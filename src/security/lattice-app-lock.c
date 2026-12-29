/* lattice-app-lock.c - lock the client after it has been idle
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * security.app_lock and security.app_lock_timeout.  The library keeps
 * the idle clock (frontends call lattice_app_lock_report_activity() on
 * input) and decides when the lock engages; while it is locked the
 * frontends hide every room, message and draft, and the bridge strips
 * sender, room and text from notifications.
 *
 * Unlocking needs a secret the library can check without keeping it:
 *
 *   - with security.secret_backend: passphrase, the start-up
 *     passphrase.  The account manager keeps a salted PBKDF2 verifier of
 *     it in memory only (computed once the passphrase opened the store);
 *   - otherwise a separate app-lock PIN or passphrase, kept in the
 *     secret store (keyring) as a salted PBKDF2 verifier, never the PIN.
 *
 * Without either the lock never engages (a lock nobody can open would
 * only lock the user out); frontends offer to set a PIN.
 *
 * Verifiers are "pbkdf2-sha512$<iterations>$<salt b64>$<hash b64>":
 * PBKDF2-HMAC-SHA512 through OpenSSL (Argon2id is not available),
 * LATTICE_APP_LOCK_ITERATIONS rounds, 16 random bytes of salt, a 64-byte
 * hash, compared in constant time (CRYPTO_memcmp).  The derivation runs
 * in a worker thread; copies of the secret are wiped as soon as they are
 * hashed.  Wrong attempts are slowed down (a growing wait after the
 * third), and nothing about an attempt is ever logged.
 */

#include "lattice.h"
#include "security/lattice-security-private.h"
#include "account/lattice-account-private.h"

#include <string.h>
#include <time.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#define VERIFIER_SCHEME     "pbkdf2-sha512"
#define VERIFIER_SALT_LEN   (16)
#define VERIFIER_HASH_LEN   (64)
#define SECRET_ACCOUNT      "lattice"
#define SECRET_NAME         "lattice.app-lock"
/* the wrong-try count and its wait, kept beside the verifier so a restart
 * does not reset them: "failures:retry_after" (wall clock, microseconds) */
#define ATTEMPTS_NAME       "lattice.app-lock-attempts"
/* lookups of a lock closed at start-up before an unreadable keyring opens it */
#define START_RETRIES       (3)
#define FREE_ATTEMPTS       (3)
#define MAX_BACKOFF_S       (300)
/* the idle check runs at least this often (seconds) */
#define CHECK_INTERVAL_S    (30)

struct _LatticeAppLock
{
	GObject                parent_instance;

	LatticeConfig         *config;    /* ref */
	LatticeAccountManager *accounts;  /* weak: the app owns both */
	gulong                 config_id;
	gboolean               locked;
	gint64                 last_activity;   /* monotonic, microseconds */
	gint64                 last_suspended;  /* suspended_us() at last_activity */
	gint64                 test_suspended;  /* added by the tests */
	guint                  timer_id;
	/* the stored app-lock secret: unknown until looked up */
	gboolean               secret_known;
	gboolean               has_secret;
	gboolean               looking_up;
	/* the lock was closed at start-up until the lookup says whether a
	 * secret is stored (none: nothing to open it with, so it opens) */
	gboolean               start_pending;
	guint                  start_id;        /* the first lookup, once the app is set up */
	guint                  start_retries;   /* failed lookups of a lock closed at start-up */
	/* unlock attempts */
	gboolean               unlocking;
	guint                  failures;
	gint64                 retry_after;     /* monotonic, microseconds */
	gboolean               attempts_known;  /* the stored count has been read */
	gboolean               attempts_reading;
};

G_DEFINE_FINAL_TYPE(LatticeAppLock, lattice_app_lock, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ENABLED,
	PROP_LOCKED,
	PROP_METHOD,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static const GEnumValue method_values[] = {
	{ LATTICE_APP_LOCK_METHOD_NONE, "LATTICE_APP_LOCK_METHOD_NONE", "none" },
	{ LATTICE_APP_LOCK_METHOD_PASSPHRASE, "LATTICE_APP_LOCK_METHOD_PASSPHRASE", "passphrase" },
	{ LATTICE_APP_LOCK_METHOD_SECRET, "LATTICE_APP_LOCK_METHOD_SECRET", "secret" },
	{ 0, NULL, NULL }
};

/**
 * lattice_app_lock_method_get_type:
 *
 * Returns: the #GType of #LatticeAppLockMethod
 */
GType
lattice_app_lock_method_get_type(void)
{
	static gsize type_id = 0;

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeAppLockMethod"),
		                                                  method_values));
	return type_id;
}

static void schedule_check(LatticeAppLock *self);
static void lookup_secret(LatticeAppLock *self);
static void read_attempts(LatticeAppLock *self);
static void apply_attempts(LatticeAppLock *self, GBytes *value);
static void set_locked(LatticeAppLock *self, gboolean locked);
static gboolean on_start_lookup(gpointer user_data);

/* ── verifiers ───────────────────────────────────────────────────────── */

/* Wipes and frees a secret copy (NULL-safe). */
static void
wipe_string(
	gchar *secret
){
	if (secret == NULL)
		return;
	OPENSSL_cleanse(secret, strlen(secret));
	g_free(secret);
}

/* Whether @secret is acceptable as an app-lock PIN or passphrase. */
static gboolean
secret_valid(
	const gchar  *secret,
	GError      **error
){
	gsize len;

	len = (secret != NULL) ? strlen(secret) : 0;
	if (secret == NULL || len > LATTICE_APP_LOCK_MAX_SECRET || !g_utf8_validate(secret, (gssize)len, NULL) ||
	    g_utf8_strlen(secret, (gssize)len) < LATTICE_APP_LOCK_MIN_SECRET)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "an app-lock PIN or passphrase has %d to %d characters", LATTICE_APP_LOCK_MIN_SECRET,
		            LATTICE_APP_LOCK_MAX_SECRET);
		return FALSE;
	}
	return TRUE;
}

/* PBKDF2-HMAC-SHA512 of @secret into @out (VERIFIER_HASH_LEN bytes). */
static gboolean
derive(
	const gchar  *secret,
	const guchar *salt,
	gsize         salt_len,
	guint         iterations,
	guchar       *out
){
	return PKCS5_PBKDF2_HMAC(secret, (int)strlen(secret), salt, (int)salt_len, (int)iterations, EVP_sha512(),
	                         VERIFIER_HASH_LEN, out) == 1;
}

/**
 * lattice_app_lock_hash_secret:
 * @secret: a PIN or passphrase
 * @error: return location for a #GError
 *
 * A verifier for @secret: PBKDF2-HMAC-SHA512 (OpenSSL) with
 * %LATTICE_APP_LOCK_ITERATIONS rounds and a fresh random salt, encoded
 * as `pbkdf2-sha512$iterations$salt$hash` (base64).  Slow on purpose
 * (call it from a worker thread in an interactive program).  A secret
 * shorter than %LATTICE_APP_LOCK_MIN_SECRET characters, longer than
 * %LATTICE_APP_LOCK_MAX_SECRET bytes or not UTF-8 is refused with
 * %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the verifier
 */
gchar *
lattice_app_lock_hash_secret(
	const gchar  *secret,
	GError      **error
){
	guchar salt[VERIFIER_SALT_LEN];
	guchar hash[VERIFIER_HASH_LEN];
	g_autofree gchar *salt64 = NULL;
	g_autofree gchar *hash64 = NULL;
	gchar *encoded;

	if (!secret_valid(secret, error))
		return NULL;
	if (RAND_bytes(salt, sizeof salt) != 1 || !derive(secret, salt, sizeof salt, LATTICE_APP_LOCK_ITERATIONS, hash))
	{
		OPENSSL_cleanse(hash, sizeof hash);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "could not derive the app-lock verifier");
		return NULL;
	}
	salt64 = g_base64_encode(salt, sizeof salt);
	hash64 = g_base64_encode(hash, sizeof hash);
	OPENSSL_cleanse(hash, sizeof hash);
	encoded = g_strdup_printf(VERIFIER_SCHEME "$%u$%s$%s", (guint)LATTICE_APP_LOCK_ITERATIONS, salt64, hash64);
	return encoded;
}

/**
 * lattice_app_lock_verify_secret:
 * @encoded: a verifier from lattice_app_lock_hash_secret()
 * @secret: what the user typed
 *
 * Whether @secret matches @encoded, compared in constant time.  A
 * malformed verifier (another scheme, fewer than
 * %LATTICE_APP_LOCK_ITERATIONS or more than
 * %LATTICE_APP_LOCK_MAX_ITERATIONS rounds, a salt or hash of the wrong
 * size) never matches.  Slow on purpose, like the hashing.
 *
 * Returns: %TRUE when the secret is right
 */
gboolean
lattice_app_lock_verify_secret(
	const gchar *encoded,
	const gchar *secret
){
	g_auto(GStrv) parts = NULL;
	g_autofree guchar *salt = NULL;
	g_autofree guchar *expected = NULL;
	guchar hash[VERIFIER_HASH_LEN];
	gsize salt_len;
	gsize hash_len;
	guint64 iterations;
	gchar *end;
	gboolean ok;

	if (encoded == NULL || secret == NULL || strlen(secret) > LATTICE_APP_LOCK_MAX_SECRET)
		return FALSE;
	parts = g_strsplit(encoded, "$", -1);
	if (g_strv_length(parts) != 4 || g_strcmp0(parts[0], VERIFIER_SCHEME) != 0)
		return FALSE;
	if (!g_ascii_isdigit(parts[1][0]))
		return FALSE;
	iterations = g_ascii_strtoull(parts[1], &end, 10);
	if (*end != '\0' || iterations < LATTICE_APP_LOCK_ITERATIONS || iterations > LATTICE_APP_LOCK_MAX_ITERATIONS)
		return FALSE;
	salt = g_base64_decode(parts[2], &salt_len);
	expected = g_base64_decode(parts[3], &hash_len);
	if (salt_len != VERIFIER_SALT_LEN || hash_len != VERIFIER_HASH_LEN)
		return FALSE;
	if (!derive(secret, salt, salt_len, (guint)iterations, hash))
		return FALSE;
	ok = CRYPTO_memcmp(hash, expected, VERIFIER_HASH_LEN) == 0;
	OPENSSL_cleanse(hash, sizeof hash);
	return ok;
}

/* ── state ───────────────────────────────────────────────────────────── */

static gboolean
config_enabled(
	LatticeAppLock *self
){
	return self->config != NULL && lattice_config_get_boolean(self->config, "security.app_lock");
}

static gboolean
uses_passphrase(
	LatticeAppLock *self
){
	return lattice_secret_backend_is_passphrase_internal(self->config);
}

/*
 * lattice_suspended_us_internal:
 *
 * How long the machine has been suspended since it started: the time
 * that counts for the idle clock but that g_get_monotonic_time() leaves
 * out.  Read as the difference of two clocks, so a few microseconds off;
 * 0 where the system has no such pair.
 */
gint64
lattice_suspended_us_internal(void)
{
	gint64 us = 0;
#if defined(__APPLE__)
	/* there the monotonic clock runs on and the uptime clock stops */
	us = (gint64)((clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1000);
#elif defined(CLOCK_BOOTTIME)
	struct timespec with;
	struct timespec without;

	if (clock_gettime(CLOCK_MONOTONIC, &without) == 0 && clock_gettime(CLOCK_BOOTTIME, &with) == 0)
		us = ((gint64)with.tv_sec - (gint64)without.tv_sec) * G_USEC_PER_SEC +
		     ((gint64)with.tv_nsec - (gint64)without.tv_nsec) / 1000;
#endif
	return us;
}

static gint64
suspended_us(
	LatticeAppLock *self
){
	return lattice_suspended_us_internal() + self->test_suspended;
}

/* The idle clock starts again now. */
static void
restart_idle(
	LatticeAppLock *self
){
	self->last_activity = g_get_monotonic_time();
	self->last_suspended = suspended_us(self);
}

/* Microseconds without activity at the monotonic time @now_us, suspended
 * ones included. */
static gint64
idle_us(
	LatticeAppLock *self,
	gint64          now_us
){
	return now_us - self->last_activity + MAX(suspended_us(self) - self->last_suspended, 0);
}

/* The tests' suspend: the machine slept for @us (it can only add time). */
void
lattice_app_lock_add_suspended_internal(
	LatticeAppLock *self,
	gint64          us
){
	self->test_suspended += MAX(us, 0);
}

static void
set_locked(
	LatticeAppLock *self,
	gboolean        locked
){
	if (self->locked == locked)
		return;
	self->locked = locked;
	if (self->accounts != NULL)
		lattice_account_manager_set_content_locked_internal(self->accounts, locked);
	if (!locked)
		restart_idle(self);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LOCKED]);
	schedule_check(self);
}

static gboolean
on_check(
	gpointer user_data
){
	LatticeAppLock *self;

	self = LATTICE_APP_LOCK(user_data);
	self->timer_id = 0;
	(void)lattice_app_lock_check_idle(self, g_get_monotonic_time());
	schedule_check(self);
	return G_SOURCE_REMOVE;
}

/*
 * schedule_check:
 *
 * (Re)arms the idle timer while the lock is enabled and open: due when
 * the idle time runs out, and at least every CHECK_INTERVAL_S (activity
 * only moves the deadline later; the secret store may open meanwhile).
 */
static void
schedule_check(
	LatticeAppLock *self
){
	gint64 remaining;
	guint seconds;

	if (self->timer_id != 0)
	{
		g_source_remove(self->timer_id);
		self->timer_id = 0;
	}
	if (!config_enabled(self) || self->locked)
		return;
	remaining = (gint64)lattice_app_lock_get_timeout(self) * 60 * G_USEC_PER_SEC -
	            idle_us(self, g_get_monotonic_time());
	seconds = (remaining <= 0) ? 1 : (guint)MIN(remaining / G_USEC_PER_SEC + 1, CHECK_INTERVAL_S);
	self->timer_id = g_timeout_add_seconds(seconds, on_check, self);
}

static void
on_config_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeAppLock *self;

	self = LATTICE_APP_LOCK(user_data);
	if (g_strcmp0(key, "security.app_lock") == 0)
	{
		/*
		 * Turning the option off stops the lock from engaging again; it
		 * does not open one that is closed.  The option is an ordinary
		 * preference, written without a confirmation, so opening here
		 * would let whoever sits at a locked window open it without the
		 * PIN: the lock stays closed until lattice_app_lock_unlock_async()
		 * is given the secret.
		 */
		restart_idle(self);
		if (config_enabled(self) && !self->secret_known)
			lookup_secret(self);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ENABLED]);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_METHOD]);
	}
	else if (g_strcmp0(key, "security.secret_backend") == 0)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_METHOD]);
	schedule_check(self);
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_app_lock_dispose(
	GObject *object
){
	LatticeAppLock *self;

	self = LATTICE_APP_LOCK(object);
	if (self->timer_id != 0)
	{
		g_source_remove(self->timer_id);
		self->timer_id = 0;
	}
	if (self->start_id != 0)
	{
		g_source_remove(self->start_id);
		self->start_id = 0;
	}
	if (self->config != NULL && self->config_id != 0)
		g_signal_handler_disconnect(self->config, self->config_id);
	self->config_id = 0;
	g_clear_object(&self->config);
	self->accounts = NULL;
	G_OBJECT_CLASS(lattice_app_lock_parent_class)->dispose(object);
}

static void
lattice_app_lock_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeAppLock *self;

	self = LATTICE_APP_LOCK(object);
	switch (prop_id)
	{
	case PROP_ENABLED:
		g_value_set_boolean(value, lattice_app_lock_get_enabled(self));
		break;
	case PROP_LOCKED:
		g_value_set_boolean(value, self->locked);
		break;
	case PROP_METHOD:
		g_value_set_enum(value, lattice_app_lock_get_method(self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_app_lock_class_init(
	LatticeAppLockClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_app_lock_dispose;
	object_class->get_property = lattice_app_lock_get_property;

	/**
	 * LatticeAppLock:enabled:
	 *
	 * security.app_lock is on.
	 */
	props[PROP_ENABLED] = g_param_spec_boolean("enabled", NULL, NULL, FALSE,
	                                           G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	/**
	 * LatticeAppLock:locked:
	 *
	 * The client is locked: frontends hide all content until
	 * lattice_app_lock_unlock_async() succeeds.
	 */
	props[PROP_LOCKED] = g_param_spec_boolean("locked", NULL, NULL, FALSE,
	                                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	/**
	 * LatticeAppLock:method:
	 *
	 * What unlocks it (#LatticeAppLockMethod).
	 */
	props[PROP_METHOD] = g_param_spec_enum("method", NULL, NULL, LATTICE_TYPE_APP_LOCK_METHOD,
	                                       LATTICE_APP_LOCK_METHOD_NONE,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_app_lock_init(
	LatticeAppLock *self
){
	restart_idle(self);
}

/* The first lookups of a lock closed at start-up. */
static gboolean
on_start_lookup(
	gpointer user_data
){
	LatticeAppLock *self = LATTICE_APP_LOCK(user_data);

	self->start_id = 0;
	lookup_secret(self);
	read_attempts(self);
	return G_SOURCE_REMOVE;
}

/*
 * on_passphrase_gate:
 *
 * With the passphrase backend the start-up passphrase is the gate, and in
 * a client of the lattice daemon the daemon may have been given it long
 * ago.  So such a client starts locked, and opens with the passphrase:
 * the one its user gives the daemon, or here.
 */
static void
on_passphrase_gate(
	LatticeAccountManager *accounts,
	const gchar           *what,
	gpointer               user_data
){
	LatticeAppLock *self = LATTICE_APP_LOCK(user_data);

	(void)accounts;
	if (!uses_passphrase(self))
		return;
	if (strcmp(what, "close") == 0 && config_enabled(self))
		set_locked(self, TRUE);
	else if (strcmp(what, "open") == 0)
		set_locked(self, FALSE);
	else if (strcmp(what, "known") == 0)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_METHOD]);
}

/*
 * lattice_app_lock_new_internal:
 *
 * The app's lock over its config and account manager (whose secret
 * store holds the app-lock verifier and which keeps the start-up
 * passphrase's verifier).
 */
LatticeAppLock *
lattice_app_lock_new_internal(
	LatticeConfig         *config,
	LatticeAccountManager *accounts
){
	LatticeAppLock *self;

	self = g_object_new(LATTICE_TYPE_APP_LOCK, NULL);
	self->config = (config != NULL) ? g_object_ref(config) : NULL;
	self->accounts = accounts;
	if (self->config != NULL)
		self->config_id = g_signal_connect(self->config, "changed", G_CALLBACK(on_config_changed), self);
	/*
	 * With a stored PIN the app starts locked: otherwise closing and
	 * starting lattice again would open a locked window without the PIN.
	 * The passphrase backend needs no help (the start-up passphrase is
	 * the gate).  The lookup decides: no stored secret opens it again.
	 */
	if (config_enabled(self) && !uses_passphrase(self))
	{
		self->start_pending = TRUE;
		self->locked = TRUE;
		if (self->accounts != NULL)
			lattice_account_manager_set_content_locked_internal(self->accounts, TRUE);
		/* on the first idle: the frontend (or a test) chooses its
		 * secret store right after making the app */
		self->start_id = g_idle_add(on_start_lookup, self);
	}
	if (self->accounts != NULL)
		g_signal_connect_object(self->accounts, "passphrase-gate", G_CALLBACK(on_passphrase_gate), self, 0);
	schedule_check(self);
	return self;
}

/* ── the stored app-lock secret ──────────────────────────────────────── */

static void
on_secret_looked_up(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAppLock *self;
	g_autoptr(GBytes) value = NULL;
	g_autoptr(GError) error = NULL;
	gboolean had;

	self = LATTICE_APP_LOCK(user_data);
	value = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	self->looking_up = FALSE;
	had = self->has_secret;
	if (error == NULL)
	{
		self->secret_known = TRUE;
		self->has_secret = (value != NULL && g_bytes_get_size(value) > 0);
	}
	if (had != self->has_secret)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_METHOD]);
	/* closed at start-up, and there is no secret to open it with: open */
	if (self->start_pending && self->secret_known)
	{
		self->start_pending = FALSE;
		if (!self->has_secret && !uses_passphrase(self))
			set_locked(self, FALSE);
	}
	/*
	 * The keyring could not be read (it may still be starting): try again
	 * a few times.  If it stays unreadable no PIN can be checked at all,
	 * and a lock nobody can open would only lock the user out of their
	 * own client: it opens, and says why.
	 */
	else if (self->start_pending && error != NULL)
	{
		if (++self->start_retries < START_RETRIES)
		{
			if (self->start_id == 0)
				self->start_id = g_timeout_add_seconds(1, on_start_lookup, self);
		}
		else
		{
			g_warning("app lock: the keyring could not be read (%s); no PIN can be checked, so lattice "
			          "starts unlocked", error->message);
			self->start_pending = FALSE;
			if (!uses_passphrase(self))
				set_locked(self, FALSE);
		}
	}
	g_object_unref(self);
}

/* ── the stored wrong-try count ──────────────────────────────────────── */

/* The kept "failures:retry_after" merged into this run's count. */
static void
apply_attempts(
	LatticeAppLock *self,
	GBytes         *value
){
	g_autofree gchar *text = NULL;
	g_auto(GStrv) parts = NULL;

	self->attempts_known = TRUE;
	if (value == NULL || g_bytes_get_size(value) == 0 || g_bytes_get_size(value) >= 64)
		return;
	text = g_strndup(g_bytes_get_data(value, NULL), g_bytes_get_size(value));
	parts = g_strsplit(text, ":", 3);
	if (g_strv_length(parts) == 2 && g_ascii_isdigit(parts[0][0]) && g_ascii_isdigit(parts[1][0]))
	{
		guint64 failures = g_ascii_strtoull(parts[0], NULL, 10);
		gint64 until = (gint64)g_ascii_strtoull(parts[1], NULL, 10);
		gint64 left = until - g_get_real_time();

		/* the larger of what this run counted and what was kept */
		self->failures = MAX(self->failures, (guint)MIN(failures, 1000u));
		if (left > 0)
			self->retry_after = MAX(self->retry_after, g_get_monotonic_time() +
			                                           MIN(left, (gint64)MAX_BACKOFF_S * G_USEC_PER_SEC));
	}
}

static void
on_attempts_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAppLock *self;
	g_autoptr(GBytes) value = NULL;
	g_autoptr(GError) error = NULL;

	self = LATTICE_APP_LOCK(user_data);
	value = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	self->attempts_reading = FALSE;
	if (error != NULL)
	{
		/* the store failed: unlocking tries the read again first */
		g_object_unref(self);
		return;
	}
	apply_attempts(self, value);
	g_object_unref(self);
}

/* Reads the kept wrong-try count once the secret store is open. */
static void
read_attempts(
	LatticeAppLock *self
){
	MatrixSecretStore *store;

	if (self->attempts_known || self->attempts_reading || self->accounts == NULL)
		return;
	store = lattice_account_manager_open_secret_store_internal(self->accounts);
	if (store == NULL)
		return;
	self->attempts_reading = TRUE;
	matrix_secret_store_lookup_async(store, SECRET_ACCOUNT, ATTEMPTS_NAME, NULL, on_attempts_read,
	                                 g_object_ref(self));
}

static void
on_attempts_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_secret_store_store_finish(MATRIX_SECRET_STORE(source), result, &error))
		g_warning("Could not keep the app-lock wrong-try count: %s", error->message);
}

static void
on_attempts_cleared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_secret_store_clear_finish(MATRIX_SECRET_STORE(source), result, &error))
		g_debug("Could not clear the app-lock wrong-try count: %s", error->message);
}

/* Keeps the current count (or clears it at zero) in the secret store. */
static void
write_attempts(
	LatticeAppLock *self
){
	MatrixSecretStore *store;
	g_autofree gchar *text = NULL;
	g_autoptr(GBytes) value = NULL;
	gint64 left;

	store = (self->accounts != NULL) ? lattice_account_manager_get_secret_store_internal(self->accounts) : NULL;
	if (store == NULL)
		return;
	if (self->failures == 0)
	{
		matrix_secret_store_clear_async(store, SECRET_ACCOUNT, ATTEMPTS_NAME, NULL, on_attempts_cleared, NULL);
		return;
	}
	left = MAX(self->retry_after - g_get_monotonic_time(), 0);
	text = g_strdup_printf("%u:%" G_GINT64_FORMAT, self->failures, g_get_real_time() + left);
	value = g_bytes_new(text, strlen(text));
	matrix_secret_store_store_async(store, SECRET_ACCOUNT, ATTEMPTS_NAME, value, NULL, on_attempts_written, NULL);
}

/* Starts a lookup of the stored verifier once the secret store is open. */
static void
lookup_secret(
	LatticeAppLock *self
){
	MatrixSecretStore *store;

	if (self->looking_up || self->accounts == NULL)
		return;
	/* opened if need be (the keyring needs nothing from the user): a
	 * lock closed at start-up must find its secret */
	store = lattice_account_manager_open_secret_store_internal(self->accounts);
	if (store == NULL)
		return;
	self->looking_up = TRUE;
	matrix_secret_store_lookup_async(store, SECRET_ACCOUNT, SECRET_NAME, NULL, on_secret_looked_up,
	                                 g_object_ref(self));
}

/* ── public API ──────────────────────────────────────────────────────── */

/**
 * lattice_app_lock_get_enabled:
 * @self: a #LatticeAppLock
 *
 * Returns: whether security.app_lock is on
 */
gboolean
lattice_app_lock_get_enabled(
	LatticeAppLock *self
){
	g_return_val_if_fail(LATTICE_IS_APP_LOCK(self), FALSE);
	return config_enabled(self);
}

/**
 * lattice_app_lock_get_locked:
 * @self: a #LatticeAppLock
 *
 * Returns: whether the client is locked (frontends hide all content)
 */
gboolean
lattice_app_lock_get_locked(
	LatticeAppLock *self
){
	g_return_val_if_fail(LATTICE_IS_APP_LOCK(self), FALSE);
	return self->locked;
}

/**
 * lattice_app_lock_get_method:
 * @self: a #LatticeAppLock
 *
 * What unlocks the lock: the start-up passphrase when that backend is
 * in use (and the passphrase was entered in this run), else a stored
 * app-lock PIN or passphrase, else nothing (the lock does not engage).
 *
 * Returns: the #LatticeAppLockMethod
 */
LatticeAppLockMethod
lattice_app_lock_get_method(
	LatticeAppLock *self
){
	g_return_val_if_fail(LATTICE_IS_APP_LOCK(self), LATTICE_APP_LOCK_METHOD_NONE);
	if (uses_passphrase(self) && self->accounts != NULL &&
	    lattice_account_manager_get_passphrase_verifier_internal(self->accounts) != NULL)
		return LATTICE_APP_LOCK_METHOD_PASSPHRASE;
	if (!self->secret_known)
		lookup_secret(self);
	return self->has_secret ? LATTICE_APP_LOCK_METHOD_SECRET : LATTICE_APP_LOCK_METHOD_NONE;
}

/**
 * lattice_app_lock_get_timeout:
 * @self: a #LatticeAppLock
 *
 * Returns: security.app_lock_timeout, in minutes
 */
guint
lattice_app_lock_get_timeout(
	LatticeAppLock *self
){
	gint minutes;

	g_return_val_if_fail(LATTICE_IS_APP_LOCK(self), 15);
	minutes = (self->config != NULL) ? lattice_config_get_int(self->config, "security.app_lock_timeout") : 15;
	return (guint)CLAMP(minutes, 1, 1440);
}

/**
 * lattice_app_lock_report_activity:
 * @self: a #LatticeAppLock
 *
 * The user did something (a key, a click, a focus change): the idle
 * clock starts again.  Cheap; frontends call it on every input event.
 * Does nothing while locked (only unlocking opens the lock).
 *
 * When the idle time had run out already (the first key after the machine
 * was suspended, before the library's own timer ran) it locks instead: a
 * frontend looks at #LatticeAppLock:locked afterwards and drops the event
 * when the lock is closed.
 */
void
lattice_app_lock_report_activity(
	LatticeAppLock *self
){
	g_return_if_fail(LATTICE_IS_APP_LOCK(self));
	if (self->locked)
		return;
	/* the shortest timeout is a minute: nothing to ask about before that */
	if (idle_us(self, g_get_monotonic_time()) >= (gint64)60 * G_USEC_PER_SEC &&
	    lattice_app_lock_check_idle(self, g_get_monotonic_time()))
		return;
	restart_idle(self);
}

/**
 * lattice_app_lock_check_idle:
 * @self: a #LatticeAppLock
 * @now_us: the monotonic time (g_get_monotonic_time()) to check at
 *
 * Locks when the lock is enabled, something can unlock it and
 * security.app_lock_timeout minutes passed since the last activity; time
 * the machine was suspended counts.
 * The library runs this on its own timer; frontends and tests may call
 * it, e.g. when the window regains focus.
 *
 * Returns: whether the client is locked afterwards
 */
gboolean
lattice_app_lock_check_idle(
	LatticeAppLock *self,
	gint64          now_us
){
	g_return_val_if_fail(LATTICE_IS_APP_LOCK(self), FALSE);
	if (self->locked)
		return TRUE;
	if (!config_enabled(self) || lattice_app_lock_get_method(self) == LATTICE_APP_LOCK_METHOD_NONE)
		return FALSE;
	if (idle_us(self, now_us) >= (gint64)lattice_app_lock_get_timeout(self) * 60 * G_USEC_PER_SEC)
		set_locked(self, TRUE);
	return self->locked;
}

/**
 * lattice_app_lock_lock:
 * @self: a #LatticeAppLock
 * @error: return location for a #GError
 *
 * Locks at once ("Lock now").  Refused with %LATTICE_ERROR_NOT_SUPPORTED
 * when nothing could unlock it again (no passphrase, no app-lock PIN).
 * Works whether or not security.app_lock is on.
 *
 * Returns: %TRUE when the client is locked
 */
gboolean
lattice_app_lock_lock(
	LatticeAppLock  *self,
	GError         **error
){
	g_return_val_if_fail(LATTICE_IS_APP_LOCK(self), FALSE);
	if (lattice_app_lock_get_method(self) == LATTICE_APP_LOCK_METHOD_NONE)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "set an app-lock PIN or passphrase first");
		return FALSE;
	}
	set_locked(self, TRUE);
	return TRUE;
}

/* ── unlocking ───────────────────────────────────────────────────────── */

typedef struct
{
	gchar *secret;     /* a copy, wiped */
	gchar *verifier;   /* the verifier to check against, or NULL to look up */
	gboolean ok;
} UnlockData;

static void
unlock_data_free(
	gpointer data
){
	UnlockData *u;

	u = data;
	wipe_string(u->secret);
	g_free(u->verifier);
	g_free(u);
}

static void
unlock_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	UnlockData *u;

	u = task_data;
	u->ok = lattice_app_lock_verify_secret(u->verifier, u->secret);
	g_task_return_boolean(task, TRUE);
}

static void
on_unlock_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) outer = NULL;
	LatticeAppLock *self;
	UnlockData *u;

	outer = G_TASK(user_data);
	self = g_task_get_source_object(outer);
	u = g_task_get_task_data(G_TASK(result));
	self->unlocking = FALSE;
	if (!u->ok)
	{
		guint wait;

		/* a growing wait after FREE_ATTEMPTS wrong tries */
		self->failures++;
		wait = (self->failures < FREE_ATTEMPTS) ? 0 : MIN(1u << MIN(self->failures - FREE_ATTEMPTS, 9u),
		                                                 (guint)MAX_BACKOFF_S);
		self->retry_after = g_get_monotonic_time() + (gint64)wait * G_USEC_PER_SEC;
		write_attempts(self);
		g_task_return_new_error(outer, LATTICE_ERROR, LATTICE_ERROR_DENIED, "wrong PIN or passphrase");
		return;
	}
	if (self->failures > 0)
	{
		self->failures = 0;
		self->retry_after = 0;
		write_attempts(self);
	}
	self->start_pending = FALSE;
	set_locked(self, FALSE);
	g_task_return_boolean(outer, TRUE);
}

/* Checks @outer's secret against @verifier in a worker thread. */
static void
start_check(
	GTask       *outer,
	const gchar *secret,
	const gchar *verifier
){
	GTask *inner;
	UnlockData *u;

	u = g_new0(UnlockData, 1);
	u->secret = g_strdup(secret);
	u->verifier = g_strdup(verifier);
	inner = g_task_new(g_task_get_source_object(outer), g_task_get_cancellable(outer), on_unlock_checked, outer);
	g_task_set_task_data(inner, u, unlock_data_free);
	g_task_run_in_thread(inner, unlock_thread);
	g_object_unref(inner);
}

typedef struct
{
	gchar *secret;  /* wiped */
} PendingUnlock;

static void
pending_unlock_free(
	gpointer data
){
	PendingUnlock *p;

	p = data;
	wipe_string(p->secret);
	g_free(p);
}

static void
on_unlock_lookup(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAppLock *self;
	PendingUnlock *p;
	g_autoptr(GBytes) value = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *verifier = NULL;
	gsize size;
	const gchar *data;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	p = g_task_get_task_data(task);
	value = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (value == NULL)
	{
		self->unlocking = FALSE;
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no app-lock PIN is set");
		g_object_unref(task);
		return;
	}
	data = g_bytes_get_data(value, &size);
	verifier = g_strndup(data, size);
	start_check(task, p->secret, verifier);
}

/*
 * on_unlock_attempts:
 *
 * The kept wrong-try count arrived (the first unlock of a run): its wait
 * applies to this try too, then the verifier is looked up.
 */
static void
on_unlock_attempts(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeAppLock *self = g_task_get_source_object(task);
	g_autoptr(GBytes) value = NULL;
	g_autoptr(GError) error = NULL;
	gint64 now;

	value = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (error != NULL)
	{
		self->unlocking = FALSE;
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the secret store could not be read: %s", error->message);
		g_object_unref(task);
		return;
	}
	apply_attempts(self, value);
	now = g_get_monotonic_time();
	if (now < self->retry_after)
	{
		self->unlocking = FALSE;
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED, "too many wrong tries: wait %d s",
		                        (gint)((self->retry_after - now) / G_USEC_PER_SEC + 1));
		g_object_unref(task);
		return;
	}
	matrix_secret_store_lookup_async(MATRIX_SECRET_STORE(source), SECRET_ACCOUNT, SECRET_NAME,
	                                 g_task_get_cancellable(task), on_unlock_lookup, task);
}

/**
 * lattice_app_lock_unlock_async:
 * @self: a #LatticeAppLock
 * @secret: the start-up passphrase or the app-lock PIN
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_lock_unlock_finish()
 * @user_data: data for @callback
 *
 * Checks @secret against the verifier (in a worker thread) and opens
 * the lock.  A wrong secret fails with %LATTICE_ERROR_DENIED; after
 * three wrong tries each attempt must wait longer (1 s, 2 s, ... up to
 * 5 minutes; refused with %LATTICE_ERROR_DENIED meanwhile).  The caller
 * wipes its own copy of @secret.
 */
void
lattice_app_lock_unlock_async(
	LatticeAppLock      *self,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	PendingUnlock *p;
	MatrixSecretStore *store;
	gint64 now;

	g_return_if_fail(LATTICE_IS_APP_LOCK(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_lock_unlock_async);
	now = g_get_monotonic_time();
	if (self->unlocking)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "an unlock is being checked");
		g_object_unref(task);
		return;
	}
	if (now < self->retry_after)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED, "too many wrong tries: wait %d s",
		                        (gint)((self->retry_after - now) / G_USEC_PER_SEC + 1));
		g_object_unref(task);
		return;
	}
	if (secret == NULL || *secret == '\0' || strlen(secret) > LATTICE_APP_LOCK_MAX_SECRET)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED, "wrong PIN or passphrase");
		g_object_unref(task);
		return;
	}
	self->unlocking = TRUE;
	if (lattice_app_lock_get_method(self) == LATTICE_APP_LOCK_METHOD_PASSPHRASE)
	{
		start_check(task, secret, lattice_account_manager_get_passphrase_verifier_internal(self->accounts));
		return;
	}
	store = (self->accounts != NULL) ? lattice_account_manager_open_secret_store_internal(self->accounts) : NULL;
	if (store == NULL)
	{
		self->unlocking = FALSE;
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the secret store is not open");
		g_object_unref(task);
		return;
	}
	p = g_new0(PendingUnlock, 1);
	p->secret = g_strdup(secret);
	g_task_set_task_data(task, p, pending_unlock_free);
	/* the kept wrong-try count first: no guess is checked before the
	 * wait a previous run imposed is known */
	if (!self->attempts_known)
	{
		matrix_secret_store_lookup_async(store, SECRET_ACCOUNT, ATTEMPTS_NAME, cancellable, on_unlock_attempts,
		                                 task);
		return;
	}
	matrix_secret_store_lookup_async(store, SECRET_ACCOUNT, SECRET_NAME, cancellable, on_unlock_lookup, task);
}

static void
on_system_key_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;

	if (lattice_app_lock_unlock_finish(LATTICE_APP_LOCK(source), result, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_passphrase_revealed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	GError *error = NULL;
	gchar *secret;

	secret = lattice_account_manager_reveal_finish_internal(LATTICE_ACCOUNT_MANAGER(source), result, &error);
	if (secret == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	lattice_app_lock_unlock_async(g_task_get_source_object(task), secret, g_task_get_cancellable(task),
	                              on_system_key_unlocked, task);
	lattice_secret_free(secret);
}

/**
 * lattice_app_lock_unlock_with_system_key_async: (finish-func unlock_finish)
 * @self: a #LatticeAppLock
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_lock_unlock_finish()
 * @user_data: data for @callback
 *
 * Opens the lock with the start-up passphrase that the system's key has
 * (lattice_account_manager_get_system_key_opens()): the system asks for the
 * user, by fingerprint or screen lock, and what it gives is checked like a
 * typed passphrase.  Fails with %G_IO_ERROR_CANCELLED when the user closed
 * the system's prompt.
 */
void
lattice_app_lock_unlock_with_system_key_async(
	LatticeAppLock      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_APP_LOCK(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_lock_unlock_with_system_key_async);
	if (self->accounts == NULL || lattice_app_lock_get_method(self) != LATTICE_APP_LOCK_METHOD_PASSPHRASE)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the start-up passphrase does not open this lock");
		g_object_unref(task);
		return;
	}
	lattice_account_manager_reveal_async_internal(self->accounts, cancellable, on_passphrase_revealed, task);
}

/**
 * lattice_app_lock_unlock_finish:
 * @self: a #LatticeAppLock
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the lock opened
 */
gboolean
lattice_app_lock_unlock_finish(
	LatticeAppLock  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── setting the app-lock secret ─────────────────────────────────────── */

static void
hash_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	PendingUnlock *p;
	GError *error;
	gchar *verifier;

	p = task_data;
	error = NULL;
	verifier = lattice_app_lock_hash_secret(p->secret, &error);
	if (verifier == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, verifier, g_free);
}

static void
on_secret_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	LatticeAppLock *self;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	if (!matrix_secret_store_store_finish(MATRIX_SECRET_STORE(source), result, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	self->secret_known = TRUE;
	self->has_secret = TRUE;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_METHOD]);
	g_task_return_boolean(task, TRUE);
}

static void
on_secret_hashed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *outer;
	LatticeAppLock *self;
	g_autofree gchar *verifier = NULL;
	g_autoptr(GBytes) value = NULL;
	MatrixSecretStore *store;
	GError *error;

	outer = G_TASK(user_data);
	self = g_task_get_source_object(outer);
	error = NULL;
	verifier = g_task_propagate_pointer(G_TASK(result), &error);
	if (verifier == NULL)
	{
		g_task_return_error(outer, error);
		g_object_unref(outer);
		return;
	}
	store = (self->accounts != NULL) ? lattice_account_manager_get_secret_store_internal(self->accounts) : NULL;
	if (store == NULL)
	{
		g_task_return_new_error(outer, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the secret store is not open");
		g_object_unref(outer);
		return;
	}
	value = g_bytes_new(verifier, strlen(verifier));
	matrix_secret_store_store_async(store, SECRET_ACCOUNT, SECRET_NAME, value, g_task_get_cancellable(outer),
	                                on_secret_stored, outer);
}

/**
 * lattice_app_lock_set_secret_async:
 * @self: a #LatticeAppLock
 * @secret: the new app-lock PIN or passphrase
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_lock_set_secret_finish()
 * @user_data: data for @callback
 *
 * Sets (or replaces) the app-lock PIN or passphrase: a salted PBKDF2
 * verifier (lattice_app_lock_hash_secret(), in a worker thread) goes
 * into the secret store; the secret itself is never kept.  Refused with
 * %LATTICE_ERROR_INVALID for a secret that is too short or too long,
 * and while the client is locked (%LATTICE_ERROR_DENIED).
 */
void
lattice_app_lock_set_secret_async(
	LatticeAppLock      *self,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *outer;
	GTask *inner;
	PendingUnlock *p;
	GError *error;

	g_return_if_fail(LATTICE_IS_APP_LOCK(self));
	outer = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(outer, lattice_app_lock_set_secret_async);
	error = NULL;
	if (self->locked)
	{
		g_task_return_new_error(outer, LATTICE_ERROR, LATTICE_ERROR_DENIED, "unlock first");
		g_object_unref(outer);
		return;
	}
	if (!secret_valid(secret, &error))
	{
		g_task_return_error(outer, error);
		g_object_unref(outer);
		return;
	}
	p = g_new0(PendingUnlock, 1);
	p->secret = g_strdup(secret);
	inner = g_task_new(self, cancellable, on_secret_hashed, outer);
	g_task_set_task_data(inner, p, pending_unlock_free);
	g_task_run_in_thread(inner, hash_thread);
	g_object_unref(inner);
}

/**
 * lattice_app_lock_set_secret_finish:
 * @self: a #LatticeAppLock
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the verifier was stored
 */
gboolean
lattice_app_lock_set_secret_finish(
	LatticeAppLock  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
on_refresh_lookup(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	LatticeAppLock *self;
	g_autoptr(GBytes) value = NULL;
	GError *error;
	gboolean had;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	value = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (error != NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	had = self->has_secret;
	self->secret_known = TRUE;
	self->has_secret = (value != NULL && g_bytes_get_size(value) > 0);
	if (had != self->has_secret)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_METHOD]);
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_app_lock_refresh_async:
 * @self: a #LatticeAppLock
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_lock_refresh_finish()
 * @user_data: data for @callback
 *
 * Looks up whether an app-lock PIN is stored (the secret store must be
 * open, i.e. after lattice_account_manager_load_async()); the result
 * shows in #LatticeAppLock:method.  The library also does this by
 * itself when it needs to know.
 */
void
lattice_app_lock_refresh_async(
	LatticeAppLock      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixSecretStore *store;

	g_return_if_fail(LATTICE_IS_APP_LOCK(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_lock_refresh_async);
	store = (self->accounts != NULL) ? lattice_account_manager_get_secret_store_internal(self->accounts) : NULL;
	if (store == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the secret store is not open");
		g_object_unref(task);
		return;
	}
	matrix_secret_store_lookup_async(store, SECRET_ACCOUNT, SECRET_NAME, cancellable, on_refresh_lookup, task);
}

/**
 * lattice_app_lock_refresh_finish:
 * @self: a #LatticeAppLock
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the lookup ran
 */
gboolean
lattice_app_lock_refresh_finish(
	LatticeAppLock  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}
