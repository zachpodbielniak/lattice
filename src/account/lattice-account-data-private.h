/* lattice-account-data-private.h - what lattice itself stores with an account
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Dashboards and smart folders are account data on the homeserver, and a
 * little of what goes with them is kept in the account's store on this
 * computer.  This object is that, whoever has the account: the Matrix
 * client of this process, or the lattice daemon.  One per sign-in: another
 * object means another sign-in.
 */

#ifndef LATTICE_ACCOUNT_DATA_PRIVATE_H
#define LATTICE_ACCOUNT_DATA_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-account-data-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_ACCOUNT_DATA (lattice_account_data_get_type ())
G_DECLARE_FINAL_TYPE(LatticeAccountData, lattice_account_data, LATTICE, ACCOUNT_DATA, GObject)

/* Signals:
 *   changed (type)          the stored content of @type is another
 *   store-changed (key)     a value of the local store was written by
 *                           somebody else (another client)
 *   indexed ()              a sync's messages are in the search index */

G_GNUC_INTERNAL LatticeAccountData *
lattice_account_data_new_local(
	MatrixClient *client
);

G_GNUC_INTERNAL LatticeAccountData *
lattice_account_data_new_remote(
	LatticeAccount *account
);

/* What may be read and written: lattice's own, and nothing of the rest
 * (which holds the encrypted secrets among others). */
G_GNUC_INTERNAL gboolean
lattice_account_data_is_ours(
	const gchar *type_or_key
);

/* (transfer none), or NULL when nothing is stored */
G_GNUC_INTERNAL JsonObject *
lattice_account_data_get(
	LatticeAccountData *self,
	const gchar        *type
);

G_GNUC_INTERNAL void
lattice_account_data_set_async(
	LatticeAccountData  *self,
	const gchar         *type,
	JsonObject          *content,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* A value of the store on this computer; NULL when there is none. */
G_GNUC_INTERNAL void
lattice_account_data_read_async(
	LatticeAccountData  *self,
	const gchar         *key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL gchar *
lattice_account_data_read_finish(
	LatticeAccountData  *self,
	GAsyncResult        *result,
	GError             **error
);

G_GNUC_INTERNAL void
lattice_account_data_write_async(
	LatticeAccountData  *self,
	const gchar         *key,
	const gchar         *value,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* Of set_async() and write_async(). */
G_GNUC_INTERNAL gboolean
lattice_account_data_finish(
	LatticeAccountData  *self,
	GAsyncResult        *result,
	GError             **error
);

/* ::synced: a sync batch was taken in, the first one too, its account data
 * before this.  A daemon tells its clients ("account.synced");
 * in a client it comes with ::indexed too, all an older daemon has. */
G_GNUC_INTERNAL void
lattice_account_data_emit_synced(
	LatticeAccountData *self
);

G_GNUC_INTERNAL void
lattice_account_data_emit_indexed(
	LatticeAccountData *self
);

/* ::flush: lattice quits, or the account stops.  Whoever puts off a write to
 * the store on this computer makes it now. */
G_GNUC_INTERNAL void
lattice_account_data_flush(
	LatticeAccountData *self
);

G_GNUC_INTERNAL void
lattice_account_data_emit_store_changed(
	LatticeAccountData *self,
	const gchar        *key
);

/* Everything of lattice's, by type; and that in a client. */
G_GNUC_INTERNAL JsonObject *
lattice_account_data_to_json(
	LatticeAccountData *self
);

G_GNUC_INTERNAL void
lattice_account_data_apply_json(
	LatticeAccountData *self,
	JsonObject         *object
);

/* The account's, or NULL while it is signed out (lattice-account.c). */
G_GNUC_INTERNAL LatticeAccountData *
lattice_account_get_data_internal(
	LatticeAccount *self
);

G_END_DECLS

#endif /* LATTICE_ACCOUNT_DATA_PRIVATE_H */
