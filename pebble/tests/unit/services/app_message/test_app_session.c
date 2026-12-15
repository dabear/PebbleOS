/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <pbl/pp/session.h>
#include <pbl/util/uuid.h>

#include <fff.h>
#include <pbl_test.h>
#include <pebble/process_management/pebble_process_md.h>
#include <pebble/services/app_session.h>

#define SYSTEM_SESSION ((struct pbl_pp_session *)0x1000)
#define HYBRID_SESSION ((struct pbl_pp_session *)0x2000)
#define APP_A_SESSION  ((struct pbl_pp_session *)0x3000)
#define APP_B_SESSION  ((struct pbl_pp_session *)0x4000)

static const Uuid s_app_a_uuid = UuidMake(0xa4, 0x83, 0x2a, 0x0e, 0x74, 0x54, 0x45, 0x32, 0xb2,
                                          0xa2, 0x4e, 0x6f, 0x8f, 0x3b, 0x2c, 0x01);
static const Uuid s_app_b_uuid = UuidMake(0xa4, 0x83, 0x2a, 0x0e, 0x74, 0x54, 0x45, 0x32, 0xb2,
                                          0xa2, 0x4e, 0x6f, 0x8f, 0x3b, 0x2c, 0x02);

// Fakes
////////////////////////////////////////////////////////////////////////////////////////////////////

static PebbleProcessMd s_md;
static bool s_app_running;

const PebbleProcessMd *app_manager_get_current_app_md(void) {
  return s_app_running ? &s_md : nullptr;
}

FAKE_VALUE_FUNC(struct pbl_pp_session *, pbl_pp_session_get_system);
FAKE_VALUE_FUNC(struct pbl_pp_session *, pbl_pp_session_get_app);

// App sessions open, by app.
static bool s_app_a_session_open;
static bool s_app_b_session_open;

struct pbl_pp_session *pbl_pp_session_get_app_for(const Uuid *app_uuid) {
  if (s_app_a_session_open && uuid_equal(app_uuid, &s_app_a_uuid)) {
    return APP_A_SESSION;
  }
  if (s_app_b_session_open && uuid_equal(app_uuid, &s_app_b_uuid)) {
    return APP_B_SESSION;
  }
  return nullptr;
}

// Tests
////////////////////////////////////////////////////////////////////////////////////////////////////

PBL_TEST_SETUP(app_session) {
  RESET_FAKE(pbl_pp_session_get_system);
  RESET_FAKE(pbl_pp_session_get_app);
  pbl_pp_session_get_system_fake.return_val = SYSTEM_SESSION;
  pbl_pp_session_get_app_fake.return_val = HYBRID_SESSION;
  s_md = (PebbleProcessMd){.uuid = s_app_a_uuid};
  s_app_running = true;
  s_app_a_session_open = true;
  s_app_b_session_open = true;
}

PBL_TEST(app_session, no_app_running) {
  s_app_running = false;
  pbl_test_assert_ptr_eq(app_session_get_current(), nullptr);
}

PBL_TEST(app_session, prefers_own_app_session) {
  pbl_test_assert_ptr_eq(app_session_get_current(), APP_A_SESSION);

  s_md.uuid = s_app_b_uuid;
  pbl_test_assert_ptr_eq(app_session_get_current(), APP_B_SESSION);
}

PBL_TEST(app_session, falls_back_to_hybrid_session) {
  s_app_a_session_open = false;
  pbl_test_assert_ptr_eq(app_session_get_current(), HYBRID_SESSION);

  pbl_pp_session_get_app_fake.return_val = nullptr;
  pbl_test_assert_ptr_eq(app_session_get_current(), nullptr);
}

PBL_TEST(app_session, js_app_gets_system_session) {
  s_md.allow_js = true;
  pbl_test_assert_ptr_eq(app_session_get_current(), SYSTEM_SESSION);
}

PBL_TEST(app_session, system_app_gets_none) {
  s_md.uuid = (Uuid)UUID_SYSTEM;
  pbl_test_assert_ptr_eq(app_session_get_current(), nullptr);

  s_md.uuid = UUID_INVALID;
  pbl_test_assert_ptr_eq(app_session_get_current(), nullptr);
}

PBL_TEST(app_session, sanitize) {
  struct pbl_pp_session *session = nullptr;

  app_session_sanitize(&session);
  pbl_test_assert_ptr_eq(session, APP_A_SESSION);

  session = APP_A_SESSION;
  app_session_sanitize(&session);
  pbl_test_assert_ptr_eq(session, APP_A_SESSION);

  // Another app's session, or the hybrid one while the app has its own.
  session = APP_B_SESSION;
  app_session_sanitize(&session);
  pbl_test_assert_ptr_eq(session, nullptr);

  session = HYBRID_SESSION;
  app_session_sanitize(&session);
  pbl_test_assert_ptr_eq(session, nullptr);
}

PBL_TEST(app_session, sanitize_rejects_app_session_for_js_app) {
  struct pbl_pp_session *session = APP_A_SESSION;

  s_md.allow_js = true;
  app_session_sanitize(&session);
  pbl_test_assert_ptr_eq(session, nullptr);
}
