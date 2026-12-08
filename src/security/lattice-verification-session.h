/* lattice-verification-session.h - one interactive verification (SAS emoji, decimals, QR)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_VERIFICATION_SESSION_H
#define LATTICE_VERIFICATION_SESSION_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeVerificationState:
 * @LATTICE_VERIFICATION_STATE_REQUESTED: asked; waiting for the other side
 *   to accept (or for this user to accept an incoming request)
 * @LATTICE_VERIFICATION_STATE_READY: both sides are ready: compare emoji
 *   (lattice_verification_session_start_sas()) or show / scan a QR code
 * @LATTICE_VERIFICATION_STATE_STARTED: keys are being exchanged
 * @LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED: show the emoji (or numbers)
 *   and ask whether they match
 * @LATTICE_VERIFICATION_STATE_CONFIRMED: this side confirmed; waiting for
 *   the other one
 * @LATTICE_VERIFICATION_STATE_DONE: verified (final)
 * @LATTICE_VERIFICATION_STATE_CANCELLED: cancelled, see the reason (final)
 * @LATTICE_VERIFICATION_STATE_RECIPROCATED: the other session scanned the
 *   QR code shown here: ask the user whether it reported success, then
 *   lattice_verification_session_confirm_reciprocation() or cancel
 *
 * Where a verification stands.  Values are append-only.
 */
typedef enum
{
	LATTICE_VERIFICATION_STATE_REQUESTED,
	LATTICE_VERIFICATION_STATE_READY,
	LATTICE_VERIFICATION_STATE_STARTED,
	LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED,
	LATTICE_VERIFICATION_STATE_CONFIRMED,
	LATTICE_VERIFICATION_STATE_DONE,
	LATTICE_VERIFICATION_STATE_CANCELLED,
	LATTICE_VERIFICATION_STATE_RECIPROCATED
} LatticeVerificationState;

GType
lattice_verification_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_VERIFICATION_STATE (lattice_verification_state_get_type ())

#define LATTICE_TYPE_VERIFICATION_SESSION (lattice_verification_session_get_type ())

G_DECLARE_FINAL_TYPE(LatticeVerificationSession, lattice_verification_session, LATTICE, VERIFICATION_SESSION,
                     GObject)

LatticeVerificationState
lattice_verification_session_get_state(
	LatticeVerificationSession *self
);

const gchar *
lattice_verification_session_get_other_user_id(
	LatticeVerificationSession *self
);

const gchar *
lattice_verification_session_get_other_device_id(
	LatticeVerificationSession *self
);

const gchar *
lattice_verification_session_get_room_id(
	LatticeVerificationSession *self
);

gboolean
lattice_verification_session_get_incoming(
	LatticeVerificationSession *self
);

gboolean
lattice_verification_session_get_is_self(
	LatticeVerificationSession *self
);

gboolean
lattice_verification_session_is_finished(
	LatticeVerificationSession *self
);

const gchar *
lattice_verification_session_get_title(
	LatticeVerificationSession *self
);

gchar *
lattice_verification_session_dup_status_text(
	LatticeVerificationSession *self
);

const gchar *
lattice_verification_session_get_cancel_reason(
	LatticeVerificationSession *self
);

gboolean
lattice_verification_session_accept(
	LatticeVerificationSession  *self,
	GError                     **error
);

gboolean
lattice_verification_session_start_sas(
	LatticeVerificationSession  *self,
	GError                     **error
);

gchar **
lattice_verification_session_get_emoji(
	LatticeVerificationSession *self
);

gchar **
lattice_verification_session_get_emoji_names(
	LatticeVerificationSession *self
);

gboolean
lattice_verification_session_get_decimals(
	LatticeVerificationSession *self,
	guint                      *first,
	guint                      *second,
	guint                      *third
);

gboolean
lattice_verification_session_confirm(
	LatticeVerificationSession  *self,
	GError                     **error
);

void
lattice_verification_session_mismatch(
	LatticeVerificationSession *self
);

void
lattice_verification_session_cancel(
	LatticeVerificationSession *self
);

gboolean
lattice_verification_session_can_show_qr(
	LatticeVerificationSession *self
);

gboolean
lattice_verification_session_can_scan_qr(
	LatticeVerificationSession *self
);

GBytes *
lattice_verification_session_get_qr_modules(
	LatticeVerificationSession  *self,
	guint                       *width,
	GError                     **error
);

gboolean
lattice_verification_session_scan_qr(
	LatticeVerificationSession  *self,
	GBytes                      *payload,
	GError                     **error
);

gboolean
lattice_verification_session_confirm_reciprocation(
	LatticeVerificationSession  *self,
	GError                     **error
);

G_END_DECLS

#endif /* LATTICE_VERIFICATION_SESSION_H */
