/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>

#include <pbl/bluetooth/clients/gatt.h>
#include <pbl/pp/transport.h>
#include <pbl/pp/transports/gatt.h>

#include <clar.h>
#include <host/ble_gap.h>
#include <pp/transports/gatt/ppogatt_internal.h>

// Fakes
///////////////////////////////////////////////////////////

#include <fake_gatt_client_operations.h>
#include <fake_gatt_client_subscriptions.h>
#include <fake_pbl_malloc.h>
#include <fake_session.h>
#include <fake_sys_work.h>
#include <fake_work.h>

#define CONN_HANDLE (1)

static pbl_bt_characteristic_t s_characteristics[PBL_PP_GATT_CHARACTERISTIC_NUM] = {
  [PBL_PP_GATT_CHARACTERISTIC_DATA] = 01,
  [PBL_PP_GATT_CHARACTERISTIC_META] = 02,
};
#define SERIAL_NUMBER "XXXXXXXXXXXX"

uint16_t ble_att_mtu(uint16_t conn_handle) {
  return 158;
}

int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason) {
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

int pbl_bt_gattc_discover(uint16_t conn_handle, const ble_uuid_t *svc_uuid, uint8_t instance,
                          const ble_uuid_t *const *chr_uuids, uint8_t num_chrs,
                          pbl_bt_gattc_discover_cb_t cb, void *arg) {
  return -ENOMEM;
}

int pbl_bt_gattc_service_start(struct pbl_bt_gattc_service *svc, uint16_t conn_handle,
                               const struct pbl_bt_gattc_service_cb *cb) {
  return 0;
}

int pbl_bt_gattc_service_rediscover(struct pbl_bt_gattc_service *svc) {
  return 0;
}

void pbl_bt_gattc_service_stop(struct pbl_bt_gattc_service *svc) {
}

//! Called once by the next subscription, which the transport makes without its lock.
static void (*s_during_subscribe)(void);

int pbl_bt_gattc_service_subscribe(struct pbl_bt_gattc_service *svc, uint8_t chr, bool enable) {
  void (*const during_subscribe)(void) = s_during_subscribe;

  s_during_subscribe = nullptr;
  if (during_subscribe != nullptr) {
    during_subscribe();
  }
  return 0;
}

int pbl_bt_gattc_service_read(struct pbl_bt_gattc_service *svc, uint8_t chr) {
  return gatt_client_op_read(s_characteristics[chr]);
}

int pbl_bt_gattc_service_write_no_rsp(struct pbl_bt_gattc_service *svc, uint8_t chr,
                                      const void *data, uint16_t len) {
  return gatt_client_op_write_without_response(s_characteristics[chr], data, len);
}

bool pbl_bt_gattc_service_notify_rx(struct pbl_bt_gattc_service *svc, uint16_t conn_handle,
                                    uint16_t attr_handle, struct os_mbuf *om) {
  return false;
}

int ppogatt_reversed_service_notify(uint16_t conn_handle, const uint8_t *buf, uint16_t len) {
  return 0;
}

void pbl_pp_main_call(void (*callback)(void *data), void *data) {
  callback(data);
}

// Helpers
///////////////////////////////////////////////////////////

extern uint32_t ppogatt_client_count(void);
extern void ppogatt_reversed_handle_subscribed(uint16_t conn_handle);
extern void ppogatt_reversed_handle_unsubscribed(uint16_t conn_handle);
extern void ppogatt_reversed_handle_data(uint16_t conn_handle, const uint8_t *buf, size_t len);

static void prv_phone_sends_reversed_reset_request(void) {
  const PPoGATTPacket reset_request = {
    .type = PPoGATTPacketTypeResetRequest,
  };
  ppogatt_reversed_handle_data(CONN_HANDLE, (const uint8_t *)&reset_request, sizeof(reset_request));
}

#define RESET_COMPLETE_SIZE (sizeof(PPoGATTPacket) + sizeof(PPoGATTResetCompleteClientIDPayload))

static void prv_build_reset_complete(uint8_t reset_complete[RESET_COMPLETE_SIZE]) {
  PPoGATTPacket *packet = (PPoGATTPacket *)reset_complete;
  memset(reset_complete, 0, RESET_COMPLETE_SIZE);
  packet->type = PPoGATTPacketTypeResetComplete;
  *(PPoGATTResetCompleteClientIDPayload *)packet->payload = (PPoGATTResetCompleteClientIDPayload){
    .ppogatt_max_rx_window = 25,
    .ppogatt_max_tx_window = 25
  };
}

static void prv_phone_sends_reversed_reset_complete(void) {
  uint8_t reset_complete[RESET_COMPLETE_SIZE];
  prv_build_reset_complete(reset_complete);
  ppogatt_reversed_handle_data(CONN_HANDLE, reset_complete, sizeof(reset_complete));
}

static const PPoGATTMeta s_meta_system = {
  .ppogatt_min_version = 0,
  .ppogatt_max_version = PPOGATT_VERSION,
  .app_uuid = (const Uuid)UUID_SYSTEM,
  .pp_session_type = PPoGATTSessionType_System,
};

static const PPoGATTMeta s_meta_app = {
  .ppogatt_min_version = 0,
  .ppogatt_max_version = PPOGATT_VERSION,
  .app_uuid = UuidMake(0xA4, 0x83, 0x2A, 0x0E, 0x74, 0x54, 0x45, 0x32, 0xB2, 0xA2, 0x4E, 0x6F, 0x8F,
                       0x7B, 0x68, 0x6F),
  .pp_session_type = PPoGATTSessionType_System,
};

static void prv_phone_answers_meta(uint8_t instance, const PPoGATTMeta *meta) {
  pbl_pp_gatt_handle_read_or_notification(instance, PBL_PP_GATT_CHARACTERISTIC_META,
                                          (const uint8_t *)meta, sizeof(*meta), 0);
}

static void prv_phone_answers_system_meta(void) {
  prv_phone_answers_meta(0, &s_meta_system);
}

//! Takes a forward service from its discovery to an open session.
static void prv_open_forward(uint8_t instance, const PPoGATTMeta *meta) {
  uint8_t reset_complete[RESET_COMPLETE_SIZE];
  const int open_count = fake_comm_session_open_call_count();

  pbl_pp_gatt_handle_service_discovered(instance);
  prv_phone_answers_meta(instance, meta);
  pbl_pp_gatt_handle_subscribe(instance, true, 0);
  prv_build_reset_complete(reset_complete);
  pbl_pp_gatt_handle_read_or_notification(instance, PBL_PP_GATT_CHARACTERISTIC_DATA, reset_complete,
                                          sizeof(reset_complete), 0);
  cl_assert_equal_i(fake_comm_session_open_call_count(), open_count + 1);
}

static void prv_reversed_active(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  prv_phone_sends_reversed_reset_request();
  cl_assert_equal_i(ppogatt_client_count(), 1);
}

// Tests
///////////////////////////////////////////////////////////

void test_ppogatt_reversed__initialize(void) {
  fake_pbl_malloc_clear_tracking();
  fake_gatt_client_op_init();
  fake_gatt_client_subscriptions_init();
  fake_comm_session_init();
  s_during_subscribe = nullptr;
  pbl_pp_gatt_configure(&(const struct pbl_pp_gatt_config){.serial_number = SERIAL_NUMBER});
  pbl_pp_gatt_create();
  pbl_pp_gatt_discover(CONN_HANDLE);
}

void test_ppogatt_reversed__cleanup(void) {
  pbl_pp_gatt_destroy();
  cl_assert_equal_i(ppogatt_client_count(), 0);
  fake_wallclock_work_cleanup();
  fake_gatt_client_op_deinit();
  fake_gatt_client_subscriptions_deinit();
  fake_pbl_malloc_check_net_allocs();
  fake_pbl_malloc_clear_tracking();
  fake_comm_session_cleanup();
  fake_work_cleanup();
}

// A bonded phone's subscription is restored when it reconnects, while the
// phone may host forward PPoG: the forward handshake must still run.
void test_ppogatt_reversed__subscription_does_not_block_forward(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  cl_assert_equal_i(ppogatt_client_count(), 1);

  pbl_pp_gatt_handle_service_discovered(0);
  fake_gatt_client_op_assert_read(s_characteristics[PBL_PP_GATT_CHARACTERISTIC_META]);
  cl_assert_equal_i(ppogatt_client_count(), 2);
}

// Once the phone starts the reversed handshake, reversed replaces forward.
void test_ppogatt_reversed__reset_request_takes_over_forward(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  pbl_pp_gatt_handle_service_discovered(0);
  prv_phone_answers_system_meta();
  cl_assert_equal_i(ppogatt_client_count(), 2);

  prv_phone_sends_reversed_reset_request();
  cl_assert_equal_i(ppogatt_client_count(), 1);

  // Forward PPoG yields to the reversed session from now on.
  pbl_pp_gatt_handle_service_discovered(0);
  prv_phone_answers_system_meta();
  cl_assert_equal_i(ppogatt_client_count(), 1);
}

void test_ppogatt_reversed__reset_request_without_forward(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  prv_phone_sends_reversed_reset_request();
  cl_assert_equal_i(ppogatt_client_count(), 1);
}

void test_ppogatt_reversed__unsubscribe_deletes_reversed(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  pbl_pp_gatt_handle_service_discovered(0);
  ppogatt_reversed_handle_unsubscribed(CONN_HANDLE);
  cl_assert_equal_i(ppogatt_client_count(), 1);
}

void test_ppogatt_reversed__invalidate_all_keeps_reversed(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  pbl_pp_gatt_handle_service_discovered(0);
  cl_assert_equal_i(ppogatt_client_count(), 2);

  pbl_pp_gatt_invalidate_all_references();
  cl_assert_equal_i(ppogatt_client_count(), 1);

  prv_phone_sends_reversed_reset_request();
  cl_assert_equal_i(ppogatt_client_count(), 1);
}

void test_ppogatt_reversed__invalidate_all_keeps_open_reversed_session(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  prv_phone_sends_reversed_reset_request();
  prv_phone_sends_reversed_reset_complete();
  cl_assert_equal_i(fake_comm_session_open_call_count(), 1);

  pbl_pp_gatt_invalidate_all_references();
  pbl_pp_gatt_handle_service_discovered(0);
  prv_phone_answers_system_meta();
  cl_assert_equal_i(ppogatt_client_count(), 1);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 0);
}

// Phone apps host their services next to the reversed session of the system app.
void test_ppogatt_reversed__app_service_accepted_while_reversed_active(void) {
  prv_reversed_active();

  prv_open_forward(1, &s_meta_app);

  cl_assert_equal_i(ppogatt_client_count(), 2);
  cl_assert(pbl_pp_session_get_app_for(&s_meta_app.app_uuid) != nullptr);
}

void test_ppogatt_reversed__system_service_dropped_while_reversed_active(void) {
  PPoGATTMeta meta_hybrid = s_meta_system;
  meta_hybrid.pp_session_type = PPoGATTSessionType_Hybrid;

  prv_reversed_active();

  pbl_pp_gatt_handle_service_discovered(0);
  cl_assert_equal_i(ppogatt_client_count(), 2);
  prv_phone_answers_meta(0, &s_meta_system);
  cl_assert_equal_i(ppogatt_client_count(), 1);

  pbl_pp_gatt_handle_service_discovered(0);
  prv_phone_answers_meta(0, &meta_hybrid);
  cl_assert_equal_i(ppogatt_client_count(), 1);
}

// The main thread runs both, so they do not interleave today.
void test_ppogatt_reversed__system_service_dropped_by_take_over_while_subscribing(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  pbl_pp_gatt_handle_service_discovered(0);
  pbl_pp_gatt_handle_service_discovered(1);
  cl_assert_equal_i(ppogatt_client_count(), 3);

  s_during_subscribe = prv_phone_sends_reversed_reset_request;
  prv_phone_answers_meta(0, &s_meta_system);
  cl_assert_equal_i(ppogatt_client_count(), 2);

  // The answer to the subscription finds no client, which is fine.
  pbl_pp_gatt_handle_subscribe(0, true, 0);
  cl_assert_equal_i(ppogatt_client_count(), 2);

  // The reversed client is the one that is left, next to the service of the app.
  prv_phone_sends_reversed_reset_complete();
  cl_assert_equal_i(fake_comm_session_open_call_count(), 1);
  prv_phone_answers_meta(1, &s_meta_app);
  cl_assert_equal_i(ppogatt_client_count(), 2);
}

void test_ppogatt_reversed__app_service_kept_by_take_over_while_subscribing(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  pbl_pp_gatt_handle_service_discovered(1);

  s_during_subscribe = prv_phone_sends_reversed_reset_request;
  prv_phone_answers_meta(1, &s_meta_app);

  cl_assert_equal_i(ppogatt_client_count(), 2);
}

void test_ppogatt_reversed__take_over_keeps_app_clients_and_their_sessions(void) {
  ppogatt_reversed_handle_subscribed(CONN_HANDLE);
  prv_open_forward(0, &s_meta_system);
  prv_open_forward(1, &s_meta_app);
  // A service whose meta is still being read.
  pbl_pp_gatt_handle_service_discovered(2);
  cl_assert_equal_i(ppogatt_client_count(), 4);
  struct pbl_pp_session *app = pbl_pp_session_get_app_for(&s_meta_app.app_uuid);

  prv_phone_sends_reversed_reset_request();

  // The system client and its session are gone, the client of the app and its session are left.
  cl_assert_equal_i(ppogatt_client_count(), 3);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 1);
  cl_assert_equal_p(pbl_pp_session_get_system(), nullptr);
  cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), app);

  // The pending one yields once it proves to be a system service.
  prv_phone_answers_meta(2, &s_meta_system);
  cl_assert_equal_i(ppogatt_client_count(), 2);
  cl_assert_equal_p(pbl_pp_session_get_app_for(&s_meta_app.app_uuid), app);
  cl_assert_equal_i(fake_comm_session_close_call_count(), 1);
}
