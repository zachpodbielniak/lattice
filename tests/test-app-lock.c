/* test-app-lock.c - LatticeAppLock: verifiers, the idle clock, unlocking
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   - /app-lock/verifier: PBKDF2-HMAC-SHA512 verifiers round-trip, are
 *     salted, and every malformed or weakened record (another scheme,
 *     too few or too many iterations, wrong salt or hash sizes, garbage)
 *     never matches; secrets too short, too long or not UTF-8 are
 *     refused
 *   - /app-lock/idle: without anything to unlock with the lock never
 *     engages; with a PIN in the (memory) secret store it engages after
 *     security.app_lock_timeout idle minutes, not before; activity moves
 *     the deadline; while locked activity changes nothing, and turning
 *     the option off does not open it (only the PIN does)
 *   - /app-lock/unlock: a wrong PIN is DENIED, the right one opens it;
 *     after three wrong tries the next attempt must wait; the PIN
 *     itself is in no file lattice wrote
 *   - /app-lock/passphrase: with security.secret_backend: passphrase
 *     the start-up passphrase unlocks (its verifier is memory-only)
 *   - /app-lock/system-key/...: the passphrase in a key of the system
 *     (Android's fingerprint): a new store, declined, a typed passphrase
 *     taken over, a closed prompt, a lost key, and the app lock
 *   - /app-lock/passphrase-default-macos: on macOS the default
 *     `libsecret` is the start-up passphrase too (skipped elsewhere)
 *   - /app-lock/start-locked: with the option on, lattice starts locked
 *     (closing and starting it again is no way around a PIN); with no
 *     PIN stored it opens again; the wrong-try count and its wait are
 *     kept in the secret store and apply after a restart; a right PIN
 *     clears them
 */

#include <lattice.h>
#include "lattice-test-time.h"
#include <glib/gstdio.h>
#include <matrix-glib.h>
#include <string.h>

/* liblattice's own, for the tests */
void lattice_app_lock_add_suspended_internal(LatticeAppLock *self, gint64 us);

/* ── a prompt that answers the start-up passphrase ───────────────────── */

#define TEST_TYPE_PROMPT (test_prompt_get_type())
G_DECLARE_FINAL_TYPE(TestPrompt, test_prompt, TEST, PROMPT, GObject)

struct _TestPrompt
{
	GObject parent_instance;
};

static void test_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestPrompt, test_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, test_prompt_iface_init))

static void
test_prompt_class_init(
	TestPromptClass *klass
){
}

static void
test_prompt_init(
	TestPrompt *self
){
}

/* what the user types, and whether it was asked for twice */
static const gchar *prompt_answer = "start-up passphrase";
static gboolean prompt_twice = FALSE;
static guint prompt_asked = 0;

static void
test_prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	task = g_task_new(prompt, cancellable, callback, user_data);
	prompt_twice = create;
	prompt_asked++;
	g_task_return_pointer(task, g_strdup(prompt_answer), g_free);
	g_object_unref(task);
}

static gchar *
test_prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = test_prompt_ask_async;
	iface->ask_passphrase_finish = test_prompt_ask_finish;
}

typedef struct
{
	LatticeConfig *config;
	LatticeApp    *app;
	gchar         *dir;
} Fixture;

static void
store_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	*(GAsyncResult **)user_data = g_object_ref(result);
}

static void
await(
	GAsyncResult **slot
){
	while (*slot == NULL)
		g_main_context_iteration(NULL, TRUE);
}

static void
fixture_init(
	Fixture *f
){
	LatticeAccountManager *manager;

	f->config = lattice_config_new();
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = g_build_filename(g_get_user_data_dir(), "app-lock-test", NULL);
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
}

static void
fixture_clear(
	Fixture *f
){
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
}

static gboolean
set_secret(
	LatticeAppLock  *lock,
	const gchar     *secret,
	GError         **error
){
	GAsyncResult *result = NULL;
	gboolean ok;

	lattice_app_lock_set_secret_async(lock, secret, NULL, store_result, &result);
	await(&result);
	ok = lattice_app_lock_set_secret_finish(lock, result, error);
	g_object_unref(result);
	return ok;
}

static gboolean
unlock(
	LatticeAppLock  *lock,
	const gchar     *secret,
	GError         **error
){
	GAsyncResult *result = NULL;
	gboolean ok;

	lattice_app_lock_unlock_async(lock, secret, NULL, store_result, &result);
	await(&result);
	ok = lattice_app_lock_unlock_finish(lock, result, error);
	g_object_unref(result);
	return ok;
}

/* ── verifiers ───────────────────────────────────────────────────────── */

static void
test_verifier(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *one = NULL;
	g_autofree gchar *two = NULL;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *weak = NULL;
	g_autofree gchar *huge = NULL;
	g_autofree gchar *short_salt = NULL;
	g_autofree gchar *short_hash = NULL;
	g_autofree gchar *long_secret = NULL;
	const gchar *garbage[] = {
		"", "$", "pbkdf2-sha512", "pbkdf2-sha512$$$", "pbkdf2-sha256$600000$AAAA$AAAA",
		"pbkdf2-sha512$-600000$AAAA$AAAA", "pbkdf2-sha512$600000x$AAAA$AAAA", "plain text 2468",
		NULL
	};
	guint i;

	one = lattice_app_lock_hash_secret("2468", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(one, "pbkdf2-sha512$600000$"));
	g_assert_null(strstr(one, "2468"));
	g_assert_true(lattice_app_lock_verify_secret(one, "2468"));
	g_assert_false(lattice_app_lock_verify_secret(one, "2469"));
	g_assert_false(lattice_app_lock_verify_secret(one, "24680"));
	g_assert_false(lattice_app_lock_verify_secret(one, ""));
	g_assert_false(lattice_app_lock_verify_secret(one, NULL));
	g_assert_false(lattice_app_lock_verify_secret(NULL, "2468"));

	/* salted: the same secret, another verifier */
	two = lattice_app_lock_hash_secret("2468", &error);
	g_assert_cmpstr(one, !=, two);
	g_assert_true(lattice_app_lock_verify_secret(two, "2468"));

	/* weakened or forged records never match */
	parts = g_strsplit(one, "$", -1);
	weak = g_strdup_printf("pbkdf2-sha512$1000$%s$%s", parts[2], parts[3]);
	g_assert_false(lattice_app_lock_verify_secret(weak, "2468"));
	huge = g_strdup_printf("pbkdf2-sha512$99999999999$%s$%s", parts[2], parts[3]);
	g_assert_false(lattice_app_lock_verify_secret(huge, "2468"));
	short_salt = g_strdup_printf("pbkdf2-sha512$600000$AAAA$%s", parts[3]);
	g_assert_false(lattice_app_lock_verify_secret(short_salt, "2468"));
	short_hash = g_strdup_printf("pbkdf2-sha512$600000$%s$AAAA", parts[2]);
	g_assert_false(lattice_app_lock_verify_secret(short_hash, "2468"));
	for (i = 0; garbage[i] != NULL; i++)
		g_assert_false(lattice_app_lock_verify_secret(garbage[i], "2468"));

	/* refused secrets */
	g_assert_null(lattice_app_lock_hash_secret("123", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_app_lock_hash_secret("\xff\xfe\xfd\xfc\xfb", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	long_secret = g_strnfill(LATTICE_APP_LOCK_MAX_SECRET + 1, 'x');
	g_assert_null(lattice_app_lock_hash_secret(long_secret, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_app_lock_hash_secret(NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* ── the idle clock ──────────────────────────────────────────────────── */

static void
on_locked_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(*(guint *)user_data)++;
}

static void
test_idle(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeAppLock *lock;
	gint64 timeout_us;
	guint notifies = 0;

	fixture_init(&f);
	lock = lattice_app_get_app_lock(f.app);
	g_assert_nonnull(lock);
	g_assert_false(lattice_app_lock_get_enabled(lock));
	g_assert_cmpuint(lattice_app_lock_get_timeout(lock), ==, 15);
	g_signal_connect(lock, "notify::locked", G_CALLBACK(on_locked_notify), &notifies);

	/* on, but nothing to unlock with: it never engages */
	g_assert_true(lattice_config_set_boolean(f.config, "security.app_lock", TRUE, &error));
	g_assert_true(lattice_config_set_int(f.config, "security.app_lock_timeout", 2, &error));
	g_assert_no_error(error);
	timeout_us = (gint64)2 * 60 * G_USEC_PER_SEC;
	g_assert_true(lattice_app_lock_get_enabled(lock));
	g_assert_cmpint(lattice_app_lock_get_method(lock), ==, LATTICE_APP_LOCK_METHOD_NONE);
	g_assert_false(lattice_app_lock_check_idle(lock, g_get_monotonic_time() + 100 * timeout_us));
	g_assert_false(lattice_app_lock_lock(lock, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	/* a PIN: the timeout counts */
	g_assert_true(set_secret(lock, "2468", &error));
	g_assert_no_error(error);
	g_assert_cmpint(lattice_app_lock_get_method(lock), ==, LATTICE_APP_LOCK_METHOD_SECRET);
	lattice_app_lock_report_activity(lock);
	g_assert_false(lattice_app_lock_check_idle(lock, g_get_monotonic_time() + timeout_us - G_USEC_PER_SEC));
	g_assert_false(lattice_app_lock_get_locked(lock));
	g_assert_cmpuint(notifies, ==, 0);
	g_assert_true(lattice_app_lock_check_idle(lock, g_get_monotonic_time() + timeout_us + 1));
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_cmpuint(notifies, ==, 1);

	/* a suspended machine's time counts: the first key after it locks
	 * instead of starting the clock again */
	g_assert_true(unlock(lock, "2468", &error));
	lattice_app_lock_add_suspended_internal(lock, timeout_us / 2);
	lattice_app_lock_report_activity(lock);
	g_assert_false(lattice_app_lock_get_locked(lock));
	lattice_app_lock_add_suspended_internal(lock, timeout_us / 2);
	g_assert_false(lattice_app_lock_check_idle(lock, g_get_monotonic_time()));
	lattice_app_lock_add_suspended_internal(lock, timeout_us / 2 + G_USEC_PER_SEC);
	lattice_app_lock_report_activity(lock);
	g_assert_true(lattice_app_lock_get_locked(lock));
	notifies = 1;

	/* activity does not open it; unlocking does */
	lattice_app_lock_report_activity(lock);
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_true(unlock(lock, "2468", &error));
	g_assert_no_error(error);
	g_assert_false(lattice_app_lock_get_locked(lock));
	g_assert_cmpuint(notifies, ==, 2);

	/*
	 * The option off never opens a closed lock: it is a preference anyone
	 * at the window can flip (GTK once opened Preferences over the lock
	 * page), so the lock stays closed, through a timeout change and the
	 * option coming back too, until the PIN is given.
	 */
	g_assert_true(lattice_app_lock_lock(lock, &error));
	notifies = 0;
	g_assert_true(lattice_config_set_boolean(f.config, "security.app_lock", FALSE, &error));
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_true(lattice_config_set_int(f.config, "security.app_lock_timeout", 1440, &error));
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_true(lattice_config_set_boolean(f.config, "security.app_lock", TRUE, &error));
	g_assert_true(lattice_config_set_boolean(f.config, "security.app_lock", FALSE, &error));
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_cmpuint(notifies, ==, 0);
	g_assert_false(unlock(lock, "0000", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_true(unlock(lock, "2468", &error));
	g_assert_no_error(error);
	g_assert_false(lattice_app_lock_get_locked(lock));
	/* off and open: it never locks by itself */
	g_assert_false(lattice_app_lock_check_idle(lock, g_get_monotonic_time() + 100 * timeout_us));

	/* a new PIN replaces the old one; none while locked */
	g_assert_true(set_secret(lock, "a longer passphrase", &error));
	g_assert_true(lattice_app_lock_lock(lock, &error));
	g_assert_false(set_secret(lock, "9999", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_false(unlock(lock, "2468", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_true(unlock(lock, "a longer passphrase", &error));
	g_assert_no_error(error);
	fixture_clear(&f);
}

/* ── unlocking ───────────────────────────────────────────────────────── */

static void
collect_files(
	const gchar *dir,
	GString     *out
){
	g_autoptr(GDir) handle = g_dir_open(dir, 0, NULL);
	const gchar *name;

	if (handle == NULL)
		return;
	while ((name = g_dir_read_name(handle)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(dir, name, NULL);
		g_autofree gchar *text = NULL;
		gsize len;

		if (g_file_test(path, G_FILE_TEST_IS_DIR))
			collect_files(path, out);
		else if (g_file_get_contents(path, &text, &len, NULL))
			g_string_append_len(out, text, (gssize)len);
	}
}

static void
test_unlock(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) files = g_string_new(NULL);
	LatticeAppLock *lock;
	guint i;

	fixture_init(&f);
	lock = lattice_app_get_app_lock(f.app);
	g_assert_true(set_secret(lock, "7391", &error));
	g_assert_true(lattice_app_lock_lock(lock, &error));
	g_assert_true(lattice_app_lock_get_locked(lock));

	/* nothing to try with, or a wrong PIN */
	g_assert_false(unlock(lock, "", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	for (i = 0; i < 3; i++)
	{
		g_assert_false(unlock(lock, "0000", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
		g_clear_error(&error);
	}
	/* the third wrong try started a wait: even the right PIN is refused */
	g_assert_false(unlock(lock, "7391", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_nonnull(strstr(error->message, "wait"));
	g_clear_error(&error);
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_usleep(1100 * 1000);
	g_assert_true(unlock(lock, "7391", &error));
	g_assert_no_error(error);
	g_assert_false(lattice_app_lock_get_locked(lock));

	/* the PIN is nowhere on disk */
	collect_files(g_get_user_data_dir(), files);
	collect_files(g_get_user_config_dir(), files);
	g_assert_null(strstr(files->str, "7391"));
	fixture_clear(&f);
}

/* Another program turns the lock off in the settings file: a lock that is
 * closed stays closed, and opens with the PIN. */
static void
test_option_from_outside(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	LatticeAppLock *lock;
	gint64 until;

	fixture_init(&f);
	path = g_build_filename(g_get_tmp_dir(), "lock-config.yaml", NULL);
	lattice_config_set_save_path(f.config, path);
	g_assert_true(lattice_config_set_boolean(f.config, "security.app_lock", TRUE, &error));
	g_assert_true(lattice_config_save(f.config, &error));
	g_assert_no_error(error);
	lock = lattice_app_get_app_lock(f.app);
	g_assert_true(set_secret(lock, "7391", &error));
	g_assert_true(lattice_app_lock_lock(lock, &error));
	{
		g_autoptr(LatticeConfig) other = lattice_config_new_from_file(path, &error);

		g_assert_no_error(error);
		g_assert_true(lattice_config_get_boolean(other, "security.app_lock"));
		g_assert_true(lattice_config_set_boolean(other, "security.app_lock", FALSE, &error));
		g_assert_true(lattice_config_save(other, &error));
	}
	until = g_get_monotonic_time() + lattice_test_patience(10);
	while (lattice_app_lock_get_enabled(lock))
	{
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		g_main_context_iteration(NULL, TRUE);
	}
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_false(unlock(lock, "0000", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_true(unlock(lock, "7391", &error));
	g_assert_no_error(error);
	g_unlink(path);
	fixture_clear(&f);
}

/* ── starting locked ─────────────────────────────────────────────────── */

static void
store_secret(
	MatrixSecretStore *store,
	const gchar       *name,
	const gchar       *value
){
	GAsyncResult *result = NULL;
	g_autoptr(GBytes) bytes = g_bytes_new(value, strlen(value));
	g_autoptr(GError) error = NULL;

	matrix_secret_store_store_async(store, "lattice", name, bytes, NULL, store_result, &result);
	await(&result);
	g_assert_true(matrix_secret_store_store_finish(store, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
}

static gchar *
lookup_secret_text(
	MatrixSecretStore *store,
	const gchar       *name
){
	GAsyncResult *result = NULL;
	g_autoptr(GBytes) bytes = NULL;

	matrix_secret_store_lookup_async(store, "lattice", name, NULL, store_result, &result);
	await(&result);
	bytes = matrix_secret_store_lookup_finish(store, result, NULL);
	g_object_unref(result);
	return bytes != NULL ? g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes)) : NULL;
}

/* A fresh app with the lock on, as at start-up; memory secrets. */
static void
fixture_init_locked(
	Fixture *f
){
	LatticeAccountManager *manager;
	g_autoptr(GError) error = NULL;

	f->config = lattice_config_new();
	g_assert_true(lattice_config_set_boolean(f->config, "security.app_lock", TRUE, &error));
	g_assert_no_error(error);
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = g_build_filename(g_get_user_data_dir(), "app-lock-test", NULL);
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
}

static void
test_start_locked(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *verifier = NULL;
	g_autofree gchar *kept = NULL;
	g_autofree gchar *attempts = NULL;
	MatrixSecretStore *store;
	LatticeAppLock *lock;
	guint i;

#if defined(__APPLE__) || defined(G_OS_WIN32)
	g_test_skip("macOS and Windows always have the passphrase store: its passphrase is the gate at start");
	return;
#endif
	/* nothing stored: closed at start, open once the lookup answers */
	fixture_init_locked(&f);
	lock = lattice_app_get_app_lock(f.app);
	g_assert_true(lattice_app_lock_get_locked(lock));
	while (lattice_app_lock_get_locked(lock))
		g_main_context_iteration(NULL, TRUE);
	fixture_clear(&f);

	/* a PIN stored (as a previous run left it), and a wait in force */
	fixture_init_locked(&f);
	lock = lattice_app_get_app_lock(f.app);
	store = MATRIX_SECRET_STORE(lattice_account_manager_get_secret_store(lattice_app_get_accounts(f.app)));
	verifier = lattice_app_lock_hash_secret("5813", &error);
	g_assert_no_error(error);
	store_secret(store, "lattice.app-lock", verifier);
	attempts = g_strdup_printf("4:%" G_GINT64_FORMAT, g_get_real_time() + 2 * G_USEC_PER_SEC);
	store_secret(store, "lattice.app-lock-attempts", attempts);
	for (i = 0; i < 20; i++)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_cmpint(lattice_app_lock_get_method(lock), ==, LATTICE_APP_LOCK_METHOD_SECRET);
	/* the kept wait holds even for the right PIN */
	g_assert_false(unlock(lock, "5813", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_nonnull(strstr(error->message, "wait"));
	g_clear_error(&error);
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_usleep(2100 * 1000);
	/* a wrong try now adds to the kept count (5 > 3 free: a wait again) */
	g_assert_false(unlock(lock, "0000", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	for (i = 0; i < 20; i++)
		g_main_context_iteration(NULL, FALSE);
	kept = lookup_secret_text(store, "lattice.app-lock-attempts");
	g_assert_nonnull(kept);
	g_assert_true(g_str_has_prefix(kept, "5:"));
	g_assert_false(unlock(lock, "5813", &error));
	g_assert_nonnull(strstr(error->message, "wait"));
	g_clear_error(&error);
	fixture_clear(&f);
}

/* A keyring that cannot be read: every call fails. */
#define TEST_TYPE_BROKEN_STORE (test_broken_store_get_type())
G_DECLARE_FINAL_TYPE(TestBrokenStore, test_broken_store, TEST, BROKEN_STORE, GObject)

struct _TestBrokenStore
{
	GObject parent_instance;
	guint   lookups;
};

static void test_broken_store_iface_init(MatrixSecretStoreInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestBrokenStore, test_broken_store, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(MATRIX_TYPE_SECRET_STORE, test_broken_store_iface_init))

static void
broken_fail(
	gpointer             source,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(source, NULL, callback, user_data);

	g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "the keyring is not running");
}

static void
broken_store_async(
	MatrixSecretStore   *self,
	const gchar         *account,
	const gchar         *name,
	GBytes              *value,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	broken_fail(self, callback, user_data);
}

static gboolean
broken_bool_finish(
	MatrixSecretStore  *self,
	GAsyncResult       *result,
	GError            **error
){
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
broken_lookup_async(
	MatrixSecretStore   *self,
	const gchar         *account,
	const gchar         *name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	TEST_BROKEN_STORE(self)->lookups++;
	broken_fail(self, callback, user_data);
}

static GBytes *
broken_lookup_finish(
	MatrixSecretStore  *self,
	GAsyncResult       *result,
	GError            **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
broken_clear_async(
	MatrixSecretStore   *self,
	const gchar         *account,
	const gchar         *name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	broken_fail(self, callback, user_data);
}

static void
test_broken_store_iface_init(
	MatrixSecretStoreInterface *iface
){
	iface->store_async = broken_store_async;
	iface->store_finish = broken_bool_finish;
	iface->lookup_async = broken_lookup_async;
	iface->lookup_finish = broken_lookup_finish;
	iface->clear_async = broken_clear_async;
	iface->clear_finish = broken_bool_finish;
}

static void
test_broken_store_class_init(
	TestBrokenStoreClass *klass
){
	(void)klass;
}

static void
test_broken_store_init(
	TestBrokenStore *self
){
	(void)self;
}

/*
 * The lock is on but the keyring cannot be read at start-up: no PIN can
 * be checked, so after a few tries the lock opens (and warns) rather
 * than shutting the user out of their own client for good.
 */
static void
test_start_locked_no_keyring(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(TestBrokenStore) broken = g_object_new(TEST_TYPE_BROKEN_STORE, NULL);
	LatticeAppLock *lock;

#if defined(__APPLE__) || defined(G_OS_WIN32)
	g_test_skip("macOS and Windows always have the passphrase store: its passphrase is the gate at start");
	return;
#endif
	f.config = lattice_config_new();
	g_assert_true(lattice_config_set_boolean(f.config, "security.app_lock", TRUE, &error));
	f.app = lattice_app_new(f.config);
	f.dir = g_build_filename(g_get_user_data_dir(), "app-lock-test", NULL);
	lattice_account_manager_set_data_dir(lattice_app_get_accounts(f.app), f.dir);
	g_assert_true(lattice_account_manager_set_secret_store(lattice_app_get_accounts(f.app), G_OBJECT(broken),
	                                                       &error));
	lock = lattice_app_get_app_lock(f.app);
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*keyring could not be read*starts unlocked*");
	while (lattice_app_lock_get_locked(lock))
		g_main_context_iteration(NULL, TRUE);
	g_test_assert_expected_messages();
	g_assert_cmpuint(broken->lookups, >=, 3);
	fixture_clear(&f);
}

/* ── the start-up passphrase unlocks ─────────────────────────────────── */

/* @backend: security.secret_backend, or NULL to leave the default */
static void
check_passphrase(
	const gchar *backend
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(TestPrompt) prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	g_autofree gchar *dir = g_build_filename(g_get_user_data_dir(), "app-lock-passphrase", NULL);
	LatticeAccountManager *manager;
	LatticeAppLock *lock;
	GAsyncResult *result = NULL;
	gboolean opened;
	gint64 deadline;

	if (backend != NULL)
		g_assert_true(lattice_config_set_string(config, "security.secret_backend", backend, &error));
	g_assert_true(lattice_config_set_boolean(config, "security.app_lock", TRUE, &error));
	g_assert_no_error(error);
	app = lattice_app_new(config);
	manager = lattice_app_get_accounts(app);
	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(prompt));
	lock = lattice_app_get_app_lock(app);
	g_assert_cmpint(lattice_app_lock_get_method(lock), ==, LATTICE_APP_LOCK_METHOD_NONE);
	lattice_account_manager_unlock_async(manager, NULL, store_result, &result);
	await(&result);
	opened = lattice_account_manager_unlock_finish(manager, result, &error);
	g_assert_no_error(error); /* first: it says why */
	g_assert_true(opened);
	g_clear_object(&result);

	/* the verifier is derived in the background */
	deadline = g_get_monotonic_time() + lattice_test_patience(30);
	while (lattice_app_lock_get_method(lock) != LATTICE_APP_LOCK_METHOD_PASSPHRASE &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpint(lattice_app_lock_get_method(lock), ==, LATTICE_APP_LOCK_METHOD_PASSPHRASE);
	g_assert_true(lattice_app_lock_lock(lock, &error));
	g_assert_false(unlock(lock, "not it", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_true(unlock(lock, "start-up passphrase", &error));
	g_assert_no_error(error);
	g_assert_false(lattice_app_lock_get_locked(lock));
}

static void
test_passphrase(void)
{
	check_passphrase("passphrase");
}

/* One start of lattice with the passphrase store in @dir and nobody signed
 * in: whether @answer opens it. */
static gboolean
opens_with(
	const gchar *dir,
	const gchar *answer,
	gboolean     add_secret
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(TestPrompt) prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	g_autoptr(LatticeAccountManager) manager = NULL;
	GAsyncResult *result = NULL;
	gboolean opened;

	g_assert_true(lattice_config_set_string(config, "security.secret_backend", "passphrase", &error));
	manager = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(prompt));
	prompt_answer = answer;
	lattice_account_manager_unlock_async(manager, NULL, store_result, &result);
	await(&result);
	opened = lattice_account_manager_unlock_finish(manager, result, &error);
	if (!opened)
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_object(&result);
	prompt_answer = "start-up passphrase";
	if (opened && add_secret)
	{
		MatrixSecretStore *store = MATRIX_SECRET_STORE(lattice_account_manager_get_secret_store(manager));
		g_autoptr(GBytes) value = g_bytes_new_static("kept", 4);

		matrix_secret_store_store_async(store, "@gone:mock.test", "lattice.store-key", value, NULL, store_result,
		                                &result);
		await(&result);
		g_assert_true(matrix_secret_store_store_finish(store, result, &error));
		g_clear_object(&result);
	}
	return opened;
}

/* A mistyped passphrase is noticed with no account listed, too. */
static void
test_passphrase_checked(void)
{
	g_autofree gchar *dir = g_build_filename(g_get_user_data_dir(), "passphrase-checked", NULL);
	g_autofree gchar *secrets = g_build_filename(dir, "secrets", NULL);
	g_autoptr(MatrixSecretStorePassphrase) names = NULL;
	g_autofree gchar *check = NULL;
	gint64 deadline = g_get_monotonic_time() + lattice_test_patience(30);

	/* a new store: chosen, so typed twice */
	g_assert_true(opens_with(dir, "the right one", TRUE));
	g_assert_true(prompt_twice);
	names = matrix_secret_store_passphrase_new(secrets, "-", NULL);
	check = matrix_secret_store_passphrase_get_path(names, "lattice", "lattice.passphrase-check");
	/* made in the background */
	while (!g_file_test(check, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(g_file_test(check, G_FILE_TEST_EXISTS));

	g_assert_false(opens_with(dir, "the rihgt one", FALSE));
	g_assert_false(prompt_twice);
	g_assert_true(opens_with(dir, "the right one", FALSE));

	/* a store from before the check, with nobody listed: asked for twice,
	 * and what was typed is not made the check */
	g_assert_cmpint(g_unlink(check), ==, 0);
	g_assert_true(opens_with(dir, "the right one", FALSE));
	g_assert_true(prompt_twice);
	while (g_main_context_iteration(NULL, FALSE));
	g_assert_false(g_file_test(check, G_FILE_TEST_EXISTS));
}

/* ── a key of the system ─────────────────────────────────────────────── */

/* "Seals" by flipping bits; fails as told. */
#define TEST_TYPE_KEY (test_key_get_type())
G_DECLARE_FINAL_TYPE(TestKey, test_key, TEST, KEY, GObject)

struct _TestKey
{
	GObject  parent_instance;
	GError  *seal_error;  /* what the next calls fail with, or NULL */
	GError  *open_error;
	gboolean outdated;
	guint    sealed;
	guint    opened;
	guint    asked;       /* of those opened: with the user asked for */
	gboolean ask;
};

static void test_key_iface_init(LatticeSystemKeyInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestKey, test_key, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SYSTEM_KEY, test_key_iface_init))

static void
test_key_finalize(
	GObject *object
){
	g_clear_error(&TEST_KEY(object)->seal_error);
	g_clear_error(&TEST_KEY(object)->open_error);
	G_OBJECT_CLASS(test_key_parent_class)->finalize(object);
}

static void
test_key_class_init(
	TestKeyClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = test_key_finalize;
}

static void
test_key_init(
	TestKey *self
){
}

static gchar *
flipped(
	const gchar *data,
	gsize        size
){
	gchar *copy = g_strndup(data, size);
	gsize i;

	for (i = 0; i < size; i++)
		copy[i] = (gchar)(data[i] ^ 0x80);
	return copy;
}

static void
test_key_seal_async(
	LatticeSystemKey    *key,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(key, cancellable, callback, user_data);

	TEST_KEY(key)->sealed++;
	if (TEST_KEY(key)->seal_error != NULL)
		g_task_return_error(task, g_error_copy(TEST_KEY(key)->seal_error));
	else
		g_task_return_pointer(task, g_bytes_new_take(flipped(secret, strlen(secret)), strlen(secret)),
		                      (GDestroyNotify)g_bytes_unref);
}

static GBytes *
test_key_seal_finish(
	LatticeSystemKey  *key,
	GAsyncResult      *result,
	GError           **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_key_open_async(
	LatticeSystemKey    *key,
	GBytes              *sealed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(key, cancellable, callback, user_data);

	TEST_KEY(key)->opened++;
	TEST_KEY(key)->asked += TEST_KEY(key)->ask ? 1 : 0;
	if (TEST_KEY(key)->open_error != NULL)
		g_task_return_error(task, g_error_copy(TEST_KEY(key)->open_error));
	else
		g_task_return_pointer(task, flipped(g_bytes_get_data(sealed, NULL), g_bytes_get_size(sealed)), g_free);
}

static void
test_key_set_ask_user(
	LatticeSystemKey *key,
	gboolean          ask
){
	TEST_KEY(key)->ask = ask;
}

static gchar *
test_key_open_finish(
	LatticeSystemKey  *key,
	GAsyncResult      *result,
	gboolean          *outdated,
	GError           **error
){
	*outdated = TEST_KEY(key)->outdated;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_key_iface_init(
	LatticeSystemKeyInterface *iface
){
	iface->seal_async = test_key_seal_async;
	iface->seal_finish = test_key_seal_finish;
	iface->open_async = test_key_open_async;
	iface->open_finish = test_key_open_finish;
	iface->set_ask_user = test_key_set_ask_user;
}

/* Whatever was started in the background is done, and on disk. */
static void
settle(void)
{
	while (g_main_context_iteration(NULL, FALSE));
	lattice_io_flush();
	while (g_main_context_iteration(NULL, FALSE));
}

/* whether the next start has the app lock on */
static gboolean start_locked = FALSE;

/* One start of lattice with @key and the store in @dir. */
static LatticeApp *
start_with_key(
	const gchar  *dir,
	TestKey      *key,
	GError      **error
){
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(TestPrompt) prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	LatticeApp *app;
	LatticeAccountManager *manager;
	GAsyncResult *result = NULL;

	g_assert_true(lattice_config_set_string(config, "security.secret_backend", "passphrase", NULL));
	g_assert_true(lattice_config_set_boolean(config, "security.app_lock", start_locked, NULL));
	app = lattice_app_new(config);
	manager = lattice_app_get_accounts(app);
	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(prompt));
	lattice_account_manager_set_system_key(manager, LATTICE_SYSTEM_KEY(key));
	prompt_asked = 0;
	key->sealed = 0;
	key->opened = 0;
	key->asked = 0;
	lattice_account_manager_unlock_async(manager, NULL, store_result, &result);
	await(&result);
	(void)lattice_account_manager_unlock_finish(manager, result, error);
	g_object_unref(result);
	return app;
}

/* Runs the main loop until @path is there (written in the background). */
static void
await_file(
	const gchar *path
){
	gint64 deadline = g_get_monotonic_time() + lattice_test_patience(30);

	while (!g_file_test(path, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
}

/* the secret every passphrase is tried on: until it is there, a store is new */
static void
await_store(
	const gchar *dir
){
	g_autofree gchar *secrets = g_build_filename(dir, "secrets", NULL);
	g_autoptr(MatrixSecretStorePassphrase) names = matrix_secret_store_passphrase_new(secrets, "-", NULL);
	g_autofree gchar *check = matrix_secret_store_passphrase_get_path(names, "lattice", "lattice.passphrase-check");

	await_file(check);
}

/* A new store: nobody is asked for a passphrase, then or later; a closed
 * prompt and a lost key are told apart, and starting over makes a new one. */
static void
test_system_key_new(void)
{
	g_autofree gchar *dir = g_build_filename(g_get_user_data_dir(), "system-key-new", NULL);
	g_autofree gchar *path = g_build_filename(dir, "secrets", "system-key", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(TestKey) key = g_object_new(TEST_TYPE_KEY, NULL);
	g_autoptr(GError) error = NULL;
	LatticeAccountManager *manager;
	LatticeAppLock *lock;
	LatticeApp *app;
	GAsyncResult *result = NULL;
	gint64 deadline;
	GStatBuf info;

	app = start_with_key(dir, key, &error);
	manager = lattice_app_get_accounts(app);
	g_assert_no_error(error);
	g_assert_cmpuint(prompt_asked, ==, 0);
	g_assert_cmpuint(key->sealed, ==, 1);
	g_assert_true(lattice_account_manager_get_system_key_opens(manager));
	g_assert_false(lattice_account_manager_get_passphrase_known(manager));
	g_assert_cmpint(g_stat(path, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_true(g_str_has_prefix(text, "lattice system key 1\nonly\n"));
	await_store(dir);

	/* the app lock takes the same key, and only that */
	lock = lattice_app_get_app_lock(app);
	deadline = g_get_monotonic_time() + lattice_test_patience(30);
	while (lattice_app_lock_get_method(lock) != LATTICE_APP_LOCK_METHOD_PASSPHRASE &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(lattice_app_lock_lock(lock, &error));
	g_set_error_literal(&key->open_error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "no");
	lattice_app_lock_unlock_with_system_key_async(lock, NULL, store_result, &result);
	await(&result);
	g_assert_false(lattice_app_lock_unlock_finish(lock, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_clear_error(&error);
	g_clear_error(&key->open_error);
	g_clear_object(&result);
	lattice_app_lock_unlock_with_system_key_async(lock, NULL, store_result, &result);
	await(&result);
	g_assert_true(lattice_app_lock_unlock_finish(lock, result, &error));
	g_assert_no_error(error);
	g_assert_false(lattice_app_lock_get_locked(lock));
	g_clear_object(&result);
	/* both times the system was told to ask for the user */
	g_assert_cmpuint(key->opened, ==, 2);
	g_assert_cmpuint(key->asked, ==, 2);

	/* not while it is open */
	lattice_account_manager_start_over_async(manager, NULL, store_result, &result);
	await(&result);
	g_assert_false(lattice_account_manager_start_over_finish(manager, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	g_clear_object(&result);
	g_object_unref(app);

	/* the next start */
	app = start_with_key(dir, key, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(prompt_asked, ==, 0);
	g_assert_cmpuint(key->opened, ==, 1);
	g_assert_cmpuint(key->sealed, ==, 0);
	g_assert_cmpuint(key->asked, ==, 0);
	g_object_unref(app);

	/* and one with the app lock on: not without the user */
	start_locked = TRUE;
	app = start_with_key(dir, key, &error);
	start_locked = FALSE;
	g_assert_no_error(error);
	g_assert_cmpuint(key->opened, ==, 1);
	g_assert_cmpuint(key->asked, ==, 1);
	g_object_unref(app);

	/* the phone has a screen lock now: sealed again, still nobody's */
	key->outdated = TRUE;
	app = start_with_key(dir, key, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(key->sealed, ==, 1);
	settle();
	g_assert_false(lattice_account_manager_get_passphrase_known(lattice_app_get_accounts(app)));
	g_object_unref(app);
	key->outdated = FALSE;

	/* closed: nothing to type, so it fails and may be tried again */
	g_set_error_literal(&key->open_error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "no");
	app = start_with_key(dir, key, &error);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_cmpuint(prompt_asked, ==, 0);
	g_clear_error(&error);
	g_clear_error(&key->open_error);
	g_object_unref(app);

	/* lost: the old store goes out of the way, a new one takes its place */
	g_set_error_literal(&key->open_error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "gone");
	app = start_with_key(dir, key, &error);
	manager = lattice_app_get_accounts(app);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_assert_cmpuint(prompt_asked, ==, 0);
	g_clear_error(&error);
	lattice_account_manager_start_over_async(manager, NULL, store_result, &result);
	await(&result);
	g_assert_true(lattice_account_manager_start_over_finish(manager, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	lattice_account_manager_unlock_async(manager, NULL, store_result, &result);
	await(&result);
	g_assert_true(lattice_account_manager_unlock_finish(manager, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
	await_store(dir);
	g_object_unref(app);
}

/* The system's key declined for a new store: the user chooses a passphrase. */
static void
test_system_key_declined(void)
{
	g_autofree gchar *dir = g_build_filename(g_get_user_data_dir(), "system-key-declined", NULL);
	g_autofree gchar *path = g_build_filename(dir, "secrets", "system-key", NULL);
	g_autoptr(TestKey) key = g_object_new(TEST_TYPE_KEY, NULL);
	g_autoptr(GError) error = NULL;
	LatticeApp *app;

	g_set_error_literal(&key->seal_error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "no");
	app = start_with_key(dir, key, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(prompt_asked, ==, 1);
	g_assert_true(prompt_twice);
	g_assert_true(lattice_account_manager_get_passphrase_known(lattice_app_get_accounts(app)));
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	await_store(dir);
	g_object_unref(app);
	g_assert_true(opens_with(dir, "start-up passphrase", FALSE));
}

/* A passphrase typed until now is typed once more, then the system's key
 * has it; it works beside the key, and is asked for without it. */
static void
test_system_key_taken_over(void)
{
	g_autofree gchar *dir = g_build_filename(g_get_user_data_dir(), "system-key-taken-over", NULL);
	g_autofree gchar *path = g_build_filename(dir, "secrets", "system-key", NULL);
	g_autoptr(TestKey) key = g_object_new(TEST_TYPE_KEY, NULL);
	g_autoptr(GError) error = NULL;
	LatticeApp *app;

	g_assert_true(opens_with(dir, "start-up passphrase", TRUE));
	await_store(dir);

	/* a wrong one is not sealed */
	prompt_answer = "start-up passphrsae";
	app = start_with_key(dir, key, &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_cmpuint(key->sealed, ==, 0);
	g_clear_error(&error);
	g_object_unref(app);
	prompt_answer = "start-up passphrase";

	app = start_with_key(dir, key, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(prompt_asked, ==, 1);
	g_assert_false(prompt_twice);
	await_file(path);
	while (!lattice_account_manager_get_system_key_opens(lattice_app_get_accounts(app)))
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(lattice_account_manager_get_passphrase_known(lattice_app_get_accounts(app)));
	g_object_unref(app);

	app = start_with_key(dir, key, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(prompt_asked, ==, 0);
	g_assert_cmpuint(key->opened, ==, 1);
	g_object_unref(app);

	/* closed: typed instead, and not sealed again */
	g_set_error_literal(&key->open_error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "no");
	app = start_with_key(dir, key, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(prompt_asked, ==, 1);
	g_assert_cmpuint(key->sealed, ==, 0);
	g_object_unref(app);
	g_clear_error(&key->open_error);

	/* lost: typed, and sealed with the new key */
	g_set_error_literal(&key->open_error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "gone");
	app = start_with_key(dir, key, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(prompt_asked, ==, 1);
	g_assert_cmpuint(key->sealed, ==, 1);
	settle();
	g_object_unref(app);
	g_clear_error(&key->open_error);

	/* a file that is none of ours is no key: typed */
	g_assert_true(g_file_set_contents(path, "lattice system key 1\nonly\n", -1, NULL));
	app = start_with_key(dir, key, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(key->opened, ==, 0);
	g_assert_cmpuint(prompt_asked, ==, 1);
	g_object_unref(app);
	/* the passphrase alone still opens it */
	g_assert_true(opens_with(dir, "start-up passphrase", FALSE));
}

/* macOS has no Secret Service: the default `libsecret` is the passphrase */
static void
test_passphrase_default_macos(void)
{
#if defined(__APPLE__) || defined(G_OS_WIN32)
	check_passphrase(NULL);
#else
	g_test_skip("macOS and Windows only: elsewhere the default is the desktop keyring");
#endif
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/app-lock/verifier", test_verifier);
	g_test_add_func("/app-lock/idle", test_idle);
	g_test_add_func("/app-lock/unlock", test_unlock);
	g_test_add_func("/app-lock/option-from-outside", test_option_from_outside);
	g_test_add_func("/app-lock/passphrase", test_passphrase);
	g_test_add_func("/app-lock/passphrase-checked", test_passphrase_checked);
	g_test_add_func("/app-lock/system-key/new", test_system_key_new);
	g_test_add_func("/app-lock/system-key/declined", test_system_key_declined);
	g_test_add_func("/app-lock/system-key/taken-over", test_system_key_taken_over);
	g_test_add_func("/app-lock/passphrase-default-macos", test_passphrase_default_macos);
	g_test_add_func("/app-lock/start-locked", test_start_locked);
	g_test_add_func("/app-lock/start-locked-no-keyring", test_start_locked_no_keyring);
	return g_test_run();
}
