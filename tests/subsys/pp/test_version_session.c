/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "pp_private.h"

#include <pbl/pp/protocol.h>
#include <pbl/pp/send.h>
#include <pbl/pp/session.h>
#include <pbl/pp/transport.h>
#include <pbl/util/uuid.h>

#include <clar.h>

// The version request a session sends when it opens, on the real session and send code.

// Fakes
///////////////////////////////////////////////////////////

#include <fake_kernel_malloc.h>
#include <fake_rtc.h>
#include <fake_sem.h>
#include <fake_sys_work.h>

void pbl_pp_main_call(void (*fn)(void *data), void *data) {
  pbl_sys_work_call(fn, data);
}

bool pbl_pp_main_is_current(void) {
  return false;
}

void pbl_pp__receive_drop(struct pbl_pp_session *session) {
}

static int s_send_next_count;

static void prv_send_next(struct pbl_pp_session *session) {
  ++s_send_next_count;
}

static void prv_close(struct pbl_pp_session *session) {
  pbl_pp_session_close(session);
}

static const struct pbl_pp_transport s_transport = {
  .name = "app",
  .priority = 0,
  .shared = true,
  .send_next = prv_send_next,
  .close = prv_close,
};

static const Uuid s_app_uuid = UuidMake(0xa4, 0x83, 0x2a, 0x0e, 0x74, 0x54, 0x45, 0x32, 0xb2, 0xa2,
                                        0x4e, 0x6f, 0x8f, 0x3b, 0x2c, 0x01);

// Tests
///////////////////////////////////////////////////////////

void test_version_session__initialize(void) {
  fake_kernel_malloc_init();
  fake_kernel_malloc_mark();
  s_send_next_count = 0;
}

void test_version_session__cleanup(void) {
  fake_sys_work_callbacks_cleanup();
  fake_kernel_malloc_mark_assert_equal();
  fake_kernel_malloc_deinit();
}

void test_version_session__request_sent_once_open(void) {
  struct pbl_pp_session *session = pbl_pp_session_open_app(&s_transport, &s_app_uuid);
  cl_assert(session != nullptr);
  cl_assert_equal_i(pbl_pp_session_send_queue_length(session), 0);

  // The request is sent from the main thread, then the transport is told.
  fake_sys_work_callbacks_invoke_pending();
  cl_assert_equal_i(pbl_pp_session_send_queue_length(session), sizeof(struct pbl_pp_header) + 1U);
  fake_sys_work_callbacks_invoke_pending();
  cl_assert_equal_i(s_send_next_count, 1);

  pbl_pp_session_close(session);
}

void test_version_session__request_dropped_when_session_closed_first(void) {
  struct pbl_pp_session *session = pbl_pp_session_open_app(&s_transport, &s_app_uuid);
  cl_assert(session != nullptr);
  pbl_pp_session_close(session);

  // The deferred request only compares the freed pointer with the open sessions: the address
  // sanitizer fails the test on any read of it.
  fake_sys_work_callbacks_invoke_pending();
  fake_sys_work_callbacks_invoke_pending();
  cl_assert_equal_i(s_send_next_count, 0);
}
