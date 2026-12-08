/* lattice-moderation.h - reports, server ACLs, restricted joins, upgrades, ignoring
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MODERATION_H
#define LATTICE_MODERATION_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "account/lattice-room.h"

G_BEGIN_DECLS

/**
 * LATTICE_SERVER_ACL_MAX_ENTRIES:
 *
 * The most entries one server ACL list (allow or deny) may hold.
 */
#define LATTICE_SERVER_ACL_MAX_ENTRIES (500)

/* ── reporting ───────────────────────────────────────────────────────── */

void
lattice_room_report_async(
	LatticeRoom         *self,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_report_event_async(
	LatticeRoom         *self,
	const gchar         *event_id,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_report_user_async(
	LatticeAccount      *self,
	const gchar         *user_id,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_moderation_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

/* ── server ACLs ─────────────────────────────────────────────────────── */

gboolean
lattice_server_acl_check_entry(
	const gchar  *entry,
	GError      **error
);

gchar **
lattice_server_acl_parse_list(
	const gchar  *text,
	GError      **error
);

gboolean
lattice_room_get_server_acl(
	LatticeRoom   *self,
	gchar       ***allow,
	gchar       ***deny,
	gboolean      *allow_ip_literals
);

void
lattice_room_set_server_acl_async(
	LatticeRoom         *self,
	const gchar * const *allow,
	const gchar * const *deny,
	gboolean             allow_ip_literals,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* ── restricted join rules ───────────────────────────────────────────── */

gchar **
lattice_room_get_allowed_rooms(
	LatticeRoom *self
);

void
lattice_room_set_restricted_join_async(
	LatticeRoom         *self,
	const gchar * const *allow_rooms,
	gboolean             allow_knock,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* ── upgrades and tombstones ─────────────────────────────────────────── */

gboolean
lattice_room_get_tombstoned(
	LatticeRoom *self
);

const gchar *
lattice_room_get_tombstone_message(
	LatticeRoom *self
);

const gchar *
lattice_room_get_successor_id(
	LatticeRoom *self
);

const gchar *
lattice_room_get_predecessor_id(
	LatticeRoom *self
);

const gchar *
lattice_room_get_room_version(
	LatticeRoom *self
);

void
lattice_room_upgrade_async(
	LatticeRoom         *self,
	const gchar         *new_version,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_room_upgrade_finish(
	LatticeRoom   *self,
	GAsyncResult  *result,
	GError       **error
);

/* ── ignoring users ──────────────────────────────────────────────────── */

gboolean
lattice_account_is_user_ignored(
	LatticeAccount *self,
	const gchar    *user_id
);

gchar **
lattice_account_get_ignored_users(
	LatticeAccount *self
);

void
lattice_account_ignore_user_async(
	LatticeAccount      *self,
	const gchar         *user_id,
	gboolean             ignore,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_END_DECLS

#endif /* LATTICE_MODERATION_H */
