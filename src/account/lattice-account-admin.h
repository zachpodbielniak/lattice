/* lattice-account-admin.h - account administration: email addresses, password, deactivation
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ACCOUNT_ADMIN_H
#define LATTICE_ACCOUNT_ADMIN_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "account/lattice-account.h"

G_BEGIN_DECLS

/**
 * LATTICE_ACCOUNT_PASSWORD_MAX:
 *
 * The longest new password lattice sends (bytes).
 */
#define LATTICE_ACCOUNT_PASSWORD_MAX (512)

/* ── LatticeThirdPartyId ─────────────────────────────────────────────── */

#define LATTICE_TYPE_THIRD_PARTY_ID (lattice_third_party_id_get_type ())

G_DECLARE_FINAL_TYPE(LatticeThirdPartyId, lattice_third_party_id, LATTICE, THIRD_PARTY_ID, GObject)

const gchar *
lattice_third_party_id_get_medium(
	LatticeThirdPartyId *self
);

const gchar *
lattice_third_party_id_get_address(
	LatticeThirdPartyId *self
);

gint64
lattice_third_party_id_get_added_at(
	LatticeThirdPartyId *self
);

gint64
lattice_third_party_id_get_validated_at(
	LatticeThirdPartyId *self
);

/* ── administration on LatticeAccount ────────────────────────────────── */

gboolean
lattice_account_admin_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_list_3pids_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_account_list_3pids_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_request_email_async(
	LatticeAccount      *self,
	const gchar         *email,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_get_email_pending(
	LatticeAccount *self
);

void
lattice_account_confirm_email_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_cancel_email(
	LatticeAccount *self
);

void
lattice_account_remove_3pid_async(
	LatticeAccount      *self,
	const gchar         *medium,
	const gchar         *address,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_change_password_async(
	LatticeAccount      *self,
	const gchar         *new_password,
	gboolean             sign_out_others,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_deactivation_confirmed(
	LatticeAccount *self,
	const gchar    *typed
);

void
lattice_account_deactivate_async(
	LatticeAccount      *self,
	const gchar         *confirmation,
	gboolean             erase,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_END_DECLS

#endif /* LATTICE_ACCOUNT_ADMIN_H */
