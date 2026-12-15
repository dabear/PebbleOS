/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "pp_private.h"

#include <pbl/kernel/section.h>
#include <pbl/pp/session.h>
#include <pbl/pp/transport.h>
#include <pbl/util/uuid.h>

#include <fake_kernel_malloc.h>
#include <fake_sys_work.h>
#include <pbl_test.h>
#include <pebble/core/event_loop.h>
#include <pebble/core/events.h>

void launcher_task_add_callback(CallbackEventCallback callback, void *data) {
  pbl_sys_work_call(callback, data);
}

bool launcher_task_is_current_task(void) {
  return false;
}

void pbl_pp__version_request(struct pbl_pp_session *session) {
}

void pbl_pp__receive_drop(struct pbl_pp_session *session) {
}

static int s_system_events_open;
static int s_system_events_closed;
static int s_app_events_open;
static int s_app_events_closed;
static int s_remote_info_events;
static enum pbl_pp_remote_os s_remote_info_os;
static int s_events;

void event_put(PebbleEvent *event) {
  ++s_events;
  if (event->type == PEBBLE_REMOTE_APP_INFO_EVENT) {
    ++s_remote_info_events;
    s_remote_info_os = event->bluetooth.app_info_event.os;
    return;
  }
  if (event->type != PEBBLE_COMM_SESSION_EVENT) {
    return;
  }
  const bool is_open = event->bluetooth.comm_session_event.is_open;
  if (event->bluetooth.comm_session_event.is_system) {
    is_open ? ++s_system_events_open : ++s_system_events_closed;
  } else {
    is_open ? ++s_app_events_open : ++s_app_events_closed;
  }
}

static void prv_send_next(struct pbl_pp_session *session) {
}

static void prv_close(struct pbl_pp_session *session) {
  pbl_pp_session_close(session);
}

static const struct pbl_pp_transport s_gatt = {
  .name = "gatt",
  .send_next = prv_send_next,
  .close = prv_close,
};

PBL_TEST_SETUP(pp) {
  fake_kernel_malloc_init();
  fake_kernel_malloc_mark();
  s_system_events_open = 0;
  s_system_events_closed = 0;
  s_app_events_open = 0;
  s_app_events_closed = 0;
  s_remote_info_events = 0;
  s_remote_info_os = PBL_PP_REMOTE_OS_UNKNOWN;
  s_events = 0;
}

PBL_TEST_TEARDOWN(pp) {
  fake_sys_work_callbacks_cleanup();
  fake_kernel_malloc_mark_assert_equal();
  fake_kernel_malloc_deinit();
}

PBL_TEST(pp, system_events) {
  struct pbl_pp_session *session = pbl_pp_session_open(&s_gatt, PBL_PP_DESTINATION_SYSTEM);
  pbl_test_assert_ptr_eq(pbl_pp_session_get_system(), session);
  pbl_pp_session_close(session);

  pbl_test_assert_eq(s_system_events_open, 1);
  pbl_test_assert_eq(s_system_events_closed, 1);
  pbl_test_assert_eq(s_app_events_open, 0);
  pbl_test_assert_eq(s_app_events_closed, 0);
}

PBL_TEST(pp, hybrid_events) {
  struct pbl_pp_session *session = pbl_pp_session_open(&s_gatt, PBL_PP_DESTINATION_HYBRID);
  pbl_test_assert_ptr_eq(pbl_pp_session_get_system(), session);
  pbl_pp_session_close(session);

  pbl_test_assert_eq(s_system_events_open, 1);
  pbl_test_assert_eq(s_system_events_closed, 1);
  pbl_test_assert_eq(s_app_events_open, 1);
  pbl_test_assert_eq(s_app_events_closed, 1);
}

static const Uuid s_app_uuid = UuidMake(0xa4, 0x83, 0x2a, 0x0e, 0x74, 0x54, 0x45, 0x32, 0xb2, 0xa2,
                                        0x4e, 0x6f, 0x8f, 0x3b, 0x2c, 0x01);

PBL_TEST(pp, app_session_puts_no_events) {
  struct pbl_pp_session *system = pbl_pp_session_open(&s_gatt, PBL_PP_DESTINATION_SYSTEM);
  struct pbl_pp_session *app = pbl_pp_session_open_app(&s_gatt, &s_app_uuid);
  pbl_test_assert(app);
  pbl_test_assert_eq(s_system_events_open, 1);
  pbl_test_assert_eq(s_app_events_open, 0);

  pbl_pp_session_close(app);
  pbl_test_assert_eq(s_system_events_closed, 0);
  pbl_test_assert_eq(s_app_events_closed, 0);
  pbl_test_assert_ptr_eq(pbl_pp_session_get_system(), system);

  pbl_pp_session_close(system);
}

PBL_TEST(pp, app_session_alone_puts_no_events) {
  struct pbl_pp_session *app = pbl_pp_session_open_app(&s_gatt, &s_app_uuid);
  pbl_test_assert(app);
  pbl_pp__session_set_remote_os(app, PBL_PP_REMOTE_OS_IOS);
  pbl_pp_session_close(app);

  pbl_test_assert_eq(s_events, 0);
}

PBL_TEST(pp, remote_info_events) {
  struct pbl_pp_session *system = pbl_pp_session_open(&s_gatt, PBL_PP_DESTINATION_SYSTEM);
  struct pbl_pp_session *app = pbl_pp_session_open_app(&s_gatt, &s_app_uuid);

  pbl_pp__session_set_remote_os(app, PBL_PP_REMOTE_OS_IOS);
  pbl_test_assert_eq(s_remote_info_events, 0);

  pbl_pp__session_set_remote_os(system, PBL_PP_REMOTE_OS_ANDROID);
  pbl_test_assert_eq(s_remote_info_events, 1);
  pbl_test_assert_eq(s_remote_info_os, PBL_PP_REMOTE_OS_ANDROID);

  pbl_pp_session_close(app);
  pbl_pp_session_close(system);
}

PBL_ITERABLE_SECTION_DECLARE(const struct pbl_pp_session_listener, pp_listeners);

// What kind of session it was is not known anymore.
PBL_TEST(pp, remote_info_of_closed_session_puts_no_event) {
  struct pbl_pp_session *app = pbl_pp_session_open_app(&s_gatt, &s_app_uuid);
  pbl_pp_session_close(app);

  PBL_ITERABLE_SECTION_FOREACH(const struct pbl_pp_session_listener, pp_listeners, l) {
    l->callback(app, PBL_PP_SESSION_REMOTE_INFO, l->user_data);
  }

  pbl_test_assert_eq(s_events, 0);
}
