/* lattice-app-lock.h - lock the client after it has been idle
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_APP_LOCK_H
#define LATTICE_APP_LOCK_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_APP_LOCK_ITERATIONS:
 *
 * PBKDF2-HMAC-SHA512 iterations for a new app-lock verifier (OWASP's
 * 2023 recommendation for PBKDF2-HMAC-SHA512 is 210000; lattice uses
 * more).  A stored verifier with fewer iterations is refused.
 */
#define LATTICE_APP_LOCK_ITERATIONS (600000)

/**
 * LATTICE_APP_LOCK_MAX_ITERATIONS:
 *
 * The most iterations a stored verifier may ask for (a forged record
 * cannot make an unlock spin for ever).
 */
#define LATTICE_APP_LOCK_MAX_ITERATIONS (10000000)

/**
 * LATTICE_APP_LOCK_MIN_SECRET:
 *
 * The shortest app-lock PIN or passphrase, in characters.
 */
#define LATTICE_APP_LOCK_MIN_SECRET (4)

/**
 * LATTICE_APP_LOCK_MAX_SECRET:
 *
 * The longest app-lock PIN or passphrase, in bytes.
 */
#define LATTICE_APP_LOCK_MAX_SECRET (1024)

/**
 * LatticeAppLockMethod:
 * @LATTICE_APP_LOCK_METHOD_NONE: nothing to unlock with yet: the lock
 *   never engages (set an app-lock PIN or passphrase first)
 * @LATTICE_APP_LOCK_METHOD_PASSPHRASE: the start-up passphrase
 *   (`security.secret_backend: passphrase`)
 * @LATTICE_APP_LOCK_METHOD_SECRET: a separate app-lock PIN or
 *   passphrase, kept as a salted PBKDF2 hash in the secret store
 *
 * What unlocks the app lock.  Append-only.
 */
typedef enum
{
	LATTICE_APP_LOCK_METHOD_NONE,
	LATTICE_APP_LOCK_METHOD_PASSPHRASE,
	LATTICE_APP_LOCK_METHOD_SECRET
} LatticeAppLockMethod;

GType
lattice_app_lock_method_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_APP_LOCK_METHOD (lattice_app_lock_method_get_type ())

#define LATTICE_TYPE_APP_LOCK (lattice_app_lock_get_type ())

G_DECLARE_FINAL_TYPE(LatticeAppLock, lattice_app_lock, LATTICE, APP_LOCK, GObject)

gchar *
lattice_app_lock_hash_secret(
	const gchar  *secret,
	GError      **error
);

gboolean
lattice_app_lock_verify_secret(
	const gchar *encoded,
	const gchar *secret
);

gboolean
lattice_app_lock_get_enabled(
	LatticeAppLock *self
);

gboolean
lattice_app_lock_get_locked(
	LatticeAppLock *self
);

LatticeAppLockMethod
lattice_app_lock_get_method(
	LatticeAppLock *self
);

guint
lattice_app_lock_get_timeout(
	LatticeAppLock *self
);

void
lattice_app_lock_report_activity(
	LatticeAppLock *self
);

gboolean
lattice_app_lock_check_idle(
	LatticeAppLock *self,
	gint64          now_us
);

gboolean
lattice_app_lock_lock(
	LatticeAppLock  *self,
	GError         **error
);

void
lattice_app_lock_unlock_async(
	LatticeAppLock      *self,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_app_lock_unlock_finish(
	LatticeAppLock  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_app_lock_unlock_with_system_key_async(
	LatticeAppLock      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_app_lock_set_secret_async(
	LatticeAppLock      *self,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_app_lock_set_secret_finish(
	LatticeAppLock  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_app_lock_refresh_async(
	LatticeAppLock      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_app_lock_refresh_finish(
	LatticeAppLock  *self,
	GAsyncResult    *result,
	GError         **error
);

G_END_DECLS

#endif /* LATTICE_APP_LOCK_H */
