/* lattice-security-center.h - one account's end-to-end encryption: status, recovery, backup, sessions
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SECURITY_CENTER_H
#define LATTICE_SECURITY_CENTER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "model/lattice-event-data.h"
#include "security/lattice-device.h"
#include "security/lattice-verification-session.h"

G_BEGIN_DECLS

/**
 * LatticeCryptoState:
 * @LATTICE_CRYPTO_STATE_UNAVAILABLE: signed out, or the offline demo
 * @LATTICE_CRYPTO_STATE_STARTING: the encryption engine is starting
 * @LATTICE_CRYPTO_STATE_READY: encryption works
 * @LATTICE_CRYPTO_STATE_FAILED: it could not start; see the error
 *
 * Whether end-to-end encryption runs for the account.  Append-only.
 */
typedef enum
{
	LATTICE_CRYPTO_STATE_UNAVAILABLE,
	LATTICE_CRYPTO_STATE_STARTING,
	LATTICE_CRYPTO_STATE_READY,
	LATTICE_CRYPTO_STATE_FAILED
} LatticeCryptoState;

GType
lattice_crypto_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CRYPTO_STATE (lattice_crypto_state_get_type ())

/**
 * LatticeCrossSigningState:
 * @LATTICE_CROSS_SIGNING_UNKNOWN: not known yet
 * @LATTICE_CROSS_SIGNING_NOT_SET_UP: the account has no cross-signing
 *   identity: set up recovery to create one
 * @LATTICE_CROSS_SIGNING_UNTRUSTED: the account has an identity but this
 *   session does not trust it yet, or has no signature by it, so that
 *   others do not trust this session: verify with another session or enter
 *   the recovery key
 * @LATTICE_CROSS_SIGNING_TRUSTED: this session is verified
 *
 * This session's place in the account's cross-signing identity.
 * Append-only.
 */
typedef enum
{
	LATTICE_CROSS_SIGNING_UNKNOWN,
	LATTICE_CROSS_SIGNING_NOT_SET_UP,
	LATTICE_CROSS_SIGNING_UNTRUSTED,
	LATTICE_CROSS_SIGNING_TRUSTED
} LatticeCrossSigningState;

GType
lattice_cross_signing_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CROSS_SIGNING_STATE (lattice_cross_signing_state_get_type ())

/**
 * LatticeKeyBackupState:
 * @LATTICE_KEY_BACKUP_UNKNOWN: not checked yet
 * @LATTICE_KEY_BACKUP_NONE: there is no key backup
 * @LATTICE_KEY_BACKUP_UNTRUSTED: a backup exists but is not trusted;
 *   nothing is uploaded to it
 * @LATTICE_KEY_BACKUP_TRUSTED_NO_KEY: a trusted backup exists; keys are
 *   uploaded, but restoring needs the recovery key
 * @LATTICE_KEY_BACKUP_ENABLED: backup is on and this session can restore
 *
 * Server-side key backup as this session sees it.  Append-only.
 */
typedef enum
{
	LATTICE_KEY_BACKUP_UNKNOWN,
	LATTICE_KEY_BACKUP_NONE,
	LATTICE_KEY_BACKUP_UNTRUSTED,
	LATTICE_KEY_BACKUP_TRUSTED_NO_KEY,
	LATTICE_KEY_BACKUP_ENABLED
} LatticeKeyBackupState;

GType
lattice_key_backup_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_KEY_BACKUP_STATE (lattice_key_backup_state_get_type ())

/**
 * LatticeBackupKeyStorage:
 * @LATTICE_BACKUP_KEY_STORAGE_UNKNOWN: not known: no backup is on here, or
 *   it was made before this start and the storage is locked
 * @LATTICE_BACKUP_KEY_STORAGE_STORED: the backup's key is in the account's
 *   secret storage: the recovery key opens the backup on a new session
 * @LATTICE_BACKUP_KEY_STORAGE_NOT_STORED: it is not: if this session is
 *   lost, nothing opens the backup.  Say so, and offer
 *   lattice_security_center_store_backup_key_async() (without a secret
 *   storage: setting up recovery)
 *
 * Whether the recovery key opens the key backup.  Append-only.
 */
typedef enum
{
	LATTICE_BACKUP_KEY_STORAGE_UNKNOWN,
	LATTICE_BACKUP_KEY_STORAGE_STORED,
	LATTICE_BACKUP_KEY_STORAGE_NOT_STORED
} LatticeBackupKeyStorage;

GType
lattice_backup_key_storage_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_BACKUP_KEY_STORAGE (lattice_backup_key_storage_get_type ())

/**
 * LatticeDehydratedState:
 * @LATTICE_DEHYDRATED_UNAVAILABLE: no encryption running (signed out)
 * @LATTICE_DEHYDRATED_OFF: no dehydrated device; security.dehydrated_device is off
 * @LATTICE_DEHYDRATED_NEEDS_SETUP: the option is on, but cross-signing and
 *   recovery (secret storage) must be set up on this session first
 * @LATTICE_DEHYDRATED_NEEDS_KEY: a dehydrated device waits on the server
 *   but this session lacks its key: unlock with the recovery key
 * @LATTICE_DEHYDRATED_ACTIVE: this session keeps a dehydrated device on
 *   the server and rotates it
 * @LATTICE_DEHYDRATED_REHYDRATED: the keys sent to it were imported and
 *   it was removed (no replacement made)
 * @LATTICE_DEHYDRATED_FAILED: creating one failed; see the status text
 *
 * Whether room keys keep arriving while no session is online (MSC3814
 * dehydrated devices).  Append-only.
 */
typedef enum
{
	LATTICE_DEHYDRATED_UNAVAILABLE,
	LATTICE_DEHYDRATED_OFF,
	LATTICE_DEHYDRATED_NEEDS_SETUP,
	LATTICE_DEHYDRATED_NEEDS_KEY,
	LATTICE_DEHYDRATED_ACTIVE,
	LATTICE_DEHYDRATED_REHYDRATED,
	LATTICE_DEHYDRATED_FAILED
} LatticeDehydratedState;

GType
lattice_dehydrated_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_DEHYDRATED_STATE (lattice_dehydrated_state_get_type ())

#define LATTICE_TYPE_SECURITY_CENTER (lattice_security_center_get_type ())

G_DECLARE_FINAL_TYPE(LatticeSecurityCenter, lattice_security_center, LATTICE, SECURITY_CENTER, GObject)

/* ── status ──────────────────────────────────────────────────────────── */

LatticeCryptoState
lattice_security_center_get_crypto_state(
	LatticeSecurityCenter *self
);

const gchar *
lattice_security_center_get_crypto_error(
	LatticeSecurityCenter *self
);

LatticeCrossSigningState
lattice_security_center_get_cross_signing(
	LatticeSecurityCenter *self
);

gboolean
lattice_security_center_get_has_cross_signing_keys(
	LatticeSecurityCenter *self
);

gboolean
lattice_security_center_get_has_secret_storage(
	LatticeSecurityCenter *self
);

LatticeKeyBackupState
lattice_security_center_get_key_backup(
	LatticeSecurityCenter *self
);

const gchar *
lattice_security_center_get_key_backup_version(
	LatticeSecurityCenter *self
);

gboolean
lattice_security_center_get_busy(
	LatticeSecurityCenter *self
);

const gchar *
lattice_security_center_get_status_text(
	LatticeSecurityCenter *self
);

const gchar *
lattice_security_center_get_user_id(
	LatticeSecurityCenter *self
);

const gchar *
lattice_security_center_get_device_id(
	LatticeSecurityCenter *self
);

const gchar *
lattice_security_center_get_fingerprint(
	LatticeSecurityCenter *self
);

gboolean
lattice_security_center_is_unsigned(
	LatticeSecurityCenter *self
);

gboolean
lattice_security_center_needs_verification(
	LatticeSecurityCenter *self
);

gboolean
lattice_security_center_needs_setup(
	LatticeSecurityCenter *self
);

gchar *
lattice_security_center_dup_summary(
	LatticeSecurityCenter *self
);

/* ── devices and trust ───────────────────────────────────────────────── */

GListModel *
lattice_security_center_get_devices(
	LatticeSecurityCenter *self,
	const gchar           *user_id
);

LatticeTrustLevel
lattice_security_center_get_user_trust(
	LatticeSecurityCenter *self,
	const gchar           *user_id
);

gboolean
lattice_security_center_acknowledge_identity(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	GError                **error
);

void
lattice_security_center_refresh_async(
	LatticeSecurityCenter *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

void
lattice_security_center_rename_device_async(
	LatticeSecurityCenter *self,
	const gchar           *device_id,
	const gchar           *name,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

void
lattice_security_center_delete_device_async(
	LatticeSecurityCenter *self,
	const gchar           *device_id,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

gboolean
lattice_security_center_finish(
	LatticeSecurityCenter  *self,
	GAsyncResult           *result,
	GError                **error
);

/* ── verification ────────────────────────────────────────────────────── */

GListModel *
lattice_security_center_get_sessions(
	LatticeSecurityCenter *self
);

LatticeVerificationSession *
lattice_security_center_verify_device(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	GError                **error
);

gboolean
lattice_security_center_verify_device_manually(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	const gchar            *fingerprint,
	GError                **error
);

gboolean
lattice_security_center_block_device(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id,
	gboolean                blocked,
	GError                **error
);

LatticeVerificationSession *
lattice_security_center_demo_request(
	LatticeSecurityCenter  *self,
	const gchar            *user_id,
	const gchar            *device_id
);

LatticeVerificationSession *
lattice_security_center_verify_user(
	LatticeSecurityCenter  *self,
	const gchar            *room_id,
	const gchar            *user_id,
	GError                **error
);

/* ── cross-signing, recovery and key backup ──────────────────────────── */

void
lattice_security_center_setup_recovery_async(
	LatticeSecurityCenter *self,
	const gchar           *passphrase,
	gboolean               reset_identity,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

gchar *
lattice_security_center_setup_recovery_finish(
	LatticeSecurityCenter  *self,
	GAsyncResult           *result,
	GError                **error
);

void
lattice_security_center_unlock_async(
	LatticeSecurityCenter *self,
	const gchar           *secret,
	gboolean               is_passphrase,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

void
lattice_security_center_enable_backup_async(
	LatticeSecurityCenter *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

void
lattice_security_center_store_backup_key_async(
	LatticeSecurityCenter *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

LatticeBackupKeyStorage
lattice_security_center_get_backup_key_storage(
	LatticeSecurityCenter *self
);

const gchar *
lattice_security_center_get_recovery_warning(
	LatticeSecurityCenter *self
);

void
lattice_security_center_delete_dehydrated_async(
	LatticeSecurityCenter *self,
	gboolean               forget_key,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

void
lattice_security_center_restore_backup_async(
	LatticeSecurityCenter *self,
	const gchar           *recovery_key,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

LatticeDehydratedState
lattice_security_center_get_dehydrated_state(
	LatticeSecurityCenter *self
);

guint
lattice_security_center_get_rehydrated_keys(
	LatticeSecurityCenter *self
);

gchar *
lattice_security_center_dup_dehydrated_summary(
	LatticeSecurityCenter *self
);

guint
lattice_security_center_get_restored_keys(
	LatticeSecurityCenter *self
);

gboolean
lattice_security_center_cancel_restore(
	LatticeSecurityCenter *self
);

gboolean
lattice_security_center_is_restoring(
	LatticeSecurityCenter *self
);

gdouble
lattice_security_center_get_restore_progress(
	LatticeSecurityCenter *self,
	guint                 *total,
	guint                 *imported,
	guint                 *failed
);

G_END_DECLS

#endif /* LATTICE_SECURITY_CENTER_H */
