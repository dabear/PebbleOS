/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>

#include <pbl/bluetooth/clients/gatt.h>
#include <pbl/pp/transport.h>
#include <pbl/pp/transports/gatt.h>
#include <pbl/util/size.h>

#include <clar.h>
#include <host/ble_att.h>
#include <host/ble_gap.h>
#include <pp/transports/gatt/ppogatt_internal.h>

// Stubs
///////////////////////////////////////////////////////////

// Fakes
///////////////////////////////////////////////////////////

#include <fake_gatt_client_operations.h>
#include <fake_gatt_client_subscriptions.h>
#include <fake_pbl_malloc.h>
#include <fake_session.h>
#include <fake_sys_work.h>
#include <fake_work.h>

#define MTU_SIZE         (158)
#define MAX_PAYLOAD_SIZE (MTU_SIZE - 3 /* ATT Header size */ - 1 /* PPoGATT Packet Header */)
//! The windows the phone offers, as libpebble3 does.
#define PHONE_WINDOW_SIZE (25)

uint16_t s_mtu_size;

#define SERIAL_NUMBER "XXXXXXXXXXXX"

uint16_t ble_att_mtu(uint16_t conn_handle) {
  return s_mtu_size;
}

static int s_num_terminations;

int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason) {
  s_num_terminations++;
  return 0;
}

int ble_gap_conn_find(uint16_t handle, struct ble_gap_conn_desc *out_desc) {
  if (out_desc != nullptr) {
    *out_desc = (struct ble_gap_conn_desc){.sec_state.encrypted = 1};
  }
  return 0;
}

bool pbl_pp_main_is_current(void) {
  return true;
}

static uint64_t s_uptime_ticks;

uint64_t pbl_uptime_ticks(void) {
  return s_uptime_ticks;
}

// Reversed PPoG only fires from a reversed-role client, which this test never creates.
int ppogatt_reversed_service_notify(uint16_t conn_handle, const uint8_t *buf, uint16_t len) {
  cl_fail("unexpected call: no reversed client in this test");
  return 0;
}

void pbl_pp_main_call(void (*callback)(void *data), void *data) {
  callback(data);
}

// Helpers
///////////////////////////////////////////////////////////

extern struct pbl_pp_session *ppogatt_get_session(void);
extern bool ppogatt_has_client(void);
extern uint32_t ppogatt_client_count(void);
extern uint8_t ppogatt_get_disconnect_counter(void);
extern void ppogatt_trigger_rx_ack_send_timeout(void);
extern enum pbl_pp_destination ppogatt_get_destination(void);
extern const struct pbl_pp_transport *ppogatt_get_transport(void);
extern const struct pbl_pp_transport *ppogatt_get_app_transport(void);

static void prv_send_next(struct pbl_pp_session *session) {
  ppogatt_get_transport()->send_next(session);
}

//! As many as the transport looks for.
#define NUM_SERVICE_INSTANCES 8
//! More than that, for the services that take the place of others.
#define NUM_PHONE_SERVICES 10
#define CHARACTERISTICS(_instance)                            \
  [_instance] = {                                             \
    [PBL_PP_GATT_CHARACTERISTIC_DATA] = (_instance) * 10 + 1, \
    [PBL_PP_GATT_CHARACTERISTIC_META] = (_instance) * 10 + 2, \
  }
static pbl_bt_characteristic_t
    s_characteristics[NUM_PHONE_SERVICES][PBL_PP_GATT_CHARACTERISTIC_NUM] = {
      CHARACTERISTICS(0), CHARACTERISTICS(1), CHARACTERISTICS(2), CHARACTERISTICS(3),
      CHARACTERISTICS(4), CHARACTERISTICS(5), CHARACTERISTICS(6), CHARACTERISTICS(7),
      CHARACTERISTICS(8), CHARACTERISTICS(9),
};

static const pbl_bt_characteristic_t s_unknown_characteristics = 0x55;

//! An instance of the service the transport has no client for, that the tests using it never
//! start: unknown characteristics are told to be its own.
#define UNKNOWN_INSTANCE (NUM_SERVICE_INSTANCES - 1)

// The service clients, on the fakes of the layer they replaced: a characteristic of an instance
// is told by its reference in s_characteristics.

static pbl_bt_characteristic_t prv_ref(uint8_t instance, uint8_t chr) {
  return (instance < NUM_PHONE_SERVICES) ? s_characteristics[instance][chr]
                                         : s_unknown_characteristics;
}

//! The service client started for each of the phone's services, by position.
static struct pbl_bt_gattc_service *s_started[NUM_PHONE_SERVICES];
//! The first of the array of the transport.
static struct pbl_bt_gattc_service *s_first_service;
static const struct pbl_bt_gattc_service_cb *s_service_cb;
static int s_num_starts;
static int s_num_rediscoveries;

static uint8_t prv_instance(pbl_bt_characteristic_t characteristic, uint8_t *chr_out) {
  for (uint8_t i = 0; i < NUM_PHONE_SERVICES; i++) {
    for (uint8_t c = 0; c < PBL_PP_GATT_CHARACTERISTIC_NUM; c++) {
      if (s_characteristics[i][c] == characteristic) {
        *chr_out = c;
        return (s_started[i] != nullptr) ? s_started[i] - s_first_service : i;
      }
    }
  }
  *chr_out = PBL_PP_GATT_CHARACTERISTIC_DATA;
  return UNKNOWN_INSTANCE;
}

//! Handles of the Data characteristics of the phone's services, by position.
static uint16_t s_data_handles[NUM_PHONE_SERVICES];

//! What is looked at without a service client.
static struct {
  uint8_t instance;
  pbl_bt_gattc_discover_cb_t cb;
  void *arg;
} s_looks[2 * NUM_SERVICE_INSTANCES];
static int s_num_looks;

int pbl_bt_gattc_discover(uint16_t conn_handle, const ble_uuid_t *svc_uuid, uint8_t instance,
                          const ble_uuid_t *const *chr_uuids, uint8_t num_chrs,
                          pbl_bt_gattc_discover_cb_t cb, void *arg) {
  cl_assert(s_num_looks < PBL_ARRAY_SIZE(s_looks));
  s_looks[s_num_looks].instance = instance;
  s_looks[s_num_looks].cb = cb;
  s_looks[s_num_looks].arg = arg;
  s_num_looks++;
  return 0;
}

//! Answers what was looked at so far, for a phone with that many services.
static void prv_answer_looks(int num_services) {
  const int num_looks = s_num_looks;

  for (int i = 0; i < num_looks; i++) {
    struct pbl_bt_gattc_chr chrs[PBL_PP_GATT_CHARACTERISTIC_NUM] = {};
    const bool is_there = s_looks[i].instance < num_services;

    if (is_there) {
      const uint16_t handle = s_data_handles[s_looks[i].instance];
      chrs[PBL_PP_GATT_CHARACTERISTIC_DATA].val_handle = handle;
      chrs[PBL_PP_GATT_CHARACTERISTIC_DATA].cccd_handle = handle + 1;
      chrs[PBL_PP_GATT_CHARACTERISTIC_META].val_handle = handle + 2;
    }
    s_looks[i].cb(0, is_there ? 0 : -ENOENT, chrs, s_looks[i].arg);
  }

  s_num_looks -= num_looks;
  memmove(s_looks, &s_looks[num_looks], s_num_looks * sizeof(s_looks[0]));
}

int pbl_bt_gattc_service_start(struct pbl_bt_gattc_service *svc, uint16_t conn_handle,
                               const struct pbl_bt_gattc_service_cb *cb) {
  cl_assert(svc->instance < NUM_PHONE_SERVICES);
  if (s_started[svc->instance] != nullptr) {
    return -EALREADY;
  }
  if (s_first_service == nullptr) {
    s_first_service = svc;
  }
  s_started[svc->instance] = svc;
  s_service_cb = cb;
  s_num_starts++;
  return 0;
}

int pbl_bt_gattc_service_rediscover(struct pbl_bt_gattc_service *svc) {
  if (s_started[svc->instance] == nullptr) {
    return -ENOTCONN;
  }
  s_num_rediscoveries++;
  return 0;
}

void pbl_bt_gattc_service_stop(struct pbl_bt_gattc_service *svc) {
  s_started[svc->instance] = nullptr;
}

static void prv_service_discovered(uint8_t instance, int status) {
  cl_assert(s_started[instance] != nullptr);
  s_started[instance]->chrs[PBL_PP_GATT_CHARACTERISTIC_DATA].val_handle =
      (status == 0) ? s_data_handles[instance] : 0;
  s_service_cb->discovered(s_started[instance], status);
}

int pbl_bt_gattc_service_subscribe(struct pbl_bt_gattc_service *svc, uint8_t chr, bool enable) {
  return gatt_client_subscriptions_subscribe(
      prv_ref(svc->instance, chr), enable ? BLESubscriptionNotifications : BLESubscriptionNone);
}

int pbl_bt_gattc_service_read(struct pbl_bt_gattc_service *svc, uint8_t chr) {
  return gatt_client_op_read(prv_ref(svc->instance, chr));
}

int pbl_bt_gattc_service_write_no_rsp(struct pbl_bt_gattc_service *svc, uint8_t chr,
                                      const void *data, uint16_t len) {
  return gatt_client_op_write_without_response(prv_ref(svc->instance, chr), data, len);
}

bool pbl_bt_gattc_service_notify_rx(struct pbl_bt_gattc_service *svc, uint16_t conn_handle,
                                    uint16_t attr_handle, struct os_mbuf *om) {
  return false;
}

// What the transport is told, by characteristic reference as the tests have them.

static void prv_handle_read_or_notification(pbl_bt_characteristic_t characteristic,
                                            const uint8_t *value, size_t value_length, int status) {
  uint8_t chr;
  const uint8_t instance = prv_instance(characteristic, &chr);
  pbl_pp_gatt_handle_read_or_notification(instance, chr, value, value_length, status);
}

static void prv_handle_subscribe(pbl_bt_characteristic_t characteristic,
                                 BLESubscription subscription_type, int status) {
  uint8_t chr;
  const uint8_t instance = prv_instance(characteristic, &chr);
  pbl_pp_gatt_handle_subscribe(instance, subscription_type != BLESubscriptionNone, status);
}

static const PPoGATTMeta s_meta_app = {
  .ppogatt_min_version = 0,
  .ppogatt_max_version = PPOGATT_VERSION,
  .app_uuid = UuidMake(0xA4, 0x83, 0x2A, 0x0E, 0x74, 0x54, 0x45, 0x32, 0xB2, 0xA2, 0x4E, 0x6F, 0x8F,
                       0x7B, 0x68, 0x6F),
  .pp_session_type = PPoGATTSessionType_System,
};

static const PPoGATTMeta s_meta_system = {
  .ppogatt_min_version = 0,
  .ppogatt_max_version = PPOGATT_VERSION,
  .app_uuid = (const Uuid)UUID_SYSTEM,
  .pp_session_type = PPoGATTSessionType_System,
};

static const PPoGATTMeta s_meta_hybrid = {
  .ppogatt_min_version = 0,
  .ppogatt_max_version = PPOGATT_VERSION,
  .app_uuid = (const Uuid)UUID_SYSTEM,
  .pp_session_type = PPoGATTSessionType_Hybrid,
};

static PPoGATTPacket s_server_reset_request = (const PPoGATTPacket){
  .sn = 0,
  .type = PPoGATTPacketTypeResetRequest,
};

static PPoGATTPacket *s_client_reset_request;
static uint16_t s_client_reset_request_size;

static PPoGATTPacket *s_client_reset_complete;
static uint16_t s_client_reset_complete_size;

static int s_tx_window_size;
static int s_rx_window_size;

static void prv_create_expected_reset_request(void) {
  s_client_reset_request_size = sizeof(PPoGATTPacket) + sizeof(PPoGATTResetRequestClientIDPayload);
  s_client_reset_request = (PPoGATTPacket *)malloc(s_client_reset_request_size);
  *s_client_reset_request = (const PPoGATTPacket){
    .sn = 0,
    .type = PPoGATTPacketTypeResetRequest,
  };
  PPoGATTResetRequestClientIDPayload *client_id_payload =
      (PPoGATTResetRequestClientIDPayload *)s_client_reset_request->payload;
  *client_id_payload = (const PPoGATTResetRequestClientIDPayload){
    .ppogatt_version = PPOGATT_VERSION,
  };
  memcpy(client_id_payload->serial_number, SERIAL_NUMBER, PBL_PP_GATT_SERIAL_NUMBER_SIZE);
}

static void prv_create_expected_reset_complete(void) {
  s_client_reset_complete_size =
      sizeof(PPoGATTPacket) + sizeof(PPoGATTResetCompleteClientIDPayload);

  s_client_reset_complete = (PPoGATTPacket *)malloc(s_client_reset_complete_size);
  *s_client_reset_complete = (const PPoGATTPacket){
    .sn = 0,
    .type = PPoGATTPacketTypeResetComplete,
  };

  *((PPoGATTResetCompleteClientIDPayload *)s_client_reset_complete->payload) =
      (const PPoGATTResetCompleteClientIDPayload){
        .ppogatt_max_rx_window = s_rx_window_size,
        .ppogatt_max_tx_window = s_tx_window_size,
  };
}

static void prv_receive_reset_request(pbl_bt_characteristic_t characteristic) {
  prv_handle_read_or_notification(characteristic, (const uint8_t *)&s_server_reset_request,
                                  sizeof(s_server_reset_request), 0);
}
static void prv_receive_reset_complete(pbl_bt_characteristic_t characteristic) {
  prv_handle_read_or_notification(characteristic, (const uint8_t *)s_client_reset_complete,
                                  s_client_reset_complete_size, 0);
}

//! Tests send it shortened by one byte per SN, across a whole window.
static const uint8_t s_short_data_fragment[PHONE_WINDOW_SIZE] = {
  0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc,
  0xdd, 0xee, 0xff, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
};

static void prv_receive_short_data_fragment(pbl_bt_characteristic_t characteristic, uint8_t sn) {
  PPoGATTPacket *packet = malloc(sizeof(PPoGATTPacket) + sizeof(s_short_data_fragment));
  packet->sn = sn;
  packet->type = PPoGATTPacketTypeData;
  memcpy(packet->payload, s_short_data_fragment, sizeof(s_short_data_fragment));
  prv_handle_read_or_notification(characteristic, (const uint8_t *)packet,
                                  sizeof(s_short_data_fragment), 0);
  free(packet);
}

static void prv_receive_ack(pbl_bt_characteristic_t characteristic, uint8_t sn) {
  const PPoGATTPacket ack = (const PPoGATTPacket){
    .sn = sn,
    .type = PPoGATTPacketTypeAck,
  };
  prv_handle_read_or_notification(characteristic, (const uint8_t *)&ack, sizeof(ack), 0);
}

static void prv_assert_sent_reset_request(pbl_bt_characteristic_t characteristic) {
  fake_gatt_client_op_assert_write(characteristic, (const uint8_t *)s_client_reset_request,
                                   s_client_reset_request_size, false /* is_response_required */);
}

static void prv_assert_sent_reset_complete(pbl_bt_characteristic_t characteristic) {
  struct PBL_PACKED {
    PPoGATTPacketType type : 3;
    uint8_t sn : PPOGATT_SN_BITS;
    PPoGATTResetCompleteClientIDPayload payload;
  } expected_response = {
    .sn = 0,
    .type = PPoGATTPacketTypeResetComplete,
    .payload = {
      .ppogatt_max_rx_window = PPOGATT_DESIRED_RX_WINDOW_SIZE,
      .ppogatt_max_tx_window = PPOGATT_SN_MOD_DIV - 1,
    },
  };

  fake_gatt_client_op_assert_write(characteristic, (const uint8_t *)&expected_response,
                                   s_client_reset_complete_size, false /* is_response_required */);

  s_tx_window_size = PBL_MIN(s_tx_window_size, expected_response.payload.ppogatt_max_tx_window);
  s_rx_window_size = PBL_MIN(s_rx_window_size, expected_response.payload.ppogatt_max_rx_window);
}

static void prv_assert_sent_ack(pbl_bt_characteristic_t characteristic, uint8_t sn) {
  const PPoGATTPacket ack = (const PPoGATTPacket){
    .sn = sn,
    .type = PPoGATTPacketTypeAck,
  };
  fake_gatt_client_op_assert_write(characteristic, (const uint8_t *)&ack, sizeof(ack),
                                   false /* is_response_required */);
}

static void prv_assert_sent_data(pbl_bt_characteristic_t characteristic, uint8_t sn,
                                 const uint8_t *data, size_t length) {
  cl_assert(length <= MAX_PAYLOAD_SIZE);
  PPoGATTPacket *packet = malloc(sizeof(PPoGATTPacket) + length);
  packet->sn = sn;
  packet->type = PPoGATTPacketTypeData;
  memcpy(packet->payload, data, length);
  fake_gatt_client_op_assert_write(characteristic, (const uint8_t *)packet,
                                   sizeof(PPoGATTPacket) + length,
                                   false /* is_response_required */);
  free(packet);
}

// Tests
///////////////////////////////////////////////////////////

void test_ppogatt__initialize(void) {
  s_tx_window_size = PHONE_WINDOW_SIZE;
  s_rx_window_size = PHONE_WINDOW_SIZE;
  prv_create_expected_reset_request();
  prv_create_expected_reset_complete();
  s_mtu_size = MTU_SIZE;
  fake_pbl_malloc_clear_tracking();
  fake_gatt_client_op_init();
  fake_gatt_client_subscriptions_init();
  fake_comm_session_init();
  memset(s_started, 0, sizeof(s_started));
  s_num_starts = 0;
  s_num_rediscoveries = 0;
  s_num_terminations = 0;
  s_num_looks = 0;
  s_uptime_ticks = 0;
  for (int i = 0; i < NUM_PHONE_SERVICES; i++) {
    s_data_handles[i] = 100 + i * 10;
  }
  pbl_pp_gatt_configure(&(const struct pbl_pp_gatt_config){.serial_number = SERIAL_NUMBER});
  pbl_pp_gatt_create();
}

static uint32_t prv_wallclock_work_count(void) {
  uint32_t count = 0;
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_fake_wallclock_started); i++) {
    if (s_fake_wallclock_started[i] != nullptr) {
      count++;
    }
  }
  return count;
}

void test_ppogatt__cleanup(void) {
  pbl_pp_gatt_destroy();
  // Answered once the phone is gone, which is to be ignored.
  prv_answer_looks(NUM_PHONE_SERVICES);
  cl_assert_equal_i(s_num_looks, 0);
  cl_assert_equal_i(ppogatt_client_count(), 0);
  cl_assert_equal_i(prv_wallclock_work_count(), 0);
  fake_wallclock_work_cleanup();
  fake_gatt_client_op_deinit();
  fake_gatt_client_subscriptions_deinit();

  // Check for leaks:
  fake_pbl_malloc_check_net_allocs();
  fake_pbl_malloc_clear_tracking();

  fake_comm_session_cleanup();
  fake_work_cleanup();
  free(s_client_reset_request);
  free(s_client_reset_complete);
}

void prv_notify_services_discovered(int num_services_to_register) {
  for (int i = 0; i < NUM_SERVICE_INSTANCES && i < num_services_to_register; i++) {
    pbl_pp_gatt_handle_service_discovered(i);
  }
}

void test_ppogatt__finds_pebble_app_and_3rd_party_app(void) {
  prv_notify_services_discovered(2);

  // Assert GATT reads requests to Meta characteristics happened:
  fake_gatt_client_op_assert_read(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META]);
  fake_gatt_client_op_assert_read(s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_META]);

  // Simulate read responses:
  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  cl_assert_equal_b(ppogatt_has_client(), true);

  prv_handle_read_or_notification(s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_app, sizeof(s_meta_app), 0);
  cl_assert_equal_b(ppogatt_has_client(), true);
  cl_assert_equal_i(ppogatt_get_destination(), PBL_PP_DESTINATION_SYSTEM);
#ifdef CONFIG_PP_TRANSPORT_GATT_SYSTEM_ONLY
  // Recovery firmwares refuse the service of the app.
  cl_assert_equal_i(ppogatt_client_count(), 1);
#else
  cl_assert_equal_i(ppogatt_client_count(), 2);
#endif
}

// Clar lists tests without preprocessing them: those of one build only are empty in the other.
void test_ppogatt__system_only_refuses_app_services_of_any_session_type(void) {
#ifdef CONFIG_PP_TRANSPORT_GATT_SYSTEM_ONLY
  PPoGATTMeta meta = s_meta_app;

  for (uint8_t type = 0; type < PPoGATTSessionTypeCount; ++type) {
    meta.pp_session_type = type;
    prv_notify_services_discovered(1);
    prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                    (const uint8_t *)&meta, sizeof(meta), 0);
    cl_assert_equal_i(ppogatt_client_count(), 0);
  }
#endif
}

void test_ppogatt__handles_unknown_read_response(void) {
  uint8_t data = 0;
  prv_handle_read_or_notification(s_unknown_characteristics, &data, sizeof(data), 0);
  // No crashes / asserts etc.
}

void test_ppogatt__handles_too_short_meta_length(void) {
  prv_notify_services_discovered(1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system,
                                  sizeof(s_meta_system) - 1 /* missing last byte */, 0);
  // No client created:
  cl_assert_equal_i(ppogatt_client_count(), 0);
  cl_assert_equal_b(ppogatt_has_client(), false);
}

void test_ppogatt__handles_session_types(void) {
  struct {
    const PPoGATTMeta *meta;
    enum pbl_pp_destination expected_destination;
  } metas[] = {
    {
      .meta = &s_meta_hybrid,
      .expected_destination = PBL_PP_DESTINATION_HYBRID,
    },
    {
      .meta = &s_meta_system,
      .expected_destination = PBL_PP_DESTINATION_SYSTEM,
    },
  };

  for (int i = 0; i < PBL_ARRAY_SIZE(metas); ++i) {
    prv_notify_services_discovered(1);
    prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                    (const uint8_t *)metas[i].meta, sizeof(PPoGATTMeta), 0);
    // Client created:
    cl_assert_equal_i(ppogatt_client_count(), 1);

    cl_assert_equal_i(ppogatt_get_destination(), metas[i].expected_destination);
    pbl_pp_gatt_invalidate_all_references();
  }
}

void test_ppogatt__refuses_version_0_only(void) {
  PPoGATTMeta meta = s_meta_system;
  meta.ppogatt_max_version = 0;

  prv_notify_services_discovered(1);
  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&meta, sizeof(meta), 0);
  cl_assert_equal_i(ppogatt_client_count(), 0);
}

void test_ppogatt__handles_unsupported_meta_ppogatt_version(void) {
  PPoGATTMeta future_meta_non_compatible = s_meta_system;
  future_meta_non_compatible.ppogatt_min_version = 0xaa;
  future_meta_non_compatible.ppogatt_max_version = 0xff;

  prv_notify_services_discovered(1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&future_meta_non_compatible,
                                  sizeof(future_meta_non_compatible), 0);
  // No client created:
  cl_assert_equal_i(ppogatt_client_count(), 0);
  cl_assert_equal_b(ppogatt_has_client(), false);
}

void test_ppogatt__handles_invalid_uuid_meta(void) {
  PPoGATTMeta meta_invalid_uuid = s_meta_system;
  meta_invalid_uuid.app_uuid = UUID_INVALID;

  prv_notify_services_discovered(1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&meta_invalid_uuid, sizeof(meta_invalid_uuid),
                                  0);
  // No client created:
  cl_assert_equal_i(ppogatt_client_count(), 0);
  cl_assert_equal_b(ppogatt_has_client(), false);
}

void test_ppogatt__deletes_existing_client_after_rediscovery(void) {
  prv_notify_services_discovered(1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  // Client created:
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_b(ppogatt_has_client(), true);

  // Rediscovery:
  pbl_pp_gatt_invalidate_all_references();
  prv_notify_services_discovered(1);

  // Still one client:
  cl_assert_equal_i(ppogatt_client_count(), 1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  // Still one client:
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_b(ppogatt_has_client(), true);
}

static void prv_discover_system_service(void) {
  pbl_pp_gatt_discover(0);
  prv_service_discovered(0, 0);
  prv_service_discovered(1, -ENOENT);
  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  cl_assert_equal_b(ppogatt_has_client(), true);
  cl_assert(s_started[0] != nullptr);
  /* Not there: still looked for. */
  cl_assert(s_started[1] != nullptr);
  cl_assert(s_started[2] == nullptr);
}

void test_ppogatt__services_changed_keeps_the_client_of_a_service_that_did_not_move(void) {
  prv_discover_system_service();

  pbl_pp_gatt_handle_services_changed();

  cl_assert_equal_i(s_num_rediscoveries, 2);
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_b(ppogatt_has_client(), true);
}

void test_ppogatt__services_changed_looks_again_for_the_service_that_was_not_there(void) {
  prv_discover_system_service();

  /* Looked for again, not started over: a burst of changes looks for it once. */
  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(s_num_rediscoveries, 2);
  cl_assert(s_started[2] == nullptr);

  prv_service_discovered(1, 0);
  cl_assert_equal_i(ppogatt_client_count(), 2);
  cl_assert_equal_b(ppogatt_has_client(), true);
  cl_assert(s_started[2] != nullptr);
}

void test_ppogatt__services_changed_starts_over_with_a_service_that_moved(void) {
  prv_discover_system_service();

  pbl_pp_gatt_handle_services_changed();
  prv_service_discovered(0, 0);

  // A new client, yet to read what the service is for:
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_b(ppogatt_has_client(), false);
}

void test_ppogatt__services_changed_deletes_the_client_of_a_service_that_is_gone(void) {
  prv_discover_system_service();

  pbl_pp_gatt_handle_services_changed();
  prv_service_discovered(0, -ENOENT);

  cl_assert_equal_i(ppogatt_client_count(), 0);
  cl_assert(s_started[0] != nullptr);
}

void test_ppogatt__services_changed_finds_a_service_that_comes_back(void) {
  prv_discover_system_service();

  pbl_pp_gatt_handle_services_changed();
  prv_service_discovered(0, -ENOENT);

  /* The app publishes it again. */
  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(s_num_rediscoveries, 4);
  prv_service_discovered(0, 0);
  cl_assert_equal_i(ppogatt_client_count(), 1);
  // A new client, yet to read what the service is for:
  cl_assert_equal_b(ppogatt_has_client(), false);
}

void test_ppogatt__handle_subscribe_to_unknown_characteristic(void) {
  prv_handle_subscribe(s_unknown_characteristics, BLESubscriptionNotifications, 0);

  // Expect to unsubscribe from the Data characteristic of the service it was told to be in:
  fake_gatt_client_subscriptions_assert_subscribe(
      s_characteristics[UNKNOWN_INSTANCE][PBL_PP_GATT_CHARACTERISTIC_DATA], BLESubscriptionNone);
}

void test_ppogatt__cleanup_client_when_meta_read_fails(void) {
  fake_gatt_client_op_set_read_return_value(-EINVAL);
  prv_notify_services_discovered(1);
  cl_assert_equal_i(ppogatt_client_count(), 0);
}

// Fires the pending meta-read retry timer and re-delivers a failing meta read
// response, advancing one step through the PPOGATT_META_READ_RETRY_COUNT_MAX
// retry budget. Used to drive a retriable meta failure to client deletion.
static void prv_fail_meta_read_retry(pbl_bt_characteristic_t meta, const uint8_t *value,
                                     size_t value_length, int status) {
  fake_work_fire(fake_work_get_next());
  prv_handle_read_or_notification(meta, value, value_length, status);
}

void test_ppogatt__cleanup_client_when_meta_read_gets_error_response(void) {
  fake_gatt_client_op_set_read_return_value(0);
  prv_notify_services_discovered(1);

  pbl_bt_characteristic_t meta = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META];

  // A failing meta read is now retriable (commit 8651be8fb): the first failure
  // schedules a retry rather than deleting the client.
  prv_handle_read_or_notification(meta, nullptr, 0, BLE_ATT_ERR_INVALID_HANDLE);
  cl_assert_equal_i(ppogatt_client_count(), 1);

  // Exhaust the remaining retries; the client is deleted only after
  // PPOGATT_META_READ_RETRY_COUNT_MAX failures.
  for (int i = 1; i < PPOGATT_META_READ_RETRY_COUNT_MAX; i++) {
    prv_fail_meta_read_retry(meta, nullptr, 0, BLE_ATT_ERR_INVALID_HANDLE);
  }
  cl_assert_equal_i(ppogatt_client_count(), 0);
}

void test_ppogatt__cleanup_client_when_data_subscription_cccd_write_failed(void) {
  fake_gatt_client_subscriptions_set_subscribe_return_value(-EINVAL);

  prv_notify_services_discovered(1);

  pbl_bt_characteristic_t meta = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META];

  // The meta read succeeds, but the data subscription cccd write fails. That is
  // now treated as a retriable failure (commit 8651be8fb), so the first attempt
  // schedules a retry instead of deleting the client.
  prv_handle_read_or_notification(meta, (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  cl_assert_equal_i(ppogatt_client_count(), 1);

  // Each retry re-reads the meta (success) and re-attempts the failing
  // subscription; the client is deleted only after the retry budget is spent.
  for (int i = 1; i < PPOGATT_META_READ_RETRY_COUNT_MAX; i++) {
    prv_fail_meta_read_retry(meta, (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  }
  cl_assert_equal_i(ppogatt_client_count(), 0);
  cl_assert_equal_b(ppogatt_has_client(), false);
}

void test_ppogatt__cleanup_client_when_data_subscription_error_response(void) {
  prv_notify_services_discovered(1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  // Expect subscribe request was made:
  fake_gatt_client_subscriptions_assert_subscribe(
      s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], BLESubscriptionNotifications);
  // Simulate getting the subscription failure:
  prv_handle_subscribe(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                       BLESubscriptionNotifications, BLE_ATT_ERR_READ_NOT_PERMITTED);
  cl_assert_equal_i(ppogatt_client_count(), 0);
  cl_assert_equal_b(ppogatt_has_client(), false);
}

static void prv_discover_and_read_meta_and_reset(void) {
  prv_notify_services_discovered(1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  // Expect subscribe request was made:
  fake_gatt_client_subscriptions_assert_subscribe(
      s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], BLESubscriptionNotifications);
  // Simulate getting the subscription confirmation:
  prv_handle_subscribe(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                       BLESubscriptionNotifications, 0);

  // Expect Reset to be initiated ("Reset Request" sent by FW):
  prv_assert_sent_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  // Session should still no have opened yet:
  cl_assert_equal_i(fake_comm_session_open_call_count(), 0);
}

void test_ppogatt__open_session_when_found_pebble_app(void) {
  prv_discover_and_read_meta_and_reset();

  // Simulate getting "Reset Complete" from remote:
  prv_receive_reset_complete(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  // Expect "Reset Complete" to be sent by FW:
  prv_assert_sent_reset_complete(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  // Expect Session to be opened now:
  cl_assert_equal_i(fake_comm_session_open_call_count(), 1);
}

void test_ppogatt__start_reset_upon_out_of_range_ack(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  // Simulate getting an Ack that's outside of the window of outstanding SNs:
  prv_receive_ack(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], PPOGATT_SN_MOD_DIV / 2);
  // Expect Reset to be initiated ("Reset Request" sent by FW):
  prv_assert_sent_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
}

void test_ppogatt__ignore_retransmitted_ack(void) {
  test_ppogatt__open_session_when_found_pebble_app();

  struct pbl_pp_session *session = ppogatt_get_session();
  for (uint8_t sn = 0; sn < 3; ++sn) {
    const bool success = fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                                 sizeof(s_short_data_fragment));
    cl_assert_equal_b(success, true);
    prv_send_next(session);
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment));
  }

  // Receive ACK for first data packet with sn=0:
  prv_receive_ack(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);

  // Pretend data packets with sn=1 got lost in the ether, but data sn=2 was received...

  // Receive a retransmit for the ACK sn=0, to indicate data was missing.
  prv_receive_ack(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);

  // The retransmitted ACK should be ignored.
  fake_gatt_client_op_assert_no_write();

  // Session shouldn't get closed:
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

void test_ppogatt__ignore_server_reset_request_while_resetting_due_to_server_reset_request(void) {
  test_ppogatt__open_session_when_found_pebble_app();

  prv_receive_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  prv_assert_sent_reset_complete(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  prv_receive_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  fake_gatt_client_op_assert_no_write();
}

void test_ppogatt__ignore_server_reset_request_while_resetting_due_to_own_reset_request(void) {
  prv_notify_services_discovered(1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  prv_handle_subscribe(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                       BLESubscriptionNotifications, 0);

  // Expect Reset to be initiated ("Reset Request" sent by FW):
  prv_assert_sent_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  prv_receive_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  fake_gatt_client_op_assert_no_write();
}

void test_ppogatt__timeout_waiting_for_reset_complete_remote_initiated(void) {
  test_ppogatt__open_session_when_found_pebble_app();

  prv_receive_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  prv_assert_sent_reset_complete(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  // Timeout waiting for "Reset Complete":
  for (int i = 0; i < PPOGATT_TIMEOUT_TICKS; ++i) {
    fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
  }

  // Expect "Reset Request" sent by FW:
  prv_assert_sent_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
}

void test_ppogatt__timeout_waiting_for_reset_complete_self_initiated(void) {
  prv_discover_and_read_meta_and_reset();

  // Timeout waiting for "Reset Complete":
  for (int i = 0; i < PPOGATT_TIMEOUT_TICKS; ++i) {
    fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
  }

  // Expect "Reset Request" sent by FW:
  prv_assert_sent_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
}

void test_ppogatt__server_reset_request_while_pending_ack(void) {
  test_ppogatt__open_session_when_found_pebble_app();

  // Simulate outbound queue full, so ack will have to wait until there's buffer space:
  fake_gatt_client_op_set_write_return_value(-ENOMEM);
  // Receive data (that needs to be ack'd):
  uint8_t sn = 0;
  prv_receive_short_data_fragment(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn);
  fake_gatt_client_op_assert_no_write();

  // Receive Reset Request:
  prv_receive_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  fake_gatt_client_op_assert_no_write();

  // Simulate outbound queue having space again, the retry timer resends:
  fake_gatt_client_op_set_write_return_value(0);
  fake_work_fire(fake_work_get_next());

  // Expect Reset Complete to be sent out, but nothing more than that:
  prv_assert_sent_reset_complete(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  fake_gatt_client_op_assert_no_write();

  // In the past we had a bug here where the pending ACK would get sent out.
}

void test_ppogatt__ignore_invalid_packet_type(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  PPoGATTPacket packet = {
    .sn = 0,
    .type = PPoGATTPacketTypeInvalidRangeStart,
  };
  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                                  (const uint8_t *)&packet, sizeof(packet), 0);
  // No crash etc, client still alive:
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_b(ppogatt_has_client(), true);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

void test_ppogatt__ignore_reset_complete_while_open(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  // Simulate getting "Reset Complete" from remote:
  prv_receive_reset_complete(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  // No crash etc, client still alive:
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_b(ppogatt_has_client(), true);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

void test_ppogatt__ignore_data_during_reset(void) {
  prv_notify_services_discovered(1);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  prv_handle_subscribe(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                       BLESubscriptionNotifications, 0);

  // Expect Reset to be initiated ("Reset Request" sent by FW):
  prv_assert_sent_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  // Receive data:
  prv_receive_short_data_fragment(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                                  3 /* sn */);

  // Simulate getting "Reset Complete" from remote:
  prv_receive_reset_complete(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  // Expect "Reset Complete" to be sent by FW:
  prv_assert_sent_reset_complete(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  // Expect Session to be opened now:
  cl_assert_equal_i(fake_comm_session_open_call_count(), 1);
}

void test_ppogatt__ignore_zero_length_notification(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], nullptr, 0,
                                  0);
  // No crash etc, client still alive:
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_b(ppogatt_has_client(), true);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

void test_ppogatt__ack_received_data(void) {
  test_ppogatt__open_session_when_found_pebble_app();

  // Receive data:
  for (uint8_t i = 0; i < PPOGATT_SN_MOD_DIV + 1; ++i) {
    const uint8_t sn = i % PPOGATT_SN_MOD_DIV;
    ppogatt_trigger_rx_ack_send_timeout();
    prv_receive_short_data_fragment(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn);
    prv_assert_sent_ack(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn);
  }
}

void test_ppogatt__defer_ack_until_half_rx_window_received(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  struct pbl_pp_session *session = ppogatt_get_session();
  const pbl_bt_characteristic_t data = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA];

  // An Ack every half window:
  const uint8_t num_packets = s_rx_window_size / 2;
  for (uint8_t sn = 0; sn < num_packets - 1; ++sn) {
    prv_receive_short_data_fragment(data, sn);
    // Send attempts don't count as received packets:
    for (uint8_t i = 0; i < s_rx_window_size; ++i) {
      prv_send_next(session);
    }
    fake_gatt_client_op_assert_no_write();
  }
  prv_receive_short_data_fragment(data, num_packets - 1);
  prv_assert_sent_ack(data, num_packets - 1);
}

void test_ppogatt__close(void) {
  test_ppogatt__open_session_when_found_pebble_app();

  struct pbl_pp_session *session = ppogatt_get_session();
  cl_assert(session);

  ppogatt_get_transport()->close(session);

  cl_assert_equal_b(ppogatt_has_client(), false);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 1);
}

void test_ppogatt__missing_inbound_packet(void) {
  test_ppogatt__open_session_when_found_pebble_app();

  // Receive data:
  prv_receive_short_data_fragment(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                                  1 /* sn (expecting sn=0) */);
  // Expect nothing to be sent, rely on other end to hit time-out and retransmit
  fake_gatt_client_op_assert_no_write();
}

void test_ppogatt__send_data_max_payload_size(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  uint8_t *data = malloc(MAX_PAYLOAD_SIZE);
  memset(data, 0x55, MAX_PAYLOAD_SIZE);

  // The fake send buffer holds this many:
  const uint8_t num_packets = PBL_MIN(s_tx_window_size, 4);
  struct pbl_pp_session *session = ppogatt_get_session();
  for (uint8_t sn = 0; sn < num_packets; ++sn) {
    cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, data, MAX_PAYLOAD_SIZE),
                      true);
    prv_send_next(session);
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn, data,
                         MAX_PAYLOAD_SIZE);
  }

  free(data);
}

void test_ppogatt__cap_number_of_data_packets_in_flight(void) {
  test_ppogatt__open_session_when_found_pebble_app();

  uint8_t sn = 0;
  struct pbl_pp_session *session = ppogatt_get_session();
  // The phone's window is taken whatever the MTU:
  cl_assert_equal_i(s_tx_window_size, PHONE_WINDOW_SIZE);

  // Get s_rx_window_size packets in flight:
  for (sn = 0; sn < s_tx_window_size; ++sn) {
    const bool success = fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                                 sizeof(s_short_data_fragment));
    printf("SEND %d %d\n", sn, success);
    cl_assert_equal_b(success, true);
    prv_send_next(session);
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment));
  }

  printf("done\n");

  // Enqueue another:
  cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                            sizeof(s_short_data_fragment)),
                    true);
  prv_send_next(session);
  fake_gatt_client_op_assert_no_write();

  // Ack the first one (sn=0):
  prv_receive_ack(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 0 /* sn */);

  // The last enqueued one should now be sent out:
  prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                       s_short_data_fragment, sizeof(s_short_data_fragment));
}

void test_ppogatt__receive_ack_for_all_packets_in_flight(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  uint8_t sn = 0;
  struct pbl_pp_session *session = ppogatt_get_session();

  // Get s_tx_window_size packets in flight:
  for (sn = 0; sn < s_tx_window_size; ++sn) {
    cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                              sizeof(s_short_data_fragment)),
                      true);
    prv_send_next(session);
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment));
  }

  // Ack the last one (sn == s_tx_window_size - 1), which will be interpreted as Ack'ing all
  // the packets before it too:
  prv_receive_ack(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                  s_tx_window_size - 1 /* sn */);

  // We should now be able to submit s_tx_window_size packets again:
  for (sn = s_tx_window_size; sn < 2 * s_tx_window_size; ++sn) {
    cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                              sizeof(s_short_data_fragment)),
                      true);
    prv_send_next(session);
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment));
  }
}

void test_ppogatt__handle_client_disappearing_for_send_callback(void) {
  // send_next runs after the session may have closed: a session the transport does not own
  // must be ignored.
  uint8_t fake_session = 0;
  prv_send_next((struct pbl_pp_session *)&fake_session);
  // No crashes, no writes, etc.
  fake_gatt_client_op_assert_no_write();
}

void test_ppogatt__retry_send_with_backoff_when_bluetooth_stack_out_of_buffers(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  struct pbl_pp_session *session = ppogatt_get_session();
  const pbl_bt_characteristic_t data = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA];

  for (uint8_t sn = 0; sn < 2; ++sn) {
    fake_gatt_client_op_set_write_return_value(-ENOMEM);
    cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                              sizeof(s_short_data_fragment)),
                      true);
    prv_send_next(session);

    // NimBLE has no "Buffer Empty" event; the retry timer backs off:
    uint32_t delay_ms = PPOGATT_SEND_RETRY_DELAY_MS;
    for (int i = 0; i < 6; ++i) {
      fake_gatt_client_op_assert_no_write();
      cl_assert_equal_i(fake_work_timeout_ms(fake_work_get_next()),
                        PBL_MIN(delay_ms, PPOGATT_SEND_RETRY_MAX_DELAY_MS));
      fake_work_fire(fake_work_get_next());
      delay_ms *= 2;
    }

    fake_gatt_client_op_set_write_return_value(0);
    fake_work_fire(fake_work_get_next());
    prv_assert_sent_data(data, sn, s_short_data_fragment, sizeof(s_short_data_fragment));
    // The next stall starts over at the shortest delay.
  }
}

void test_ppogatt__retransmit_timed_out_data_packets_all_at_once(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  uint8_t sn = 0;
  struct pbl_pp_session *session = ppogatt_get_session();

  // Get s_tx_window_size packets in flight:
  for (sn = 0; sn < s_tx_window_size; ++sn) {
    cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                              sizeof(s_short_data_fragment) - sn),
                      true);
    prv_send_next(session);
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment) - sn);
  }

  // Simulate the timer firing a bunch of times to expire the timeout for all the packets:
  for (int i = 0; i < PPOGATT_TIMEOUT_TICKS; ++i) {
    fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
  }

  fake_comm_session_process_send_next();

  // The data should *NOT* get concatenated in a single packet, even though it might fit. The
  // fragmentation should be the same as the previous transmission pass, because there is a race
  // condition where there are Ack(s) in flight for the "original" data packets. Because we're
  // using the same SNs, we cannot change the fragmentation, because we cannot know whether they
  // would refer to the old or new fragmentation.

  for (sn = 0; sn < s_tx_window_size; ++sn) {
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn /* sn */,
                         s_short_data_fragment, sizeof(s_short_data_fragment) - sn);
  }
}

void test_ppogatt__retransmit_timed_out_data_packets_first_but_not_later_ones(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  uint8_t sn = 0;
  struct pbl_pp_session *session = ppogatt_get_session();

  // Get s_tx_window_size packets in flight:
  uint8_t secs_passed = 0;
  for (sn = 0; sn < s_tx_window_size; ++sn) {
    cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                              sizeof(s_short_data_fragment) - sn),
                      true);
    prv_send_next(session);
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment) - sn);
    if (sn == 0 || sn == 1) {
      // Make the first and second packet time out each, one second earlier
      // than the 3rd and 4rd packets:
      fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
      ++secs_passed;
    }
    cl_assert(secs_passed < PPOGATT_TIMEOUT_TICKS);
  }

  // Simulate the timer firing a bunch of times to expire the timeout for the in-flight
  // packets This will trigger a retransmit of the un-acked packets
  for (int i = 0; i < PPOGATT_TIMEOUT_TICKS - 1; ++i) {
    fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
  }

  fake_comm_session_process_send_next();

  for (sn = 0; sn < s_tx_window_size; ++sn) {
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn /* sn */,
                         s_short_data_fragment, sizeof(s_short_data_fragment) - sn);
  }
}

void test_ppogatt__retransmit_timed_out_data_packets_race_everything_acked_at_once(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  struct pbl_pp_session *session = ppogatt_get_session();

  // Get s_tx_window_size packets in flight:
  uint8_t sn = 0;
  for (; sn < s_tx_window_size; ++sn) {
    cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                              sizeof(s_short_data_fragment) - sn),
                      true);
    prv_send_next(session);
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment) - sn);
  }

  // Time-out all packets in flight, rolling back for retransmission:
  for (int i = 0; i < PPOGATT_TIMEOUT_TICKS; ++i) {
    fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
  }

  // Simulate receiving an ack for the last, after the roll-back, but before the packets are
  // retransmitted (the last part shouldn't matter much, but simplifies the test a bit)
  prv_receive_ack(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                  (sn - 1) % PPOGATT_SN_MOD_DIV);

  // Some new data has been queued up in the mean time:
  cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                            sizeof(s_short_data_fragment)),
                    true);
  // Only now the background work queue callback is fired (prv_send_next_packets_async):
  fake_comm_session_process_send_next();

  // Expect the new data to come through, no retransmissions at all.
  // (They all got considered Ack'd by the one Ack)
  prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn /* sn */,
                       s_short_data_fragment, sizeof(s_short_data_fragment));
}

void test_ppogatt__retransmit_max_number_of_times(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  struct pbl_pp_session *session = ppogatt_get_session();

  // Get a packet in flight:
  uint8_t sn = 0;
  cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                            sizeof(s_short_data_fragment) - sn),
                    true);
  prv_send_next(session);
  prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                       s_short_data_fragment, sizeof(s_short_data_fragment) - sn);

  for (int j = 0; j < PPOGATT_TIMEOUT_COUNT_MAX - 1; ++j) {
    // Time-out the packet over and over until (max - 1) is reached:
    for (int i = 0; i < PPOGATT_TIMEOUT_TICKS; ++i) {
      fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
    }
    fake_comm_session_process_send_next();
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment) - sn);
  }

  // The last straw:
  for (int i = 0; i < PPOGATT_TIMEOUT_TICKS; ++i) {
    fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
  }
  prv_assert_sent_reset_request(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
}

void test_ppogatt__make_sure_timeout_reset_after_data_ack(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  struct pbl_pp_session *session = ppogatt_get_session();

  uint8_t num_packets = s_tx_window_size;

  // Get a packet in flight:
  for (int sn = 0; sn < num_packets; sn++) {
    cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                              sizeof(s_short_data_fragment) - sn),
                      true);
    prv_send_next(session);
  }

  for (int sn = 0; sn < num_packets; sn++) {
    for (int i = 0; i < (PPOGATT_TIMEOUT_TICKS - 1); ++i) {
      fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
    }

    prv_receive_ack(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn /* sn */);
  }

  fake_comm_session_process_send_next();

  for (int sn = 0; sn < num_packets; sn++) {
    prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], sn,
                         s_short_data_fragment, sizeof(s_short_data_fragment) - sn);
  }

  // There should be no writes we haven't already checked for. That would only happen if we timed
  // out!
  fake_gatt_client_op_assert_no_write();
}

void test_ppogatt__send_retried_when_out_of_heap(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  struct pbl_pp_session *session = ppogatt_get_session();

  cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                            sizeof(s_short_data_fragment)),
                    true);
  fake_malloc_set_largest_free_block(0);
  prv_send_next(session);
  fake_gatt_client_op_assert_no_write();

  fake_malloc_set_largest_free_block(~0);
  fake_work_fire(fake_work_get_next());
  prv_assert_sent_data(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 0,
                       s_short_data_fragment, sizeof(s_short_data_fragment));
  fake_gatt_client_op_assert_no_write();
}

void test_ppogatt__mtu_zero_due_to_disconnection(void) {
  test_ppogatt__open_session_when_found_pebble_app();
  struct pbl_pp_session *session = ppogatt_get_session();

  // Get a packet in flight:
  uint8_t sn = 0;
  cl_assert_equal_b(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                            sizeof(s_short_data_fragment) - sn),
                    true);
  fake_malloc_set_largest_free_block(1000);
  s_mtu_size = 0;
  prv_send_next(session);
  // No crash
}

//! When client ID info got added to the Reset Packet, a potential buffer overrun
//! situation got introduced accidentally. This test is a white-box test to catch this issue.
//! For the Reset Packet, a buffer needs to be allocated. The size of this buffer is based upon
//! the MTU of the connection. It's possible the lookup fails and returns 0. In this case, the
//! packet shouldn't be attempted to be written at all, because it will not fit and overrun the
//! buffer.
void test_ppogatt__mtu_zero_due_to_service_rediscovery_while_resetting(void) {
  pbl_pp_gatt_handle_service_discovered(0);

  prv_handle_read_or_notification(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  // Expect subscribe request was made:
  fake_gatt_client_subscriptions_assert_subscribe(
      s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], BLESubscriptionNotifications);

  // The connection may be gone, which makes the ble_att_mtu call return 0.
  s_mtu_size = 0;

  // Simulate getting the subscription confirmation, this will normally trigger PPoGATT to try to
  // write out the Reset packet, but because the MTU is couldn't be looked up, no packet should get
  // sent out:
  prv_handle_subscribe(s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA],
                       BLESubscriptionNotifications, 0);

  // Expect nothing to be sent out by FW:
  fake_gatt_client_op_assert_no_write();

  // No crash nor DUMA failures
}

void test_ppogatt__unsubscribe_when_no_memory_for_comm_session(void) {
  // TODO
}

//! Takes a service of the phone from its discovery to an open session.
static void prv_open_discovered_service(uint8_t instance, const PPoGATTMeta *meta) {
  const pbl_bt_characteristic_t data = s_characteristics[instance][PBL_PP_GATT_CHARACTERISTIC_DATA];
  const pbl_bt_characteristic_t meta_chr =
      s_characteristics[instance][PBL_PP_GATT_CHARACTERISTIC_META];
  const int open_count = fake_comm_session_open_call_count();

  fake_gatt_client_op_assert_read(meta_chr);
  prv_handle_read_or_notification(meta_chr, (const uint8_t *)meta, sizeof(*meta), 0);
  fake_gatt_client_subscriptions_assert_subscribe(data, BLESubscriptionNotifications);
  prv_handle_subscribe(data, BLESubscriptionNotifications, 0);
  prv_assert_sent_reset_request(data);
  prv_receive_reset_complete(data);
  prv_assert_sent_reset_complete(data);
  cl_assert_equal_i(fake_comm_session_open_call_count(), open_count + 1);
}

static void prv_open_service(uint8_t instance, const PPoGATTMeta *meta) {
  pbl_pp_gatt_handle_service_discovered(instance);
  prv_open_discovered_service(instance, meta);
}

static void prv_send_acknowledged(struct pbl_pp_session *session, pbl_bt_characteristic_t data,
                                  uint8_t sn) {
  cl_assert(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                    sizeof(s_short_data_fragment)));
  prv_send_next(session);
  prv_assert_sent_data(data, sn, s_short_data_fragment, sizeof(s_short_data_fragment));
  prv_receive_ack(data, sn);
}

void test_ppogatt__reads_meta_of_every_service_instance(void) {
  prv_notify_services_discovered(NUM_SERVICE_INSTANCES);

  for (int i = 0; i < NUM_SERVICE_INSTANCES; i++) {
    fake_gatt_client_op_assert_read(s_characteristics[i][PBL_PP_GATT_CHARACTERISTIC_META]);
  }
}

void test_ppogatt__system_service_at_any_instance(void) {
  for (uint8_t instance = 4; instance < NUM_SERVICE_INSTANCES; instance++) {
    const pbl_bt_characteristic_t data =
        s_characteristics[instance][PBL_PP_GATT_CHARACTERISTIC_DATA];

    prv_open_service(instance, &s_meta_system);
    struct pbl_pp_session *system = pbl_pp_session_get_system();
    cl_assert(system != nullptr);
    cl_assert_equal_p(ppogatt_get_session(), system);

    prv_send_acknowledged(system, data, 0);
    ppogatt_trigger_rx_ack_send_timeout();
    prv_receive_short_data_fragment(data, 0);
    prv_assert_sent_ack(data, 0);
    fake_gatt_client_op_assert_no_write();

    pbl_pp_gatt_invalidate_all_references();
    cl_assert_equal_i(ppogatt_client_count(), 0);
  }
}

// Services of third party phone apps
///////////////////////////////////////////////////////////

// Recovery firmwares refuse them. Clar lists tests without preprocessing them, so they cannot be
// left out of that build.
#ifdef CONFIG_PP_TRANSPORT_GATT_SYSTEM_ONLY
#define SKIP_IF_SYSTEM_ONLY() return
#else
#define SKIP_IF_SYSTEM_ONLY()
#endif

static const Uuid s_app_b_uuid = UuidMake(0xA4, 0x83, 0x2A, 0x0E, 0x74, 0x54, 0x45, 0x32, 0xB2,
                                          0xA2, 0x4E, 0x6F, 0x8F, 0x7B, 0x68, 0x70);

static struct pbl_pp_session *prv_assert_app_session(const Uuid *app_uuid) {
  struct pbl_pp_session *session = pbl_pp_session_get_app_for(app_uuid);

  cl_assert(session != nullptr);
  cl_assert(pbl_pp_session_is_app(session));
  cl_assert_equal_p(pbl_pp_session_get_transport(session), ppogatt_get_app_transport());
  return session;
}

void test_ppogatt__app_service_opens_app_session_whatever_its_session_type(void) {
  SKIP_IF_SYSTEM_ONLY();
  PPoGATTMeta meta = s_meta_app;

  for (uint8_t type = 0; type < PPoGATTSessionTypeCount; ++type) {
    meta.pp_session_type = type;
    prv_open_service(0, &meta);

    prv_assert_app_session(&s_meta_app.app_uuid);
    cl_assert_equal_p(pbl_pp_session_get_system(), nullptr);
    // Only the system client counts as one.
    cl_assert(!ppogatt_has_client());
    cl_assert_equal_p(ppogatt_get_session(), nullptr);

    pbl_pp_gatt_invalidate_all_references();
    cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), nullptr);
  }
}

static void prv_assert_system_and_app_coexist(struct pbl_pp_session *system) {
  cl_assert_equal_i(ppogatt_client_count(), 2);
  cl_assert(ppogatt_has_client());
  cl_assert_equal_i(ppogatt_get_destination(), PBL_PP_DESTINATION_SYSTEM);
  cl_assert_equal_p(ppogatt_get_session(), system);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  cl_assert_equal_p(pbl_pp_session_get_transport(system), ppogatt_get_transport());
  prv_assert_app_session(&s_meta_app.app_uuid);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

void test_ppogatt__app_service_found_last_keeps_system_client(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_open_service(0, &s_meta_system);
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  prv_open_service(1, &s_meta_app);

  prv_assert_system_and_app_coexist(system);
}

void test_ppogatt__app_service_found_first_keeps_system_client(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_open_service(0, &s_meta_app);
  prv_open_service(1, &s_meta_system);

  prv_assert_system_and_app_coexist(pbl_pp_session_get_system());
}

void test_ppogatt__services_of_two_apps_coexist_with_system_client(void) {
  SKIP_IF_SYSTEM_ONLY();
  PPoGATTMeta meta_b = s_meta_app;
  meta_b.app_uuid = s_app_b_uuid;

  prv_open_service(0, &s_meta_system);
  prv_open_service(1, &s_meta_app);
  prv_open_service(2, &meta_b);

  cl_assert_equal_i(ppogatt_client_count(), 3);
  cl_assert(ppogatt_has_client());
  cl_assert(pbl_pp_session_get_system() != nullptr);
  struct pbl_pp_session *a = prv_assert_app_session(&s_meta_app.app_uuid);
  struct pbl_pp_session *b = prv_assert_app_session(&s_app_b_uuid);
  cl_assert(a != b);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

void test_ppogatt__service_of_same_app_replaces_only_the_older_one(void) {
  SKIP_IF_SYSTEM_ONLY();
  PPoGATTMeta meta_b = s_meta_app;
  meta_b.app_uuid = s_app_b_uuid;

  prv_open_service(0, &s_meta_system);
  prv_open_service(1, &s_meta_app);
  prv_open_service(2, &meta_b);
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  struct pbl_pp_session *b = pbl_pp_session_get_app_for(&s_app_b_uuid);

  // The app runs again, while iOS still shows the service of its previous run.
  pbl_pp_gatt_handle_service_discovered(3);
  fake_gatt_client_op_assert_read(s_characteristics[3][PBL_PP_GATT_CHARACTERISTIC_META]);
  prv_handle_read_or_notification(s_characteristics[3][PBL_PP_GATT_CHARACTERISTIC_META],
                                  (const uint8_t *)&s_meta_app, sizeof(s_meta_app), 0);

  cl_assert_equal_i(fake_comm_session_close_call_count(), 1);
  cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), nullptr);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  cl_assert_equal_p(pbl_pp_session_get_app_for(&s_app_b_uuid), b);
  cl_assert_equal_i(ppogatt_client_count(), 3);

  // The new service opens a new app session.
  const pbl_bt_characteristic_t data = s_characteristics[3][PBL_PP_GATT_CHARACTERISTIC_DATA];
  fake_gatt_client_subscriptions_assert_subscribe(data, BLESubscriptionNotifications);
  prv_handle_subscribe(data, BLESubscriptionNotifications, 0);
  prv_assert_sent_reset_request(data);
  prv_receive_reset_complete(data);
  prv_assert_sent_reset_complete(data);
  prv_assert_app_session(&s_meta_app.app_uuid);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 1);

  // Data from the service of the previous run is ignored, not acknowledged.
  prv_receive_short_data_fragment(s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);
  ppogatt_trigger_rx_ack_send_timeout();
  fake_gatt_client_op_assert_no_write();
  cl_assert_equal_i(fake_comm_session_close_call_count(), 1);
}

static void prv_advance_until_resets_run_out(void) {
  const int ticks =
      (PPOGATT_TIMEOUT_COUNT_MAX + PPOGATT_RESET_COUNT_MAX + 1) * PPOGATT_TIMEOUT_TICKS;
  for (int i = 0; i < ticks; ++i) {
    fake_wallclock_work_advance(1, PPOGATT_TIMEOUT_TICK_INTERVAL_SECS);
    fake_comm_session_process_send_next();
  }
  fake_gatt_client_op_clear_write_list();
}

//! Sends a packet the phone never acknowledges, then lets every timeout and reset run out.
static void prv_time_out_until_resets_run_out(struct pbl_pp_session *session,
                                              pbl_bt_characteristic_t data) {
  cl_assert(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                    sizeof(s_short_data_fragment)));
  prv_send_next(session);
  prv_assert_sent_data(data, 0, s_short_data_fragment, sizeof(s_short_data_fragment));
  prv_advance_until_resets_run_out();
}

void test_ppogatt__unresponsive_app_service_keeps_the_link_and_system_session(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_open_service(0, &s_meta_system);
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  prv_open_service(1, &s_meta_app);
  struct pbl_pp_session *app = prv_assert_app_session(&s_meta_app.app_uuid);
  const pbl_bt_characteristic_t system_data = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA];
  const pbl_bt_characteristic_t app_data = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA];

  // The system session got its version reply.
  prv_send_acknowledged(system, system_data, 0);

  // The version request, to the service of a phone app that was killed:
  prv_time_out_until_resets_run_out(app, app_data);

  cl_assert_equal_i(s_num_terminations, 0);
  cl_assert_equal_i(ppogatt_get_disconnect_counter(), 0);
  cl_assert_equal_i(ppogatt_client_count(), 2);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), nullptr);
  // The stalled client does not keep the ack timer running.
  cl_assert_equal_i(prv_wallclock_work_count(), 0);

  // The system client carries on where it was, with no reset.
  prv_send_acknowledged(system, system_data, 1);
  fake_gatt_client_op_assert_no_write();

  // The phone app runs again and resets its service.
  prv_receive_reset_request(app_data);
  prv_assert_sent_reset_complete(app_data);
  prv_receive_reset_complete(app_data);
  prv_assert_app_session(&s_meta_app.app_uuid);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
}

//! Finds the services of the system and of an app, and lets the one of the app stall.
static void prv_discover_system_and_stalled_app(void) {
  pbl_pp_gatt_discover(0);
  prv_service_discovered(0, 0);
  prv_open_discovered_service(0, &s_meta_system);
  // The system session got its version reply.
  prv_send_acknowledged(pbl_pp_session_get_system(),
                        s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);
  prv_service_discovered(1, 0);
  prv_open_discovered_service(1, &s_meta_app);
  prv_service_discovered(2, -ENOENT);

  prv_time_out_until_resets_run_out(prv_assert_app_session(&s_meta_app.app_uuid),
                                    s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  cl_assert_equal_i(ppogatt_client_count(), 2);
  cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), nullptr);
}

void test_ppogatt__stalled_app_client_reclaimed_on_disconnect(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_discover_system_and_stalled_app();

  // What the gateway does when the phone disconnects, then connects.
  pbl_pp_gatt_destroy();
  cl_assert_equal_i(ppogatt_client_count(), 0);
  pbl_pp_gatt_create();

  // The service starts over, with all its resets.
  prv_discover_system_and_stalled_app();
}

void test_ppogatt__stalled_app_client_reclaimed_when_its_service_moved_or_is_gone(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_discover_system_and_stalled_app();
  struct pbl_pp_session *system = pbl_pp_session_get_system();

  pbl_pp_gatt_handle_services_changed();
  prv_service_discovered(1, 0);
  cl_assert_equal_i(ppogatt_client_count(), 2);
  prv_open_discovered_service(1, &s_meta_app);
  prv_time_out_until_resets_run_out(prv_assert_app_session(&s_meta_app.app_uuid),
                                    s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA]);

  pbl_pp_gatt_handle_services_changed();
  prv_service_discovered(1, -ENOENT);
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
}

//! The pending retry of a stalled app client: nothing else waits that long.
static struct pbl_delayed_work *prv_get_stall_retry(void) {
  struct pbl_delayed_work *retry = nullptr;

  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_fake_work_pending); i++) {
    struct pbl_delayed_work *dwork = s_fake_work_pending[i];
    if (dwork != nullptr && fake_work_timeout_ms(dwork) >= PPOGATT_STALL_RETRY_DELAY_SECS * 1000U) {
      cl_assert(retry == nullptr);
      retry = dwork;
    }
  }
  return retry;
}

//! Lets the delay of the retry of a stalled app client pass.
static void prv_fire_stall_retry(uint32_t delay_secs) {
  struct pbl_delayed_work *retry = prv_get_stall_retry();

  cl_assert(retry != nullptr);
  cl_assert_equal_i(fake_work_timeout_ms(retry), delay_secs * 1000U);
  fake_work_fire(retry);
}

//! The app service of prv_discover_system_and_stalled_app is found again, and stalls again.
static void prv_rediscover_app_until_stalled(void) {
  const pbl_bt_characteristic_t data = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA];
  const pbl_bt_characteristic_t meta = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_META];

  prv_service_discovered(1, 0);
  fake_gatt_client_op_assert_read(meta);
  prv_handle_read_or_notification(meta, (const uint8_t *)&s_meta_app, sizeof(s_meta_app), 0);
  fake_gatt_client_subscriptions_assert_subscribe(data, BLESubscriptionNotifications);
  prv_handle_subscribe(data, BLESubscriptionNotifications, 0);
  prv_assert_sent_reset_request(data);
  prv_advance_until_resets_run_out();
  cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), nullptr);
}

//! After prv_discover_system_and_stalled_app: the system session carries on where it was.
static void prv_assert_link_and_system_session_kept(struct pbl_pp_session *system) {
  cl_assert_equal_i(s_num_terminations, 0);
  cl_assert_equal_i(ppogatt_get_disconnect_counter(), 0);
  cl_assert(system != nullptr);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  prv_send_acknowledged(system, s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 1);
}

void test_ppogatt__stalled_app_client_starts_over_after_30_s(void) {
  SKIP_IF_SYSTEM_ONLY();
  const pbl_bt_characteristic_t app_data = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA];
  prv_discover_system_and_stalled_app();
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  const int close_count = fake_comm_session_close_call_count();
  const int num_starts = s_num_starts;

  // The phone app published its service again, maybe with other handles: it is looked for from
  // scratch, as when it was first found.
  prv_fire_stall_retry(PPOGATT_STALL_RETRY_DELAY_SECS);
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_i(s_num_starts, num_starts + 1);
  s_data_handles[1] += 50;
  prv_service_discovered(1, 0);
  prv_open_discovered_service(1, &s_meta_app);
  prv_send_acknowledged(prv_assert_app_session(&s_meta_app.app_uuid), app_data, 0);
  cl_assert(prv_get_stall_retry() == nullptr);

  prv_assert_link_and_system_session_kept(system);
  cl_assert_equal_i(fake_comm_session_close_call_count(), close_count);
}

void test_ppogatt__stalled_app_client_retries_back_off_to_120_s(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_discover_system_and_stalled_app();
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  const uint32_t delays_secs[] = {30, 60, 120, 120, 120};

  for (size_t i = 0; i < PBL_ARRAY_SIZE(delays_secs); i++) {
    prv_fire_stall_retry(delays_secs[i]);
    prv_rediscover_app_until_stalled();
  }

  cl_assert_equal_i(ppogatt_client_count(), 2);
  prv_assert_link_and_system_session_kept(system);
}

void test_ppogatt__stall_retry_delay_starts_over_once_a_session_opens(void) {
  SKIP_IF_SYSTEM_ONLY();
  const pbl_bt_characteristic_t app_data = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA];
  prv_discover_system_and_stalled_app();
  prv_fire_stall_retry(30);
  prv_rediscover_app_until_stalled();
  prv_fire_stall_retry(60);

  prv_service_discovered(1, 0);
  prv_open_discovered_service(1, &s_meta_app);
  struct pbl_pp_session *app = prv_assert_app_session(&s_meta_app.app_uuid);
  cl_assert(prv_get_stall_retry() == nullptr);

  prv_time_out_until_resets_run_out(app, app_data);
  prv_fire_stall_retry(30);
}

void test_ppogatt__stalled_app_client_retries_again_when_starting_over_fails(void) {
  SKIP_IF_SYSTEM_ONLY();
  const pbl_bt_characteristic_t meta = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_META];
  prv_discover_system_and_stalled_app();
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  const uint32_t num_sys_work_calls = fake_sys_work_count_callbacks();

  // The phone app is not there yet to answer.
  prv_fire_stall_retry(30);
  prv_service_discovered(1, 0);
  fake_gatt_client_op_assert_read(meta);
  prv_handle_read_or_notification(meta, nullptr, 0, BLE_ATT_ERR_UNLIKELY);
  for (int i = 1; i < PPOGATT_META_READ_RETRY_COUNT_MAX; i++) {
    prv_fail_meta_read_retry(meta, nullptr, 0, BLE_ATT_ERR_UNLIKELY);
    fake_gatt_client_op_assert_read(meta);
  }
  cl_assert_equal_i(ppogatt_client_count(), 1);
  // Not by looking for all services again, which would cost the system session.
  cl_assert_equal_i(fake_sys_work_count_callbacks(), num_sys_work_calls);

  prv_fire_stall_retry(60);
  prv_service_discovered(1, 0);
  prv_open_discovered_service(1, &s_meta_app);
  prv_assert_app_session(&s_meta_app.app_uuid);
  prv_assert_link_and_system_session_kept(system);
}

void test_ppogatt__services_changed_starts_a_stalled_app_client_over_at_once(void) {
  SKIP_IF_SYSTEM_ONLY();
  const pbl_bt_characteristic_t app_data = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA];
  prv_discover_system_and_stalled_app();
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  const int num_starts = s_num_starts;
  const int num_rediscoveries = s_num_rediscoveries;

  // The phone app published its service again where it was, which looking again would not tell:
  // it is looked for from scratch, without waiting for the retry.
  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_i(s_num_starts, num_starts + 1);
  // The system's, and the one not there.
  cl_assert_equal_i(s_num_rediscoveries, num_rediscoveries + 2);

  prv_service_discovered(1, 0);
  prv_open_discovered_service(1, &s_meta_app);
  prv_send_acknowledged(prv_assert_app_session(&s_meta_app.app_uuid), app_data, 0);
  cl_assert(prv_get_stall_retry() == nullptr);
  prv_assert_link_and_system_session_kept(system);
}

void test_ppogatt__services_changed_starts_over_only_app_clients_without_a_session(void) {
  SKIP_IF_SYSTEM_ONLY();
  const PPoGATTMeta meta_b = {
    .ppogatt_max_version = PPOGATT_VERSION,
    .app_uuid = s_app_b_uuid,
  };
  const pbl_bt_characteristic_t b_data = s_characteristics[2][PBL_PP_GATT_CHARACTERISTIC_DATA];
  const pbl_bt_characteristic_t b_meta = s_characteristics[2][PBL_PP_GATT_CHARACTERISTIC_META];
  pbl_pp_gatt_discover(0);
  prv_service_discovered(0, 0);
  prv_open_discovered_service(0, &s_meta_system);
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  prv_service_discovered(1, 0);
  prv_open_discovered_service(1, &s_meta_app);
  struct pbl_pp_session *app = prv_assert_app_session(&s_meta_app.app_uuid);
  // The phone app of app B does not answer its reset request yet.
  prv_service_discovered(2, 0);
  fake_gatt_client_op_assert_read(b_meta);
  prv_handle_read_or_notification(b_meta, (const uint8_t *)&meta_b, sizeof(meta_b), 0);
  fake_gatt_client_subscriptions_assert_subscribe(b_data, BLESubscriptionNotifications);
  prv_handle_subscribe(b_data, BLESubscriptionNotifications, 0);
  prv_assert_sent_reset_request(b_data);
  prv_service_discovered(3, -ENOENT);
  const int num_starts = s_num_starts;

  // Only app B starts over.
  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(s_num_starts, num_starts + 1);
  cl_assert_equal_i(ppogatt_client_count(), 2);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), app);

  prv_service_discovered(2, 0);
  prv_open_discovered_service(2, &meta_b);
  prv_assert_app_session(&s_app_b_uuid);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

// The system service never starts over by itself, in recovery firmwares too.

void test_ppogatt__stalled_system_client_never_starts_over(void) {
  const pbl_bt_characteristic_t data = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA];
  const pbl_bt_characteristic_t meta = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META];

  // The system service never answers: disconnected as often as allowed, then stalled.
  for (int i = 0; i <= PPOGATT_DISCONNECT_COUNT_MAX; i++) {
    pbl_pp_gatt_destroy();
    pbl_pp_gatt_create();
    pbl_pp_gatt_discover(0);
    prv_service_discovered(0, 0);
    fake_gatt_client_op_assert_read(meta);
    prv_handle_read_or_notification(meta, (const uint8_t *)&s_meta_system, sizeof(s_meta_system),
                                    0);
    fake_gatt_client_subscriptions_assert_subscribe(data, BLESubscriptionNotifications);
    prv_handle_subscribe(data, BLESubscriptionNotifications, 0);
    prv_advance_until_resets_run_out();
  }
  cl_assert_equal_i(s_num_terminations, PPOGATT_DISCONNECT_COUNT_MAX);
  cl_assert(prv_get_stall_retry() == nullptr);

  const int num_starts = s_num_starts;
  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(s_num_starts, num_starts);
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert(prv_get_stall_retry() == nullptr);
  cl_assert_equal_i(s_num_terminations, PPOGATT_DISCONNECT_COUNT_MAX);
  cl_assert_equal_i(ppogatt_get_disconnect_counter(), PPOGATT_DISCONNECT_COUNT_MAX + 1);

  // Only the phone brings it back.
  prv_receive_reset_request(data);
  prv_receive_reset_complete(data);
  cl_assert(pbl_pp_session_get_system() != nullptr);
}

void test_ppogatt__services_changed_keeps_a_system_client_without_a_session(void) {
  const pbl_bt_characteristic_t data = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA];
  const pbl_bt_characteristic_t meta = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META];
  pbl_pp_gatt_discover(0);
  prv_service_discovered(0, 0);
  fake_gatt_client_op_assert_read(meta);
  prv_handle_read_or_notification(meta, (const uint8_t *)&s_meta_system, sizeof(s_meta_system), 0);
  fake_gatt_client_subscriptions_assert_subscribe(data, BLESubscriptionNotifications);
  prv_handle_subscribe(data, BLESubscriptionNotifications, 0);
  prv_assert_sent_reset_request(data);
  const int num_starts = s_num_starts;

  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(s_num_starts, num_starts);
  cl_assert_equal_i(ppogatt_client_count(), 1);

  // Its handshake carries on.
  prv_receive_reset_complete(data);
  prv_assert_sent_reset_complete(data);
  cl_assert(pbl_pp_session_get_system() != nullptr);
}

void test_ppogatt__system_only_never_starts_a_service_over(void) {
#ifdef CONFIG_PP_TRANSPORT_GATT_SYSTEM_ONLY
  const pbl_bt_characteristic_t data = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA];
  const pbl_bt_characteristic_t app_meta = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_META];
  pbl_pp_gatt_discover(0);
  prv_service_discovered(0, 0);
  prv_open_discovered_service(0, &s_meta_system);
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  prv_send_acknowledged(system, data, 0);
  // The service of an app is refused.
  prv_service_discovered(1, 0);
  fake_gatt_client_op_assert_read(app_meta);
  prv_handle_read_or_notification(app_meta, (const uint8_t *)&s_meta_app, sizeof(s_meta_app), 0);
  prv_service_discovered(2, -ENOENT);
  cl_assert_equal_i(ppogatt_client_count(), 1);
  const int num_starts = s_num_starts;

  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(s_num_starts, num_starts);
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert(prv_get_stall_retry() == nullptr);
  cl_assert_equal_i(s_num_terminations, 0);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  prv_send_acknowledged(system, data, 1);
#endif
}

//! The service of one of the watch apps of the tests below.
static PPoGATTMeta prv_meta_of_app(uint8_t app) {
  PPoGATTMeta meta = s_meta_app;
  meta.app_uuid.byte15 = app;
  return meta;
}

static struct pbl_pp_session *prv_get_session_of_app(uint8_t app) {
  const PPoGATTMeta meta = prv_meta_of_app(app);
  return pbl_pp_session_get_app_for(&meta.app_uuid);
}

//! Up to the acknowledgment of the version request, so that the session can be left idle.
static void prv_find_and_open_app_service(uint8_t position, uint8_t app) {
  const PPoGATTMeta meta = prv_meta_of_app(app);
  prv_service_discovered(position, 0);
  prv_open_discovered_service(position, &meta);
  prv_send_acknowledged(prv_assert_app_session(&meta.app_uuid),
                        s_characteristics[position][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);
}

//! As many services as are looked for: the system's first, then one of each of the apps 1 to 7.
static void prv_fill_every_instance(void) {
  pbl_pp_gatt_discover(0);
  prv_service_discovered(0, 0);
  prv_open_discovered_service(0, &s_meta_system);
  prv_send_acknowledged(pbl_pp_session_get_system(),
                        s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);
  for (uint8_t app = 1; app < NUM_SERVICE_INSTANCES; app++) {
    prv_find_and_open_app_service(app, app);
  }
}

static void prv_stall_app(uint8_t app) {
  struct pbl_pp_session *session = prv_get_session_of_app(app);
  s_uptime_ticks++;
  cl_assert(fake_comm_session_send_buffer_write_raw(session, s_short_data_fragment,
                                                    sizeof(s_short_data_fragment)));
  prv_send_next(session);
  prv_advance_until_resets_run_out();
  cl_assert_equal_p(prv_get_session_of_app(app), nullptr);
}

void test_ppogatt__new_app_service_takes_the_place_of_the_app_client_that_stalled_first(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_fill_every_instance();
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  struct pbl_pp_session *healthy = prv_get_session_of_app(1);
  prv_stall_app(5);
  prv_stall_app(3);
  const int close_count = fake_comm_session_close_call_count();

  // The phone adds two.
  pbl_pp_gatt_handle_services_changed();
  prv_answer_looks(NUM_PHONE_SERVICES);
  cl_assert(s_started[5] == nullptr);
  cl_assert(s_started[3] != nullptr);
  prv_find_and_open_app_service(8, 8);

  prv_answer_looks(NUM_PHONE_SERVICES);
  cl_assert(s_started[3] == nullptr);
  prv_find_and_open_app_service(9, 9);

  // No one else had to go, and no one else is looked for: none is stalled.
  cl_assert_equal_i(s_num_looks, 0);
  cl_assert_equal_i(ppogatt_client_count(), NUM_SERVICE_INSTANCES);
  cl_assert_equal_i(fake_comm_session_close_call_count(), close_count);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  cl_assert_equal_p(prv_get_session_of_app(1), healthy);

  // Each session sends on the service it came from.
  prv_send_acknowledged(system, s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 1);
  prv_send_acknowledged(healthy, s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA], 1);
  for (uint8_t app = 8; app < NUM_PHONE_SERVICES; app++) {
    prv_send_acknowledged(prv_get_session_of_app(app),
                          s_characteristics[app][PBL_PP_GATT_CHARACTERISTIC_DATA], 1);
  }
  fake_gatt_client_op_assert_no_write();

  // The skipped services are still the stalled ones: nothing happens.
  pbl_pp_gatt_handle_services_changed();
  prv_answer_looks(NUM_PHONE_SERVICES);
  cl_assert(s_started[3] == nullptr);
  cl_assert(s_started[5] == nullptr);
  cl_assert_equal_i(ppogatt_client_count(), NUM_SERVICE_INSTANCES);
  cl_assert_equal_i(fake_comm_session_close_call_count(), close_count);
}

void test_ppogatt__new_app_service_refused_when_no_app_client_is_stalled(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_fill_every_instance();

  pbl_pp_gatt_handle_services_changed();
  prv_answer_looks(NUM_PHONE_SERVICES);

  cl_assert(s_started[8] == nullptr);
  cl_assert_equal_i(ppogatt_client_count(), NUM_SERVICE_INSTANCES);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

void test_ppogatt__stalled_system_client_is_never_reclaimed(void) {
  SKIP_IF_SYSTEM_ONLY();
  const pbl_bt_characteristic_t data = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA];
  const pbl_bt_characteristic_t meta = s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_META];

  // The system service never answers: disconnected as often as allowed, then stalled.
  for (int i = 0; i <= PPOGATT_DISCONNECT_COUNT_MAX; i++) {
    cl_assert_equal_i(s_num_terminations, i);
    pbl_pp_gatt_destroy();
    pbl_pp_gatt_create();
    pbl_pp_gatt_discover(0);
    prv_service_discovered(0, 0);
    fake_gatt_client_op_assert_read(meta);
    prv_handle_read_or_notification(meta, (const uint8_t *)&s_meta_system, sizeof(s_meta_system),
                                    0);
    fake_gatt_client_subscriptions_assert_subscribe(data, BLESubscriptionNotifications);
    prv_handle_subscribe(data, BLESubscriptionNotifications, 0);
    prv_advance_until_resets_run_out();
  }
  cl_assert_equal_i(s_num_terminations, PPOGATT_DISCONNECT_COUNT_MAX);
  for (uint8_t app = 1; app < NUM_SERVICE_INSTANCES; app++) {
    prv_find_and_open_app_service(app, app);
  }

  // No app client is stalled.
  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(s_num_looks, 0);

  // One is, after the system one.
  prv_stall_app(4);
  pbl_pp_gatt_handle_services_changed();
  prv_answer_looks(NUM_PHONE_SERVICES);
  cl_assert(s_started[0] != nullptr);
  cl_assert(s_started[4] == nullptr);
  prv_find_and_open_app_service(8, 8);

  // The system service comes back.
  prv_receive_reset_request(data);
  prv_receive_reset_complete(data);
  cl_assert(pbl_pp_session_get_system() != nullptr);
}

void test_ppogatt__stalled_app_client_kept_until_there_is_a_new_service(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_fill_every_instance();
  prv_stall_app(3);

  // Something else changed: it starts over, in its place.
  pbl_pp_gatt_handle_services_changed();
  cl_assert_equal_i(s_num_looks, 1);
  prv_answer_looks(NUM_SERVICE_INSTANCES);
  cl_assert(s_started[3] != nullptr);

  // The phone app answers while the next one is looked for: it is not stalled any more.
  pbl_pp_gatt_handle_services_changed();
  prv_find_and_open_app_service(3, 3);
  prv_answer_looks(NUM_PHONE_SERVICES);
  cl_assert(s_started[8] == nullptr);
  cl_assert(prv_get_session_of_app(3) != nullptr);
  cl_assert_equal_i(ppogatt_client_count(), NUM_SERVICE_INSTANCES);
}

//! The service of app 8 took the place of the one of app 1, next to the system's.
static void prv_skip_app_1_for_app_8(void) {
  prv_fill_every_instance();
  prv_stall_app(1);
  pbl_pp_gatt_handle_services_changed();
  prv_answer_looks(9);
  prv_find_and_open_app_service(8, 8);
  cl_assert(s_started[1] == nullptr);
}

void test_ppogatt__service_that_shifts_to_where_one_was_skipped_is_found(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_skip_app_1_for_app_8();
  struct pbl_pp_session *system = pbl_pp_session_get_system();

  // The skipped service goes away: those after it shift down, the one of app 2 to its position.
  memmove(&s_data_handles[1], &s_data_handles[2],
          (NUM_PHONE_SERVICES - 2) * sizeof(s_data_handles[0]));
  pbl_pp_gatt_handle_services_changed();
  for (uint8_t position = 2; position < 8; position++) {
    prv_find_and_open_app_service(position, position + 1);
  }
  prv_service_discovered(8, -ENOENT);
  prv_answer_looks(8);
  prv_find_and_open_app_service(1, 2);

  for (uint8_t app = 2; app <= 8; app++) {
    cl_assert(prv_get_session_of_app(app) != nullptr);
  }
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  cl_assert_equal_i(ppogatt_client_count(), NUM_SERVICE_INSTANCES);
}

void test_ppogatt__system_service_that_shifts_to_where_one_was_skipped_is_found(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_skip_app_1_for_app_8();

  // A service comes before all others, which shift up: the system's to the skipped position.
  memmove(&s_data_handles[1], &s_data_handles[0],
          (NUM_PHONE_SERVICES - 1) * sizeof(s_data_handles[0]));
  s_data_handles[0] = 50;
  pbl_pp_gatt_handle_services_changed();
  prv_service_discovered(0, 0);
  for (uint8_t position = 2; position <= 8; position++) {
    prv_service_discovered(position, 0);
  }
  cl_assert_equal_p(pbl_pp_session_get_system(), nullptr);

  prv_answer_looks(NUM_PHONE_SERVICES);
  cl_assert(s_started[1] != nullptr);
  cl_assert(s_started[8] == nullptr);
  fake_gatt_client_op_deinit();
  fake_gatt_client_op_init();
  prv_service_discovered(1, 0);
  prv_open_discovered_service(1, &s_meta_system);
  cl_assert(pbl_pp_session_get_system() != nullptr);
}

void test_ppogatt__skipped_position_never_costs_a_healthy_session(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_skip_app_1_for_app_8();
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  const int close_count = fake_comm_session_close_call_count();

  // Another service where the skipped one was, while the others stay where they are.
  s_data_handles[1]++;
  pbl_pp_gatt_handle_services_changed();
  prv_answer_looks(9);
  cl_assert(s_started[1] == nullptr);
  cl_assert_equal_i(fake_comm_session_close_call_count(), close_count);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);

  // It is taken once an app client stalls and the services change again.
  prv_stall_app(4);
  pbl_pp_gatt_handle_services_changed();
  prv_answer_looks(9);
  cl_assert(s_started[4] == nullptr);
  prv_find_and_open_app_service(1, 9);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
}

void test_ppogatt__app_service_reset_keeps_the_disconnect_counter(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_open_service(0, &s_meta_system);
  prv_open_service(1, &s_meta_app);
  const pbl_bt_characteristic_t app_data = s_characteristics[1][PBL_PP_GATT_CHARACTERISTIC_DATA];
  prv_send_acknowledged(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), app_data, 0);

  prv_time_out_until_resets_run_out(pbl_pp_session_get_system(),
                                    s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA]);
  cl_assert_equal_i(s_num_terminations, 1);
  cl_assert_equal_i(ppogatt_get_disconnect_counter(), 1);

  // The app service completes a reset before the link is gone.
  prv_receive_reset_request(app_data);
  prv_assert_sent_reset_complete(app_data);
  prv_receive_reset_complete(app_data);
  prv_assert_app_session(&s_meta_app.app_uuid);
  cl_assert_equal_i(ppogatt_get_disconnect_counter(), 1);

  pbl_pp_gatt_reset_disconnect_counter();
}

void test_ppogatt__app_services_at_every_instance_coexist_with_system_client(void) {
  SKIP_IF_SYSTEM_ONLY();
  struct pbl_pp_session *app_sessions[NUM_SERVICE_INSTANCES] = {};
  PPoGATTMeta meta = s_meta_app;

  prv_open_service(0, &s_meta_system);
  struct pbl_pp_session *system = pbl_pp_session_get_system();
  for (uint8_t instance = 1; instance < NUM_SERVICE_INSTANCES; instance++) {
    meta.app_uuid.byte15 = instance;
    prv_open_service(instance, &meta);
    app_sessions[instance] = prv_assert_app_session(&meta.app_uuid);
  }

  cl_assert_equal_i(ppogatt_client_count(), NUM_SERVICE_INSTANCES);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);

  // Each session sends on the service it came from.
  prv_send_acknowledged(system, s_characteristics[0][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);
  for (uint8_t instance = 4; instance < NUM_SERVICE_INSTANCES; instance++) {
    prv_send_acknowledged(app_sessions[instance],
                          s_characteristics[instance][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);
  }
  fake_gatt_client_op_assert_no_write();
}

static void prv_noop_send_next(struct pbl_pp_session *session) {
}

void test_ppogatt__app_session_of_higher_priority_transport_serves_the_app(void) {
  SKIP_IF_SYSTEM_ONLY();
  static const struct pbl_pp_transport s_higher = {
    .name = "higher",
    .priority = 1,
    .shared = true,
    .send_next = prv_noop_send_next,
  };
  cl_assert(ppogatt_get_app_transport()->priority < s_higher.priority);

  // Whichever opens first.
  for (int higher_first = 0; higher_first < 2; higher_first++) {
    struct pbl_pp_session *higher = nullptr;
    if (higher_first) {
      higher = pbl_pp_session_open_app(&s_higher, &s_meta_app.app_uuid);
    }
    prv_open_service(0, &s_meta_app);
    if (!higher_first) {
      higher = pbl_pp_session_open_app(&s_higher, &s_meta_app.app_uuid);
    }

    cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), higher);

    pbl_pp_session_close(higher);
    prv_assert_app_session(&s_meta_app.app_uuid);
    pbl_pp_gatt_invalidate_all_references();
  }
}

void test_ppogatt__service_of_same_app_at_last_instance_replaces_the_older_one(void) {
  SKIP_IF_SYSTEM_ONLY();
  prv_open_service(0, &s_meta_system);
  prv_open_service(4, &s_meta_app);
  struct pbl_pp_session *system = pbl_pp_session_get_system();

  prv_open_service(NUM_SERVICE_INSTANCES - 1, &s_meta_app);

  cl_assert_equal_i(fake_comm_session_close_call_count(), 1);
  cl_assert_equal_i(ppogatt_client_count(), 2);
  cl_assert_equal_p(pbl_pp_session_get_system(), system);
  prv_send_acknowledged(
      prv_assert_app_session(&s_meta_app.app_uuid),
      s_characteristics[NUM_SERVICE_INSTANCES - 1][PBL_PP_GATT_CHARACTERISTIC_DATA], 0);
  fake_gatt_client_op_assert_no_write();
}
