/* lattice-pushers.h - push gateways (HTTP pushers, UnifiedPush)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PUSHERS_H
#define LATTICE_PUSHERS_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "account/lattice-account.h"

G_BEGIN_DECLS

/**
 * LATTICE_PUSHER_DEFAULT_APP_ID:
 *
 * The app id lattice registers pushers under when the user names none.
 */
#define LATTICE_PUSHER_DEFAULT_APP_ID "org.lattice.client"

#define LATTICE_TYPE_PUSHER (lattice_pusher_get_type ())

G_DECLARE_FINAL_TYPE(LatticePusher, lattice_pusher, LATTICE, PUSHER, GObject)

const gchar *
lattice_pusher_get_app_id(
	LatticePusher *self
);

const gchar *
lattice_pusher_get_pushkey(
	LatticePusher *self
);

const gchar *
lattice_pusher_get_kind(
	LatticePusher *self
);

const gchar *
lattice_pusher_get_app_display_name(
	LatticePusher *self
);

const gchar *
lattice_pusher_get_device_display_name(
	LatticePusher *self
);

const gchar *
lattice_pusher_get_url(
	LatticePusher *self
);

gchar *
lattice_pusher_describe(
	LatticePusher *self
);

gboolean
lattice_pusher_check(
	const gchar  *url,
	const gchar  *pushkey,
	const gchar  *app_id,
	GError      **error
);

void
lattice_account_get_pushers_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_account_get_pushers_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_add_pusher_async(
	LatticeAccount      *self,
	const gchar         *url,
	const gchar         *pushkey,
	const gchar         *app_id,
	const gchar         *device_display_name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_account_dup_muted_bridges(
	LatticeAccount      *self,
	const gchar * const *muted_spaces,
	const gchar * const *muted_rooms
);

void
lattice_account_add_apple_pusher_async(
	LatticeAccount      *self,
	const gchar         *url,
	const gchar         *token,
	const gchar         *app_id,
	const gchar         *device_display_name,
	gboolean             sound,
	const gchar * const *muted_rooms,
	const gchar         *muted_bridges,
	const gchar         *preview_key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_set_unified_push_async(
	LatticeAccount      *self,
	const gchar         *endpoint,
	const gchar         *gateway,
	const gchar         *device_display_name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_remove_pusher_async(
	LatticeAccount      *self,
	const gchar         *app_id,
	const gchar         *pushkey,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_pusher_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

G_END_DECLS

#endif /* LATTICE_PUSHERS_H */
