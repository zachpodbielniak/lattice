/* lattice-security-center.c - one account's end-to-end encryption: status, recovery, backup, sessions
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every E2EE decision a frontend needs lives here, over matrix-glib's
 * MatrixCryptoMachine (docs/e2ee-ux/index.org):
 *
 *   status       crypto state, cross-signing (is this session verified?),
 *                secret storage, key backup; one summary line
 *   recovery     set up (cross-signing bootstrap with user-interactive
 *                auth, secret storage with a recovery key or a
 *                passphrase, key backup), reset (a new identity), unlock
 *                on a new session (recovery key or passphrase: the
 *                cross-signing secrets and the backup key come back, then
 *                the backup is restored)
 *   key backup   status, enable, restore
 *   sessions     a GListModel of LatticeDevice per user (own sessions
 *                merged with the homeserver's device list for names and
 *                last activity), rename and sign out (user-interactive
 *                auth), per-user trust for shields
 *   verification LatticeVerificationSession for every incoming and
 *                outgoing request (to-device and in-room); after a
 *                successful self-verification the cross-signing secrets
 *                and the backup key are requested from the other session
 *
 * User-interactive auth.  matrix-glib asks for each stage synchronously,
 * so the password cannot be prompted for in the middle.  An operation
 * runs once without a password; when the server wants m.login.password,
 * the account's LatticeSecretPrompt asks ("Confirm it is you") and the
 * operation runs again with it.  The password is wiped as soon as the
 * operation ends.
 *
 * Secrets.  Recovery keys and passphrases cross this file only as
 * arguments and results; they are never logged, never put in an error
 * message, never stored, and wiped (matrix_secure_free_string()) when
 * the operation ends.  The recovery key returned by setup is the caller's
 * to show once and free with lattice_secret_free().
 *
 * The device list, rename and sign-out go through matrix-glib's account
 * management API (matrix_client_get_devices_async(),
 * matrix_client_rename_device_async(), matrix_client_delete_devices_async()
 * with user-interactive auth); lattice speaks no client-server API itself.
 *
 * Dehydrated devices (MSC3814, security.dehydrated_device): with the
 * option on, once cross-signing and secret storage are set up, the
 * machine creates a dehydrated device (and rotates it); after a new
 * sign-in or an unlock that brought the dehydration key, the keys sent to
 * it while no session was online are imported (rehydration).  The key is
 * matrix-glib's: it never crosses this file.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "security/lattice-security-private.h"
#include "render/lattice-rich-text-private.h"

#include <string.h>

/**
 * LatticeSecurityCenter:
 *
 * The end-to-end encryption state and actions of one account.
 */
struct _LatticeSecurityCenter
{
	GObject                   parent_instance;

	LatticeAccount           *account;        /* weak: the account owns us */
	MatrixClient             *client;         /* ref while bound */
	MatrixCryptoMachine      *machine;        /* ref while bound */
	gchar                    *user_id;
	gchar                    *device_id;
	gchar                    *fingerprint;
	LatticeCryptoState        crypto_state;
	gchar                    *crypto_error;
	LatticeCrossSigningState  cross_signing;
	gboolean                  has_keys;
	gboolean                  secret_storage;
	LatticeKeyBackupState     backup;
	gchar                    *backup_version;
	gboolean                  busy;
	gchar                    *status;
	guint                     restored;
	/* key backup restore progress (matrix-glib's MatrixBackupRestoreProgress) */
	gboolean                  restoring;
	guint                     restore_total;
	guint                     restore_imported;
	guint                     restore_failed;
	gdouble                   restore_fraction;  /* -1.0 until the total is known */
	GCancellable             *restore_cancellable;
	GCancellable             *restore_parent;     /* the caller's, chained to ours */
	gulong                    restore_parent_id;
	gboolean                  own_queried;
	gboolean                  own_unsigned;    /* this session has had no signature for a while */
	guint                     unsigned_timer;
	GHashTable               *devices;        /* user id -> GListStore of LatticeDevice */
	GHashTable               *server_devices; /* own: device id -> ServerDevice (GET /devices) */
	GListStore               *sessions;       /* LatticeVerificationSession */
	gboolean                  demo;
	GCancellable             *cancellable;
	gulong                    ready_id;
	gulong                    backup_id;
	gulong                    devices_id;
	gulong                    identity_id;
	gulong                    request_id;
	gulong                    account_data_id;
	gulong                    backup_key_id;   /* MatrixCryptoMachine::backup-key-received */
	gulong                    lookup_id;       /* MatrixCryptoMachine::backup-lookup-changed */
	gboolean                  restore_pending; /* a backup key arrived while busy */
	LatticeBackupKeyStorage   key_storage;     /* as published */
	LatticeBackupKeyStorage   key_told;        /* what a write said; UNKNOWN: nothing yet */
	gchar                    *recovery_warning; /* what failed after a recovery key was made */
	guint                     restore_idle;    /* the deferred automatic restore */
	/* dehydrated devices (MSC3814) */
	LatticeDehydratedState    dehydrated;
	guint                     rehydrated;
	gboolean                  new_login;       /* rehydrate once this machine is up */
	gboolean                  rehydrate_done;
	gboolean                  rehydrate_wait;  /* the key is missing: wait for an unlock */
	guint                     rehydrate_retry;   /* the timer of the next try, or 0 */
	guint                     rehydrate_failures;
	gboolean                  dehydrating;     /* a create or rehydrate runs */
	gboolean                  dehydrate_failed;
	gboolean                  dehydrate_again;  /* secret storage opened during the step that runs */
	gboolean                  dehydrate_delete;  /* the option went off: delete the server's device */
	gboolean                  dehydrate_forget;  /* ... and forget the key (explicit request) */
	LatticeConfig            *config;          /* ref while bound */
	gulong                    config_id;
	gulong                    verify_config_id;
	gulong                    verify_users_id;
	GHashTable               *remote_trust;    /* a client's: user id -> LatticeTrustLevel */
};

G_DEFINE_FINAL_TYPE(LatticeSecurityCenter, lattice_security_center, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_CRYPTO_STATE,
	PROP_CRYPTO_ERROR,
	PROP_CROSS_SIGNING,
	PROP_HAS_CROSS_SIGNING_KEYS,
	PROP_HAS_SECRET_STORAGE,
	PROP_KEY_BACKUP,
	PROP_BUSY,
	PROP_STATUS_TEXT,
	PROP_RESTORED_KEYS,
	PROP_DEHYDRATED_STATE,
	PROP_RESTORING,
	PROP_RESTORE_PROGRESS,
	PROP_RESTORE_TOTAL,
	PROP_RESTORE_IMPORTED,
	PROP_RESTORE_FAILED,
	PROP_BACKUP_KEY_STORAGE,
	PROP_RECOVERY_WARNING,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_VERIFICATION_REQUESTED,
	SIGNAL_DEVICES_CHANGED,
	SIGNAL_IDENTITY_CHANGED,
	SIGNAL_BACKUP_LOOKUP_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void refresh_state(LatticeSecurityCenter *self);
static void update_key_storage(LatticeSecurityCenter *self);
static void dehydration_run(LatticeSecurityCenter *self);
static void rebuild_devices(LatticeSecurityCenter *self, const gchar *user_id);

/* ── enums ───────────────────────────────────────────────────────────── */

static const GEnumValue crypto_state_values[] = {
	{ LATTICE_CRYPTO_STATE_UNAVAILABLE, "LATTICE_CRYPTO_STATE_UNAVAILABLE", "unavailable" },
	{ LATTICE_CRYPTO_STATE_STARTING, "LATTICE_CRYPTO_STATE_STARTING", "starting" },
	{ LATTICE_CRYPTO_STATE_READY, "LATTICE_CRYPTO_STATE_READY", "ready" },
	{ LATTICE_CRYPTO_STATE_FAILED, "LATTICE_CRYPTO_STATE_FAILED", "failed" },
	{ 0, NULL, NULL }
};

static const GEnumValue cross_signing_values[] = {
	{ LATTICE_CROSS_SIGNING_UNKNOWN, "LATTICE_CROSS_SIGNING_UNKNOWN", "unknown" },
	{ LATTICE_CROSS_SIGNING_NOT_SET_UP, "LATTICE_CROSS_SIGNING_NOT_SET_UP", "not-set-up" },
	{ LATTICE_CROSS_SIGNING_UNTRUSTED, "LATTICE_CROSS_SIGNING_UNTRUSTED", "untrusted" },
	{ LATTICE_CROSS_SIGNING_TRUSTED, "LATTICE_CROSS_SIGNING_TRUSTED", "trusted" },
	{ 0, NULL, NULL }
};

static const GEnumValue backup_values[] = {
	{ LATTICE_KEY_BACKUP_UNKNOWN, "LATTICE_KEY_BACKUP_UNKNOWN", "unknown" },
	{ LATTICE_KEY_BACKUP_NONE, "LATTICE_KEY_BACKUP_NONE", "none" },
	{ LATTICE_KEY_BACKUP_UNTRUSTED, "LATTICE_KEY_BACKUP_UNTRUSTED", "untrusted" },
	{ LATTICE_KEY_BACKUP_TRUSTED_NO_KEY, "LATTICE_KEY_BACKUP_TRUSTED_NO_KEY", "trusted-no-key" },
	{ LATTICE_KEY_BACKUP_ENABLED, "LATTICE_KEY_BACKUP_ENABLED", "enabled" },
	{ 0, NULL, NULL }
};

static const GEnumValue key_storage_values[] = {
	{ LATTICE_BACKUP_KEY_STORAGE_UNKNOWN, "LATTICE_BACKUP_KEY_STORAGE_UNKNOWN", "unknown" },
	{ LATTICE_BACKUP_KEY_STORAGE_STORED, "LATTICE_BACKUP_KEY_STORAGE_STORED", "stored" },
	{ LATTICE_BACKUP_KEY_STORAGE_NOT_STORED, "LATTICE_BACKUP_KEY_STORAGE_NOT_STORED", "not-stored" },
	{ 0, NULL, NULL }
};

/**
 * lattice_backup_key_storage_get_type:
 *
 * Returns: the #GType of #LatticeBackupKeyStorage
 */
GType
lattice_backup_key_storage_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
		g_once_init_leave(&type, g_enum_register_static(g_intern_static_string("LatticeBackupKeyStorage"),
		                                              key_storage_values));
	return (GType)type;
}

static const GEnumValue dehydrated_values[] = {
	{ LATTICE_DEHYDRATED_UNAVAILABLE, "LATTICE_DEHYDRATED_UNAVAILABLE", "unavailable" },
	{ LATTICE_DEHYDRATED_OFF, "LATTICE_DEHYDRATED_OFF", "off" },
	{ LATTICE_DEHYDRATED_NEEDS_SETUP, "LATTICE_DEHYDRATED_NEEDS_SETUP", "needs-setup" },
	{ LATTICE_DEHYDRATED_NEEDS_KEY, "LATTICE_DEHYDRATED_NEEDS_KEY", "needs-key" },
	{ LATTICE_DEHYDRATED_ACTIVE, "LATTICE_DEHYDRATED_ACTIVE", "active" },
	{ LATTICE_DEHYDRATED_REHYDRATED, "LATTICE_DEHYDRATED_REHYDRATED", "rehydrated" },
	{ LATTICE_DEHYDRATED_FAILED, "LATTICE_DEHYDRATED_FAILED", "failed" },
	{ 0, NULL, NULL }
};

/**
 * lattice_dehydrated_state_get_type:
 *
 * Returns: the #GType of #LatticeDehydratedState
 */
GType
lattice_dehydrated_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeDehydratedState"),
		                                              dehydrated_values));
	return (GType)id;
}

/**
 * lattice_crypto_state_get_type:
 *
 * Returns: the #GType of #LatticeCryptoState
 */
GType
lattice_crypto_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCryptoState"),
		                                              crypto_state_values));
	return (GType)id;
}

/**
 * lattice_cross_signing_state_get_type:
 *
 * Returns: the #GType of #LatticeCrossSigningState
 */
GType
lattice_cross_signing_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCrossSigningState"),
		                                              cross_signing_values));
	return (GType)id;
}

/**
 * lattice_key_backup_state_get_type:
 *
 * Returns: the #GType of #LatticeKeyBackupState
 */
GType
lattice_key_backup_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeKeyBackupState"),
		                                              backup_values));
	return (GType)id;
}

/* ── policy ──────────────────────────────────────────────────────────── */

/*
 * lattice_security_policy_from_config:
 *
 * security.share_keys_with  verified | cross_signed | all
 * security.accept_forwarded_keys  own_verified | none
 *
 * Anything unexpected maps to the strict value.
 */
MatrixCryptoPolicy *
lattice_security_policy_from_config(
	LatticeConfig *config
){
	MatrixCryptoPolicy *policy;
	g_autofree gchar *share = NULL;
	g_autofree gchar *forwarded = NULL;

	policy = matrix_crypto_policy_new();
	if (config == NULL)
		return policy;
	share = lattice_config_get_string(config, "security.share_keys_with");
	forwarded = lattice_config_get_string(config, "security.accept_forwarded_keys");
	if (g_strcmp0(share, "all") == 0)
		matrix_crypto_policy_set_share_keys_with(policy, MATRIX_KEY_SHARE_ALL);
	else if (g_strcmp0(share, "cross_signed") == 0)
		matrix_crypto_policy_set_share_keys_with(policy, MATRIX_KEY_SHARE_CROSS_SIGNED);
	else
		matrix_crypto_policy_set_share_keys_with(policy, MATRIX_KEY_SHARE_VERIFIED);
	if (g_strcmp0(forwarded, "none") == 0)
		matrix_crypto_policy_set_accept_forwarded(policy, MATRIX_FORWARDED_KEYS_NONE);
	else
		matrix_crypto_policy_set_accept_forwarded(policy, MATRIX_FORWARDED_KEYS_OWN_VERIFIED);
	return policy;
}

/* ── small setters ───────────────────────────────────────────────────── */

/* A public key as "abcd efgh ..." for comparing by eye. */
static gchar *
group_key(
	const gchar *key
){
	GString *out;
	gsize i;

	if (key == NULL)
		return NULL;
	out = g_string_new(NULL);
	for (i = 0; key[i] != '\0' && i < 64; i++)
	{
		if (i > 0 && i % 4 == 0)
			g_string_append_c(out, ' ');
		g_string_append_c(out, g_ascii_isprint(key[i]) ? key[i] : '?');
	}
	return g_string_free(out, FALSE);
}

static void
set_status(
	LatticeSecurityCenter *self,
	const gchar           *text
){
	if (g_strcmp0(self->status, text) == 0)
		return;
	g_free(self->status);
	self->status = g_strdup(text);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATUS_TEXT]);
}

static void
set_recovery_warning(
	LatticeSecurityCenter *self,
	const gchar           *text
){
	if (g_strcmp0(self->recovery_warning, text) == 0)
		return;
	g_free(self->recovery_warning);
	self->recovery_warning = g_strdup(text);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RECOVERY_WARNING]);
}

static gboolean auto_restore_idle(gpointer user_data);

static void
set_busy(
	LatticeSecurityCenter *self,
	gboolean               busy
){
	if (self->busy == busy)
		return;
	self->busy = busy;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_BUSY]);
	if (!busy && self->restore_pending && self->restore_idle == 0)
		self->restore_idle = g_idle_add(auto_restore_idle, self);
}

/* A failure as one line the user reads: no secrets, bounded. */
static gchar *
describe_error(
	const GError *error
){
	if (error == NULL)
		return g_strdup("It failed");
	if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_SIGNATURE))
		return g_strdup("That recovery key or passphrase is not right");
	if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_DECODE))
		return g_strdup("That is not a valid recovery key: check it for typos");
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return g_strdup("Cancelled");
	{
		g_autofree gchar *valid = g_utf8_make_valid(error->message, -1);
		gchar *clean = lattice_rich_strip_controls(valid, -1);

		if (g_utf8_strlen(clean, -1) > 160)
		{
			gchar *cut = g_utf8_substring(clean, 0, 160);

			g_free(clean);
			clean = cut;
		}
		return clean;
	}
}

static LatticeConfig *
center_config(
	LatticeSecurityCenter *self
){
	LatticeAccountManager *manager;

	manager = (self->account != NULL) ? lattice_account_get_manager_internal(self->account) : NULL;
	return (manager != NULL) ? lattice_account_manager_get_config(manager) : NULL;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_security_center_dispose(
	GObject *object
){
	LatticeSecurityCenter *self;

	self = LATTICE_SECURITY_CENTER(object);
	lattice_security_center_unbind_internal(self);
	if (self->account != NULL)
	{
		g_object_remove_weak_pointer(G_OBJECT(self->account), (gpointer *)&self->account);
		self->account = NULL;
	}
	g_clear_object(&self->sessions);
	G_OBJECT_CLASS(lattice_security_center_parent_class)->dispose(object);
}

static void
lattice_security_center_finalize(
	GObject *object
){
	LatticeSecurityCenter *self;

	self = LATTICE_SECURITY_CENTER(object);
	g_free(self->user_id);
	g_free(self->device_id);
	g_free(self->fingerprint);
	g_free(self->crypto_error);
	g_free(self->backup_version);
	g_free(self->status);
	g_free(self->recovery_warning);
	g_hash_table_unref(self->devices);
	g_hash_table_unref(self->remote_trust);
	g_clear_pointer(&self->server_devices, g_hash_table_unref);
	G_OBJECT_CLASS(lattice_security_center_parent_class)->finalize(object);
}

static void
lattice_security_center_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeSecurityCenter *self;

	self = LATTICE_SECURITY_CENTER(object);
	switch (prop_id)
	{
	case PROP_CRYPTO_STATE:
		g_value_set_enum(value, self->crypto_state);
		break;
	case PROP_CRYPTO_ERROR:
		g_value_set_string(value, self->crypto_error);
		break;
	case PROP_CROSS_SIGNING:
		g_value_set_enum(value, self->cross_signing);
		break;
	case PROP_HAS_CROSS_SIGNING_KEYS:
		g_value_set_boolean(value, self->has_keys);
		break;
	case PROP_HAS_SECRET_STORAGE:
		g_value_set_boolean(value, self->secret_storage);
		break;
	case PROP_KEY_BACKUP:
		g_value_set_enum(value, self->backup);
		break;
	case PROP_BACKUP_KEY_STORAGE:
		g_value_set_enum(value, self->key_storage);
		break;
	case PROP_RECOVERY_WARNING:
		g_value_set_string(value, self->recovery_warning);
		break;
	case PROP_BUSY:
		g_value_set_boolean(value, self->busy);
		break;
	case PROP_STATUS_TEXT:
		g_value_set_string(value, self->status);
		break;
	case PROP_RESTORED_KEYS:
		g_value_set_uint(value, self->restored);
		break;
	case PROP_DEHYDRATED_STATE:
		g_value_set_enum(value, self->dehydrated);
		break;
	case PROP_RESTORING:
		g_value_set_boolean(value, self->restoring);
		break;
	case PROP_RESTORE_PROGRESS:
		g_value_set_double(value, self->restore_fraction);
		break;
	case PROP_RESTORE_TOTAL:
		g_value_set_uint(value, self->restore_total);
		break;
	case PROP_RESTORE_IMPORTED:
		g_value_set_uint(value, self->restore_imported);
		break;
	case PROP_RESTORE_FAILED:
		g_value_set_uint(value, self->restore_failed);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_security_center_class_init(
	LatticeSecurityCenterClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_security_center_dispose;
	object_class->finalize = lattice_security_center_finalize;
	object_class->get_property = lattice_security_center_get_property;

	/**
	 * LatticeSecurityCenter:crypto-state:
	 *
	 * Whether end-to-end encryption runs.
	 */
	props[PROP_CRYPTO_STATE] = g_param_spec_enum("crypto-state", NULL, NULL, LATTICE_TYPE_CRYPTO_STATE,
	                                             LATTICE_CRYPTO_STATE_UNAVAILABLE, ro);
	/**
	 * LatticeSecurityCenter:crypto-error:
	 *
	 * Why encryption could not start (one line, no secrets), or %NULL.
	 */
	props[PROP_CRYPTO_ERROR] = g_param_spec_string("crypto-error", NULL, NULL, NULL, ro);
	/**
	 * LatticeSecurityCenter:cross-signing:
	 *
	 * Whether this session is verified within the account's identity.
	 */
	props[PROP_CROSS_SIGNING] = g_param_spec_enum("cross-signing", NULL, NULL, LATTICE_TYPE_CROSS_SIGNING_STATE,
	                                              LATTICE_CROSS_SIGNING_UNKNOWN, ro);
	/**
	 * LatticeSecurityCenter:has-cross-signing-keys:
	 *
	 * Whether this session holds the private cross-signing keys (it can
	 * verify other users and set up recovery).
	 */
	props[PROP_HAS_CROSS_SIGNING_KEYS] = g_param_spec_boolean("has-cross-signing-keys", NULL, NULL, FALSE, ro);
	/**
	 * LatticeSecurityCenter:has-secret-storage:
	 *
	 * Whether the account has secret storage (a recovery key).
	 */
	props[PROP_HAS_SECRET_STORAGE] = g_param_spec_boolean("has-secret-storage", NULL, NULL, FALSE, ro);
	/**
	 * LatticeSecurityCenter:key-backup:
	 *
	 * The key backup state.
	 */
	props[PROP_KEY_BACKUP] = g_param_spec_enum("key-backup", NULL, NULL, LATTICE_TYPE_KEY_BACKUP_STATE,
	                                           LATTICE_KEY_BACKUP_UNKNOWN, ro);
	/**
	 * LatticeSecurityCenter:busy:
	 *
	 * Whether an operation runs (frontends show a spinner and disable
	 * the buttons).
	 */
	props[PROP_BUSY] = g_param_spec_boolean("busy", NULL, NULL, FALSE, ro);
	/**
	 * LatticeSecurityCenter:status-text:
	 *
	 * What the last or current operation says ("Restoring keys from
	 * backup", "Restored 12 keys"), plain text, or %NULL.
	 */
	props[PROP_STATUS_TEXT] = g_param_spec_string("status-text", NULL, NULL, NULL, ro);
	/**
	 * LatticeSecurityCenter:restored-keys:
	 *
	 * How many room keys the last backup restore brought back.
	 */
	props[PROP_RESTORED_KEYS] = g_param_spec_uint("restored-keys", NULL, NULL, 0, G_MAXUINT, 0, ro);
	/**
	 * LatticeSecurityCenter:dehydrated-state:
	 *
	 * Whether room keys keep arriving while no session is online
	 * (security.dehydrated_device).
	 */
	props[PROP_DEHYDRATED_STATE] = g_param_spec_enum("dehydrated-state", NULL, NULL, LATTICE_TYPE_DEHYDRATED_STATE,
	                                                 LATTICE_DEHYDRATED_UNAVAILABLE, ro);
	/**
	 * LatticeSecurityCenter:restoring:
	 *
	 * Whether a key backup restore runs (from
	 * lattice_security_center_restore_backup_async() or the restore that
	 * follows lattice_security_center_unlock_async()).  Frontends show
	 * #LatticeSecurityCenter:restore-progress and a cancel action
	 * (lattice_security_center_cancel_restore()) while it is %TRUE.
	 */
	props[PROP_RESTORING] = g_param_spec_boolean("restoring", NULL, NULL, FALSE, ro);
	/**
	 * LatticeSecurityCenter:restore-progress:
	 *
	 * The share of the backup handled so far, 0.0 to 1.0, or -1.0 while
	 * the total is not known yet (checking the backup, downloading):
	 * frontends then show an indeterminate spinner or pulse.  Only
	 * meaningful while #LatticeSecurityCenter:restoring is %TRUE.
	 */
	props[PROP_RESTORE_PROGRESS] = g_param_spec_double("restore-progress", NULL, NULL, -1.0, 1.0, -1.0, ro);
	/**
	 * LatticeSecurityCenter:restore-total:
	 *
	 * How many keys the backup being restored lists (0 until known).
	 */
	props[PROP_RESTORE_TOTAL] = g_param_spec_uint("restore-total", NULL, NULL, 0, G_MAXUINT, 0, ro);
	/**
	 * LatticeSecurityCenter:restore-imported:
	 *
	 * How many keys the running (or last) restore imported so far.
	 */
	props[PROP_RESTORE_IMPORTED] = g_param_spec_uint("restore-imported", NULL, NULL, 0, G_MAXUINT, 0, ro);
	/**
	 * LatticeSecurityCenter:restore-failed:
	 *
	 * How many listed keys the running (or last) restore could not
	 * import (malformed or undecryptable entries; they are skipped).
	 */
	props[PROP_RESTORE_FAILED] = g_param_spec_uint("restore-failed", NULL, NULL, 0, G_MAXUINT, 0, ro);
	/**
	 * LatticeSecurityCenter:backup-key-storage:
	 *
	 * Whether the recovery key opens the key backup: its key has to be in
	 * the account's secret storage for that.
	 */
	props[PROP_BACKUP_KEY_STORAGE] = g_param_spec_enum("backup-key-storage", NULL, NULL,
	                                                   LATTICE_TYPE_BACKUP_KEY_STORAGE,
	                                                   LATTICE_BACKUP_KEY_STORAGE_UNKNOWN, ro);
	/**
	 * LatticeSecurityCenter:recovery-warning:
	 *
	 * What the last lattice_security_center_setup_recovery_async() could
	 * not do after it had made the recovery key, as a sentence to show
	 * with the key; %NULL when all of it worked.
	 */
	props[PROP_RECOVERY_WARNING] = g_param_spec_string("recovery-warning", NULL, NULL, NULL, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeSecurityCenter::verification-requested:
	 * @self: the security center
	 * @session: the incoming request
	 *
	 * Another session (one's own, or another user's) asks to verify:
	 * frontends show a banner or toast that opens the verification dialog.
	 */
	signals[SIGNAL_VERIFICATION_REQUESTED] = g_signal_new("verification-requested", G_TYPE_FROM_CLASS(klass),
	                                                      G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
	                                                      LATTICE_TYPE_VERIFICATION_SESSION);
	/**
	 * LatticeSecurityCenter::devices-changed:
	 * @self: the security center
	 * @user_id: whose sessions or trust changed
	 *
	 * The devices of @user_id (and their trust) changed; shields of rooms
	 * they are in may have changed too.
	 */
	signals[SIGNAL_DEVICES_CHANGED] = g_signal_new("devices-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                               0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeSecurityCenter::identity-changed:
	 * @self: the security center
	 * @user_id: whose identity was reset
	 * @was_verified: whether the user had been verified
	 *
	 * A user's encryption identity changed (identity reset): messages
	 * from them can no longer be tied to the person verified before.
	 */
	signals[SIGNAL_IDENTITY_CHANGED] = g_signal_new("identity-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                                0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING,
	                                                G_TYPE_BOOLEAN);
	/**
	 * LatticeSecurityCenter::backup-lookup-changed:
	 * @self: the security center
	 * @room_id: the room of an undecryptable message
	 * @session_id: the room key (Megolm session) it needs
	 *
	 * The key backup is being asked for the key of an undecryptable
	 * message, or answered that it does not hold it, or could not be
	 * asked (matrix-glib's per-session lookup; the row's verification
	 * detail says which, see docs/e2ee-ux).  A key that was
	 * found decrypts its messages by itself; this tells the frontends to
	 * update what "Unable to decrypt" rows say meanwhile.
	 */
	signals[SIGNAL_BACKUP_LOOKUP_CHANGED] = g_signal_new("backup-lookup-changed", G_TYPE_FROM_CLASS(klass),
	                                                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
	                                                     G_TYPE_STRING, G_TYPE_STRING);
}

static void
lattice_security_center_init(
	LatticeSecurityCenter *self
){
	self->devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->remote_trust = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->sessions = g_list_store_new(LATTICE_TYPE_VERIFICATION_SESSION);
	self->crypto_state = LATTICE_CRYPTO_STATE_UNAVAILABLE;
	self->restore_fraction = -1.0;
}

/*
 * lattice_security_center_new_internal:
 *
 * An unbound center for @account (crypto state UNAVAILABLE).
 */
LatticeSecurityCenter *
lattice_security_center_new_internal(
	LatticeAccount *account
){
	LatticeSecurityCenter *self;

	self = g_object_new(LATTICE_TYPE_SECURITY_CENTER, NULL);
	self->account = account;
	if (account != NULL)
		g_object_add_weak_pointer(G_OBJECT(account), (gpointer *)&self->account);
	return self;
}

/* ── state from the machine ──────────────────────────────────────────── */

static LatticeKeyBackupState
map_backup(
	MatrixKeyBackupState state
){
	switch (state)
	{
	case MATRIX_KEY_BACKUP_STATE_NONE:
		return LATTICE_KEY_BACKUP_NONE;
	case MATRIX_KEY_BACKUP_STATE_UNTRUSTED:
		return LATTICE_KEY_BACKUP_UNTRUSTED;
	case MATRIX_KEY_BACKUP_STATE_TRUSTED_NO_KEY:
		return LATTICE_KEY_BACKUP_TRUSTED_NO_KEY;
	case MATRIX_KEY_BACKUP_STATE_ENABLED:
		return LATTICE_KEY_BACKUP_ENABLED;
	case MATRIX_KEY_BACKUP_STATE_UNKNOWN:
	default:
		return LATTICE_KEY_BACKUP_UNKNOWN;
	}
}

/* ── dehydrated devices ──────────────────────────────────────────────── */

static gboolean
dehydration_wanted(
	LatticeSecurityCenter *self
){
	return self->config != NULL && lattice_config_get_boolean(self->config, "security.dehydrated_device");
}

/*
 * compute_dehydrated:
 *
 * The state a frontend shows, from matrix-glib's view of the dehydrated
 * device and the option.  A device that exists is reported whatever the
 * option says (it is rotated while this session runs).
 */
static LatticeDehydratedState
compute_dehydrated(
	LatticeSecurityCenter *self
){
	MatrixDehydratedDeviceState state;

	if (self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
		return LATTICE_DEHYDRATED_UNAVAILABLE;
	state = matrix_crypto_machine_get_dehydrated_device_state(self->machine);
	if (state == MATRIX_DEHYDRATED_DEVICE_STATE_ACTIVE)
		return LATTICE_DEHYDRATED_ACTIVE;
	/* without secret storage there is no key anywhere: nothing can wait.
	 * NO_KEY only says a dehydrated device *may* exist, so with the option
	 * off it is not worth a "keys are waiting" line: a new session of an
	 * account that never used offline keys showed it, telling the user to
	 * unlock with a recovery key it had just used. */
	if (state == MATRIX_DEHYDRATED_DEVICE_STATE_NO_KEY && self->secret_storage && dehydration_wanted(self))
		return LATTICE_DEHYDRATED_NEEDS_KEY;
	if (!dehydration_wanted(self))
		return state == MATRIX_DEHYDRATED_DEVICE_STATE_REHYDRATED ? LATTICE_DEHYDRATED_REHYDRATED
		                                                          : LATTICE_DEHYDRATED_OFF;
	if (!matrix_crypto_machine_has_cross_signing_keys(self->machine) || !self->secret_storage)
		return LATTICE_DEHYDRATED_NEEDS_SETUP;
	if (self->dehydrate_failed)
		return LATTICE_DEHYDRATED_FAILED;
	return state == MATRIX_DEHYDRATED_DEVICE_STATE_REHYDRATED ? LATTICE_DEHYDRATED_REHYDRATED
	                                                          : LATTICE_DEHYDRATED_OFF;
}

static void
update_dehydrated(
	LatticeSecurityCenter *self
){
	LatticeDehydratedState state;

	if (self->demo)
		return;
	state = compute_dehydrated(self);
	if (state != self->dehydrated)
	{
		self->dehydrated = state;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_DEHYDRATED_STATE]);
	}
}

/* The first wait before rehydrating is tried again; doubled up to an hour. */
#define REHYDRATE_RETRY_S      (15)
#define REHYDRATE_RETRY_MAX_S  (3600)

static gboolean
on_rehydrate_retry(
	gpointer user_data
){
	LatticeSecurityCenter *self = user_data;

	self->rehydrate_retry = 0;
	self->dehydrate_failed = FALSE;
	dehydration_run(self);
	return G_SOURCE_REMOVE;
}

/* The step that failed runs again later, and no other before it. */
static void
retry_dehydration(
	LatticeSecurityCenter *self
){
	guint wait = REHYDRATE_RETRY_S << MIN(self->rehydrate_failures, 8);
	/* the test suite does not wait that long */
	const gchar *test_ms = g_getenv("LATTICE_TEST_REHYDRATE_RETRY_MS");

	self->rehydrate_failures++;
	g_clear_handle_id(&self->rehydrate_retry, g_source_remove);
	self->rehydrate_retry = test_ms != NULL && g_ascii_strtoull(test_ms, NULL, 10) > 0
	                        ? g_timeout_add((guint)MIN(g_ascii_strtoull(test_ms, NULL, 10), 60000), on_rehydrate_retry, self)
	                        : g_timeout_add_seconds(MIN(wait, REHYDRATE_RETRY_MAX_S), on_rehydrate_retry, self);
}

/*
 * rehydrate_may_pass:
 *
 * Whether a rehydration that failed with @error left the dehydrated device
 * on the server and may work later: no answer, a busy or broken server, or
 * senders whose sessions nobody could tell (%MATRIX_ERROR_HTTP).  What is
 * wrong with the device itself (its pickle, its keys) does not pass, nor
 * does a server without the endpoint.
 */
static gboolean
rehydrate_may_pass(
	const GError *error
){
	if (error->domain == MATRIX_SERVER_ERROR)
		return error->code != MATRIX_SERVER_ERROR_NOT_FOUND && error->code != MATRIX_SERVER_ERROR_UNRECOGNIZED &&
		       error->code != MATRIX_SERVER_ERROR_FORBIDDEN;
	return g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_HTTP) ||
	       (error->domain == G_IO_ERROR && error->code != G_IO_ERROR_CANCELLED);
}

static void
on_dehydrated_created(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeSecurityCenter *self;
	g_autofree gchar *device_id = NULL;
	g_autoptr(GError) error = NULL;

	self = LATTICE_SECURITY_CENTER(user_data);
	device_id = matrix_crypto_machine_create_dehydrated_device_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	if ((gpointer)source == (gpointer)self->machine)
	{
		self->dehydrating = FALSE;
		if (device_id == NULL)
		{
			g_autofree gchar *line = describe_error(error);

			/* only the error text: the key and the pickle never reach it */
			g_message("dehydrated device: %s", line);
			/* its key could not be stored (matrix-glib makes no device
			 * without that): secret storage that is open by now is worth
			 * another try at once, a server that did not answer one later */
			self->dehydrate_failed = !self->dehydrate_again;
			if (self->dehydrate_failed && rehydrate_may_pass(error))
				retry_dehydration(self);
			if (self->dehydrate_failed)
				set_status(self, matrix_crypto_machine_is_secret_storage_open(self->machine)
				                 ? "Could not keep a device for offline messages on the server"
				                 : "Could not keep a device for offline messages on the server: "
				                   "unlock with your recovery key first");
		}
		else
		{
			self->dehydrate_failed = FALSE;
			self->rehydrate_failures = 0;
		}
		self->dehydrate_again = FALSE;
		refresh_state(self);
		if (device_id == NULL && !self->dehydrate_failed)
			dehydration_run(self);
	}
	g_object_unref(self);
}

static void
on_rehydrated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeSecurityCenter *self;
	g_autoptr(GError) error = NULL;
	guint count;

	self = LATTICE_SECURITY_CENTER(user_data);
	count = matrix_crypto_machine_rehydrate_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	if ((gpointer)source != (gpointer)self->machine)
	{
		g_object_unref(self);
		return;
	}
	self->dehydrating = FALSE;
	if (error != NULL && rehydrate_may_pass(error))
	{
		g_autofree gchar *line = describe_error(error);

		/* The device on the server still holds keys nobody has read: ask
		 * again later, and until then dehydration_run() makes no new one,
		 * which would replace it. */
		g_message("rehydration: %s; trying again", line);
		retry_dehydration(self);
	}
	else if (matrix_crypto_machine_get_dehydrated_device_state(self->machine) == MATRIX_DEHYDRATED_DEVICE_STATE_NO_KEY)
	{
		/* try again once an unlock (or a new recovery setup) brought the key */
		self->rehydrate_wait = TRUE;
	}
	else if (error != NULL)
	{
		g_autofree gchar *line = describe_error(error);

		g_message("rehydration: %s", line);
		self->rehydrate_done = TRUE;
	}
	else
	{
		self->rehydrate_done = TRUE;
		self->rehydrated = count;
		if (count > 0)
		{
			g_autofree gchar *line = g_strdup_printf(count == 1
			                                         ? "Received %u key sent while you were offline"
			                                         : "Received %u keys sent while you were offline", count);

			set_status(self, line);
		}
	}
	refresh_state(self);
	dehydration_run(self);
	g_object_unref(self);
}

/*
 * on_dehydrated_deleted:
 *
 * The background delete after security.dehydrated_device went off.  A
 * failure is a status line; the key is kept (the user did not ask to
 * forget it), so turning the option on again reuses it.
 */
static void
on_dehydrated_deleted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeSecurityCenter *self;
	g_autoptr(GError) error = NULL;

	self = LATTICE_SECURITY_CENTER(user_data);
	if (!matrix_crypto_machine_delete_dehydrated_device_finish(MATRIX_CRYPTO_MACHINE(source), result, &error))
	{
		g_autofree gchar *line = describe_error(error);

		g_message("deleting the dehydrated device: %s", line);
		if ((gpointer)source == (gpointer)self->machine)
			set_status(self, "Could not delete the device for offline messages from the server");
	}
	else if ((gpointer)source == (gpointer)self->machine)
		set_status(self, "The device for offline messages was deleted from the server");
	if ((gpointer)source == (gpointer)self->machine)
	{
		self->dehydrating = FALSE;
		refresh_state(self);
		dehydration_run(self);
	}
	g_object_unref(self);
}

/*
 * dehydration_run:
 *
 * The background part of MSC3814, never more than one step at a time:
 * after a fresh sign-in (and again after an unlock if the key was
 * missing), and before a start's first new device replaces the one on the
 * server, import what the dehydrated device received (tried again while
 * the server cannot answer, and nothing replaces it meanwhile); with
 * security.dehydrated_device on and cross-signing and secret storage in
 * place, make sure one exists.  The key stays inside matrix-glib.
 */
static void
dehydration_run(
	LatticeSecurityCenter *self
){
	if (self->demo || self->dehydrating || self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
		return;
	if (self->rehydrate_retry != 0)
	{
		update_dehydrated(self);
		return;
	}
	if ((self->new_login || dehydration_wanted(self)) && !self->rehydrate_done && !self->rehydrate_wait)
	{
		self->dehydrating = TRUE;
		matrix_crypto_machine_rehydrate_async(self->machine, self->cancellable, on_rehydrated, g_object_ref(self));
		return;
	}
	if (self->dehydrate_delete && !dehydration_wanted(self))
	{
		self->dehydrate_delete = FALSE;
		self->dehydrating = TRUE;
		matrix_crypto_machine_delete_dehydrated_device_async(self->machine, FALSE, self->cancellable,
		                                                     on_dehydrated_deleted, g_object_ref(self));
		return;
	}
	if (dehydration_wanted(self) && !self->dehydrate_failed &&
	    matrix_crypto_machine_has_cross_signing_keys(self->machine) && self->secret_storage &&
	    matrix_crypto_machine_get_dehydrated_device_state(self->machine) != MATRIX_DEHYDRATED_DEVICE_STATE_ACTIVE)
	{
		self->dehydrating = TRUE;
		matrix_crypto_machine_create_dehydrated_device_async(self->machine, self->cancellable, on_dehydrated_created,
		                                                     g_object_ref(self));
		return;
	}
	update_dehydrated(self);
}

static void
on_dehydration_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeSecurityCenter *self;

	self = LATTICE_SECURITY_CENTER(user_data);
	self->dehydrate_failed = FALSE;
	/* turned off: the server's dehydrated device goes (the key stays) */
	self->dehydrate_delete = !dehydration_wanted(self);
	dehydration_run(self);
	update_dehydrated(self);
}

/*
 * lattice_security_center_set_new_login_internal:
 *
 * The account signed in afresh (not a restored session): once the
 * machine runs, the dehydrated device's keys are imported.
 */
void
lattice_security_center_set_new_login_internal(
	LatticeSecurityCenter *self
){
	self->new_login = TRUE;
	self->rehydrate_done = FALSE;
	self->rehydrate_failures = 0;
}

/*
 * settle_own_identity:
 *
 * Our own identity changed and this session trusts the new one: we made it
 * (a reset), or verified it with another session or the recovery key.  The
 * "identity changed" mark has said what it had to; left there it would turn
 * every encrypted room red, and hide a contact's real change.  One that is
 * not verified keeps it: a homeserver could have put it there.
 */
static void
settle_own_identity(
	LatticeSecurityCenter *self,
	MatrixUserIdentity    *identity
){
	g_autoptr(GError) error = NULL;

	if (identity == NULL || !matrix_user_identity_has_changed(identity) || !matrix_user_identity_is_verified(identity))
		return;
	if (!matrix_crypto_machine_acknowledge_identity_change(self->machine, self->user_id, &error))
		g_message("the own identity's change: %s", error->message);
}

/*
 * update_key_storage:
 *
 * Whether the recovery key opens the backup.  A write of this run said so;
 * else only its absence is certain: a storage without any backup key.  A
 * key that is there may be an older backup's, which nobody can tell while
 * the storage is locked.
 */
static void
update_key_storage(
	LatticeSecurityCenter *self
){
	LatticeBackupKeyStorage state = LATTICE_BACKUP_KEY_STORAGE_UNKNOWN;

	if (self->backup == LATTICE_KEY_BACKUP_ENABLED)
	{
		state = self->key_told;
		if (state == LATTICE_BACKUP_KEY_STORAGE_UNKNOWN && self->client != NULL && self->secret_storage)
		{
			JsonObject *storage = matrix_client_get_account_data(self->client, "m.secret_storage.default_key");
			JsonObject *key = matrix_client_get_account_data(self->client, MATRIX_SECRET_MEGOLM_BACKUP);

			if (storage != NULL && (key == NULL || !json_object_has_member(key, "encrypted")))
				state = LATTICE_BACKUP_KEY_STORAGE_NOT_STORED;
		}
		else if (state == LATTICE_BACKUP_KEY_STORAGE_UNKNOWN && !self->secret_storage)
			state = LATTICE_BACKUP_KEY_STORAGE_NOT_STORED;
	}
	if (state == self->key_storage)
		return;
	self->key_storage = state;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_BACKUP_KEY_STORAGE]);
}

/* How long this session may be without its owner's signature: right after
 * it was verified the signature is on its way. */
#define UNSIGNED_GRACE_S (60)

static gboolean
on_still_unsigned(
	gpointer user_data
){
	LatticeSecurityCenter *self = LATTICE_SECURITY_CENTER(user_data);

	self->unsigned_timer = 0;
	self->own_unsigned = TRUE;
	g_message("this session trusts the account, but the server has no signature of the account for it: "
	          "others do not send it their keys");
	/* the sessions verified with may have been away when they were asked */
	if (self->machine != NULL && !matrix_crypto_machine_has_cross_signing_keys(self->machine))
	{
		g_autoptr(GError) error = NULL;

		if (!matrix_crypto_machine_request_secrets(self->machine, &error))
			g_debug("secret request of an unsigned session: %s", error->message);
	}
	refresh_state(self);
	rebuild_devices(self, self->user_id);
	return G_SOURCE_REMOVE;
}

/*
 * check_own_signature:
 *
 * Trusting the account's identity is only this session's half.  Others
 * see the session as verified by the signature the account's self-signing
 * key put on it; without one, a sender who gives keys to verified
 * sessions only withholds them here, and everything they write is read
 * with keys from the backup ("sender not confirmed").
 *
 * Returns: %TRUE when this session has been unsigned for longer than the
 *   signature may take
 */
static gboolean
check_own_signature(
	LatticeSecurityCenter *self
){
	MatrixDevice *device = NULL;

	if (self->own_queried)
		device = matrix_crypto_machine_get_device(self->machine, self->user_id, self->device_id);
	if (device == NULL || matrix_device_is_signed_by_owner(device))
	{
		g_clear_handle_id(&self->unsigned_timer, g_source_remove);
		self->own_unsigned = FALSE;
	}
	else if (!self->own_unsigned && self->unsigned_timer == 0)
	{
		/* the test suite does not wait that long */
		const gchar *test_ms = g_getenv("LATTICE_TEST_UNSIGNED_MS");
		guint64 ms = test_ms != NULL ? g_ascii_strtoull(test_ms, NULL, 10) : 0;

		self->unsigned_timer = ms > 0 ? g_timeout_add((guint)MIN(ms, UNSIGNED_GRACE_S * 1000), on_still_unsigned, self)
		                              : g_timeout_add_seconds(UNSIGNED_GRACE_S, on_still_unsigned, self);
	}
	return self->own_unsigned;
}

/*
 * refresh_state:
 *
 * Recomputes the status properties from the machine and the client and
 * notifies the ones that changed.
 */
static void
refresh_state(
	LatticeSecurityCenter *self
){
	LatticeCrossSigningState cs;
	LatticeKeyBackupState backup;
	gboolean keys;
	gboolean storage;
	const gchar *version;

	if (self->demo || self->machine == NULL)
		return;
	cs = LATTICE_CROSS_SIGNING_UNKNOWN;
	keys = FALSE;
	if (matrix_crypto_machine_is_ready(self->machine))
	{
		MatrixUserIdentity *identity;

		identity = matrix_crypto_machine_get_user_identity(self->machine, self->user_id);
		settle_own_identity(self, identity);
		if (identity != NULL && matrix_user_identity_get_master_key(identity) != NULL)
		{
			gboolean trusted = matrix_user_identity_is_verified(identity);

			/* trusted by this session, but not known to be ours by others:
			 * verifying it again is what signs it */
			cs = trusted && !check_own_signature(self) ? LATTICE_CROSS_SIGNING_TRUSTED
			                                                    : LATTICE_CROSS_SIGNING_UNTRUSTED;
		}
		else if (self->own_queried)
			cs = LATTICE_CROSS_SIGNING_NOT_SET_UP;
		keys = matrix_crypto_machine_has_cross_signing_keys(self->machine);
	}
	storage = self->secret_storage;
	if (self->client != NULL)
	{
		JsonObject *data = matrix_client_get_account_data(self->client, "m.secret_storage.default_key");

		if (data != NULL && json_object_has_member(data, "key"))
			storage = TRUE;
	}
	backup = map_backup(matrix_crypto_machine_get_key_backup_state(self->machine));
	version = matrix_crypto_machine_get_key_backup_version(self->machine);

	if (cs != self->cross_signing)
	{
		self->cross_signing = cs;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CROSS_SIGNING]);
	}
	if (keys != self->has_keys)
	{
		self->has_keys = keys;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_CROSS_SIGNING_KEYS]);
	}
	if (storage != self->secret_storage)
	{
		self->secret_storage = storage;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_SECRET_STORAGE]);
	}
	if (g_strcmp0(version, self->backup_version) != 0)
	{
		/* another backup: what was said of the last one's key is over */
		if (self->backup_version != NULL)
			self->key_told = LATTICE_BACKUP_KEY_STORAGE_UNKNOWN;
		g_free(self->backup_version);
		self->backup_version = g_strdup(version);
	}
	if (backup != self->backup)
	{
		self->backup = backup;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_KEY_BACKUP]);
	}
	update_key_storage(self);
	update_dehydrated(self);
}

/*
 * lattice_security_center_data_restored_internal:
 *
 * The account data came from the store (whether there is secret storage,
 * whether it has the backup's key).  Nothing signals that: until the
 * account data next changed, a restarted lattice said the account had no
 * recovery key.
 */
void
lattice_security_center_data_restored_internal(
	LatticeSecurityCenter *self
){
	refresh_state(self);
	dehydration_run(self);
}

static void
on_machine_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	refresh_state(LATTICE_SECURITY_CENTER(user_data));
}

static void
on_devices_changed(
	MatrixCryptoMachine *machine,
	const gchar         *user_id,
	gpointer             user_data
){
	LatticeSecurityCenter *self;

	self = LATTICE_SECURITY_CENTER(user_data);
	if (g_strcmp0(user_id, self->user_id) == 0)
		self->own_queried = TRUE;
	rebuild_devices(self, user_id);
	refresh_state(self);
	g_signal_emit(self, signals[SIGNAL_DEVICES_CHANGED], 0, user_id);
}

static void
on_identity_changed(
	MatrixCryptoMachine *machine,
	const gchar         *user_id,
	gboolean             was_verified,
	gpointer             user_data
){
	LatticeSecurityCenter *self;

	self = LATTICE_SECURITY_CENTER(user_data);
	refresh_state(self);
	g_signal_emit(self, signals[SIGNAL_IDENTITY_CHANGED], 0, user_id, was_verified);
}

static void
on_account_data(
	MatrixClient *client,
	const gchar  *event_type,
	gpointer      user_data
){
	if (event_type != NULL && (g_str_has_prefix(event_type, "m.secret_storage") ||
	                           strcmp(event_type, MATRIX_SECRET_MEGOLM_BACKUP) == 0))
		refresh_state(LATTICE_SECURITY_CENTER(user_data));
}

/* ── verification sessions ───────────────────────────────────────────── */

/* The other user's display name from any shared room, or NULL. */
static gchar *
name_of(
	LatticeSecurityCenter *self,
	const gchar           *user_id
){
	GListModel *rooms;
	guint i;

	if (self->client == NULL)
		return NULL;
	rooms = matrix_client_get_rooms(self->client);
	for (i = 0; rooms != NULL && i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);
		MatrixRoomMember *member = matrix_room_get_member(room, user_id);

		if (member != NULL && matrix_room_member_get_display_name(member) != NULL)
			return g_strdup(matrix_room_member_get_display_name(member));
	}
	return NULL;
}

/*
 * update_plaintext_verification:
 *
 * security.verify_unencrypted takes unencrypted answers from everybody.
 * security.verify_unencrypted_users names people, but matrix-glib knows
 * one switch for all.  So with a list the switch is on only while a
 * verification is open and everybody who has one open is listed: nobody
 * else's answers are taken without encryption because of an entry there.
 */
static void
update_plaintext_verification(
	LatticeSecurityCenter *self
){
	g_auto(GStrv) allowed = NULL;
	gboolean allow;
	guint n;
	guint i;

	if (self->machine == NULL)
		return;
	if (self->config != NULL && lattice_config_get_boolean(self->config, "security.verify_unencrypted"))
	{
		matrix_crypto_machine_set_verification_allow_plaintext(self->machine, TRUE);
		return;
	}
	if (self->config != NULL)
		allowed = lattice_config_get_string_list(self->config, "security.verify_unencrypted_users");
	n = g_list_model_get_n_items(G_LIST_MODEL(self->sessions));
	allow = allowed != NULL && n > 0;
	for (i = 0; allow && i < n; i++)
	{
		g_autoptr(LatticeVerificationSession) session = g_list_model_get_item(G_LIST_MODEL(self->sessions), i);

		allow = g_strv_contains((const gchar * const *)allowed,
		                        lattice_verification_session_get_other_user_id(session));
	}
	matrix_crypto_machine_set_verification_allow_plaintext(self->machine, allow);
}

static void
on_verify_unencrypted_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	(void)key;
	update_plaintext_verification(LATTICE_SECURITY_CENTER(user_data));
}

static void
on_session_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeSecurityCenter *self;
	LatticeVerificationSession *session;
	guint position;

	self = LATTICE_SECURITY_CENTER(user_data);
	session = LATTICE_VERIFICATION_SESSION(object);
	if (lattice_verification_session_get_state(session) == LATTICE_VERIFICATION_STATE_DONE)
	{
		/* a verified own session can send us the secrets we lack */
		if (lattice_verification_session_get_is_self(session) && self->machine != NULL && !self->has_keys)
		{
			g_autoptr(GError) error = NULL;

			if (!matrix_crypto_machine_request_secrets(self->machine, &error))
				g_debug("secret request after verification: %s", error->message);
		}
		refresh_state(self);
		rebuild_devices(self, lattice_verification_session_get_other_user_id(session));
		g_signal_emit(self, signals[SIGNAL_DEVICES_CHANGED], 0, lattice_verification_session_get_other_user_id(session));
	}
	if (lattice_verification_session_is_finished(session) &&
	    g_list_store_find(self->sessions, session, &position))
	{
		g_signal_handlers_disconnect_by_func(session, on_session_state, self);
		g_list_store_remove(self->sessions, position);
		update_plaintext_verification(self);
	}
}

static LatticeVerificationSession *
track_session(
	LatticeSecurityCenter     *self,
	MatrixVerificationRequest *request
){
	LatticeVerificationSession *session;
	g_autofree gchar *name = NULL;

	name = name_of(self, matrix_verification_request_get_other_user_id(request));
	session = lattice_verification_session_new_internal(request, self->user_id, name);
	/* verifying someone else is published only with the cross-signing
	 * keys on this session (lattice-verification-session.c says so) */
	lattice_verification_session_set_can_publish_internal(session,
	                                                      matrix_crypto_machine_has_cross_signing_keys(self->machine));
	g_list_store_append(self->sessions, session);
	g_signal_connect_object(session, "notify::state", G_CALLBACK(on_session_state), self, 0);
	update_plaintext_verification(self);
	return session;
}

static void
on_verification_request(
	MatrixCryptoMachine       *machine,
	MatrixVerificationRequest *request,
	gpointer                   user_data
){
	LatticeSecurityCenter *self;
	g_autoptr(LatticeVerificationSession) session = NULL;

	self = LATTICE_SECURITY_CENTER(user_data);
	session = g_object_ref(track_session(self, request));
	g_signal_emit(self, signals[SIGNAL_VERIFICATION_REQUESTED], 0, session);
}

/* ── restoring by itself ─────────────────────────────────────────────── */

/* The automatic restore ended: its outcome is already on the status line. */
static void
on_auto_restored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_security_center_finish(LATTICE_SECURITY_CENTER(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
	    !g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT))
		g_warning("restoring the key backup by itself: %s", error->message);
}

/* Starts the automatic restore now, or marks it pending while busy. */
static void
auto_restore(
	LatticeSecurityCenter *self
){
	LatticeConfig *config = center_config(self);

	if (config != NULL && !lattice_config_get_boolean(config, "security.key_backup_auto_restore"))
		return;
	if (self->busy || self->restoring)
	{
		self->restore_pending = TRUE;
		return;
	}
	self->restore_pending = FALSE;
	lattice_security_center_restore_backup_async(self, NULL, self->cancellable, on_auto_restored, NULL);
}

static gboolean
auto_restore_idle(
	gpointer user_data
){
	LatticeSecurityCenter *self = user_data;

	self->restore_idle = 0;
	if (self->restore_pending && self->machine != NULL)
		auto_restore(self);
	return G_SOURCE_REMOVE;
}

/*
 * on_backup_key_received:
 *
 * This device now holds the key backup's key it did not hold: after
 * verifying with another session (sent over m.secret.send), or unlocked
 * from secret storage.  Restore the backup, so history from before this
 * device reads, unless security.key_backup_auto_restore is off.  An
 * unlock restores by itself: it is busy then, and its restore clears
 * the pending mark when it succeeds.
 */
static void
on_backup_key_received(
	MatrixCryptoMachine *machine,
	gpointer             user_data
){
	(void)machine;
	auto_restore(LATTICE_SECURITY_CENTER(user_data));
}

/* matrix-glib asks the backup for one missing key: tell the frontends */
static void
on_backup_lookup_changed(
	MatrixCryptoMachine *machine,
	const gchar         *room_id,
	const gchar         *session_id,
	gpointer             user_data
){
	(void)machine;
	g_signal_emit(user_data, signals[SIGNAL_BACKUP_LOOKUP_CHANGED], 0, room_id, session_id);
}

/* ── bind / unbind ───────────────────────────────────────────────────── */

/*
 * lattice_security_center_bind_internal:
 *
 * The account signed in: follow @machine (possibly not started yet).
 */
void
lattice_security_center_bind_internal(
	LatticeSecurityCenter *self,
	MatrixClient          *client,
	MatrixCryptoMachine   *machine
){
	gboolean new_login;

	/* unbinding forgets the fresh-sign-in mark; it belongs to this binding */
	new_login = self->new_login;
	lattice_security_center_unbind_internal(self);
	self->new_login = new_login;
	self->client = g_object_ref(client);
	self->machine = g_object_ref(machine);
	self->cancellable = g_cancellable_new();
	g_free(self->user_id);
	self->user_id = g_strdup(matrix_client_get_user_id(client));
	g_free(self->device_id);
	self->device_id = g_strdup(matrix_client_get_device_id(client));
	self->ready_id = g_signal_connect(machine, "notify::ready", G_CALLBACK(on_machine_notify), self);
	self->backup_id = g_signal_connect(machine, "notify::key-backup-state", G_CALLBACK(on_machine_notify), self);
	self->devices_id = g_signal_connect(machine, "devices-changed", G_CALLBACK(on_devices_changed), self);
	self->identity_id = g_signal_connect(machine, "identity-changed", G_CALLBACK(on_identity_changed), self);
	self->request_id = g_signal_connect(machine, "verification-request", G_CALLBACK(on_verification_request), self);
	self->backup_key_id = g_signal_connect(machine, "backup-key-received", G_CALLBACK(on_backup_key_received), self);
	self->lookup_id = g_signal_connect(machine, "backup-lookup-changed", G_CALLBACK(on_backup_lookup_changed), self);
	self->account_data_id = g_signal_connect(client, "account-data-changed", G_CALLBACK(on_account_data), self);
	if (center_config(self) != NULL)
	{
		self->config = g_object_ref(center_config(self));
		self->config_id = g_signal_connect(self->config, "changed::security.dehydrated_device",
		                                   G_CALLBACK(on_dehydration_option), self);
		self->verify_config_id = g_signal_connect(self->config, "changed::security.verify_unencrypted",
		                                          G_CALLBACK(on_verify_unencrypted_option), self);
		self->verify_users_id = g_signal_connect(self->config, "changed::security.verify_unencrypted_users",
		                                         G_CALLBACK(on_verify_unencrypted_option), self);
		update_plaintext_verification(self);
	}
	self->dehydrate_failed = FALSE;
	self->dehydrate_again = FALSE;
	lattice_security_center_set_crypto_state_internal(self, LATTICE_CRYPTO_STATE_STARTING, NULL);
}

/*
 * lattice_security_center_set_crypto_state_internal:
 *
 * The account reports how starting the machine went.
 */
void
lattice_security_center_set_crypto_state_internal(
	LatticeSecurityCenter *self,
	LatticeCryptoState     state,
	const gchar           *error
){
	if (state == LATTICE_CRYPTO_STATE_READY && self->machine != NULL)
	{
		g_free(self->fingerprint);
		self->fingerprint = group_key(matrix_crypto_machine_get_ed25519_key(self->machine));
	}
	if (g_strcmp0(self->crypto_error, error) != 0)
	{
		g_free(self->crypto_error);
		self->crypto_error = g_strdup(error);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CRYPTO_ERROR]);
	}
	if (self->crypto_state != state)
	{
		self->crypto_state = state;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CRYPTO_STATE]);
	}
	refresh_state(self);
	if (state == LATTICE_CRYPTO_STATE_READY)
	{
		rebuild_devices(self, self->user_id);
		dehydration_run(self);
	}
}

/*
 * lattice_security_center_unbind_internal:
 *
 * Signed out: drop the machine; sessions are cancelled and forgotten.
 */
void
lattice_security_center_unbind_internal(
	LatticeSecurityCenter *self
){
	guint i;

	g_clear_handle_id(&self->restore_idle, g_source_remove);
	g_clear_handle_id(&self->rehydrate_retry, g_source_remove);
	g_clear_handle_id(&self->unsigned_timer, g_source_remove);
	self->own_unsigned = FALSE;
	self->rehydrate_failures = 0;
	self->restore_pending = FALSE;
	self->key_told = LATTICE_BACKUP_KEY_STORAGE_UNKNOWN;
	g_clear_pointer(&self->backup_version, g_free);
	if (self->cancellable != NULL)
	{
		g_cancellable_cancel(self->cancellable);
		g_clear_object(&self->cancellable);
	}
	/* a restore in flight stops at its next step (its task holds us) */
	if (self->restore_cancellable != NULL)
		g_cancellable_cancel(self->restore_cancellable);
	for (i = 0; self->sessions != NULL && i < g_list_model_get_n_items(G_LIST_MODEL(self->sessions)); i++)
	{
		g_autoptr(LatticeVerificationSession) session = g_list_model_get_item(G_LIST_MODEL(self->sessions), i);

		g_signal_handlers_disconnect_by_func(session, on_session_state, self);
	}
	if (self->sessions != NULL)
		g_list_store_remove_all(self->sessions);
	if (self->machine != NULL)
	{
		matrix_crypto_machine_set_verification_allow_plaintext(self->machine, FALSE);
		g_clear_signal_handler(&self->ready_id, self->machine);
		g_clear_signal_handler(&self->backup_id, self->machine);
		g_clear_signal_handler(&self->devices_id, self->machine);
		g_clear_signal_handler(&self->identity_id, self->machine);
		g_clear_signal_handler(&self->request_id, self->machine);
		g_clear_signal_handler(&self->backup_key_id, self->machine);
		g_clear_signal_handler(&self->lookup_id, self->machine);
		g_clear_object(&self->machine);
	}
	if (self->client != NULL)
	{
		g_clear_signal_handler(&self->account_data_id, self->client);
		g_clear_object(&self->client);
	}
	g_clear_pointer(&self->server_devices, g_hash_table_unref);
	if (self->devices != NULL)
		g_hash_table_remove_all(self->devices);
	self->own_queried = FALSE;
	if (self->config != NULL)
	{
		g_clear_signal_handler(&self->config_id, self->config);
		g_clear_signal_handler(&self->verify_config_id, self->config);
		g_clear_signal_handler(&self->verify_users_id, self->config);
		g_clear_object(&self->config);
	}
	self->new_login = FALSE;
	self->rehydrate_done = FALSE;
	self->rehydrate_wait = FALSE;
	self->dehydrating = FALSE;
	self->rehydrated = 0;
	update_dehydrated(self);
	if (!self->demo && self->crypto_state != LATTICE_CRYPTO_STATE_UNAVAILABLE)
	{
		self->crypto_state = LATTICE_CRYPTO_STATE_UNAVAILABLE;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CRYPTO_STATE]);
		self->cross_signing = LATTICE_CROSS_SIGNING_UNKNOWN;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CROSS_SIGNING]);
		self->backup = LATTICE_KEY_BACKUP_UNKNOWN;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_KEY_BACKUP]);
		update_key_storage(self);
	}
}

/*
 * lattice_security_center_get_machine_internal:
 *
 * The bound machine, or NULL.
 */
MatrixCryptoMachine *
lattice_security_center_get_machine_internal(
	LatticeSecurityCenter *self
){
	if (self == NULL || self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
		return NULL;
	return self->machine;
}

/* ── devices ─────────────────────────────────────────────────────────── */

/*
 * ServerDevice:
 *
 * The homeserver's record of one own device (GET /devices through
 * matrix-glib): its name and last activity.
 */
typedef struct
{
	gchar  *name;
	gint64  last_seen;
} ServerDevice;

static void
server_device_free(
	gpointer data
){
	ServerDevice *record;

	record = data;
	g_free(record->name);
	g_free(record);
}

/* The server's record of own device @device_id, or NULL. */
static ServerDevice *
server_device(
	LatticeSecurityCenter *self,
	const gchar           *device_id
){
	if (self->server_devices == NULL || device_id == NULL)
		return NULL;
	return g_hash_table_lookup(self->server_devices, device_id);
}

/* Current session first, then by last activity, then by id. */
static gint
compare_devices(
	gconstpointer a,
	gconstpointer b,
	gpointer      user_data
){
	LatticeDevice *da = LATTICE_DEVICE((gpointer)a);
	LatticeDevice *db = LATTICE_DEVICE((gpointer)b);

	if (lattice_device_get_is_current(da) != lattice_device_get_is_current(db))
		return lattice_device_get_is_current(da) ? -1 : 1;
	if (lattice_device_get_last_seen(da) != lattice_device_get_last_seen(db))
		return lattice_device_get_last_seen(da) > lattice_device_get_last_seen(db) ? -1 : 1;
	return g_strcmp0(lattice_device_get_device_id(da), lattice_device_get_device_id(db));
}

static GListStore *
devices_store(
	LatticeSecurityCenter *self,
	const gchar           *user_id
){
	GListStore *store;

	store = g_hash_table_lookup(self->devices, user_id);
	if (store == NULL)
	{
		store = g_list_store_new(LATTICE_TYPE_DEVICE);
		g_hash_table_insert(self->devices, g_strdup(user_id), store);
	}
	return store;
}

/*
 * rebuild_devices:
 *
 * The list for @user_id from the machine's snapshot; for the own user the
 * homeserver's device list adds names, last activity and sessions without
 * keys.  The store is spliced in one go (one items-changed).
 */
static void
rebuild_devices(
	LatticeSecurityCenter *self,
	const gchar           *user_id
){
	GListStore *store;
	g_autoptr(GPtrArray) fresh = NULL;
	g_autoptr(GListModel) known = NULL;
	g_autoptr(GHashTable) seen = NULL;
	gboolean own;
	guint i;

	if (self->demo || user_id == NULL || self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
		return;
	own = g_strcmp0(user_id, self->user_id) == 0;
	store = devices_store(self, user_id);
	fresh = g_ptr_array_new_with_free_func(g_object_unref);
	seen = g_hash_table_new(g_str_hash, g_str_equal);
	known = matrix_crypto_machine_get_devices(self->machine, user_id);
	for (i = 0; known != NULL && i < g_list_model_get_n_items(known); i++)
	{
		g_autoptr(MatrixDevice) device = g_list_model_get_item(known, i);
		ServerDevice *record;
		const gchar *name;
		gboolean current;

		/* the dehydrated device is not a session anyone uses: not listed */
		if (matrix_device_is_dehydrated(device))
			continue;
		record = own ? server_device(self, matrix_device_get_device_id(device)) : NULL;
		name = (record != NULL && record->name != NULL) ? record->name : matrix_device_get_display_name(device);
		/* this session: "verified" means cross-signed, as the summary says
		 * (matrix-glib trusts its own device locally, which made the list
		 * show a check mark next to "this session" while the line above it
		 * said "not verified") */
		current = own && g_strcmp0(matrix_device_get_device_id(device), self->device_id) == 0;
		g_ptr_array_add(fresh, lattice_device_new_internal(
			user_id, matrix_device_get_device_id(device), name, matrix_device_get_ed25519_key(device),
			record != NULL ? record->last_seen : 0,
			current ? lattice_security_center_get_cross_signing(self) == LATTICE_CROSS_SIGNING_TRUSTED
			        : matrix_device_is_verified(device),
			matrix_device_get_local_trust(device) == MATRIX_DEVICE_LOCAL_TRUST_VERIFIED,
			matrix_device_is_blocked(device), current));
		g_hash_table_add(seen, (gpointer)matrix_device_get_device_id(device));
	}
	/* own sessions the server lists that published no keys */
	if (own && self->server_devices != NULL)
	{
		GHashTableIter iter;
		gpointer key;
		gpointer value;

		g_hash_table_iter_init(&iter, self->server_devices);
		while (g_hash_table_iter_next(&iter, &key, &value))
		{
			ServerDevice *record = value;

			if (g_hash_table_contains(seen, key) || g_strcmp0(key, matrix_crypto_machine_get_dehydrated_device_id(self->machine)) == 0)
				continue;
			g_ptr_array_add(fresh, lattice_device_new_internal(
				user_id, key, record->name, NULL, record->last_seen, FALSE, FALSE, FALSE,
				g_strcmp0(key, self->device_id) == 0));
		}
	}
	g_ptr_array_sort_values_with_data(fresh, compare_devices, NULL);
	g_list_store_splice(store, 0, g_list_model_get_n_items(G_LIST_MODEL(store)), fresh->pdata, fresh->len);
}

static gchar *squeeze_key(const gchar *typed);
static void restore_publish(LatticeSecurityCenter *self, gboolean restoring, guint total, guint imported, guint failed,
                            gdouble fraction);

/* ── a client of the daemon ──────────────────────────────────────────── */

/* The daemon's side of the account, or NULL when it is this process's. */
static LatticeRemoteAccount *
remote_of(
	LatticeSecurityCenter *self
){
	return self->account != NULL ? lattice_account_get_remote_internal(self->account) : NULL;
}

/* An operation the daemon does: lattice_security_center_finish(). */
static void
remote_run(
	LatticeSecurityCenter *self,
	const gchar           *method,
	JsonObject            *params,
	gpointer               tag,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task = g_task_new(self, cancellable, callback, user_data);

	g_task_set_source_tag(task, tag);
	lattice_remote_account_run(remote_of(self), method, params, task);
}

/* The device is gone from the server: the option is off here too, as the
 * daemon turned it off for itself.  Not before: the daemon would hear of
 * the option and delete the device on its own meanwhile. */
static gpointer
read_dehydrated_gone(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	LatticeConfig *config = center_config(g_task_get_source_object(task));
	g_autoptr(GError) option = NULL;

	(void)reply;
	(void)error;
	if (config != NULL && !lattice_config_set_boolean(config, "security.dehydrated_device", FALSE, &option))
		g_message("turning security.dehydrated_device off: %s", option->message);
	return NULL;
}

static void
take_devices(
	LatticeSecurityCenter *self,
	JsonObject            *params
){
	const gchar *user_id = lattice_ipc_get_string(params, "user_id");
	JsonArray *list = lattice_ipc_get_array(params, "devices");
	g_autoptr(GPtrArray) fresh = NULL;
	GListStore *store;
	guint i;

	if (user_id == NULL || list == NULL)
		return;
	fresh = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		g_autofree gchar *key = NULL;

		if (o == NULL || lattice_ipc_get_string(o, "device_id") == NULL)
			continue;
		if (lattice_ipc_get_string(o, "fingerprint") != NULL)
			key = squeeze_key(lattice_ipc_get_string(o, "fingerprint"));
		g_ptr_array_add(fresh, lattice_device_new_internal(
			user_id, lattice_ipc_get_string(o, "device_id"), lattice_ipc_get_string(o, "name"), key,
			lattice_ipc_get_int(o, "last_seen", 0), lattice_ipc_get_bool(o, "verified"),
			lattice_ipc_get_bool(o, "locally_verified"), lattice_ipc_get_bool(o, "blocked"),
			lattice_ipc_get_bool(o, "current")));
	}
	g_hash_table_replace(self->remote_trust, g_strdup(user_id),
	                     GINT_TO_POINTER(lattice_ipc_get_enum(params, "trust", LATTICE_TYPE_TRUST_LEVEL,
	                                                          LATTICE_TRUST_LEVEL_NONE)));
	store = devices_store(self, user_id);
	g_list_store_splice(store, 0, g_list_model_get_n_items(G_LIST_MODEL(store)), fresh->pdata, fresh->len);
	g_signal_emit(self, signals[SIGNAL_DEVICES_CHANGED], 0, user_id);
}

static void
on_remote_devices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(GError) error = NULL;

	(void)user_data;
	reply = g_task_propagate_pointer(G_TASK(result), &error);
	if (reply != NULL)
		take_devices(LATTICE_SECURITY_CENTER(source), reply);
	else
		g_debug("sessions from the daemon: %s", error->message);
}

/* Once asked, the daemon goes on telling (security.devices). */
static void
remote_ask_devices(
	LatticeSecurityCenter *self,
	const gchar           *user_id
){
	JsonObject *params;

	if (*user_id == '\0')
		return;
	params = json_object_new();
	lattice_ipc_set_string(params, "user_id", user_id);
	lattice_remote_account_run_object(remote_of(self), "security.devices", params,
	                                  g_task_new(self, NULL, on_remote_devices, NULL));
}

/* It is over: it leaves the list, as it does without a daemon. */
static void
on_remote_session_state(
	GObject    *session,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeSecurityCenter *self = user_data;
	guint position;

	(void)pspec;
	if (!lattice_verification_session_is_finished(LATTICE_VERIFICATION_SESSION(session)))
		return;
	g_signal_handlers_disconnect_by_func(session, on_remote_session_state, self);
	if (g_list_store_find(self->sessions, session, &position))
		g_list_store_remove(self->sessions, position);
}

static LatticeVerificationSession *
remote_track(
	LatticeSecurityCenter *self,
	const gchar           *id,
	const gchar           *user_id,
	const gchar           *device_id
){
	LatticeVerificationSession *session;

	session = lattice_verification_session_new_remote_internal(self->account, id, self->user_id, user_id, device_id);
	g_list_store_append(self->sessions, session);
	g_signal_connect_object(session, "notify::state", G_CALLBACK(on_remote_session_state), self, 0);
	return session;
}

static LatticeVerificationSession *
remote_find_session(
	LatticeSecurityCenter *self,
	const gchar           *id
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->sessions)); i++)
	{
		LatticeVerificationSession *session = g_list_model_get_item(G_LIST_MODEL(self->sessions), i);

		if (g_strcmp0(lattice_verification_session_get_id_internal(session), id) == 0)
			return session;
		g_object_unref(session);
	}
	return NULL;
}

static void
take_session(
	LatticeSecurityCenter *self,
	JsonObject            *object
){
	const gchar *id = object != NULL ? lattice_ipc_get_string(object, "id") : NULL;
	const gchar *user_id = object != NULL ? lattice_ipc_get_string(object, "user_id") : NULL;
	g_autoptr(LatticeVerificationSession) session = NULL;
	gboolean fresh;

	if (id == NULL || user_id == NULL)
		return;
	session = remote_find_session(self, id);
	fresh = session == NULL;
	if (fresh)
		session = remote_track(self, id, user_id, lattice_ipc_get_string(object, "device_id"));
	lattice_verification_session_apply_json_internal(session, object);
	/* news to this user only while nobody answered it, in any client */
	if (fresh && lattice_verification_session_get_incoming(session) &&
	    lattice_verification_session_get_state(session) == LATTICE_VERIFICATION_STATE_REQUESTED)
		g_signal_emit(self, signals[SIGNAL_VERIFICATION_REQUESTED], 0, session);
}

static void
on_remote_verify(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeVerificationSession) session = user_data;
	g_autoptr(GError) error = NULL;

	(void)source;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
		lattice_verification_session_fail_internal(session, error->message);
}

/* Asks the daemon to start one.  The session is there at once; a refusal
 * is how it ends. */
static LatticeVerificationSession *
remote_verify(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	const gchar            *room_id,
	GError                **error
){
	LatticeVerificationSession *session;
	JsonObject *params;
	g_autofree gchar *id = NULL;

	if (self->crypto_state != LATTICE_CRYPTO_STATE_READY)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "end-to-end encryption is not running for this account");
		return NULL;
	}
	if (g_strcmp0(user_id, self->user_id) == 0 && g_strcmp0(device_id, self->device_id) == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "this is the current session");
		return NULL;
	}
	id = g_uuid_string_random();
	session = remote_track(self, id, user_id, device_id);
	params = json_object_new();
	lattice_ipc_set_string(params, "id", id);
	lattice_ipc_set_string(params, "user_id", user_id);
	lattice_ipc_set_string(params, "device_id", device_id);
	lattice_ipc_set_string(params, "room", room_id);
	lattice_remote_account_run(remote_of(self), "security.verify", params,
	                           g_task_new(self, NULL, on_remote_verify, g_object_ref(session)));
	return session;
}

static gboolean
remote_has_device(
	LatticeSecurityCenter *self,
	const gchar           *user_id,
	const gchar           *device_id
){
	GListModel *devices = lattice_security_center_get_devices(self, user_id);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(devices); i++)
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, i);

		if (g_strcmp0(lattice_device_get_device_id(device), device_id) == 0)
			return lattice_device_get_has_keys(device);
	}
	return FALSE;
}

/* A typo is said at once; the daemon compares again. */
static gboolean
remote_verify_manually(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	const gchar            *fingerprint,
	GError                **error
){
	GListModel *devices = lattice_security_center_get_devices(self, user_id);
	g_autofree gchar *typed = squeeze_key(fingerprint);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(devices); i++)
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, i);
		g_autofree gchar *key = NULL;
		JsonObject *params;

		if (g_strcmp0(lattice_device_get_device_id(device), device_id) != 0 ||
		    lattice_device_get_fingerprint(device) == NULL)
			continue;
		key = squeeze_key(lattice_device_get_fingerprint(device));
		if (strcmp(typed, key) != 0)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
			                    "the fingerprint does not match that session's: it was not verified");
			return FALSE;
		}
		params = json_object_new();
		lattice_ipc_set_string(params, "user_id", user_id);
		lattice_ipc_set_string(params, "device_id", device_id);
		lattice_ipc_set_string(params, "fingerprint", typed);
		lattice_remote_account_tell(remote_of(self), "security.verify_manually", params);
		return TRUE;
	}
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "that session has published no keys");
	return FALSE;
}

/* Sets @field and notifies when it is another value. */
#define TAKE(field, value, prop) \
	G_STMT_START { \
		if (self->field != (value)) \
		{ \
			self->field = (value); \
			g_object_notify_by_pspec(G_OBJECT(self), props[prop]); \
		} \
	} G_STMT_END

void
lattice_security_center_apply_remote_internal(
	LatticeSecurityCenter *self,
	JsonObject            *state
){
	const gchar *error;
	gdouble fraction;

	if (state == NULL)
		return;
	g_object_freeze_notify(G_OBJECT(self));
	g_free(self->user_id);
	self->user_id = g_strdup(lattice_ipc_get_string(state, "user_id"));
	g_free(self->device_id);
	self->device_id = g_strdup(lattice_ipc_get_string(state, "device_id"));
	g_free(self->fingerprint);
	self->fingerprint = g_strdup(lattice_ipc_get_string(state, "fingerprint"));
	g_free(self->backup_version);
	self->backup_version = g_strdup(lattice_ipc_get_string(state, "key_backup_version"));
	set_recovery_warning(self, lattice_ipc_get_string(state, "recovery_warning"));
	error = lattice_ipc_get_string(state, "crypto_error");
	if (g_strcmp0(self->crypto_error, error) != 0)
	{
		g_free(self->crypto_error);
		self->crypto_error = g_strdup(error);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CRYPTO_ERROR]);
	}
	self->rehydrated = (guint)CLAMP(lattice_ipc_get_int(state, "rehydrated", 0), 0, G_MAXINT);
	TAKE(crypto_state, (LatticeCryptoState)lattice_ipc_get_enum(state, "crypto", LATTICE_TYPE_CRYPTO_STATE,
	                                                            LATTICE_CRYPTO_STATE_UNAVAILABLE), PROP_CRYPTO_STATE);
	self->own_unsigned = lattice_ipc_get_bool(state, "unsigned");
	TAKE(cross_signing, (LatticeCrossSigningState)lattice_ipc_get_enum(state, "cross_signing",
	                                                                   LATTICE_TYPE_CROSS_SIGNING_STATE,
	                                                                   LATTICE_CROSS_SIGNING_UNKNOWN),
	     PROP_CROSS_SIGNING);
	TAKE(has_keys, lattice_ipc_get_bool(state, "has_keys"), PROP_HAS_CROSS_SIGNING_KEYS);
	TAKE(secret_storage, lattice_ipc_get_bool(state, "secret_storage"), PROP_HAS_SECRET_STORAGE);
	TAKE(backup, (LatticeKeyBackupState)lattice_ipc_get_enum(state, "key_backup", LATTICE_TYPE_KEY_BACKUP_STATE,
	                                                         LATTICE_KEY_BACKUP_UNKNOWN), PROP_KEY_BACKUP);
	TAKE(key_storage, (LatticeBackupKeyStorage)lattice_ipc_get_enum(state, "backup_key", LATTICE_TYPE_BACKUP_KEY_STORAGE,
	                                                                LATTICE_BACKUP_KEY_STORAGE_UNKNOWN),
	     PROP_BACKUP_KEY_STORAGE);
	TAKE(dehydrated, (LatticeDehydratedState)lattice_ipc_get_enum(state, "dehydrated", LATTICE_TYPE_DEHYDRATED_STATE,
	                                                              LATTICE_DEHYDRATED_UNAVAILABLE), PROP_DEHYDRATED_STATE);
	TAKE(busy, lattice_ipc_get_bool(state, "busy"), PROP_BUSY);
	TAKE(restored, (guint)CLAMP(lattice_ipc_get_int(state, "restored", 0), 0, G_MAXINT), PROP_RESTORED_KEYS);
	fraction = CLAMP(lattice_ipc_get_double(state, "restore_progress"), -1.0, 1.0);
	restore_publish(self, lattice_ipc_get_bool(state, "restoring"),
	                (guint)CLAMP(lattice_ipc_get_int(state, "restore_total", 0), 0, G_MAXINT),
	                (guint)CLAMP(lattice_ipc_get_int(state, "restore_imported", 0), 0, G_MAXINT),
	                (guint)CLAMP(lattice_ipc_get_int(state, "restore_failed", 0), 0, G_MAXINT), fraction);
	set_status(self, lattice_ipc_get_string(state, "status"));
	g_object_thaw_notify(G_OBJECT(self));
}

#undef TAKE

void
lattice_security_center_add_remote_sessions_internal(
	LatticeSecurityCenter *self,
	JsonArray             *sessions
){
	guint i;

	for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++)
	{
		JsonNode *node = json_array_get_element(sessions, i);

		if (JSON_NODE_HOLDS_OBJECT(node))
			take_session(self, json_node_get_object(node));
	}
}

void
lattice_security_center_remote_event_internal(
	LatticeSecurityCenter *self,
	const gchar           *event,
	JsonObject            *params
){
	const gchar *user_id = lattice_ipc_get_string(params, "user_id");

	if (strcmp(event, "devices") == 0)
		take_devices(self, params);
	else if (strcmp(event, "session") == 0)
		take_session(self, lattice_ipc_get_object(params, "session"));
	else if (strcmp(event, "identity_changed") == 0 && user_id != NULL)
		g_signal_emit(self, signals[SIGNAL_IDENTITY_CHANGED], 0, user_id,
		              lattice_ipc_get_bool(params, "was_verified"));
	else if (strcmp(event, "lookup_changed") == 0)
		g_signal_emit(self, signals[SIGNAL_BACKUP_LOOKUP_CHANGED], 0, lattice_ipc_get_string(params, "room"),
		              lattice_ipc_get_string(params, "session_id"));
}

void
lattice_security_center_reopen_remote_internal(
	LatticeSecurityCenter *self
){
	g_autoptr(GPtrArray) lost = g_ptr_array_new_with_free_func(g_object_unref);
	GHashTableIter it;
	gpointer key;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->sessions)); i++)
		g_ptr_array_add(lost, g_list_model_get_item(G_LIST_MODEL(self->sessions), i));
	for (i = 0; i < lost->len; i++)
		lattice_verification_session_fail_internal(lost->pdata[i], "The lattice daemon was restarted");
	g_hash_table_iter_init(&it, self->devices);
	while (g_hash_table_iter_next(&it, &key, NULL))
		remote_ask_devices(self, key);
}

/* ── user-interactive auth and operations ────────────────────────────── */

typedef void (*OpStep)(GTask *task);

/*
 * OpData:
 *
 * One operation: its secrets (wiped on free), its user-interactive auth
 * state and what to run again once the password is known.
 */
typedef struct
{
	gchar    *secret;          /* recovery key or passphrase (wiped) */
	gboolean  is_passphrase;
	gboolean  reset;
	gchar    *recovery_key;    /* setup's result (wiped unless handed out) */
	gchar    *device_id;
	gchar    *name;
	gchar    *uia_password;    /* wiped */
	gboolean  uia_wanted;
	gboolean  uia_asked;
	OpStep    uia_step;        /* the step that needs the auth */
	OpStep    unlocked_step;   /* what the storage was opened for */
	gboolean  had_key;         /* the backup's key was here before the unlock */
	guint     count;
} OpData;

static void
op_data_free(
	gpointer data
){
	OpData *op;

	op = data;
	if (op->secret != NULL)
		matrix_secure_free_string(op->secret);
	if (op->recovery_key != NULL)
		matrix_secure_free_string(op->recovery_key);
	if (op->uia_password != NULL)
		matrix_secure_free_string(op->uia_password);
	g_free(op->device_id);
	g_free(op->name);
	g_free(op);
}

/* The stage function: dummy always, password when known. */
static JsonNode *
uia_stage(
	MatrixUia   *uia,
	const gchar *stage,
	gpointer     user_data
){
	GTask *task;
	OpData *op;
	LatticeSecurityCenter *self;

	task = G_TASK(user_data);
	op = g_task_get_task_data(task);
	self = g_task_get_source_object(task);
	if (g_strcmp0(stage, "m.login.dummy") == 0)
		return matrix_uia_build_dummy_auth(uia);
	if (g_strcmp0(stage, "m.login.password") == 0)
	{
		if (op->uia_password != NULL)
			return matrix_uia_build_password_auth(uia, self->user_id, op->uia_password);
		op->uia_wanted = TRUE;
	}
	return NULL;
}

static void
op_fail(
	GTask  *task,
	GError *error
){
	LatticeSecurityCenter *self;
	g_autofree gchar *line = NULL;

	self = g_task_get_source_object(task);
	line = describe_error(error);
	set_status(self, line);
	set_busy(self, FALSE);
	refresh_state(self);
	g_task_return_error(task, error);
	g_object_unref(task);
}

static void
op_done(
	GTask       *task,
	const gchar *status
){
	LatticeSecurityCenter *self;

	self = g_task_get_source_object(task);
	set_status(self, status);
	set_busy(self, FALSE);
	refresh_state(self);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
on_uia_password(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	OpData *op;
	GError *error;
	gchar *password;

	task = G_TASK(user_data);
	op = g_task_get_task_data(task);
	error = NULL;
	password = lattice_secret_prompt_ask_passphrase_finish(LATTICE_SECRET_PROMPT(source), result, &error);
	if (password == NULL)
	{
		op_fail(task, error != NULL ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled"));
		return;
	}
	op->uia_password = g_strdup(password);
	lattice_secret_free(password);
	op->uia_wanted = FALSE;
	op->uia_step(task);
}

/*
 * uia_retry:
 *
 * A UIA-protected step failed.  If the server wanted the password and it
 * was not asked yet, ask through the account's secret prompt and run the
 * step again; otherwise fail with @error.  Returns TRUE when it retries
 * (and took @error).
 */
static gboolean
uia_retry(
	GTask  *task,
	GError *error
){
	LatticeSecurityCenter *self;
	OpData *op;
	LatticeAccountManager *manager;
	LatticeSecretPrompt *prompt;

	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	if (!op->uia_wanted || op->uia_asked)
		return FALSE;
	manager = (self->account != NULL) ? lattice_account_get_manager_internal(self->account) : NULL;
	prompt = (manager != NULL) ? lattice_account_manager_get_secret_prompt_internal(manager) : NULL;
	if (prompt == NULL)
		return FALSE;
	g_error_free(error);
	op->uia_asked = TRUE;
	set_status(self, "Confirm your password to continue");
	lattice_secret_prompt_ask_passphrase_async(prompt, "Confirm it is you",
	                                           "Enter your account password to change your encryption settings.",
	                                           FALSE, g_task_get_cancellable(task), on_uia_password, task);
	return TRUE;
}

/* Common start: refuse when not ready or busy; NULL when refused. */
static GTask *
op_begin(
	LatticeSecurityCenter *self,
	gpointer               tag,
	const gchar           *status,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	g_task_set_task_data(task, g_new0(OpData, 1), op_data_free);
	if (self->demo)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the demo account is offline");
		g_object_unref(task);
		return NULL;
	}
	if (self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "end-to-end encryption is not running for this account");
		g_object_unref(task);
		return NULL;
	}
	if (self->busy)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "another security operation runs");
		g_object_unref(task);
		return NULL;
	}
	set_busy(self, TRUE);
	set_status(self, status);
	return task;
}

/**
 * lattice_security_center_finish:
 * @self: a #LatticeSecurityCenter
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Completes lattice_security_center_refresh_async(),
 * lattice_security_center_unlock_async(),
 * lattice_security_center_enable_backup_async(),
 * lattice_security_center_store_backup_key_async(),
 * lattice_security_center_restore_backup_async(),
 * lattice_security_center_rename_device_async(),
 * lattice_security_center_delete_device_async() and
 * lattice_security_center_delete_dehydrated_async().  A user who cancels the
 * password prompt gets %G_IO_ERROR_CANCELLED.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_security_center_finish(
	LatticeSecurityCenter  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── refresh: own keys, the device list, the backup ──────────────────── */

static void
on_refresh_backup(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	g_autoptr(GError) error = NULL;

	task = G_TASK(user_data);
	(void)matrix_crypto_machine_check_key_backup_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	if (error != NULL)
		g_debug("key backup check: %s", error->message);
	op_done(task, NULL);
}

static void
on_refresh_devices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	g_autoptr(GListModel) list = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	list = matrix_client_get_devices_finish(MATRIX_CLIENT(source), result, &error);
	if (list != NULL)
	{
		g_clear_pointer(&self->server_devices, g_hash_table_unref);
		self->server_devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, server_device_free);
		for (i = 0; i < g_list_model_get_n_items(list); i++)
		{
			g_autoptr(MatrixDeviceInfo) info = g_list_model_get_item(list, i);
			ServerDevice *record = g_new0(ServerDevice, 1);

			/* names are other people's text too: cleaned before they reach a label */
			record->name = (matrix_device_info_get_display_name(info) != NULL)
			               ? lattice_rich_strip_controls(matrix_device_info_get_display_name(info), -1) : NULL;
			record->last_seen = matrix_device_info_get_last_seen_ts(info);
			g_hash_table_replace(self->server_devices, g_strdup(matrix_device_info_get_device_id(info)), record);
		}
	}
	else if (error != NULL)
		g_debug("device list: %s", error->message);
	rebuild_devices(self, self->user_id);
	if (self->machine == NULL)
	{
		op_done(task, NULL);
		return;
	}
	matrix_crypto_machine_check_key_backup_async(self->machine, g_task_get_cancellable(task), on_refresh_backup,
	                                             task);
}

static void
on_refresh_keys(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	g_autoptr(GError) error = NULL;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	if (matrix_crypto_machine_query_keys_finish(MATRIX_CRYPTO_MACHINE(source), result, &error))
		self->own_queried = TRUE;
	else
		g_debug("own key query: %s", error->message);
	if (self->client == NULL)
	{
		op_done(task, NULL);
		return;
	}
	matrix_client_get_devices_async(self->client, g_task_get_cancellable(task), on_refresh_devices, task);
}

/**
 * lattice_security_center_refresh_async: (finish-func finish)
 * @self: a #LatticeSecurityCenter
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_finish()
 * @user_data: data for @callback
 *
 * Reloads the own identity and sessions (with names and last activity)
 * and the key backup state.  Frontends call it when the security page
 * opens.
 */
void
lattice_security_center_refresh_async(
	LatticeSecurityCenter *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	const gchar *users[2];

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	if (remote_of(self) != NULL)
	{
		JsonObject *params = json_object_new();

		remote_run(self, "security.refresh", params, lattice_security_center_refresh_async, cancellable, callback, user_data);
		return;
	}
	task = op_begin(self, lattice_security_center_refresh_async, NULL, cancellable, callback, user_data);
	if (task == NULL)
		return;
	users[0] = self->user_id;
	users[1] = NULL;
	matrix_crypto_machine_query_keys_async(self->machine, users, cancellable, on_refresh_keys, task);
}

/* ── rename and sign out other sessions ──────────────────────────────── */

static void
on_renamed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	OpData *op;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	error = NULL;
	if (!matrix_client_rename_device_finish(MATRIX_CLIENT(source), result, &error))
	{
		op_fail(task, error);
		return;
	}
	/* the local record follows at once; the next refresh confirms it */
	{
		ServerDevice *record = server_device(self, op->device_id);

		if (record != NULL)
		{
			g_free(record->name);
			record->name = g_strdup(op->name);
		}
	}
	rebuild_devices(self, self->user_id);
	op_done(task, "Session renamed");
}

/**
 * lattice_security_center_rename_device_async: (finish-func finish)
 * @self: a #LatticeSecurityCenter
 * @device_id: one of the user's own sessions
 * @name: the new name (plain text; others in encrypted rooms can see it)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_finish()
 * @user_data: data for @callback
 *
 * Renames an own session.
 */
void
lattice_security_center_rename_device_async(
	LatticeSecurityCenter *self,
	const gchar           *device_id,
	const gchar           *name,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	OpData *op;

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	g_return_if_fail(device_id != NULL && name != NULL);
	if (remote_of(self) != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "device_id", device_id);
		lattice_ipc_set_string(params, "name", name);
		remote_run(self, "security.rename_device", params, lattice_security_center_rename_device_async, cancellable, callback, user_data);
		return;
	}
	task = op_begin(self, lattice_security_center_rename_device_async, "Renaming the session", cancellable,
	                callback, user_data);
	if (task == NULL)
		return;
	op = g_task_get_task_data(task);
	if (!g_utf8_validate(name, -1, NULL) || g_utf8_strlen(name, -1) > 100 || *device_id == '\0')
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "that name is not valid"));
		return;
	}
	op->device_id = g_strdup(device_id);
	op->name = lattice_rich_strip_controls(name, -1);
	matrix_client_rename_device_async(self->client, device_id, op->name, cancellable, on_renamed, task);
}

static void delete_step(GTask *task);

static void
on_deleted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	OpData *op;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	error = NULL;
	if (!matrix_client_delete_devices_finish(MATRIX_CLIENT(source), result, &error))
	{
		if (!uia_retry(task, error))
			op_fail(task, error);
		return;
	}
	if (self->server_devices != NULL)
		g_hash_table_remove(self->server_devices, op->device_id);
	rebuild_devices(self, self->user_id);
	op_done(task, "Signed the session out");
}

static void
delete_step(
	GTask *task
){
	LatticeSecurityCenter *self;
	OpData *op;
	const gchar *ids[2];

	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	if (self->client == NULL)
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "signed out"));
		return;
	}
	ids[0] = op->device_id;
	ids[1] = NULL;
	matrix_client_delete_devices_async(self->client, ids, uia_stage, task, NULL, g_task_get_cancellable(task),
	                                   on_deleted, task);
}

/**
 * lattice_security_center_delete_device_async: (finish-func finish)
 * @self: a #LatticeSecurityCenter
 * @device_id: another of the user's own sessions (never the current one)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_finish()
 * @user_data: data for @callback
 *
 * Signs another own session out (deletes the device).  The homeserver
 * usually asks for the password; the account's #LatticeSecretPrompt asks
 * for it.  Signing out the current session is lattice_account_logout_async().
 */
void
lattice_security_center_delete_device_async(
	LatticeSecurityCenter *self,
	const gchar           *device_id,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	OpData *op;

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	g_return_if_fail(device_id != NULL);
	if (remote_of(self) != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "device_id", device_id);
		remote_run(self, "security.delete_device", params, lattice_security_center_delete_device_async, cancellable, callback, user_data);
		return;
	}
	task = op_begin(self, lattice_security_center_delete_device_async, "Signing the session out", cancellable,
	                callback, user_data);
	if (task == NULL)
		return;
	if (g_strcmp0(device_id, self->device_id) == 0 || *device_id == '\0')
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                                  "sign out of this session from the account menu instead"));
		return;
	}
	op = g_task_get_task_data(task);
	op->device_id = g_strdup(device_id);
	op->uia_step = delete_step;
	delete_step(task);
}

/* ── setting up and resetting recovery ───────────────────────────────── */

static void setup_storage(GTask *task);
static void setup_bootstrap(GTask *task);

/* What a write of backup @version's key to secret storage came to. */
static void
tell_key_storage(
	LatticeSecurityCenter *self,
	const gchar           *version,
	gboolean               stored
){
	/* the version first: a change of it forgets what was told */
	refresh_state(self);
	if (g_strcmp0(version, self->backup_version) != 0)
		return;
	self->key_told = stored ? LATTICE_BACKUP_KEY_STORAGE_STORED : LATTICE_BACKUP_KEY_STORAGE_NOT_STORED;
	update_key_storage(self);
}

static void
setup_return(
	GTask *task
){
	LatticeSecurityCenter *self;
	OpData *op;

	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	set_status(self, self->recovery_warning != NULL ? self->recovery_warning
	                 : "Recovery is set up. Keep your recovery key somewhere safe.");
	set_busy(self, FALSE);
	self->secret_storage = TRUE;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_SECRET_STORAGE]);
	refresh_state(self);
	/* cross-signing and secret storage now exist: a dehydrated device can */
	self->dehydrate_failed = FALSE;
	self->rehydrate_wait = FALSE;
	dehydration_run(self);
	g_task_return_pointer(task, g_steal_pointer(&op->recovery_key), (GDestroyNotify)matrix_secure_free_string);
	g_object_unref(task);
}

/*
 * The storage is made and opens with a key only we have seen: from here on
 * the operation succeeds and hands it out, whatever else goes wrong, and
 * @what, with @error's line if there is one, says what did.
 */
static void
setup_warn(
	GTask        *task,
	const gchar  *what,
	const GError *error
){
	g_autofree gchar *line = error != NULL ? describe_error(error) : NULL;
	g_autofree gchar *text = line != NULL ? g_strdup_printf("%s (%s)", what, line) : g_strdup(what);

	set_recovery_warning(g_task_get_source_object(task), text);
}

#define KEY_NOT_STORED \
	"Key backup is on, but its key could not be stored: your recovery key does not open the backup yet"

static void
on_setup_backup_created(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeSecurityCenter *self = g_task_get_source_object(task);
	g_autofree gchar *version = NULL;
	g_autoptr(GError) error = NULL;
	gboolean stored = FALSE;

	version = matrix_crypto_machine_create_key_backup_stored_finish(MATRIX_CRYPTO_MACHINE(source), result, &stored,
	                                                                &error);
	if (version == NULL)
		setup_warn(task, "Your recovery key works, but key backup could not be turned on", error);
	else
	{
		tell_key_storage(self, version, stored);
		if (!stored)
			setup_warn(task, KEY_NOT_STORED, NULL);
	}
	setup_return(task);
}

/* The backup that was there already: its key belongs in the new storage. */
static void
on_setup_key_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	g_autoptr(GError) error = NULL;
	gboolean stored;

	stored = matrix_crypto_machine_store_backup_key_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	tell_key_storage(g_task_get_source_object(task),
	                 matrix_crypto_machine_get_key_backup_version(MATRIX_CRYPTO_MACHINE(source)), stored);
	if (!stored)
		setup_warn(task, KEY_NOT_STORED, error);
	setup_return(task);
}

static void
on_setup_backup_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	OpData *op;
	MatrixCryptoMachine *machine = MATRIX_CRYPTO_MACHINE(source);
	MatrixKeyBackupState state;
	g_autoptr(GError) error = NULL;
	LatticeConfig *config;
	gboolean wanted;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	state = matrix_crypto_machine_check_key_backup_finish(machine, result, &error);
	config = center_config(self);
	wanted = config == NULL || lattice_config_get_boolean(config, "security.key_backup");
	/* a fresh backup when there is none we can restore from (or a reset) */
	if (wanted && (op->reset || state != MATRIX_KEY_BACKUP_STATE_ENABLED))
	{
		set_status(self, "Turning on key backup");
		matrix_crypto_machine_create_key_backup_stored_async(machine, g_task_get_cancellable(task),
		                                                     on_setup_backup_created, task);
		return;
	}
	if (state == MATRIX_KEY_BACKUP_STATE_ENABLED)
	{
		matrix_crypto_machine_store_backup_key_async(machine, g_task_get_cancellable(task), on_setup_key_stored,
		                                             task);
		return;
	}
	setup_return(task);
}

static void
on_storage_created(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	OpData *op;
	GError *error;

	task = G_TASK(user_data);
	op = g_task_get_task_data(task);
	error = NULL;
	op->recovery_key = matrix_crypto_machine_create_secret_storage_finish(MATRIX_CRYPTO_MACHINE(source), result,
	                                                                     &error);
	if (op->secret != NULL)
	{
		matrix_secure_free_string(op->secret);
		op->secret = NULL;
	}
	if (op->recovery_key == NULL)
	{
		op_fail(task, error);
		return;
	}
	/* cancelled now or later, the user still gets the key */
	g_task_set_check_cancellable(task, FALSE);
	matrix_crypto_machine_check_key_backup_async(MATRIX_CRYPTO_MACHINE(source), g_task_get_cancellable(task),
	                                             on_setup_backup_checked, task);
}

static void
setup_storage(
	GTask *task
){
	LatticeSecurityCenter *self;
	OpData *op;

	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	if (g_cancellable_is_cancelled(g_task_get_cancellable(task)) || self->machine == NULL)
	{
		op_fail(task, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled"));
		return;
	}
	set_status(self, "Creating your recovery key");
	/* Not cancellable: stopped between the server's last write and its
	 * answer, the account's storage would open with a key nobody saw. */
	matrix_crypto_machine_create_secret_storage_async(self->machine, op->secret, NULL, on_storage_created, task);
}

static void
on_bootstrapped(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!matrix_crypto_machine_bootstrap_cross_signing_finish(MATRIX_CRYPTO_MACHINE(source), result, &error))
	{
		if (!uia_retry(task, error))
			op_fail(task, error);
		return;
	}
	setup_storage(task);
}

static void
setup_bootstrap(
	GTask *task
){
	LatticeSecurityCenter *self;

	self = g_task_get_source_object(task);
	set_status(self, "Creating your cross-signing identity");
	matrix_crypto_machine_bootstrap_cross_signing_async(self->machine, uia_stage, task, NULL,
	                                                    g_task_get_cancellable(task), on_bootstrapped, task);
}

/**
 * lattice_security_center_setup_recovery_async:
 * @self: a #LatticeSecurityCenter
 * @passphrase: (nullable): a passphrase to derive the storage key from, or
 *   %NULL for a random recovery key only; it is wiped once used
 * @reset_identity: make a new cross-signing identity even if one exists
 *   (everyone who verified the user sees an identity reset; frontends
 *   must say so and ask first)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_setup_recovery_finish()
 * @user_data: data for @callback
 *
 * Sets up (or resets) recovery: a cross-signing identity when there is
 * none (or @reset_identity; user-interactive auth asks for the password
 * through the #LatticeSecretPrompt), secret storage holding the
 * cross-signing keys, and key backup (`security.key_backup`) when there
 * is none this session can restore.  A session that is not verified and
 * holds no cross-signing keys cannot set up recovery without a reset
 * (%LATTICE_ERROR_DENIED): verify it or enter the recovery key first.
 *
 * Once the recovery key exists the operation succeeds and hands it out,
 * also when the key backup then fails or @cancellable is cancelled:
 * #LatticeSecurityCenter:recovery-warning says what did not work, and is
 * shown with the key.  A client of the daemon cannot cancel it.
 */
void
lattice_security_center_setup_recovery_async(
	LatticeSecurityCenter *self,
	const gchar           *passphrase,
	gboolean               reset_identity,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	OpData *op;
	MatrixUserIdentity *identity;

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	if (remote_of(self) != NULL)
	{
		JsonObject *params = json_object_new();

		/* cancelled here, the answer with the new key would be dropped */
		task = g_task_new(self, NULL, callback, user_data);
		g_task_set_source_tag(task, lattice_security_center_setup_recovery_async);
		if (passphrase != NULL && *passphrase != '\0')
			lattice_ipc_set_string(params, "secret", passphrase);
		json_object_set_boolean_member(params, "reset", reset_identity);
		lattice_remote_account_run_string(remote_of(self), "security.setup_recovery", params, "recovery_key", task);
		return;
	}
	task = op_begin(self, lattice_security_center_setup_recovery_async, "Setting up recovery", cancellable,
	                callback, user_data);
	if (task == NULL)
		return;
	op = g_task_get_task_data(task);
	op->secret = (passphrase != NULL && *passphrase != '\0') ? g_strdup(passphrase) : NULL;
	op->reset = reset_identity;
	op->uia_step = setup_bootstrap;
	set_recovery_warning(self, NULL);
	identity = matrix_crypto_machine_get_user_identity(self->machine, self->user_id);
	if (reset_identity || identity == NULL || matrix_user_identity_get_master_key(identity) == NULL)
	{
		setup_bootstrap(task);
		return;
	}
	if (!matrix_crypto_machine_has_cross_signing_keys(self->machine))
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                                  "verify this session or enter your recovery key first "
		                                  "(or reset your identity)"));
		return;
	}
	setup_storage(task);
}

/**
 * lattice_security_center_setup_recovery_finish:
 * @self: a #LatticeSecurityCenter
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * The recovery key, to show the user exactly once (with a copy button
 * and an "I saved it" confirmation) and then free with
 * lattice_secret_free().  It is never stored or logged by lattice.
 * Show lattice_security_center_get_recovery_warning() with it.
 *
 * Returns: (transfer full): the recovery key, or %NULL
 */
gchar *
lattice_security_center_setup_recovery_finish(
	LatticeSecurityCenter  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── unlocking on a new session, key backup ──────────────────────────── */

/* Publishes the restore counters in one notification batch. */
static void
restore_publish(
	LatticeSecurityCenter *self,
	gboolean               restoring,
	guint                  total,
	guint                  imported,
	guint                  failed,
	gdouble                fraction
){
	g_object_freeze_notify(G_OBJECT(self));
	if (self->restoring != restoring)
	{
		self->restoring = restoring;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORING]);
	}
	if (self->restore_total != total)
	{
		self->restore_total = total;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORE_TOTAL]);
	}
	if (self->restore_imported != imported)
	{
		self->restore_imported = imported;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORE_IMPORTED]);
	}
	if (self->restore_failed != failed)
	{
		self->restore_failed = failed;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORE_FAILED]);
	}
	if (self->restore_fraction != fraction)
	{
		self->restore_fraction = fraction;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORE_PROGRESS]);
	}
	g_object_thaw_notify(G_OBJECT(self));
}

/* " (3 could not be restored)" or "", for the status lines. */
static const gchar *
restore_failed_suffix(
	guint  failed,
	gchar *buf,
	gsize  len
){
	if (failed == 0)
		return "";
	g_snprintf(buf, len, " (%u could not be restored)", failed);
	return buf;
}

/* matrix-glib's progress function: counters and the status line.  The
 * line is the library's, so both frontends say the same thing. */
static void
on_restore_progress(
	MatrixBackupRestoreProgress *progress,
	gpointer                     user_data
){
	LatticeSecurityCenter *self;
	g_autofree gchar *line = NULL;
	gchar suffix[64];
	guint total;
	guint imported;
	guint failed;

	self = LATTICE_SECURITY_CENTER(user_data);
	total = matrix_backup_restore_progress_get_total(progress);
	imported = matrix_backup_restore_progress_get_imported(progress);
	failed = matrix_backup_restore_progress_get_failed(progress);
	switch (matrix_backup_restore_progress_get_stage(progress))
	{
	case MATRIX_BACKUP_RESTORE_STAGE_CHECKING:
	case MATRIX_BACKUP_RESTORE_STAGE_DOWNLOADING:
		restore_publish(self, TRUE, 0, 0, 0, -1.0);
		set_status(self, "Downloading the key backup\xe2\x80\xa6");
		return;
	case MATRIX_BACKUP_RESTORE_STAGE_IMPORTING:
	case MATRIX_BACKUP_RESTORE_STAGE_DONE:
	default:
		break;
	}
	restore_publish(self, TRUE, total, imported, failed, matrix_backup_restore_progress_get_fraction(progress));
	line = g_strdup_printf("Restoring keys from backup: %u of %u%s", imported + failed, total,
	                       restore_failed_suffix(failed, suffix, sizeof(suffix)));
	set_status(self, line);
}

/* The caller's cancellable fired: stop the restore too. */
static void
on_restore_parent_cancelled(
	GCancellable *parent,
	gpointer      user_data
){
	g_cancellable_cancel(G_CANCELLABLE(user_data));
}

/* The restore is over (any outcome): drop the cancellables; the counters
 * keep the last values, restoring goes FALSE. */
static void
restore_end(
	LatticeSecurityCenter *self
){
	if (self->restore_parent != NULL)
	{
		g_cancellable_disconnect(self->restore_parent, self->restore_parent_id);
		self->restore_parent_id = 0;
		g_clear_object(&self->restore_parent);
	}
	g_clear_object(&self->restore_cancellable);
	restore_publish(self, FALSE, self->restore_total, self->restore_imported, self->restore_failed,
	                self->restore_fraction);
}

/* The search index caught up with the restored keys (or could not). */
static void
on_reindexed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	gint64 rows;

	(void)user_data;
	rows = matrix_client_reindex_encrypted_history_finish(MATRIX_CLIENT(source), result, &error);
	if (rows < 0)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
		    !g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_NOT_SUPPORTED))
			g_warning("search index after the key backup restore: %s", error->message);
		return;
	}
	g_debug("search index: %" G_GINT64_FORMAT " messages indexed after the key backup restore", rows);
}

static void
on_restored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	g_autoptr(MatrixBackupRestoreProgress) final = NULL;
	g_autofree gchar *line = NULL;
	gchar suffix[64];
	GError *error;
	guint count;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	final = matrix_crypto_machine_restore_key_backup_with_progress_finish(MATRIX_CRYPTO_MACHINE(source), result,
	                                                                       &error);
	restore_end(self);
	if (final == NULL)
	{
		/* cancelled midway: what was imported stays imported, and says so */
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			self->restored = self->restore_imported;
			g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORED_KEYS]);
			line = g_strdup_printf(self->restored == 1 ? "Restore cancelled: %u key restored"
			                                           : "Restore cancelled: %u keys restored", self->restored);
			set_status(self, line);
			/* a key that arrived meanwhile asked for this very restore: the
			 * user does not want it (set_busy() would start it again) */
			self->restore_pending = FALSE;
			set_busy(self, FALSE);
			refresh_state(self);
			g_task_return_error(task, error);
			g_object_unref(task);
			return;
		}
		op_fail(task, error);
		return;
	}
	count = matrix_backup_restore_progress_get_imported(final);
	restore_publish(self, FALSE, matrix_backup_restore_progress_get_total(final), count,
	                matrix_backup_restore_progress_get_failed(final), 1.0);
	self->restored = count;
	self->restore_pending = FALSE;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORED_KEYS]);
	/* the history walk skipped what it could not decrypt: add what the
	 * restored keys opened to the search index (off the main loop; it
	 * does nothing unless encrypted messages are indexed) */
	if (count > 0 && self->client != NULL)
		matrix_client_reindex_encrypted_history_async(self->client, self->cancellable, on_reindexed, NULL);
	line = g_strdup_printf(count == 1 ? "Restored %u key from backup%s" : "Restored %u keys from backup%s", count,
	                       restore_failed_suffix(matrix_backup_restore_progress_get_failed(final), suffix,
	                                             sizeof(suffix)));
	op_done(task, line);
}

/* A restore starts: our own cancellable, so
 * lattice_security_center_cancel_restore() can stop it while the
 * caller's (@parent) still stops it too; counters reset, indeterminate
 * until the total is known. */
static void
restore_begin(
	LatticeSecurityCenter *self,
	GCancellable          *parent
){
	g_clear_object(&self->restore_cancellable);
	self->restore_cancellable = g_cancellable_new();
	if (parent != NULL)
	{
		self->restore_parent = g_object_ref(parent);
		self->restore_parent_id = g_cancellable_connect(parent, G_CALLBACK(on_restore_parent_cancelled),
		                                                g_object_ref(self->restore_cancellable),
		                                                g_object_unref);
	}
	restore_publish(self, TRUE, 0, 0, 0, -1.0);
	set_status(self, "Restoring keys from backup\xe2\x80\xa6");
}

static void
restore_step(
	GTask *task
){
	LatticeSecurityCenter *self;
	OpData *op;

	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);

	restore_begin(self, g_task_get_cancellable(task));
	matrix_crypto_machine_restore_key_backup_with_progress_async(self->machine,
	                                                             op->is_passphrase ? NULL : op->secret,
	                                                             on_restore_progress, self, NULL,
	                                                             self->restore_cancellable, on_restored, task);
}

static void
on_key_stored_quietly(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeSecurityCenter) self = LATTICE_SECURITY_CENTER(user_data);
	g_autoptr(GError) error = NULL;
	gboolean stored;

	stored = matrix_crypto_machine_store_backup_key_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	if (!stored && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_message("the key backup's key: %s", error->message);
	if ((gpointer)source == (gpointer)self->machine)
		tell_key_storage(self, matrix_crypto_machine_get_key_backup_version(self->machine), stored);
}

static void
on_unlock_backup_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	MatrixKeyBackupState state;
	g_autoptr(GError) error = NULL;
	OpData *op;

	task = G_TASK(user_data);
	op = g_task_get_task_data(task);
	state = matrix_crypto_machine_check_key_backup_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	if (state == MATRIX_KEY_BACKUP_STATE_ENABLED)
	{
		/* A key that was here before may never have reached the storage
		 * (the backup was turned on while it was locked); one that was not
		 * just came out of it.  Restore with it. */
		LatticeSecurityCenter *self = g_task_get_source_object(task);
		MatrixCryptoMachine *machine = MATRIX_CRYPTO_MACHINE(source);

		if (op->had_key)
			matrix_crypto_machine_store_backup_key_async(machine, self->cancellable, on_key_stored_quietly,
			                                             g_object_ref(self));
		else
			tell_key_storage(self, matrix_crypto_machine_get_key_backup_version(machine), TRUE);
		if (op->secret != NULL)
		{
			matrix_secure_free_string(op->secret);
			op->secret = NULL;
		}
		op->is_passphrase = TRUE;
		restore_step(task);
		return;
	}
	op_done(task, "Unlocked: this session now trusts your other sessions");
}

/* Secret storage is open: what waited for it goes on. */
static void
storage_opened(
	GTask *task
){
	LatticeSecurityCenter *self = g_task_get_source_object(task);
	OpData *op = g_task_get_task_data(task);

	if (op->secret != NULL)
	{
		matrix_secure_free_string(op->secret);
		op->secret = NULL;
	}
	/* the dehydration key may have come with the other secrets */
	self->rehydrate_wait = FALSE;
	/* a device whose key could not be stored while it was locked: now it
	 * can, and there is no reason to wait for a retry either */
	self->dehydrate_failed = FALSE;
	self->dehydrate_again = self->dehydrating;
	g_clear_handle_id(&self->rehydrate_retry, g_source_remove);
	refresh_state(self);
	dehydration_run(self);
}

static void
on_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!matrix_crypto_machine_unlock_secret_storage_finish(MATRIX_CRYPTO_MACHINE(source), result, &error))
	{
		op_fail(task, error);
		return;
	}
	storage_opened(task);
	matrix_crypto_machine_check_key_backup_async(MATRIX_CRYPTO_MACHINE(source), g_task_get_cancellable(task),
	                                             on_unlock_backup_checked, task);
}

static void
on_unlock_prechecked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	OpData *op;
	g_autoptr(GError) error = NULL;

	task = G_TASK(user_data);
	op = g_task_get_task_data(task);
	/* this session held the backup's key before: perhaps nobody else does */
	op->had_key = matrix_crypto_machine_check_key_backup_finish(MATRIX_CRYPTO_MACHINE(source), result, &error) ==
	              MATRIX_KEY_BACKUP_STATE_ENABLED;
	matrix_crypto_machine_unlock_secret_storage_async(MATRIX_CRYPTO_MACHINE(source),
	                                                  op->is_passphrase ? NULL : op->secret,
	                                                  op->is_passphrase ? op->secret : NULL,
	                                                  g_task_get_cancellable(task), on_unlocked, task);
}

/**
 * lattice_security_center_unlock_async: (finish-func finish)
 * @self: a #LatticeSecurityCenter
 * @secret: the recovery key, or the passphrase (wiped once used)
 * @is_passphrase: whether @secret is the passphrase
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_finish()
 * @user_data: data for @callback
 *
 * Unlocks secret storage on this session: the cross-signing keys come
 * back (this session becomes verified), then the backup key, and the key
 * backup is restored (#LatticeSecurityCenter:restored-keys).  A wrong key
 * fails with a plain message ("That recovery key or passphrase is not
 * right"), a typo in a recovery key with "not a valid recovery key".
 */
void
lattice_security_center_unlock_async(
	LatticeSecurityCenter *self,
	const gchar           *secret,
	gboolean               is_passphrase,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	OpData *op;

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	g_return_if_fail(secret != NULL);
	if (remote_of(self) != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "secret", secret);
		json_object_set_boolean_member(params, "passphrase", is_passphrase);
		remote_run(self, "security.unlock", params, lattice_security_center_unlock_async, cancellable, callback, user_data);
		return;
	}
	task = op_begin(self, lattice_security_center_unlock_async, "Unlocking", cancellable, callback, user_data);
	if (task == NULL)
		return;
	op = g_task_get_task_data(task);
	op->secret = g_strdup(secret);
	op->is_passphrase = is_passphrase;
	/* the current backup first, so its key is accepted from storage */
	matrix_crypto_machine_check_key_backup_async(self->machine, cancellable, on_unlock_prechecked, task);
}

/* ── turning key backup on ───────────────────────────────────────────── */

/* A recovery key as typed, not a passphrase: about as long, and base58. */
static gboolean
looks_like_recovery_key(
	const gchar *text
){
	gsize length = 0;

	for (; *text != '\0'; text++)
	{
		if (g_ascii_isspace(*text))
			continue;
		if (!g_ascii_isalnum(*text))
			return FALSE;
		if (length++ == 0 && *text != 'E')
			return FALSE;
	}
	return length >= 40 && length <= 60;
}

static void
on_storage_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	OpData *op = g_task_get_task_data(task);
	GError *error = NULL;

	if (!matrix_crypto_machine_unlock_secret_storage_finish(MATRIX_CRYPTO_MACHINE(source), result, &error))
	{
		op_fail(task, error);
		return;
	}
	storage_opened(task);
	if (((LatticeSecurityCenter *)g_task_get_source_object(task))->machine == NULL)
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "signed out"));
		return;
	}
	op->unlocked_step(task);
}

static void
on_storage_secret(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeSecurityCenter *self = g_task_get_source_object(task);
	OpData *op = g_task_get_task_data(task);
	GError *error = NULL;
	gchar *typed;

	typed = lattice_secret_prompt_ask_passphrase_finish(LATTICE_SECRET_PROMPT(source), result, &error);
	if (typed == NULL || self->machine == NULL)
	{
		if (typed != NULL)
			lattice_secret_free(typed);
		op_fail(task, error != NULL ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled"));
		return;
	}
	op->secret = g_strdup(typed);
	lattice_secret_free(typed);
	op->is_passphrase = !looks_like_recovery_key(op->secret);
	set_status(self, "Unlocking");
	matrix_crypto_machine_unlock_secret_storage_async(self->machine, op->is_passphrase ? NULL : op->secret,
	                                                  op->is_passphrase ? op->secret : NULL,
	                                                  g_task_get_cancellable(task), on_storage_unlocked, task);
}

/*
 * with_storage_open:
 *
 * Runs @step once secret storage is open, asking for the recovery key when
 * the account has one that this run did not open yet: without that a new
 * backup's key would stay on this session, and the recovery key would open
 * nothing.
 */
static void
with_storage_open(
	GTask  *task,
	OpStep  step
){
	LatticeSecurityCenter *self = g_task_get_source_object(task);
	OpData *op = g_task_get_task_data(task);
	LatticeAccountManager *manager;
	LatticeSecretPrompt *prompt;

	if (!self->secret_storage || matrix_crypto_machine_is_secret_storage_open(self->machine))
	{
		step(task);
		return;
	}
	manager = (self->account != NULL) ? lattice_account_get_manager_internal(self->account) : NULL;
	prompt = (manager != NULL) ? lattice_account_manager_get_secret_prompt_internal(manager) : NULL;
	if (prompt == NULL)
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                                  "unlock this session with your recovery key first: "
		                                  "the key backup's key belongs in your secret storage"));
		return;
	}
	op->unlocked_step = step;
	set_status(self, "Enter your recovery key to continue");
	lattice_secret_prompt_ask_passphrase_async(prompt, "Enter your recovery key",
	                                           "The key backup's key is kept in your secret storage, so that your "
	                                           "recovery key opens the backup. Enter the recovery key (or the "
	                                           "recovery passphrase).",
	                                           FALSE, g_task_get_cancellable(task), on_storage_secret, task);
}

/* The status line once key backup is on. */
static const gchar *
backup_line(
	LatticeSecurityCenter *self,
	gboolean               stored
){
	if (stored)
		return "Key backup is on";
	return self->secret_storage ? KEY_NOT_STORED
	       : "Key backup is on, but only this session holds its key: set up recovery to open it elsewhere";
}

static void
on_backup_created(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	g_autofree gchar *version = NULL;
	gboolean stored = FALSE;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	version = matrix_crypto_machine_create_key_backup_stored_finish(MATRIX_CRYPTO_MACHINE(source), result, &stored,
	                                                                &error);
	if (version == NULL)
	{
		op_fail(task, error);
		return;
	}
	tell_key_storage(self, version, stored);
	op_done(task, backup_line(self, stored));
}

static void
create_backup_step(
	GTask *task
){
	LatticeSecurityCenter *self = g_task_get_source_object(task);

	set_status(self, "Turning on key backup");
	matrix_crypto_machine_create_key_backup_stored_async(self->machine, g_task_get_cancellable(task),
	                                                     on_backup_created, task);
}

static void
on_enable_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeSecurityCenter *self = g_task_get_source_object(task);
	OpData *op = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	MatrixKeyBackupState state;

	state = matrix_crypto_machine_check_key_backup_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	if (state == MATRIX_KEY_BACKUP_STATE_ENABLED && !op->had_key)
	{
		/* the storage held the key of the account's backup: it is on now */
		tell_key_storage(self, matrix_crypto_machine_get_key_backup_version(MATRIX_CRYPTO_MACHINE(source)), TRUE);
		op_done(task, "Key backup is on");
		return;
	}
	if (self->machine == NULL)
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "signed out"));
		return;
	}
	create_backup_step(task);
}

/* Secret storage is open, or there is none.  One that was opened just now
 * may have held the key of the backup on the server. */
static void
enable_backup_step(
	GTask *task
){
	LatticeSecurityCenter *self = g_task_get_source_object(task);
	OpData *op = g_task_get_task_data(task);

	if (op->unlocked_step == NULL)
	{
		create_backup_step(task);
		return;
	}
	matrix_crypto_machine_check_key_backup_async(self->machine, g_task_get_cancellable(task), on_enable_checked,
	                                             task);
}

static void
on_enable_prechecked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeSecurityCenter *self = g_task_get_source_object(task);
	OpData *op = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;

	op->had_key = matrix_crypto_machine_check_key_backup_finish(MATRIX_CRYPTO_MACHINE(source), result, &error) ==
	              MATRIX_KEY_BACKUP_STATE_ENABLED;
	refresh_state(self);
	if (self->machine == NULL)
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "signed out"));
		return;
	}
	with_storage_open(task, enable_backup_step);
}

/**
 * lattice_security_center_enable_backup_async: (finish-func finish)
 * @self: a #LatticeSecurityCenter
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_finish()
 * @user_data: data for @callback
 *
 * Turns key backup on: a new one, whose key goes into the account's secret
 * storage, so that the recovery key opens it.  When the account has a
 * secret storage that was not opened since lattice started, the account's
 * #LatticeSecretPrompt asks for the recovery key (or passphrase) first; a
 * user who cancels gets %G_IO_ERROR_CANCELLED and nothing is made.  When
 * that storage already holds the key of the backup on the server, that one
 * is used.
 *
 * The operation succeeds when the backup is on.  Whether the recovery key
 * opens it is #LatticeSecurityCenter:backup-key-storage, and the status
 * line says it too; lattice_security_center_store_backup_key_async() tries
 * again.
 */
void
lattice_security_center_enable_backup_async(
	LatticeSecurityCenter *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	if (remote_of(self) != NULL)
	{
		JsonObject *params = json_object_new();

		remote_run(self, "security.enable_backup", params, lattice_security_center_enable_backup_async, cancellable, callback, user_data);
		return;
	}
	task = op_begin(self, lattice_security_center_enable_backup_async, "Turning on key backup", cancellable,
	                callback, user_data);
	if (task == NULL)
		return;
	/* the current backup first, so its key is accepted from storage */
	matrix_crypto_machine_check_key_backup_async(self->machine, cancellable, on_enable_prechecked, task);
}

static void
on_backup_key_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeSecurityCenter *self = g_task_get_source_object(task);
	GError *error = NULL;
	gboolean stored;

	stored = matrix_crypto_machine_store_backup_key_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	tell_key_storage(self, matrix_crypto_machine_get_key_backup_version(MATRIX_CRYPTO_MACHINE(source)), stored);
	if (!stored)
	{
		op_fail(task, error);
		return;
	}
	op_done(task, "Your recovery key opens the key backup now");
}

static void
store_key_step(
	GTask *task
){
	LatticeSecurityCenter *self = g_task_get_source_object(task);

	matrix_crypto_machine_store_backup_key_async(self->machine, g_task_get_cancellable(task), on_backup_key_stored,
	                                             task);
}

/**
 * lattice_security_center_store_backup_key_async: (finish-func finish)
 * @self: a #LatticeSecurityCenter
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_finish()
 * @user_data: data for @callback
 *
 * Puts the key of the current key backup, which this session holds, into
 * the account's secret storage, for when
 * #LatticeSecurityCenter:backup-key-storage is not
 * %LATTICE_BACKUP_KEY_STORAGE_STORED.  The #LatticeSecretPrompt asks for
 * the recovery key when the storage is locked.  Without a secret storage
 * (%LATTICE_ERROR_NOT_FOUND) set up recovery instead.
 */
void
lattice_security_center_store_backup_key_async(
	LatticeSecurityCenter *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	if (remote_of(self) != NULL)
	{
		remote_run(self, "security.store_backup_key", json_object_new(), lattice_security_center_store_backup_key_async,
		           cancellable, callback, user_data);
		return;
	}
	task = op_begin(self, lattice_security_center_store_backup_key_async, "Storing the key backup's key", cancellable,
	                callback, user_data);
	if (task == NULL)
		return;
	if (!self->secret_storage)
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                                  "there is no secret storage yet: set up recovery"));
		return;
	}
	with_storage_open(task, store_key_step);
}

/**
 * lattice_security_center_get_backup_key_storage:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: whether the recovery key opens the key backup
 *   (#LatticeSecurityCenter:backup-key-storage)
 */
LatticeBackupKeyStorage
lattice_security_center_get_backup_key_storage(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), LATTICE_BACKUP_KEY_STORAGE_UNKNOWN);
	return self->key_storage;
}

/**
 * lattice_security_center_get_recovery_warning:
 * @self: a #LatticeSecurityCenter
 *
 * What the last recovery setup could not do after it made the recovery
 * key (#LatticeSecurityCenter:recovery-warning): shown with the key.
 *
 * Returns: (nullable): a sentence, or %NULL when all of it worked
 */
const gchar *
lattice_security_center_get_recovery_warning(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	return self->recovery_warning;
}

static void
on_dehydrated_forgotten(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	self->dehydrating = FALSE;
	if (!matrix_crypto_machine_delete_dehydrated_device_finish(MATRIX_CRYPTO_MACHINE(source), result, &error))
	{
		op_fail(task, error);
		return;
	}
	op_done(task, "The device for offline messages and its key are gone");
}

/**
 * lattice_security_center_delete_dehydrated_async: (finish-func finish)
 * @self: a #LatticeSecurityCenter
 * @forget_key: also forget the dehydration key (in secret storage and
 *   on this session), so no later session can read what a dehydrated
 *   device received
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_finish()
 * @user_data: data for @callback
 *
 * Turns security.dehydrated_device off (a tightening: no confirmation)
 * and deletes the account's dehydrated device (MSC3814) from the server.
 * Turning the option off by itself already deletes the device in the
 * background and keeps the key; this call is for "turn it off and forget
 * the key", or for a device another session left behind.  Refused with
 * %LATTICE_ERROR_CONFLICT while a dehydrated device is being created or
 * deleted.
 */
void
lattice_security_center_delete_dehydrated_async(
	LatticeSecurityCenter *self,
	gboolean               forget_key,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	g_autoptr(GError) error = NULL;

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	if (remote_of(self) != NULL)
	{
		if (lattice_remote_ask_internal(self->account, self, lattice_security_center_delete_dehydrated_async,
		                                read_dehydrated_gone, NULL, cancellable, callback, user_data,
		                                "security.delete_dehydrated", "forget_key", 'b', forget_key, NULL))
			return;
	}
	if (self->dehydrating)
	{
		g_task_report_new_error(self, callback, user_data, lattice_security_center_delete_dehydrated_async,
		                        LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
		                        "the device for offline messages is being updated; try again");
		return;
	}
	task = op_begin(self, lattice_security_center_delete_dehydrated_async,
	                "Deleting the device for offline messages", cancellable, callback, user_data);
	if (task == NULL)
		return;
	/* claim the machine before the option change can start its own delete */
	self->dehydrating = TRUE;
	if (dehydration_wanted(self) &&
	    !lattice_config_set_boolean(self->config, "security.dehydrated_device", FALSE, &error))
		g_message("turning security.dehydrated_device off: %s", error->message);
	self->dehydrate_delete = FALSE;
	matrix_crypto_machine_delete_dehydrated_device_async(self->machine, forget_key, cancellable,
	                                                     on_dehydrated_forgotten, task);
}

static void
on_restore_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	MatrixKeyBackupState state;
	g_autoptr(GError) error = NULL;
	OpData *op;

	task = G_TASK(user_data);
	op = g_task_get_task_data(task);
	state = matrix_crypto_machine_check_key_backup_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	if (state == MATRIX_KEY_BACKUP_STATE_NONE)
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "there is no key backup"));
		return;
	}
	if (op->secret == NULL && state != MATRIX_KEY_BACKUP_STATE_ENABLED)
	{
		op_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                                  "enter your recovery key to restore the backup"));
		return;
	}
	op->is_passphrase = FALSE;
	restore_step(task);
}

/* ── the demo's restore: progress only, nothing is imported ───────────── */

/* The demo backup's size and pace: about three seconds, long enough for
 * a screenshot of the progress (LATTICE_SCREENSHOT_SECURITY=restore). */
#define DEMO_RESTORE_KEYS     (1840)
#define DEMO_RESTORE_STEP     (80)
#define DEMO_RESTORE_TICK_MS  (130)

static gboolean
demo_restore_tick(
	gpointer user_data
){
	GTask *task;
	LatticeSecurityCenter *self;
	OpData *op;
	g_autofree gchar *line = NULL;
	guint imported;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);

	/* cancelled: keep what "came in", as the real restore does */
	if (self->restore_cancellable == NULL || g_cancellable_is_cancelled(self->restore_cancellable))
	{
		restore_end(self);
		self->restored = self->restore_imported;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORED_KEYS]);
		line = g_strdup_printf("Restore cancelled: %u keys restored", self->restored);
		set_status(self, line);
		set_busy(self, FALSE);
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "the restore was cancelled");
		g_object_unref(task);
		return G_SOURCE_REMOVE;
	}

	/* the first two ticks "download", then the counts grow */
	op->count++;
	if (op->count <= 2)
	{
		set_status(self, "Downloading the key backup\xe2\x80\xa6");
		return G_SOURCE_CONTINUE;
	}
	imported = MIN(DEMO_RESTORE_KEYS, (op->count - 2) * DEMO_RESTORE_STEP);
	restore_publish(self, TRUE, DEMO_RESTORE_KEYS, imported, 0, (gdouble)imported / (gdouble)DEMO_RESTORE_KEYS);
	line = g_strdup_printf("Restoring keys from backup: %u of %u", imported, (guint)DEMO_RESTORE_KEYS);
	set_status(self, line);
	if (imported < DEMO_RESTORE_KEYS)
		return G_SOURCE_CONTINUE;
	restore_end(self);
	self->restored = imported;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RESTORED_KEYS]);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("Restored %u keys from backup", imported);
	set_status(self, line);
	set_busy(self, FALSE);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

/* The demo account restores a pretend backup on a timer: frontends and
 * screenshots show real progress drawing, the store is never touched. */
static void
demo_restore_begin(
	LatticeSecurityCenter *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_security_center_restore_backup_async);
	g_task_set_task_data(task, g_new0(OpData, 1), op_data_free);
	if (self->busy)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "another security operation runs");
		g_object_unref(task);
		return;
	}
	set_busy(self, TRUE);
	restore_begin(self, cancellable);
	g_timeout_add(DEMO_RESTORE_TICK_MS, demo_restore_tick, task);
}

/**
 * lattice_security_center_restore_backup_async: (finish-func finish)
 * @self: a #LatticeSecurityCenter
 * @recovery_key: (nullable): the backup's recovery key, or %NULL to use
 *   the key this session holds; wiped once used
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_security_center_finish()
 * @user_data: data for @callback
 *
 * Restores room keys from the key backup.  Messages decrypted with
 * restored keys are marked %LATTICE_VERIFICATION_UNTRUSTED_FORWARDED.
 * #LatticeSecurityCenter:status-text follows the progress ("Restoring
 * keys from backup: 120 of 400"), as do #LatticeSecurityCenter:restoring,
 * :restore-progress, :restore-total, :restore-imported and
 * :restore-failed; lattice_security_center_cancel_restore() stops it,
 * keeping the keys imported so far.  The demo account restores a
 * pretend backup on a timer (progress only, nothing is imported).
 */
void
lattice_security_center_restore_backup_async(
	LatticeSecurityCenter *self,
	const gchar           *recovery_key,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	OpData *op;

	g_return_if_fail(LATTICE_IS_SECURITY_CENTER(self));
	if (remote_of(self) != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "secret", recovery_key);
		remote_run(self, "security.restore_backup", params, lattice_security_center_restore_backup_async, cancellable, callback, user_data);
		return;
	}
	if (self->demo)
	{
		demo_restore_begin(self, cancellable, callback, user_data);
		return;
	}
	task = op_begin(self, lattice_security_center_restore_backup_async, "Checking the key backup", cancellable,
	                callback, user_data);
	if (task == NULL)
		return;
	op = g_task_get_task_data(task);
	op->secret = (recovery_key != NULL && *recovery_key != '\0') ? g_strdup(recovery_key) : NULL;
	matrix_crypto_machine_check_key_backup_async(self->machine, cancellable, on_restore_checked, task);
}

/**
 * lattice_security_center_cancel_restore:
 * @self: a #LatticeSecurityCenter
 *
 * Stops a running key backup restore at its next step.  Keys imported
 * until then stay imported (#LatticeSecurityCenter:restored-keys says how
 * many); the operation completes with %G_IO_ERROR_CANCELLED and the
 * status line "Restore cancelled: N keys restored".
 *
 * Returns: %TRUE if a restore was running and is now being cancelled
 */
gboolean
lattice_security_center_cancel_restore(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	if (remote_of(self) != NULL)
	{
		if (!self->restoring)
			return FALSE;
		lattice_remote_account_tell(remote_of(self), "security.cancel_restore", NULL);
		return TRUE;
	}
	if (self->restore_cancellable == NULL || g_cancellable_is_cancelled(self->restore_cancellable))
		return FALSE;
	set_status(self, "Cancelling the restore\xe2\x80\xa6");
	g_cancellable_cancel(self->restore_cancellable);
	return TRUE;
}

/**
 * lattice_security_center_is_restoring:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: whether a key backup restore runs (#LatticeSecurityCenter:restoring)
 */
gboolean
lattice_security_center_is_restoring(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	return self->restoring;
}

/**
 * lattice_security_center_get_restore_progress:
 * @self: a #LatticeSecurityCenter
 * @total: (out) (optional): the keys the backup lists (0 until known)
 * @imported: (out) (optional): the keys imported so far
 * @failed: (out) (optional): the keys that could not be imported
 *
 * The running (or last) restore's counters, as the
 * #LatticeSecurityCenter:restore-total, :restore-imported and
 * :restore-failed properties hold them.
 *
 * Returns: the share handled, 0.0 to 1.0, or -1.0 while the total is not
 *   known (#LatticeSecurityCenter:restore-progress)
 */
gdouble
lattice_security_center_get_restore_progress(
	LatticeSecurityCenter *self,
	guint                 *total,
	guint                 *imported,
	guint                 *failed
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), -1.0);
	if (total != NULL)
		*total = self->restore_total;
	if (imported != NULL)
		*imported = self->restore_imported;
	if (failed != NULL)
		*failed = self->restore_failed;
	return self->restore_fraction;
}

/* ── verification entry points ───────────────────────────────────────── */

/**
 * lattice_security_center_get_sessions:
 * @self: a #LatticeSecurityCenter
 *
 * The verifications in progress (finished ones leave the list).
 *
 * Returns: (transfer none): a #GListModel of #LatticeVerificationSession
 */
GListModel *
lattice_security_center_get_sessions(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	return G_LIST_MODEL(self->sessions);
}

/**
 * lattice_security_center_verify_device:
 * @self: a #LatticeSecurityCenter
 * @user_id: the session's owner (the own user id for another own session)
 * @device_id: the session to verify
 * @error: return location for a #GError
 *
 * Asks @device_id to verify (to-device).  The other side accepts, then
 * either side starts emoji comparison or shows a QR code.
 *
 * Returns: (transfer full): the new session, or %NULL
 */
LatticeVerificationSession *
lattice_security_center_verify_device(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	GError                **error
){
	g_autoptr(MatrixVerificationRequest) request = NULL;

	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	g_return_val_if_fail(user_id != NULL && device_id != NULL, NULL);
	if (remote_of(self) != NULL)
		return remote_verify(self, user_id, device_id, NULL, error);
	if (self->demo)
	{
		LatticeVerificationSession *session;

		/* the demo partner accepts and the emoji show at once */
		session = lattice_verification_session_new_demo_internal(self->user_id, user_id, device_id,
		                                                          g_strcmp0(user_id, self->user_id) == 0
		                                                          ? NULL : "Alice Chen", FALSE,
		                                                          LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED);
		g_list_store_append(self->sessions, session);
		return session;
	}
	if (self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "end-to-end encryption is not running for this account");
		return NULL;
	}
	if (g_strcmp0(user_id, self->user_id) == 0 && g_strcmp0(device_id, self->device_id) == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "this is the current session");
		return NULL;
	}
	request = matrix_crypto_machine_request_device_verification(self->machine, user_id, device_id, error);
	if (request == NULL)
		return NULL;
	return g_object_ref(track_session(self, request));
}

/* ── manual local trust (no SAS: comparing fingerprints) ─────────────── */

/* A key as typed or pasted: spaces, tabs and line breaks dropped. */
static gchar *
squeeze_key(
	const gchar *typed
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = typed; p != NULL && *p != '\0' && out->len < 128; p++)
		if (!g_ascii_isspace(*p))
			g_string_append_c(out, *p);
	return g_string_free(out, FALSE);
}

/* The other session, ready for a local decision; NULL with an error. */
static MatrixDevice *
trust_target(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	GError                **error
){
	MatrixDevice *device;

	if (self->demo || self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "end-to-end encryption is not running for this account");
		return NULL;
	}
	if (user_id == NULL || device_id == NULL ||
	    (g_strcmp0(user_id, self->user_id) == 0 && g_strcmp0(device_id, self->device_id) == 0))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not another session");
		return NULL;
	}
	device = matrix_crypto_machine_get_device(self->machine, user_id, device_id);
	if (device == NULL || matrix_device_get_ed25519_key(device) == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "that session has published no keys");
		return NULL;
	}
	return device;
}

/**
 * lattice_security_center_verify_device_manually:
 * @self: a #LatticeSecurityCenter
 * @user_id: the session's owner
 * @device_id: the session
 * @fingerprint: the fingerprint the user read on that session (its
 *   Ed25519 key; spaces and line breaks are ignored)
 * @error: return location for a #GError
 *
 * Marks a session verified on this device only, without emoji or QR:
 * the user compared the fingerprint the other session shows with what
 * they typed or pasted here.  The comparison is constant-time and the
 * key must match exactly (%LATTICE_ERROR_DENIED otherwise; nothing
 * changes).  The decision is local (matrix-glib keeps it, never uploads
 * it) and does not cross-sign anything.
 *
 * Returns: %TRUE when the session is now locally verified
 */
gboolean
lattice_security_center_verify_device_manually(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	const gchar            *fingerprint,
	GError                **error
){
	MatrixDevice *device;
	g_autofree gchar *typed = NULL;
	const gchar *key;
	gsize len;

	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	if (remote_of(self) != NULL)
		return remote_verify_manually(self, user_id, device_id, fingerprint, error);
	device = trust_target(self, user_id, device_id, error);
	if (device == NULL)
		return FALSE;
	key = matrix_device_get_ed25519_key(device);
	typed = squeeze_key(fingerprint);
	len = strlen(key);
	if (strlen(typed) != len || !matrix_secure_equal(typed, key, len))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "the fingerprint does not match that session's: it was not verified");
		return FALSE;
	}
	if (!matrix_crypto_machine_set_device_local_trust(self->machine, user_id, device_id,
	                                                  MATRIX_DEVICE_LOCAL_TRUST_VERIFIED, error))
		return FALSE;
	rebuild_devices(self, user_id);
	g_signal_emit(self, signals[SIGNAL_DEVICES_CHANGED], 0, user_id);
	return TRUE;
}

/**
 * lattice_security_center_block_device:
 * @self: a #LatticeSecurityCenter
 * @user_id: the session's owner
 * @device_id: the session
 * @blocked: block it, or take the local decision back
 * @error: return location for a #GError
 *
 * Blocks a session on this device: it never receives room keys from
 * here and its messages are never shown as verified.  %FALSE for
 * @blocked clears the local decision (blocked or manually verified).
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_security_center_block_device(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	gboolean                blocked,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	if (remote_of(self) != NULL)
	{
		JsonObject *params;

		if (user_id == NULL || device_id == NULL ||
		    (g_strcmp0(user_id, self->user_id) == 0 && g_strcmp0(device_id, self->device_id) == 0))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not another session");
			return FALSE;
		}
		if (g_hash_table_contains(self->remote_trust, user_id) && !remote_has_device(self, user_id, device_id))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "that session has published no keys");
			return FALSE;
		}
		params = json_object_new();
		lattice_ipc_set_string(params, "user_id", user_id);
		lattice_ipc_set_string(params, "device_id", device_id);
		json_object_set_boolean_member(params, "blocked", blocked);
		lattice_remote_account_tell(remote_of(self), "security.block_device", params);
		return TRUE;
	}
	if (trust_target(self, user_id, device_id, error) == NULL)
		return FALSE;
	if (!matrix_crypto_machine_set_device_local_trust(self->machine, user_id, device_id,
	                                                  blocked ? MATRIX_DEVICE_LOCAL_TRUST_BLOCKED
	                                                          : MATRIX_DEVICE_LOCAL_TRUST_UNSET, error))
		return FALSE;
	rebuild_devices(self, user_id);
	g_signal_emit(self, signals[SIGNAL_DEVICES_CHANGED], 0, user_id);
	return TRUE;
}

/**
 * lattice_security_center_verify_user:
 * @self: a #LatticeSecurityCenter
 * @room_id: a room shared with @user_id (the request is a message there)
 * @user_id: the user to verify
 * @error: return location for a #GError
 *
 * Asks another user to verify, in a room (any of their sessions may
 * answer).  Verifying their master key marks all their cross-signed
 * sessions trusted.
 *
 * Returns: (transfer full): the new session, or %NULL
 */
LatticeVerificationSession *
lattice_security_center_verify_user(
	LatticeSecurityCenter  *self,
	const gchar            *room_id,
	const gchar            *user_id,
	GError                **error
){
	g_autoptr(MatrixVerificationRequest) request = NULL;
	MatrixRoom *room;

	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	g_return_val_if_fail(room_id != NULL && user_id != NULL, NULL);
	if (remote_of(self) != NULL)
		return remote_verify(self, user_id, NULL, room_id, error);
	if (self->demo)
		return lattice_security_center_verify_device(self, user_id, "DEMOPHONE", error);
	if (self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine) || self->client == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "end-to-end encryption is not running for this account");
		return NULL;
	}
	room = matrix_client_get_room(self->client, room_id);
	if (room == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such room");
		return NULL;
	}
	request = matrix_crypto_machine_request_user_verification(self->machine, room, user_id, error);
	if (request == NULL)
		return NULL;
	return g_object_ref(track_session(self, request));
}

/* ── getters ─────────────────────────────────────────────────────────── */

/**
 * lattice_security_center_get_crypto_state:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: whether encryption runs
 */
LatticeCryptoState
lattice_security_center_get_crypto_state(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), LATTICE_CRYPTO_STATE_UNAVAILABLE);
	return self->crypto_state;
}

/**
 * lattice_security_center_get_crypto_error:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: (nullable): why encryption could not start, or %NULL
 */
const gchar *
lattice_security_center_get_crypto_error(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	return self->crypto_error;
}

/**
 * lattice_security_center_get_cross_signing:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: whether this session is verified
 */
LatticeCrossSigningState
lattice_security_center_get_cross_signing(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), LATTICE_CROSS_SIGNING_UNKNOWN);
	return self->cross_signing;
}

/**
 * lattice_security_center_get_has_cross_signing_keys:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: whether this session holds the private cross-signing keys
 */
gboolean
lattice_security_center_get_has_cross_signing_keys(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	return self->has_keys;
}

/**
 * lattice_security_center_get_has_secret_storage:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: whether the account has secret storage (a recovery key)
 */
gboolean
lattice_security_center_get_has_secret_storage(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	return self->secret_storage;
}

/**
 * lattice_security_center_get_key_backup:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: the key backup state
 */
LatticeKeyBackupState
lattice_security_center_get_key_backup(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), LATTICE_KEY_BACKUP_UNKNOWN);
	return self->backup;
}

/**
 * lattice_security_center_get_key_backup_version:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: (nullable): the backup version, or %NULL
 */
const gchar *
lattice_security_center_get_key_backup_version(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	return self->backup_version;
}

/**
 * lattice_security_center_get_busy:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: whether an operation runs
 */
gboolean
lattice_security_center_get_busy(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	return self->busy;
}

/**
 * lattice_security_center_get_status_text:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: (nullable): what the last or current operation says
 */
const gchar *
lattice_security_center_get_status_text(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	return self->status;
}

/**
 * lattice_security_center_get_restored_keys:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: how many room keys the last restore brought back
 */
guint
lattice_security_center_get_restored_keys(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), 0);
	return self->restored;
}

/**
 * lattice_security_center_get_user_id:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: (nullable): the account's user id while signed in
 */
const gchar *
lattice_security_center_get_user_id(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	return self->user_id;
}

/**
 * lattice_security_center_get_device_id:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: (nullable): this session's device id
 */
const gchar *
lattice_security_center_get_device_id(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	return self->device_id;
}

/**
 * lattice_security_center_get_fingerprint:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: (nullable): this session's public Ed25519 key in groups of
 *   four (for comparing by eye), or %NULL
 */
const gchar *
lattice_security_center_get_fingerprint(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	return self->fingerprint;
}

/**
 * lattice_security_center_needs_setup:
 * @self: a #LatticeSecurityCenter
 *
 * Whether to show the "set up recovery" prompt: encryption runs and the
 * server confirmed the account has no cross-signing identity yet (a new
 * account, or one only ever used by clients without cross-signing).
 * Never %TRUE before our own keys were queried, so an existing identity
 * is never offered for replacement by mistake; never in the demo.
 * Setting up recovery (lattice_security_center_setup_recovery_async())
 * makes the identity, so other people can verify this account.
 *
 * Returns: %TRUE when the prompt should show
 */
gboolean
lattice_security_center_needs_setup(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	return !self->demo && self->crypto_state == LATTICE_CRYPTO_STATE_READY &&
	       self->cross_signing == LATTICE_CROSS_SIGNING_NOT_SET_UP;
}

/**
 * lattice_security_center_is_unsigned:
 * @self: a #LatticeSecurityCenter
 *
 * Whether this session trusts the account while the account never signed
 * it: it was verified (emoji, QR code) with a session that did not hold
 * the cross-signing keys, or the signature was lost.  Others see it as
 * unverified; the recovery key signs it.
 *
 * Returns: %TRUE if the signature has been missing for a while
 *
 * Since: 0.65.1
 */
gboolean
lattice_security_center_is_unsigned(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	return self->own_unsigned;
}

/**
 * lattice_security_center_needs_verification:
 * @self: a #LatticeSecurityCenter
 *
 * Whether to show the "verify this session" banner: the account has a
 * cross-signing identity this new session does not trust yet.
 *
 * Returns: %TRUE when the banner should show
 */
gboolean
lattice_security_center_needs_verification(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	return self->crypto_state == LATTICE_CRYPTO_STATE_READY &&
	       self->cross_signing == LATTICE_CROSS_SIGNING_UNTRUSTED;
}

/**
 * lattice_security_center_dup_summary:
 * @self: a #LatticeSecurityCenter
 *
 * One line describing the account's encryption, for a status row.
 *
 * Returns: (transfer full): the summary
 */
gchar *
lattice_security_center_dup_summary(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	switch (self->crypto_state)
	{
	case LATTICE_CRYPTO_STATE_UNAVAILABLE:
		/* it runs, in another process: nothing here may read as "off" */
		if (self->account != NULL && lattice_account_get_remote_internal(self->account) != NULL)
			return g_strdup("Encryption runs in the lattice daemon, which has not said how it is yet");
		return g_strdup("Sign in to use end-to-end encryption");
	case LATTICE_CRYPTO_STATE_STARTING:
		return g_strdup("Starting end-to-end encryption\xe2\x80\xa6");
	case LATTICE_CRYPTO_STATE_FAILED:
		return g_strdup_printf("End-to-end encryption is not available: %s",
		                       self->crypto_error != NULL ? self->crypto_error : "it could not start");
	case LATTICE_CRYPTO_STATE_READY:
	default:
		break;
	}
	switch (self->cross_signing)
	{
	case LATTICE_CROSS_SIGNING_TRUSTED:
		return g_strdup(self->backup == LATTICE_KEY_BACKUP_ENABLED ||
		                self->backup == LATTICE_KEY_BACKUP_TRUSTED_NO_KEY
		                ? "This session is verified and your keys are backed up"
		                : "This session is verified; key backup is off");
	case LATTICE_CROSS_SIGNING_UNTRUSTED:
		/* verified with a session that could not sign it: the same emoji
		 * again would change nothing, so say what does */
		if (self->own_unsigned)
			return g_strdup("Others still see this session as unverified: enter your recovery key to finish");
		return g_strdup("Verify this session to read your encrypted history and be trusted by others");
	case LATTICE_CROSS_SIGNING_NOT_SET_UP:
		return g_strdup("Set up recovery so you never lose access to encrypted messages");
	case LATTICE_CROSS_SIGNING_UNKNOWN:
	default:
		return g_strdup("Checking your encryption identity\xe2\x80\xa6");
	}
}

/**
 * lattice_security_center_get_devices:
 * @self: a #LatticeSecurityCenter
 * @user_id: (nullable): whose sessions; %NULL for the account's own
 *
 * The sessions of @user_id, kept current (the current session first,
 * then by last activity).  Another user's sessions are known once lattice
 * tracked them (they share an encrypted room); call
 * lattice_security_center_refresh_async() for the own list's names and
 * last activity.
 *
 * Returns: (transfer none): a #GListModel of #LatticeDevice
 */
GListModel *
lattice_security_center_get_devices(
	LatticeSecurityCenter *self,
	const gchar           *user_id
){
	const gchar *who;
	gboolean fresh;

	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	who = (user_id != NULL) ? user_id : (self->user_id != NULL ? self->user_id : "");
	fresh = !g_hash_table_contains(self->devices, who);
	if (fresh && remote_of(self) != NULL)
	{
		GListStore *store = devices_store(self, who);

		/* it fills when the daemon answers */
		remote_ask_devices(self, who);
		return G_LIST_MODEL(store);
	}
	if (fresh)
		rebuild_devices(self, who);
	return G_LIST_MODEL(devices_store(self, who));
}

/**
 * lattice_security_center_get_user_trust:
 * @self: a #LatticeSecurityCenter
 * @user_id: a user
 *
 * The shield for @user_id: their identity changed, some session is not
 * verified, or all are.  For the own user the current session does not
 * count.
 *
 * Returns: the trust level; %LATTICE_TRUST_LEVEL_NONE when nothing is
 *   known
 */
LatticeTrustLevel
lattice_security_center_get_user_trust(
	LatticeSecurityCenter *self,
	const gchar           *user_id
){
	MatrixUserIdentity *identity;
	g_autoptr(GListModel) devices = NULL;
	gboolean own;
	guint counted;
	guint i;

	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), LATTICE_TRUST_LEVEL_NONE);
	if (remote_of(self) != NULL)
	{
		const gchar *who = user_id != NULL ? user_id : self->user_id;

		if (who == NULL)
			return LATTICE_TRUST_LEVEL_NONE;
		/* asking for the sessions brings the trust with them */
		if (!g_hash_table_contains(self->devices, who))
			(void)lattice_security_center_get_devices(self, who);
		return (LatticeTrustLevel)GPOINTER_TO_INT(g_hash_table_lookup(self->remote_trust, who));
	}
	if (user_id == NULL || self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
		return LATTICE_TRUST_LEVEL_NONE;
	identity = matrix_crypto_machine_get_user_identity(self->machine, user_id);
	if (identity != NULL && matrix_user_identity_has_changed(identity))
		return LATTICE_TRUST_LEVEL_IDENTITY_CHANGED;
	own = g_strcmp0(user_id, self->user_id) == 0;
	devices = matrix_crypto_machine_get_devices(self->machine, user_id);
	counted = 0;
	for (i = 0; devices != NULL && i < g_list_model_get_n_items(devices); i++)
	{
		g_autoptr(MatrixDevice) device = g_list_model_get_item(devices, i);

		if (own && g_strcmp0(matrix_device_get_device_id(device), self->device_id) == 0)
			continue;
		if (matrix_device_is_blocked(device))
			continue;
		counted++;
		if (!matrix_device_is_verified(device))
			return LATTICE_TRUST_LEVEL_UNVERIFIED;
	}
	if (counted == 0)
		return own ? LATTICE_TRUST_LEVEL_VERIFIED : LATTICE_TRUST_LEVEL_NONE;
	return LATTICE_TRUST_LEVEL_VERIFIED;
}

/**
 * lattice_security_center_acknowledge_identity:
 * @self: a #LatticeSecurityCenter
 * @user_id: a user whose identity changed
 * @error: return location for a #GError
 *
 * The user saw the identity-reset warning for @user_id: the warning
 * badge goes away.  Verification does not come back; verify them again.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_security_center_acknowledge_identity(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), FALSE);
	g_return_val_if_fail(user_id != NULL, FALSE);
	if (remote_of(self) != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "user_id", user_id);
		lattice_remote_account_tell(remote_of(self), "security.acknowledge_identity", params);
		return TRUE;
	}
	if (self->machine == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "end-to-end encryption is not running for this account");
		return FALSE;
	}
	if (!matrix_crypto_machine_acknowledge_identity_change(self->machine, user_id, error))
		return FALSE;
	g_signal_emit(self, signals[SIGNAL_DEVICES_CHANGED], 0, user_id);
	return TRUE;
}

/* ── the offline demo ────────────────────────────────────────────────── */

/**
 * lattice_security_center_demo_request:
 * @self: a #LatticeSecurityCenter
 * @user_id: who asks
 * @device_id: the asking session
 *
 * The offline demo only: @user_id's session @device_id asks to verify
 * this one, as a real incoming request would, and
 * #LatticeSecurityCenter::verification-requested is emitted.  For
 * screenshots, smoke tests and trying the prompt; does nothing for a
 * real account.
 *
 * Returns: (transfer none) (nullable): the incoming session, %NULL when
 *     this is not the demo account
 */
LatticeVerificationSession *
lattice_security_center_demo_request(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id
){
	g_autoptr(LatticeVerificationSession) session = NULL;

	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	g_return_val_if_fail(user_id != NULL && device_id != NULL, NULL);
	if (!self->demo)
		return NULL;
	/* an incoming request, waiting for this side to accept */
	session = lattice_verification_session_new_demo_internal(self->user_id, user_id, device_id,
	                                                          g_strcmp0(user_id, self->user_id) == 0
	                                                          ? NULL : "Alice Chen", TRUE,
	                                                          LATTICE_VERIFICATION_STATE_REQUESTED);
	g_list_store_append(self->sessions, session);
	g_signal_emit(self, signals[SIGNAL_VERIFICATION_REQUESTED], 0, session);
	return session;
}

/*
 * lattice_security_center_new_demo_internal:
 *
 * A center for the demo account: encryption "ready", this session
 * verified, backup on, three own sessions (one unverified), Alice's two
 * sessions; verification starts a demo session.  Nothing is real.
 */
LatticeSecurityCenter *
lattice_security_center_new_demo_internal(
	const gchar *own_user_id
){
	LatticeSecurityCenter *self;
	GListStore *store;
	gint64 now;
	LatticeDevice *device;

	self = g_object_new(LATTICE_TYPE_SECURITY_CENTER, NULL);
	self->demo = TRUE;
	self->user_id = g_strdup(own_user_id);
	self->device_id = g_strdup("LATTICEDEMO");
	self->fingerprint = group_key("Wk3pQ7xNbL0vYc2s8eR4tJmA9hFdG5uK1oPzXiV6nB0");
	self->crypto_state = LATTICE_CRYPTO_STATE_READY;
	self->cross_signing = LATTICE_CROSS_SIGNING_TRUSTED;
	self->has_keys = TRUE;
	self->secret_storage = TRUE;
	self->backup = LATTICE_KEY_BACKUP_ENABLED;
	self->backup_version = g_strdup("3");
	self->dehydrated = LATTICE_DEHYDRATED_ACTIVE;
	now = g_get_real_time() / 1000;

	store = devices_store(self, own_user_id);
	device = lattice_device_new_internal(own_user_id, "LATTICEDEMO", "lattice on this computer",
	                                     self->fingerprint, now, TRUE, TRUE, FALSE, TRUE);
	g_list_store_append(store, device);
	g_object_unref(device);
	device = lattice_device_new_internal(own_user_id, "PHONE7QX2", "Phone", "Hs9dT2vLq0Pz8YbN4mXc7eR1",
	                                     now - 2 * 3600 * 1000, TRUE, FALSE, FALSE, FALSE);
	g_list_store_append(store, device);
	g_object_unref(device);
	device = lattice_device_new_internal(own_user_id, "LAPTOPOLD", "Old laptop", "Ab3cD4eF5gH6iJ7kL8mN9oP0",
	                                     now - 30LL * 24 * 3600 * 1000, FALSE, FALSE, FALSE, FALSE);
	g_list_store_append(store, device);
	g_object_unref(device);

	store = devices_store(self, "@alice:lattice.demo");
	device = lattice_device_new_internal("@alice:lattice.demo", "ALICEDESK", "Element Desktop",
	                                     "Qw1eR2tY3uI4oP5aS6dF7gH8", 0, TRUE, TRUE, FALSE, FALSE);
	g_list_store_append(store, device);
	g_object_unref(device);
	device = lattice_device_new_internal("@alice:lattice.demo", "ALICEPHONE", "Alice's new phone",
	                                     "Zx9cV8bN7mL6kJ5hG4fD3sA2", 0, FALSE, FALSE, FALSE, FALSE);
	g_list_store_append(store, device);
	g_object_unref(device);
	return self;
}

/* ── dehydrated devices: status ──────────────────────────────────────── */

/**
 * lattice_security_center_get_dehydrated_state:
 * @self: a #LatticeSecurityCenter
 *
 * Whether room keys keep arriving while no session is online.  Turning
 * it on is the security.dehydrated_device option (a security option:
 * frontends confirm before enabling it).
 *
 * Returns: the state
 */
LatticeDehydratedState
lattice_security_center_get_dehydrated_state(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), LATTICE_DEHYDRATED_UNAVAILABLE);
	return self->dehydrated;
}

/**
 * lattice_security_center_get_rehydrated_keys:
 * @self: a #LatticeSecurityCenter
 *
 * Returns: how many room keys the dehydrated device delivered after this
 *   sign-in
 */
guint
lattice_security_center_get_rehydrated_keys(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), 0);
	return self->rehydrated;
}

/**
 * lattice_security_center_dup_dehydrated_summary:
 * @self: a #LatticeSecurityCenter
 *
 * One line for the security view: what the dehydrated device does now
 * and, when something is missing, what to do.
 *
 * Returns: (transfer full): plain text
 */
gchar *
lattice_security_center_dup_dehydrated_summary(
	LatticeSecurityCenter *self
){
	g_return_val_if_fail(LATTICE_IS_SECURITY_CENTER(self), NULL);
	switch (self->dehydrated)
	{
	case LATTICE_DEHYDRATED_OFF:
		return g_strdup("Off: messages sent while all your sessions are offline need key backup or another session");
	case LATTICE_DEHYDRATED_NEEDS_SETUP:
		return g_strdup("Waiting: set up recovery on this session first");
	case LATTICE_DEHYDRATED_NEEDS_KEY:
		return g_strdup("Keys are waiting on the server: unlock with your recovery key to read them");
	case LATTICE_DEHYDRATED_ACTIVE:
		if (self->rehydrated > 0)
			return g_strdup_printf("On: rotated weekly; %u keys received while you were offline", self->rehydrated);
		return g_strdup("On: room keys keep arriving while no session is online (rotated weekly)");
	case LATTICE_DEHYDRATED_REHYDRATED:
		return g_strdup_printf("Imported %u keys sent while you were offline", self->rehydrated);
	case LATTICE_DEHYDRATED_FAILED:
		return g_strdup("Could not keep a device for offline messages on the server");
	case LATTICE_DEHYDRATED_UNAVAILABLE:
	default:
		return g_strdup("Not available: encryption is not running");
	}
}
