/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <pbl/analytics/analytics.h>
#include <pbl/kernel/section.h>
#include <pbl/pp/session.h>

#include <clar.h>
#include <fff.h>

#define SESSION ((struct pbl_pp_session *)0x1234)

FAKE_VOID_FUNC(sys_pbl_analytics_timer_start, enum pbl_analytics_key);
FAKE_VOID_FUNC(sys_pbl_analytics_timer_stop, enum pbl_analytics_key);

static bool s_is_app;

bool pbl_pp_session_is_app(const struct pbl_pp_session *session) {
  cl_assert_equal_p(session, SESSION);
  return s_is_app;
}

PBL_ITERABLE_SECTION_DECLARE(const struct pbl_pp_session_listener, pp_listeners);

static void prv_notify(enum pbl_pp_session_event event) {
  unsigned int n = 0U;

  PBL_ITERABLE_SECTION_FOREACH(const struct pbl_pp_session_listener, pp_listeners, l) {
    l->callback(SESSION, event, l->user_data);
    n++;
  }
  cl_assert_equal_i(n, 1);
}

void test_pp_analytics__initialize(void) {
  RESET_FAKE(sys_pbl_analytics_timer_start);
  RESET_FAKE(sys_pbl_analytics_timer_stop);
  FFF_RESET_HISTORY();
  s_is_app = false;
}

void test_pp_analytics__opened(void) {
  prv_notify(PBL_PP_SESSION_OPENED);
  cl_assert_equal_i(sys_pbl_analytics_timer_start_fake.call_count, 2);
  cl_assert_equal_i(sys_pbl_analytics_timer_start_fake.arg0_history[0],
                    PBL_ANALYTICS_KEY(connectivity_expected_time_ms));
  cl_assert_equal_i(sys_pbl_analytics_timer_start_fake.arg0_history[1],
                    PBL_ANALYTICS_KEY(connectivity_connected_time_ms));
  cl_assert_equal_i(sys_pbl_analytics_timer_stop_fake.call_count, 0);
}

void test_pp_analytics__closed(void) {
  prv_notify(PBL_PP_SESSION_CLOSED);
  cl_assert_equal_i(sys_pbl_analytics_timer_start_fake.call_count, 1);
  cl_assert_equal_i(sys_pbl_analytics_timer_start_fake.arg0_val,
                    PBL_ANALYTICS_KEY(connectivity_expected_time_ms));
  cl_assert_equal_i(sys_pbl_analytics_timer_stop_fake.call_count, 1);
  cl_assert_equal_i(sys_pbl_analytics_timer_stop_fake.arg0_val,
                    PBL_ANALYTICS_KEY(connectivity_connected_time_ms));
}

void test_pp_analytics__app_session_ignored(void) {
  s_is_app = true;
  prv_notify(PBL_PP_SESSION_OPENED);
  prv_notify(PBL_PP_SESSION_CLOSED);
  cl_assert_equal_i(sys_pbl_analytics_timer_start_fake.call_count, 0);
  cl_assert_equal_i(sys_pbl_analytics_timer_stop_fake.call_count, 0);
}

void test_pp_analytics__other_events(void) {
  prv_notify(PBL_PP_SESSION_CAPABILITIES);
  prv_notify(PBL_PP_SESSION_REMOTE_INFO);
  cl_assert_equal_i(sys_pbl_analytics_timer_start_fake.call_count, 0);
  cl_assert_equal_i(sys_pbl_analytics_timer_stop_fake.call_count, 0);
}
