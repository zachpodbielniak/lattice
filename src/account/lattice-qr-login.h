/* lattice-qr-login.h - sign in with QR (MSC4108): link a new device, or sign this one in
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_QR_LOGIN_H
#define LATTICE_QR_LOGIN_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "account/lattice-account.h"
#include "account/lattice-account-manager.h"

G_BEGIN_DECLS

/**
 * LatticeQrLoginState:
 * @LATTICE_QR_LOGIN_STATE_IDLE: not started
 * @LATTICE_QR_LOGIN_STATE_STARTING: creating the rendezvous on the homeserver
 * @LATTICE_QR_LOGIN_STATE_SHOWING: the QR code is shown; waiting for the
 *   other device to scan it
 * @LATTICE_QR_LOGIN_STATE_CONNECTING: building the encrypted channel
 * @LATTICE_QR_LOGIN_STATE_CONFIRM_CODE: this device showed the code: the
 *   user types the two digits the other device shows
 *   (lattice_qr_login_confirm_check_code())
 * @LATTICE_QR_LOGIN_STATE_SHOW_CODE: this device scanned: show
 *   lattice_qr_login_get_check_code() for the user to type on the other
 * @LATTICE_QR_LOGIN_STATE_WAITING: the devices talk: the user approves the
 *   new device in the browser the existing device opened
 * @LATTICE_QR_LOGIN_STATE_SIGNING_IN: the new device signs in and imports
 *   the encryption secrets
 * @LATTICE_QR_LOGIN_STATE_DONE: finished
 * @LATTICE_QR_LOGIN_STATE_FAILED: failed or cancelled; see the status text
 *
 * Where a sign-in with QR stands.  Append-only.
 */
typedef enum
{
	LATTICE_QR_LOGIN_STATE_IDLE,
	LATTICE_QR_LOGIN_STATE_STARTING,
	LATTICE_QR_LOGIN_STATE_SHOWING,
	LATTICE_QR_LOGIN_STATE_CONNECTING,
	LATTICE_QR_LOGIN_STATE_CONFIRM_CODE,
	LATTICE_QR_LOGIN_STATE_SHOW_CODE,
	LATTICE_QR_LOGIN_STATE_WAITING,
	LATTICE_QR_LOGIN_STATE_SIGNING_IN,
	LATTICE_QR_LOGIN_STATE_DONE,
	LATTICE_QR_LOGIN_STATE_FAILED
} LatticeQrLoginState;

GType
lattice_qr_login_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_QR_LOGIN_STATE (lattice_qr_login_state_get_type ())

#define LATTICE_TYPE_QR_LOGIN (lattice_qr_login_get_type ())

G_DECLARE_FINAL_TYPE(LatticeQrLogin, lattice_qr_login, LATTICE, QR_LOGIN, GObject)

LatticeQrLogin *
lattice_qr_login_new_link(
	LatticeAccount  *account,
	GError         **error
);

LatticeQrLogin *
lattice_qr_login_new_sign_in(
	LatticeAccountManager  *manager,
	const gchar            *base_url,
	GError                **error
);

LatticeQrLogin *
lattice_qr_login_new_demo(
	gboolean new_device
);

gboolean
lattice_qr_login_get_is_new_device(
	LatticeQrLogin *self
);

LatticeQrLoginState
lattice_qr_login_get_state(
	LatticeQrLogin *self
);

const gchar *
lattice_qr_login_get_status_text(
	LatticeQrLogin *self
);

void
lattice_qr_login_start_async(
	LatticeQrLogin      *self,
	GBytes              *scanned,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_qr_login_finish(
	LatticeQrLogin  *self,
	GAsyncResult    *result,
	GError         **error
);

GBytes *
lattice_qr_login_get_qr_modules(
	LatticeQrLogin *self,
	guint          *width
);

guint
lattice_qr_login_get_check_code(
	LatticeQrLogin *self
);

gboolean
lattice_qr_login_confirm_check_code(
	LatticeQrLogin  *self,
	guint            code,
	GError         **error
);

const gchar *
lattice_qr_login_get_user_code(
	LatticeQrLogin *self
);

const gchar *
lattice_qr_login_get_verification_uri(
	LatticeQrLogin *self
);

LatticeAccount *
lattice_qr_login_get_account(
	LatticeQrLogin *self
);

void
lattice_qr_login_cancel(
	LatticeQrLogin *self
);

gchar **
lattice_qr_login_render_text(
	GBytes *modules,
	guint   width
);

gchar *
lattice_qr_login_render_svg(
	GBytes *modules,
	guint   width
);

void
lattice_qr_login_free_text(
	gchar **lines
);

void
lattice_account_check_qr_login_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_check_qr_login_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

G_END_DECLS

#endif /* LATTICE_QR_LOGIN_H */
