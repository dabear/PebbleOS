/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <string.h>

#include <pbl/kernel/section.h>
#include <pbl/pp/session.h>
#include <pbl/settings/settings.h>

#include <fff.h>
#include <pbl_test.h>
#include <pebble/process_management/pebble_process_md.h>
#include <pebble/process_management/process_manager.h>
#include <pebble/services/app_session.h>

static const enum pbl_pp_capability s_live_capabilities = (PBL_PP_CAP_INFINITE_LOG_DUMPING);

// Fakes & Stubs
////////////////////////////////////////////////////////////////////////////////////////////////////

static PebbleProcessMd s_app_md;
bool process_manager_get_uuid(PebbleTask task, Uuid *uuid) {
  pbl_test_assert_eq(task, PebbleTask_App);
  *uuid = s_app_md.uuid;
  return true;
}

//! What the session announced, none until it does.
static uint32_t s_session_capabilities;
uint32_t pbl_pp_session_get_capabilities(const struct pbl_pp_session *session) {
  if (!session) {
    return 0;
  }
  return s_session_capabilities;
}

static bool s_session_open;
static enum pbl_pp_destination s_session_destination;
int pbl_pp_session_get_destination(const struct pbl_pp_session *session,
                                   enum pbl_pp_destination *destination) {
  if (!session || !s_session_open) {
    return -ENOTCONN;
  }
  *destination = s_session_destination;
  return 0;
}

FAKE_VALUE_FUNC(struct pbl_pp_session *, app_session_get_current);
FAKE_VALUE_FUNC(int, pbl_pp_session_get_app_uuid, const struct pbl_pp_session *, Uuid *);
FAKE_VALUE_FUNC(int, pbl_settings_open, struct pbl_settings_file *, const char *, int);
FAKE_VOID_FUNC(pbl_settings_close, struct pbl_settings_file *);
FAKE_VALUE_FUNC(int, pbl_settings_get, struct pbl_settings_file *, const void *, size_t, void *,
                size_t);
FAKE_VALUE_FUNC(int, pbl_settings_set, struct pbl_settings_file *, const void *, size_t,
                const void *, size_t);
FAKE_VALUE_FUNC(int, pbl_settings_delete, struct pbl_settings_file *, const void *, size_t);
FAKE_VALUE_FUNC(int, pbl_settings_rewrite, struct pbl_settings_file *, pbl_settings_rewrite_cb_t,
                void *);

#define FAKES(FAKE)                 \
  FAKE(app_session_get_current)     \
  FAKE(pbl_pp_session_get_app_uuid) \
  FAKE(pbl_settings_open)           \
  FAKE(pbl_settings_close)          \
  FAKE(pbl_settings_get)            \
  FAKE(pbl_settings_set)            \
  FAKE(pbl_settings_delete)         \
  FAKE(pbl_settings_rewrite)

static uint64_t s_get_value;
static int prv_settings_file_get(struct pbl_settings_file *file, const void *key, size_t key_len,
                                 void *val_out, size_t val_out_len) {
  *((uint64_t *)val_out) = s_get_value;
  return 0;
}

static uint64_t s_set_value;
static int prv_settings_file_set(struct pbl_settings_file *file, const void *key, size_t key_len,
                                 const void *val, size_t val_len) {
  pbl_test_assert_eq(val_len, sizeof(uint64_t));
  s_set_value = *(uint64_t *)val;
  return 0;
}

static const Uuid s_bound_uuid = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                  0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10};
static Uuid s_set_key;
static int prv_settings_file_set_key(struct pbl_settings_file *file, const void *key,
                                     size_t key_len, const void *val, size_t val_len) {
  pbl_test_assert_eq(key_len, sizeof(Uuid));
  s_set_key = *(const Uuid *)key;
  return prv_settings_file_set(file, key, key_len, val, val_len);
}

static int prv_get_bound_uuid(const struct pbl_pp_session *session, Uuid *app_uuid) {
  *app_uuid = s_bound_uuid;
  return 0;
}

static void prv_set_cache(uint64_t value) {
  s_get_value = value;
  pbl_settings_get_fake.custom_fake = prv_settings_file_get;
}

// Helpers
////////////////////////////////////////////////////////////////////////////////////////////////////

// Tests
////////////////////////////////////////////////////////////////////////////////////////////////////

static struct pbl_pp_session *s_fake_app_session = (struct pbl_pp_session *)~0;

PBL_TEST_SETUP(app_session_capabilities) {
  FAKES(RESET_FAKE);
  FFF_RESET_HISTORY();
  pbl_settings_get_fake.return_val = -ENOENT;
  pbl_settings_set_fake.custom_fake = prv_settings_file_set;
  pbl_pp_session_get_app_uuid_fake.return_val = -EINVAL;
  s_app_md = (PebbleProcessMd){};
  s_session_capabilities = s_live_capabilities;
  s_session_open = true;
  s_session_destination = PBL_PP_DESTINATION_HYBRID;
  s_set_value = 0;
  s_set_key = (Uuid){};
}

PBL_TEST_TEARDOWN(app_session_capabilities) {
}

PBL_TEST(app_session_capabilities, no_cache_file_and_not_connected) {
  pbl_settings_open_fake.return_val = -EIO;
  bool has_cap = app_session_has_capability(PBL_PP_CAP_INFINITE_LOG_DUMPING);
  pbl_test_assert(!has_cap);
  pbl_test_assert_eq(pbl_settings_get_fake.call_count, 0);
  pbl_test_assert_eq(pbl_settings_close_fake.call_count, 0);
}

PBL_TEST(app_session_capabilities, no_cache_file_but_connected) {
  pbl_settings_open_fake.return_val = -EIO;
  app_session_get_current_fake.return_val = s_fake_app_session;
  bool has_cap = app_session_has_capability(PBL_PP_CAP_INFINITE_LOG_DUMPING);
  pbl_test_assert(has_cap);
  pbl_test_assert_eq(pbl_settings_get_fake.call_count, 0);
  pbl_test_assert_eq(pbl_settings_close_fake.call_count, 0);
}

PBL_TEST(app_session_capabilities, cache_file_and_not_connected) {
  prv_set_cache(PBL_PP_CAP_INFINITE_LOG_DUMPING);
  bool has_cap = app_session_has_capability(PBL_PP_CAP_INFINITE_LOG_DUMPING);
  pbl_test_assert(has_cap);
  pbl_test_assert_eq(pbl_settings_get_fake.call_count, 1);
  pbl_test_assert_eq(pbl_settings_close_fake.call_count, 1);
}

PBL_TEST(app_session_capabilities, cache_file_but_no_key_and_not_connected) {
  bool has_cap = app_session_has_capability(PBL_PP_CAP_INFINITE_LOG_DUMPING);
  pbl_test_assert(!has_cap);
  pbl_test_assert_eq(pbl_settings_get_fake.call_count, 1);
  pbl_test_assert_eq(pbl_settings_close_fake.call_count, 1);
}

PBL_TEST(app_session_capabilities, cache_file_and_connected_new_value) {
  prv_set_cache(PBL_PP_CAP_EXTENDED_NOTIFICATIONS);
  app_session_get_current_fake.return_val = s_fake_app_session;

  bool has_cap_infinite_log_dumping = app_session_has_capability(PBL_PP_CAP_INFINITE_LOG_DUMPING);
  pbl_test_assert(has_cap_infinite_log_dumping);

  bool has_ext_notifications = app_session_has_capability(PBL_PP_CAP_EXTENDED_NOTIFICATIONS);
  pbl_test_assert(!has_ext_notifications);

  // Check that cache is re-written:
  pbl_test_assert(pbl_settings_set_fake.call_count > 0);
  pbl_test_assert_eq(s_set_value, s_live_capabilities);

  pbl_test_assert_eq(pbl_settings_get_fake.call_count, 2);
  pbl_test_assert_eq(pbl_settings_close_fake.call_count, 2);
}

PBL_TEST(app_session_capabilities, cache_file_and_connected_same_value) {
  prv_set_cache(PBL_PP_CAP_INFINITE_LOG_DUMPING);
  app_session_get_current_fake.return_val = s_fake_app_session;

  bool has_cap_infinite_log_dumping = app_session_has_capability(PBL_PP_CAP_INFINITE_LOG_DUMPING);
  pbl_test_assert(has_cap_infinite_log_dumping);

  // Check that cache is NOT re-written:
  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 0);

  pbl_test_assert_eq(pbl_settings_get_fake.call_count, 1);
  pbl_test_assert_eq(pbl_settings_close_fake.call_count, 1);
}

PBL_ITERABLE_SECTION_DECLARE(const struct pbl_pp_session_listener, pp_listeners);

static void prv_notify_capabilities(struct pbl_pp_session *session) {
  PBL_ITERABLE_SECTION_FOREACH(const struct pbl_pp_session_listener, pp_listeners, l) {
    l->callback(session, PBL_PP_SESSION_CAPABILITIES, l->user_data);
  }
}

PBL_TEST(app_session_capabilities, system_capabilities_ignore_app_sessions) {
  struct pbl_pp_capabilities capabilities;

  pbl_settings_set_fake.custom_fake = nullptr;
  pbl_pp_session_get_app_uuid_fake.custom_fake = prv_get_bound_uuid;
  prv_notify_capabilities(s_fake_app_session);
  app_session_get_system_capabilities(&capabilities);
  pbl_test_assert_eq(capabilities.flags, 0);

  pbl_pp_session_get_app_uuid_fake.custom_fake = nullptr;
  pbl_settings_set_fake.call_count = 0;
  prv_notify_capabilities(s_fake_app_session);
  app_session_get_system_capabilities(&capabilities);
  pbl_test_assert_eq(capabilities.flags, s_live_capabilities);
  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 1);

  // Back to none for the other tests.
  prv_notify_capabilities(nullptr);
  app_session_get_system_capabilities(&capabilities);
  pbl_test_assert_eq(capabilities.flags, 0);
}

PBL_TEST(app_session_capabilities, system_capabilities_kept_when_the_session_closed) {
  struct pbl_pp_capabilities capabilities;

  pbl_settings_set_fake.custom_fake = nullptr;
  prv_notify_capabilities(s_fake_app_session);

  // Closed before the listener ran, whichever kind of session it was.
  pbl_pp_session_get_app_uuid_fake.return_val = -ENOTCONN;
  s_session_capabilities = 0;
  prv_notify_capabilities(s_fake_app_session);
  app_session_get_system_capabilities(&capabilities);

  // Back to none for the other tests.
  pbl_pp_session_get_app_uuid_fake.return_val = -EINVAL;
  prv_notify_capabilities(nullptr);

  pbl_test_assert_eq(capabilities.flags, s_live_capabilities);
}

PBL_TEST(app_session_capabilities, session_closed_meanwhile_keeps_cache) {
  prv_set_cache(PBL_PP_CAP_EXTENDED_NOTIFICATIONS);
  app_session_get_current_fake.return_val = s_fake_app_session;
  s_session_open = false;
  s_session_capabilities = 0;

  pbl_test_assert(app_session_has_capability(PBL_PP_CAP_EXTENDED_NOTIFICATIONS));
  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 0);
}

PBL_TEST(app_session_capabilities, none_never_cached) {
  prv_set_cache(PBL_PP_CAP_EXTENDED_NOTIFICATIONS);
  app_session_get_current_fake.return_val = s_fake_app_session;
  s_session_capabilities = 0;

  // The system and hybrid sessions tell what they have, though.
  pbl_test_assert(!app_session_has_capability(PBL_PP_CAP_EXTENDED_NOTIFICATIONS));
  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 0);

  // A version reply without capabilities.
  s_app_md.uuid = s_bound_uuid;
  s_session_destination = PBL_PP_DESTINATION_APP;
  pbl_pp_session_get_app_uuid_fake.custom_fake = prv_get_bound_uuid;
  prv_notify_capabilities(s_fake_app_session);
  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 0);
}

PBL_TEST(app_session_capabilities, app_session_unknown_capabilities_keep_cache) {
  prv_set_cache(PBL_PP_CAP_EXTENDED_NOTIFICATIONS);
  app_session_get_current_fake.return_val = s_fake_app_session;
  s_session_destination = PBL_PP_DESTINATION_APP;
  s_session_capabilities = 0;

  pbl_test_assert(app_session_has_capability(PBL_PP_CAP_EXTENDED_NOTIFICATIONS));
  pbl_test_assert(!app_session_has_capability(PBL_PP_CAP_INFINITE_LOG_DUMPING));
  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 0);
}

PBL_TEST(app_session_capabilities, app_session_known_capabilities_used_by_its_app) {
  prv_set_cache(PBL_PP_CAP_EXTENDED_NOTIFICATIONS);
  s_app_md.uuid = s_bound_uuid;
  app_session_get_current_fake.return_val = s_fake_app_session;
  s_session_destination = PBL_PP_DESTINATION_APP;
  pbl_settings_set_fake.custom_fake = prv_settings_file_set_key;

  // Announced before the app started, when they could not be cached.
  pbl_test_assert(app_session_has_capability(PBL_PP_CAP_INFINITE_LOG_DUMPING));
  pbl_test_assert(!app_session_has_capability(PBL_PP_CAP_EXTENDED_NOTIFICATIONS));
  pbl_test_assert(pbl_settings_set_fake.call_count > 0);
  pbl_test_assert_eq(s_set_value, s_live_capabilities);
  pbl_test_assert_eq(memcmp(&s_set_key, &s_bound_uuid, sizeof(Uuid)), 0);
}

PBL_TEST(app_session_capabilities, app_session_capabilities_not_cached_for_other_apps) {
  pbl_pp_session_get_app_uuid_fake.custom_fake = prv_get_bound_uuid;
  s_app_md.uuid = s_bound_uuid;

  // The app it claims is a PebbleKit JS app, served by the system session.
  app_session_get_current_fake.return_val = (struct pbl_pp_session *)&s_bound_uuid;
  prv_notify_capabilities(s_fake_app_session);
  // No session serves the running app, if any.
  app_session_get_current_fake.return_val = nullptr;
  prv_notify_capabilities(s_fake_app_session);

  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 0);
  pbl_test_assert_eq(pbl_settings_open_fake.call_count, 0);
}

PBL_TEST(app_session_capabilities, app_session_known_capabilities_cached_for_its_app) {
  pbl_settings_set_fake.custom_fake = prv_settings_file_set_key;
  pbl_pp_session_get_app_uuid_fake.custom_fake = prv_get_bound_uuid;
  app_session_get_current_fake.return_val = s_fake_app_session;
  s_app_md.uuid = s_bound_uuid;

  prv_notify_capabilities(s_fake_app_session);

  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 1);
  pbl_test_assert_eq(s_set_value, s_live_capabilities);
  pbl_test_assert_eq(memcmp(&s_set_key, &s_bound_uuid, sizeof(Uuid)), 0);

  // Unchanged capabilities are not written again.
  prv_set_cache(s_live_capabilities);
  prv_notify_capabilities(s_fake_app_session);
  pbl_test_assert_eq(pbl_settings_set_fake.call_count, 1);
}
