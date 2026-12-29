/* lattice-security-private.h - the security layer's internal entry points
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Only liblattice includes this: it names matrix-glib types.
 */

#ifndef LATTICE_SECURITY_PRIVATE_H
#define LATTICE_SECURITY_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-security-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

/* the app's lock (lattice-app-lock.c), owned by LatticeApp */
G_GNUC_INTERNAL LatticeAppLock *
lattice_app_lock_new_internal(
	LatticeConfig         *config,
	LatticeAccountManager *accounts
);

gint64
lattice_suspended_us_internal(void);

/* for the tests: the machine was suspended for @us */
void
lattice_app_lock_add_suspended_internal(
	LatticeAppLock *self,
	gint64          us
);

G_GNUC_INTERNAL LatticeDevice *
lattice_device_new_internal(
	const gchar *user_id,
	const gchar *device_id,
	const gchar *display_name,
	const gchar *ed25519,
	gint64       last_seen,
	gboolean     verified,
	gboolean     locally_verified,
	gboolean     blocked,
	gboolean     is_current
);

G_GNUC_INTERNAL LatticeVerificationSession *
lattice_verification_session_new_internal(
	MatrixVerificationRequest *request,
	const gchar               *own_user_id,
	const gchar               *other_name
);

G_GNUC_INTERNAL void
lattice_verification_session_set_can_publish_internal(
	LatticeVerificationSession *self,
	gboolean                    can_publish
);

G_GNUC_INTERNAL LatticeVerificationSession *
lattice_verification_session_new_demo_internal(
	const gchar              *own_user_id,
	const gchar              *other_user,
	const gchar              *other_device,
	const gchar              *other_name,
	gboolean                  incoming,
	LatticeVerificationState  state
);

G_GNUC_INTERNAL MatrixVerificationRequest *
lattice_verification_session_get_request_internal(
	LatticeVerificationSession *self
);

/* The security center: made unbound with its account, bound to the
 * client and crypto machine once signed in, unbound again on sign-out. */
G_GNUC_INTERNAL LatticeSecurityCenter *
lattice_security_center_new_internal(
	LatticeAccount *account
);

G_GNUC_INTERNAL LatticeSecurityCenter *
lattice_security_center_new_demo_internal(
	const gchar *own_user_id
);

G_GNUC_INTERNAL void
lattice_security_center_bind_internal(
	LatticeSecurityCenter *self,
	MatrixClient          *client,
	MatrixCryptoMachine   *machine
);

G_GNUC_INTERNAL void
lattice_security_center_set_crypto_state_internal(
	LatticeSecurityCenter *self,
	LatticeCryptoState     state,
	const gchar           *error
);

/* The next start of the machine follows a fresh sign-in (not a restore):
 * a dehydrated device's keys are imported (rehydration). */
G_GNUC_INTERNAL void
lattice_security_center_set_new_login_internal(
	LatticeSecurityCenter *self
);

G_GNUC_INTERNAL void
lattice_security_center_unbind_internal(
	LatticeSecurityCenter *self
);

G_GNUC_INTERNAL void
lattice_security_center_data_restored_internal(
	LatticeSecurityCenter *self
);

G_GNUC_INTERNAL MatrixCryptoMachine *
lattice_security_center_get_machine_internal(
	LatticeSecurityCenter *self
);

/* ── a client of the daemon: the center and its verifications mirror ─── */

/* The state the daemon sent (lattice_security_describe_internal()). */
G_GNUC_INTERNAL void
lattice_security_center_apply_remote_internal(
	LatticeSecurityCenter *self,
	JsonObject            *state
);

/* An event about encryption, "security." taken off its name. */
G_GNUC_INTERNAL void
lattice_security_center_remote_event_internal(
	LatticeSecurityCenter *self,
	const gchar           *event,
	JsonObject            *params
);

/* The verifications under way when the client came. */
G_GNUC_INTERNAL void
lattice_security_center_add_remote_sessions_internal(
	LatticeSecurityCenter *self,
	JsonArray             *sessions
);

/* Connected again: ask again; what was under way is lost. */
G_GNUC_INTERNAL void
lattice_security_center_reopen_remote_internal(
	LatticeSecurityCenter *self
);

/* A verification the daemon runs; @account (weak) carries what the user
 * does, @id is what both sides call it. */
G_GNUC_INTERNAL LatticeVerificationSession *
lattice_verification_session_new_remote_internal(
	LatticeAccount *account,
	const gchar    *id,
	const gchar    *own_user_id,
	const gchar    *other_user,
	const gchar    *other_device
);

G_GNUC_INTERNAL const gchar *
lattice_verification_session_get_id_internal(
	LatticeVerificationSession *self
);

G_GNUC_INTERNAL JsonObject *
lattice_verification_session_to_json_internal(
	LatticeVerificationSession *self
);

G_GNUC_INTERNAL void
lattice_verification_session_apply_json_internal(
	LatticeVerificationSession *self,
	JsonObject                 *object
);

/* It ended here, for @reason. */
G_GNUC_INTERNAL void
lattice_verification_session_fail_internal(
	LatticeVerificationSession *self,
	const gchar                *reason
);

/* MatrixCryptoPolicy from security.share_keys_with and
 * security.accept_forwarded_keys (NULL config: the strict defaults). */
G_GNUC_INTERNAL MatrixCryptoPolicy *
lattice_security_policy_from_config(
	LatticeConfig *config
);

/* The secret store names matrix-glib's crypto machine keeps per account
 * (docs/e2ee/machine.org in matrix-glib); wiped when local data is. */
#define LATTICE_E2EE_SECRET_NAMES \
	{ MATRIX_CRYPTO_MACHINE_PICKLE_KEY_SECRET, "e2ee-cross-signing-master", "e2ee-cross-signing-self-signing", \
	  "e2ee-cross-signing-user-signing", "e2ee-megolm-backup" }

G_END_DECLS

#endif /* LATTICE_SECURITY_PRIVATE_H */
