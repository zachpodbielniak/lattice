/* lattice-room-preview.h - what a room is before joining it, and knocking
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ROOM_PREVIEW_H
#define LATTICE_ROOM_PREVIEW_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "account/lattice-room.h"

G_BEGIN_DECLS

/**
 * LATTICE_KNOCK_REASON_MAX:
 *
 * The longest knock or report reason lattice sends, in bytes.
 */
#define LATTICE_KNOCK_REASON_MAX (1000)

#define LATTICE_TYPE_ROOM_PREVIEW (lattice_room_preview_get_type())

G_DECLARE_FINAL_TYPE(LatticeRoomPreview, lattice_room_preview, LATTICE, ROOM_PREVIEW, GObject)

const gchar *
lattice_room_preview_get_room_id(
	LatticeRoomPreview *self
);

const gchar *
lattice_room_preview_get_name(
	LatticeRoomPreview *self
);

const gchar *
lattice_room_preview_get_topic(
	LatticeRoomPreview *self
);

const gchar *
lattice_room_preview_get_avatar_mxc(
	LatticeRoomPreview *self
);

const gchar *
lattice_room_preview_get_canonical_alias(
	LatticeRoomPreview *self
);

guint
lattice_room_preview_get_member_count(
	LatticeRoomPreview *self
);

LatticeJoinRule
lattice_room_preview_get_join_rule(
	LatticeRoomPreview *self
);

gboolean
lattice_room_preview_get_is_space(
	LatticeRoomPreview *self
);

const gchar *
lattice_room_preview_get_room_version(
	LatticeRoomPreview *self
);

gboolean
lattice_room_preview_get_encrypted(
	LatticeRoomPreview *self
);

gboolean
lattice_room_preview_get_world_readable(
	LatticeRoomPreview *self
);

gboolean
lattice_room_preview_get_guest_can_join(
	LatticeRoomPreview *self
);

LatticeMembership
lattice_room_preview_get_membership(
	LatticeRoomPreview *self
);

gboolean
lattice_room_preview_get_can_join(
	LatticeRoomPreview *self
);

gboolean
lattice_room_preview_get_can_knock(
	LatticeRoomPreview *self
);

gchar *
lattice_room_preview_describe(
	LatticeRoomPreview *self
);

LatticeRoomPreview *
lattice_room_preview_new(
	const gchar     *room_id,
	const gchar     *name,
	const gchar     *topic,
	guint            member_count,
	LatticeJoinRule  join_rule
);

/* ── accounts ────────────────────────────────────────────────────────── */

void
lattice_account_preview_room_async(
	LatticeAccount      *self,
	const gchar         *room_id_or_alias,
	const gchar * const *via,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeRoomPreview *
lattice_account_preview_room_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_knock_room_async(
	LatticeAccount      *self,
	const gchar         *room_id_or_alias,
	const gchar         *reason,
	const gchar * const *via,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* ── the app (the active account or the offline demo) ────────────────── */

void
lattice_app_preview_room_async(
	LatticeApp          *self,
	const gchar         *room_id_or_alias,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeRoomPreview *
lattice_app_preview_room_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS

#endif /* LATTICE_ROOM_PREVIEW_H */
