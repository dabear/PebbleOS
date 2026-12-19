/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>

#include <pbl/bluetooth/responsiveness.h>
#include <pbl/pp/endpoint.h>

#include <applib/app_inbox.h>
#include <applib/app_message/app_message_internal.h>
#include <applib/app_message/app_message_receiver.h>
#include <clar.h>
#include <fff.h>
#include <kernel/events.h>
#include <pebble/services/app_session.h>
#include <process_management/app_install_types.h>

extern const struct pbl_pp_receiver_api g_app_message_receiver_implementation;

static const struct pbl_pp_receiver_api *s_rcv_imp = &g_app_message_receiver_implementation;

#define MAX_HEADER_SIZE (sizeof(AppMessageHeader))
#define BUFFER_SIZE     (sizeof(AppMessagePush))

////////////////////////////////////////////////////////////////////////////////////////////////////
// Fakes & Stubs

#include <fake_kernel_malloc.h>
#include <fake_sys_work.h>

bool process_manager_send_event_to_process(PebbleTask task, PebbleEvent *e) {
  cl_assert_equal_i(PEBBLE_CALLBACK_EVENT, e->type);

  // Use fake_sys_work as mock implementation:
  pbl_sys_work_call(e->callback.callback, e->callback.data);
  return true;
}

static void prv_process_events(void) {
  fake_sys_work_callbacks_invoke_pending();
}

static AppInbox *s_app_message_inbox;
AppInbox **app_state_get_app_message_inbox(void) {
  return &s_app_message_inbox;
}

FAKE_VOID_FUNC(app_install_mark_prioritized, AppInstallId, bool);

AppInstallId app_manager_get_current_app_id(void) {
  return INSTALL_ID_INVALID;
}

static const PebbleProcessMd *s_current_app_md;
const PebbleProcessMd *app_manager_get_current_app_md(void) {
  return s_current_app_md;
}

enum fake_session {
  FAKE_SESSION_SYSTEM,
  FAKE_SESSION_HYBRID,
  FAKE_SESSION_APP,
  FAKE_SESSION_COUNT,
};

static struct {
  bool open;
  Uuid app_uuid;
} s_fake_sessions[FAKE_SESSION_COUNT];

#define SESSION(_fake) ((struct pbl_pp_session *)&s_fake_sessions[_fake])

static bool prv_is_open(enum fake_session fake) {
  return s_fake_sessions[fake].open;
}

struct pbl_pp_session *pbl_pp_session_get_system(void) {
  if (prv_is_open(FAKE_SESSION_SYSTEM)) {
    return SESSION(FAKE_SESSION_SYSTEM);
  }
  return prv_is_open(FAKE_SESSION_HYBRID) ? SESSION(FAKE_SESSION_HYBRID) : nullptr;
}

struct pbl_pp_session *pbl_pp_session_get_app(void) {
  return prv_is_open(FAKE_SESSION_HYBRID) ? SESSION(FAKE_SESSION_HYBRID) : nullptr;
}

struct pbl_pp_session *pbl_pp_session_get_app_for(const Uuid *app_uuid) {
  const bool bound = prv_is_open(FAKE_SESSION_APP) &&
                     uuid_equal(&s_fake_sessions[FAKE_SESSION_APP].app_uuid, app_uuid);
  return bound ? SESSION(FAKE_SESSION_APP) : nullptr;
}

static uint8_t s_app_message_pp_buffer[BUFFER_SIZE];
static size_t s_app_message_pp_received_length;
static struct pbl_pp_session *s_app_message_pp_received_session;

void app_message_app_protocol_msg_callback(struct pbl_pp_session *session, const uint8_t *data,
                                           size_t length, AppInboxConsumerInfo *consumer_info) {
  cl_assert(length <= BUFFER_SIZE);
  memcpy(s_app_message_pp_buffer, data, length);
  s_app_message_pp_received_length = length;
  s_app_message_pp_received_session = session;
}

static void prv_protocol_msg_callback(struct pbl_pp_session *session, const uint8_t *data,
                                      size_t length) {
  app_message_app_protocol_msg_callback(session, data, length, nullptr);
}

void app_message_inbox_handle_dropped_messages(uint32_t num_drops) {
}

static int s_fast_link_requests;

void pbl_pp_session_set_responsiveness(struct pbl_pp_session *session,
                                       struct pbl_bt_responsiveness_req *req,
                                       enum pbl_bt_response_time_state state,
                                       uint16_t max_period_secs) {
  if (state == PBL_BT_RESPONSE_TIME_MIN) {
    ++s_fast_link_requests;
  }
}

//! What the system sent, as the phone sees it.
static struct {
  struct pbl_pp_session *session;
  uint16_t endpoint_id;
  AppMessageAck message;
  int count;
} s_sent;

//! Whether the send buffers, which all sessions share, are full.
static bool s_send_buffers_full;
static int s_send_attempts;

int pbl_pp_send(struct pbl_pp_session *session, uint16_t endpoint_id, const uint8_t *data,
                size_t length, uint32_t timeout_ms) {
  // The system work queue sends: it must not wait for room.
  cl_assert_equal_i(timeout_ms, 0);
  s_send_attempts++;
  if (s_send_buffers_full) {
    return -EAGAIN;
  }
  cl_assert_equal_i(length, sizeof(s_sent.message));
  s_sent.session = session;
  s_sent.endpoint_id = endpoint_id;
  memcpy(&s_sent.message, data, length);
  s_sent.count++;
  return 0;
}

static bool s_kernel_receiver_available;
static struct pbl_pp_receiver *s_kernel_receiver;
static const struct pbl_pp_endpoint *s_kernel_receiver_endpoint;
static struct pbl_pp_session *s_kernel_receiver_session;
static bool s_kernel_receiver_is_receiving;
static uint8_t s_kernel_receiver_buffer[MAX_HEADER_SIZE];
static off_t s_kernel_receiver_buffer_idx;
static bool s_kernel_receiver_finish_called;
static bool s_kernel_receiver_cleanup_called;

static struct pbl_pp_receiver *prv_default_kernel_receiver_prepare(
    struct pbl_pp_session *session, const struct pbl_pp_endpoint *endpoint,
    size_t total_payload_size) {
  if (!s_kernel_receiver_available) {
    return nullptr;
  }
  s_kernel_receiver_is_receiving = true;
  cl_assert_equal_i(endpoint->id, APP_MESSAGE_ENDPOINT_ID);
  s_kernel_receiver_endpoint = endpoint;
  s_kernel_receiver_session = session;
  cl_assert(total_payload_size <= MAX_HEADER_SIZE);
  return s_kernel_receiver;
}

static void prv_default_kernel_receiver_write(struct pbl_pp_receiver *receiver, const uint8_t *data,
                                              size_t length) {
  cl_assert_equal_p(receiver, s_kernel_receiver);
  memcpy(s_kernel_receiver_buffer + s_kernel_receiver_buffer_idx, data, length);
  s_kernel_receiver_buffer_idx += length;
  cl_assert(s_kernel_receiver_buffer_idx <= MAX_HEADER_SIZE);
}

static void prv_default_kernel_receiver_finish(struct pbl_pp_receiver *receiver) {
  cl_assert_equal_p(receiver, s_kernel_receiver);
  s_kernel_receiver_is_receiving = false;
  s_kernel_receiver_finish_called = true;
  // The kernel receiver runs the handler of the endpoint on what it received.
  s_kernel_receiver_endpoint->handler(s_kernel_receiver_session, s_kernel_receiver_buffer,
                                      s_kernel_receiver_buffer_idx);
}

static void prv_default_kernel_receiver_cleanup(struct pbl_pp_receiver *receiver) {
  cl_assert_equal_p(receiver, s_kernel_receiver);
  s_kernel_receiver_is_receiving = false;
  s_kernel_receiver_cleanup_called = true;
}

const struct pbl_pp_receiver_api pbl_pp_kernel_receiver = {
  .prepare = prv_default_kernel_receiver_prepare,
  .write = prv_default_kernel_receiver_write,
  .finish = prv_default_kernel_receiver_finish,
  .cleanup = prv_default_kernel_receiver_cleanup,
};

void test_dropped_handler(uint32_t num_dropped_messages) {
}
void test_message_handler(const uint8_t *data, size_t length, AppInboxConsumerInfo *consumer_info) {
}
void test_alt_message_handler(const uint8_t *data, size_t length,
                              AppInboxConsumerInfo *consumer_info) {
}
void test_alt_dropped_handler(uint32_t num_dropped_messages) {
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// Tests

static const PebbleProcessMd s_app_a_md = {
  .uuid = UuidMake(0xa4, 0x83, 0x2a, 0x0e, 0x74, 0x54, 0x45, 0x32, 0xb2, 0xa2, 0x4e, 0x6f, 0x8f,
                   0x3b, 0x2c, 0x01),
};

static const PebbleProcessMd s_js_app_a_md = {
  .uuid = UuidMake(0xa4, 0x83, 0x2a, 0x0e, 0x74, 0x54, 0x45, 0x32, 0xb2, 0xa2, 0x4e, 0x6f, 0x8f,
                   0x3b, 0x2c, 0x01),
  .allow_js = true,
};

static const Uuid s_app_b_uuid = UuidMake(0xa4, 0x83, 0x2a, 0x0e, 0x74, 0x54, 0x45, 0x32, 0xb2,
                                          0xa2, 0x4e, 0x6f, 0x8f, 0x3b, 0x2c, 0x02);

//! Session the tests receive on.
static struct pbl_pp_session *s_session;

static void prv_reset_receivers(void) {
  s_kernel_receiver_is_receiving = false;
  s_kernel_receiver_finish_called = false;
  s_kernel_receiver_cleanup_called = false;
  s_kernel_receiver_buffer_idx = 0;
  memset(s_kernel_receiver_buffer, 0, sizeof(s_kernel_receiver_buffer));
  s_app_message_pp_received_length = 0;
  s_app_message_pp_received_session = nullptr;
  memset(s_app_message_pp_buffer, 0, sizeof(s_app_message_pp_buffer));
  RESET_FAKE(app_install_mark_prioritized);
  s_fast_link_requests = 0;
  s_sent = (typeof(s_sent)){};
  s_send_buffers_full = false;
  s_send_attempts = 0;
}

void test_app_message_receiver__initialize(void) {
  s_kernel_receiver_available = true;
  s_kernel_receiver = (struct pbl_pp_receiver *)0xffaaffaa;
  prv_reset_receivers();
  fake_kernel_malloc_init();
  fake_kernel_malloc_enable_stats(true);
  // A non-JS app without an app session, served by the hybrid session.
  s_current_app_md = &s_app_a_md;
  memset(s_fake_sessions, 0, sizeof(s_fake_sessions));
  s_fake_sessions[FAKE_SESSION_HYBRID].open = true;
  s_session = SESSION(FAKE_SESSION_HYBRID);
}

void test_app_message_receiver__cleanup(void) {
  // Left open by a failed test.
  app_message_receiver_close();
  fake_sys_work_callbacks_cleanup();
  fake_kernel_malloc_deinit();
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// Forwarding to default system receiver to nack the message

static const AppMessagePush s_push = {
  .header = {
    .command = CMD_PUSH,
    .transaction_id = 0xa5,
  },
};

static const struct pbl_pp_endpoint s_app_message_endpoint = (const struct pbl_pp_endpoint){
  .handler = prv_protocol_msg_callback,
  .receiver = &g_app_message_receiver_implementation,
  .id = APP_MESSAGE_ENDPOINT_ID,
};

//! Asserts the push was nacked on the session it came from.
static void prv_assert_nack_sent(struct pbl_pp_session *session) {
  cl_assert_equal_i(s_sent.count, 1);
  cl_assert_equal_p(s_sent.session, session);
  cl_assert_equal_i(s_sent.endpoint_id, APP_MESSAGE_ENDPOINT_ID);
  cl_assert_equal_i(s_sent.message.header.command, CMD_NACK);
  cl_assert_equal_i(s_sent.message.header.transaction_id, s_push.header.transaction_id);
}

void test_app_message_receiver__receive_push_but_inbox_not_opened(void) {
  struct pbl_pp_receiver *r =
      s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  cl_assert(r != nullptr);
  cl_assert_equal_b(true, s_kernel_receiver_is_receiving);

  s_rcv_imp->write(r, (const uint8_t *)&s_push, sizeof(s_push));

  // Expect only up to MAX_HEADER_SIZE bytes has been written:
  cl_assert_equal_i(s_kernel_receiver_buffer_idx, MAX_HEADER_SIZE);
  // Check that the header is received correctly:
  cl_assert_equal_m(s_kernel_receiver_buffer, &s_push, MAX_HEADER_SIZE);

  s_rcv_imp->finish(r);
  prv_process_events();
  cl_assert(!s_kernel_receiver_is_receiving);
  cl_assert(s_kernel_receiver_finish_called);
  prv_assert_nack_sent(s_session);
}

void test_app_message_receiver__nack_dropped_without_waiting_when_send_buffers_are_full(void) {
  s_send_buffers_full = true;

  struct pbl_pp_receiver *r =
      s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  s_rcv_imp->write(r, (const uint8_t *)&s_push, sizeof(s_push));
  s_rcv_imp->finish(r);
  prv_process_events();

  // Tried once, not again later.
  cl_assert_equal_i(s_send_attempts, 1);
  cl_assert_equal_i(s_sent.count, 0);

  // The next push is nacked once there is room.
  prv_reset_receivers();
  r = s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  s_rcv_imp->write(r, (const uint8_t *)&s_push, sizeof(s_push));
  s_rcv_imp->finish(r);
  prv_process_events();
  prv_assert_nack_sent(s_session);
}

void test_app_message_receiver__receive_push_but_inbox_not_opened_then_cleanup(void) {
  struct pbl_pp_receiver *r =
      s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  s_rcv_imp->write(r, (const uint8_t *)&s_push, sizeof(s_push));

  s_rcv_imp->cleanup(r);
  cl_assert(!s_kernel_receiver_is_receiving);
  cl_assert(s_kernel_receiver_cleanup_called);
  cl_assert_equal_i(s_sent.count, 0);
}

void test_app_message_receiver__receive_push_but_inbox_not_opened_kernel_oom(void) {
  fake_kernel_malloc_set_largest_free_block(0);

  struct pbl_pp_receiver *r =
      s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  cl_assert_equal_p(r, nullptr);
  cl_assert_equal_b(false, s_kernel_receiver_is_receiving);
}

void test_app_message_receiver__receive_push_but_inbox_not_opened_no_kernel_receiver(void) {
  fake_kernel_malloc_mark();
  s_kernel_receiver_available = false;
  struct pbl_pp_receiver *r =
      s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  cl_assert_equal_p(r, nullptr);
  cl_assert_equal_b(false, s_kernel_receiver_is_receiving);
  fake_kernel_malloc_mark_assert_equal();
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// Normal flow: writing message to app message inbox

static struct pbl_pp_receiver *prv_create_inbox_prepare_and_write(void) {
  cl_assert_equal_b(true, app_message_receiver_open(sizeof(AppMessagePush)));
  struct pbl_pp_receiver *r =
      s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  cl_assert(r != nullptr);

  s_rcv_imp->write(r, (const uint8_t *)&s_push, sizeof(s_push));
  return r;
}

static void prv_destroy_inbox(void) {
  app_message_receiver_close();
}

void test_app_message_receiver__receive_push(void) {
  struct pbl_pp_receiver *r = prv_create_inbox_prepare_and_write();

  s_rcv_imp->finish(r);
  prv_process_events();
  cl_assert_equal_b(false, s_kernel_receiver_is_receiving);
  cl_assert_equal_b(false, s_kernel_receiver_finish_called);

  cl_assert_equal_m(&s_push, s_app_message_pp_buffer, sizeof(s_push));
  cl_assert_equal_i(s_app_message_pp_received_length, sizeof(s_push));

  cl_assert_equal_i(app_install_mark_prioritized_fake.call_count, 1);

  prv_destroy_inbox();
}

void test_app_message_receiver__receive_push_then_cleanup(void) {
  struct pbl_pp_receiver *r = prv_create_inbox_prepare_and_write();

  s_rcv_imp->cleanup(r);
  cl_assert_equal_b(false, s_kernel_receiver_is_receiving);
  cl_assert_equal_b(false, s_kernel_receiver_finish_called);

  cl_assert_equal_i(s_app_message_pp_received_length, 0);

  cl_assert_equal_i(app_install_mark_prioritized_fake.call_count, 1);

  prv_destroy_inbox();
}

void test_app_message_receiver__receive_push_buffer_overflow(void) {
  cl_assert_equal_b(true, app_message_receiver_open(sizeof(AppMessagePush)));
  // Write an ACK, we should be able to fit one (N)ACK in addition to the Push message:
  AppMessageAck ack = {};
  struct pbl_pp_receiver *r = s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(ack));
  cl_assert(r != nullptr);
  s_rcv_imp->write(r, (const uint8_t *)&ack, sizeof(ack));
  s_rcv_imp->finish(r);

  cl_assert_equal_b(false, s_kernel_receiver_finish_called);
  cl_assert_equal_b(true, s_kernel_receiver_cleanup_called);
  s_app_message_pp_received_length = 0;
  s_kernel_receiver_buffer_idx = 0;

  // Write a Push:
  r = s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  cl_assert(r != nullptr);
  s_rcv_imp->write(r, (const uint8_t *)&s_push, sizeof(s_push));

  // Write some more, doesn't fit in the buffer:
  s_rcv_imp->write(r, (const uint8_t *)&s_push, sizeof(s_push));
  s_rcv_imp->finish(r);

  prv_process_events();

  // Header fwd to default system receiver should have finished, so it can be nacked:
  cl_assert_equal_b(true, s_kernel_receiver_finish_called);

  // Only Ack is received:
  cl_assert_equal_i(s_app_message_pp_received_length, sizeof(AppMessageAck));
  prv_destroy_inbox();
}

// Covers this race:
// 1. A part of a big app message is being received, causing it to get received in chunks.
//    It's not received completely yet.
// 2. app_message_outbox_closed is called.
// 3. app_message_outbox_open is called, resetting the receiver state.
// 4. Next chunk comes in. We used to assert: the "writer" (receiver state) was not NULL.
//    Fix: just eat the message and fail the app message by letting the KernelReceiver NACK it.
void test_app_message_receiver__receive_multi_chunk_push_while_open_close_toggle(void) {
  cl_assert_equal_b(true, app_message_receiver_open(sizeof(AppMessagePush)));

  struct pbl_pp_receiver *r =
      s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(AppMessagePush));
  cl_assert(r != nullptr);

  // Receive only first byte of the push message:
  s_rcv_imp->write(r, (const uint8_t *)&s_push, 1);

  // Close app message and open again:
  app_message_receiver_close();
  cl_assert_equal_b(true, app_message_receiver_open(sizeof(AppMessagePush)));

  // Receive the remainder of the push message:
  s_rcv_imp->write(r, ((const uint8_t *)&s_push) + 1, sizeof(s_push) - 1);
  s_rcv_imp->finish(r);

  // Header fwd to default system receiver should have finished, so it can be nacked:
  prv_process_events();
  cl_assert_equal_b(false, s_kernel_receiver_is_receiving);
  cl_assert_equal_b(true, s_kernel_receiver_finish_called);

  prv_destroy_inbox();
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// Sessions: the running app only hears from the session it replies on

extern const struct pbl_pp_endpoint pbl_pp_endpoint_0x0030;

static void prv_open(enum fake_session fake, const Uuid *app_uuid) {
  s_fake_sessions[fake].open = true;
  s_fake_sessions[fake].app_uuid = (app_uuid != nullptr) ? *app_uuid : UUID_INVALID;
}

//! Asserts the app may reply on the session it received from.
static void prv_assert_reply_session(struct pbl_pp_session *session) {
  struct pbl_pp_session *reply_session = s_app_message_pp_received_session;

  cl_assert_equal_p(reply_session, session);
  app_session_sanitize(&reply_session);
  cl_assert_equal_p(reply_session, session);
}

static void prv_assert_push_delivered(void) {
  prv_reset_receivers();
  struct pbl_pp_receiver *r = prv_create_inbox_prepare_and_write();

  s_rcv_imp->finish(r);
  prv_process_events();

  // The header sent for nacking is dropped.
  cl_assert(s_kernel_receiver_cleanup_called);
  cl_assert(!s_kernel_receiver_finish_called);
  cl_assert_equal_i(s_app_message_pp_received_length, sizeof(s_push));
  cl_assert_equal_m(&s_push, s_app_message_pp_buffer, sizeof(s_push));
  cl_assert_equal_i(app_install_mark_prioritized_fake.call_count, 1);
  cl_assert_equal_i(s_sent.count, 0);
  prv_assert_reply_session(s_session);

  prv_destroy_inbox();
}

static void prv_assert_push_nacked(void) {
  prv_reset_receivers();
  struct pbl_pp_receiver *r = prv_create_inbox_prepare_and_write();

  // Only the header goes to the system receiver, which nacks it.
  cl_assert_equal_i(s_kernel_receiver_buffer_idx, MAX_HEADER_SIZE);
  s_rcv_imp->finish(r);
  prv_process_events();

  cl_assert(s_kernel_receiver_finish_called);
  cl_assert(!s_kernel_receiver_cleanup_called);
  cl_assert_equal_i(s_app_message_pp_received_length, 0);
  cl_assert_equal_i(app_install_mark_prioritized_fake.call_count, 0);
  // Even on a session the running app may not send on.
  prv_assert_nack_sent(s_session);

  prv_destroy_inbox();
}

void test_app_message_receiver__endpoint_allows_app_sessions(void) {
  cl_assert_equal_i(pbl_pp_endpoint_0x0030.id, APP_MESSAGE_ENDPOINT_ID);
  cl_assert(pbl_pp_endpoint_0x0030.app_access);
}

void test_app_message_receiver__app_session_of_running_app_delivered(void) {
  prv_open(FAKE_SESSION_APP, &s_app_a_md.uuid);
  s_session = SESSION(FAKE_SESSION_APP);

  prv_assert_push_delivered();
}

void test_app_message_receiver__app_session_of_other_app_nacked(void) {
  prv_open(FAKE_SESSION_APP, &s_app_b_uuid);
  s_session = SESSION(FAKE_SESSION_APP);

  prv_assert_push_nacked();
}

void test_app_message_receiver__no_running_app_nacked(void) {
  prv_open(FAKE_SESSION_APP, &s_app_a_md.uuid);
  s_current_app_md = nullptr;

  s_session = SESSION(FAKE_SESSION_APP);
  prv_assert_push_nacked();
  s_session = SESSION(FAKE_SESSION_HYBRID);
  prv_assert_push_nacked();
}

void test_app_message_receiver__closed_session_nacked(void) {
  s_session = SESSION(FAKE_SESSION_APP);

  prv_assert_push_nacked();
}

void test_app_message_receiver__hybrid_push_nacked_while_app_session_open(void) {
  prv_open(FAKE_SESSION_APP, &s_app_a_md.uuid);

  prv_assert_push_nacked();
}

static void prv_assert_ack_ignored(void) {
  static const AppMessageAck ack = {
    .header = {
      .command = CMD_ACK,
      .transaction_id = 0xa5,
    },
  };

  prv_reset_receivers();
  cl_assert(app_message_receiver_open(sizeof(AppMessagePush)));

  struct pbl_pp_receiver *r = s_rcv_imp->prepare(s_session, &s_app_message_endpoint, sizeof(ack));
  cl_assert(r != nullptr);
  s_rcv_imp->write(r, (const uint8_t *)&ack, sizeof(ack));
  s_rcv_imp->finish(r);
  prv_process_events();

  // Left to the system receiver, which only nacks pushes.
  cl_assert(s_kernel_receiver_finish_called);
  cl_assert_equal_i(s_app_message_pp_received_length, 0);
  cl_assert_equal_i(s_sent.count, 0);

  prv_destroy_inbox();
}

void test_app_message_receiver__hybrid_ack_ignored_while_app_session_open(void) {
  prv_open(FAKE_SESSION_APP, &s_app_a_md.uuid);

  prv_assert_ack_ignored();
}

void test_app_message_receiver__js_app_push_over_its_app_session_nacked(void) {
  s_current_app_md = &s_js_app_a_md;
  prv_open(FAKE_SESSION_SYSTEM, nullptr);
  prv_open(FAKE_SESSION_APP, &s_app_a_md.uuid);
  s_session = SESSION(FAKE_SESSION_APP);

  prv_assert_push_nacked();
}

void test_app_message_receiver__js_app_push_over_system_session_delivered(void) {
  s_current_app_md = &s_js_app_a_md;
  prv_open(FAKE_SESSION_SYSTEM, nullptr);
  prv_open(FAKE_SESSION_APP, &s_app_a_md.uuid);
  s_session = SESSION(FAKE_SESSION_SYSTEM);

  prv_assert_push_delivered();
}

void test_app_message_receiver__only_the_reply_session_delivers_without_app_session(void) {
  prv_open(FAKE_SESSION_SYSTEM, nullptr);

  // A non-JS app replies on the hybrid session.
  s_session = SESSION(FAKE_SESSION_HYBRID);
  prv_assert_push_delivered();
  s_session = SESSION(FAKE_SESSION_SYSTEM);
  prv_assert_push_nacked();

  // A JS app replies on the system session.
  s_current_app_md = &s_js_app_a_md;
  prv_assert_push_delivered();
  s_session = SESSION(FAKE_SESSION_HYBRID);
  prv_assert_push_nacked();
}

void test_app_message_receiver__system_session_alone_does_not_reach_a_non_js_app(void) {
  s_fake_sessions[FAKE_SESSION_HYBRID].open = false;
  prv_open(FAKE_SESSION_SYSTEM, nullptr);
  s_session = SESSION(FAKE_SESSION_SYSTEM);

  prv_assert_push_nacked();
  prv_assert_ack_ignored();
}

static void prv_receive_large(void) {
  struct pbl_pp_receiver *r = s_rcv_imp->prepare(s_session, &s_app_message_endpoint, 600);
  cl_assert(r != nullptr);
  s_rcv_imp->write(r, (const uint8_t *)&s_push, sizeof(s_push));
  s_rcv_imp->finish(r);
  prv_process_events();
}

void test_app_message_receiver__refused_message_keeps_link_slow(void) {
  prv_open(FAKE_SESSION_APP, &s_app_b_uuid);
  s_session = SESSION(FAKE_SESSION_APP);

  prv_receive_large();

  cl_assert_equal_i(s_fast_link_requests, 0);
  cl_assert(s_kernel_receiver_finish_called);
}

void test_app_message_receiver__large_message_speeds_up_link(void) {
  prv_open(FAKE_SESSION_APP, &s_app_a_md.uuid);
  s_session = SESSION(FAKE_SESSION_APP);

  prv_receive_large();

  // Once when it starts, once per chunk.
  cl_assert_equal_i(s_fast_link_requests, 2);
}
