/* lattice-space.h - spaces: the hierarchy, joining from it, managing children
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SPACE_H
#define LATTICE_SPACE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "account/lattice-room.h"

G_BEGIN_DECLS

/**
 * LATTICE_SPACE_MAX_VIA:
 *
 * The most servers a space child's `via` list may name (longer lists are
 * cut when read and refused when written).
 */
#define LATTICE_SPACE_MAX_VIA (20)

/**
 * LATTICE_SPACE_HIERARCHY_MAX_ROOMS:
 *
 * The most rooms one hierarchy page is read for (the rest is ignored).
 */
#define LATTICE_SPACE_HIERARCHY_MAX_ROOMS (500)

#define LATTICE_TYPE_SPACE_CHILD (lattice_space_child_get_type())

G_DECLARE_FINAL_TYPE(LatticeSpaceChild, lattice_space_child, LATTICE, SPACE_CHILD, GObject)

const gchar *
lattice_space_child_get_room_id(
	LatticeSpaceChild *self
);

const gchar *
lattice_space_child_get_parent_id(
	LatticeSpaceChild *self
);

const gchar *
lattice_space_child_get_name(
	LatticeSpaceChild *self
);

const gchar *
lattice_space_child_get_topic(
	LatticeSpaceChild *self
);

const gchar *
lattice_space_child_get_canonical_alias(
	LatticeSpaceChild *self
);

const gchar *
lattice_space_child_get_avatar_mxc(
	LatticeSpaceChild *self
);

guint
lattice_space_child_get_member_count(
	LatticeSpaceChild *self
);

LatticeJoinRule
lattice_space_child_get_join_rule(
	LatticeSpaceChild *self
);

gboolean
lattice_space_child_get_is_space(
	LatticeSpaceChild *self
);

gboolean
lattice_space_child_get_suggested(
	LatticeSpaceChild *self
);

gboolean
lattice_space_child_get_world_readable(
	LatticeSpaceChild *self
);

gboolean
lattice_space_child_get_joined(
	LatticeSpaceChild *self
);

const gchar * const *
lattice_space_child_get_via(
	LatticeSpaceChild *self
);

gchar *
lattice_space_child_describe(
	LatticeSpaceChild *self
);

GListModel *
lattice_space_hierarchy_parse(
	const gchar  *json,
	const gchar  *space_id,
	gchar       **next_batch,
	GError      **error
);

/* ── accounts ────────────────────────────────────────────────────────── */

void
lattice_account_get_space_hierarchy_async(
	LatticeAccount      *self,
	const gchar         *space_id,
	const gchar         *from,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_account_get_space_hierarchy_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	gchar          **next_batch,
	GError         **error
);

void
lattice_account_join_room_via_async(
	LatticeAccount      *self,
	const gchar         *room_id_or_alias,
	const gchar * const *via,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_create_space_async(
	LatticeAccount      *self,
	const gchar         *name,
	const gchar         *topic,
	gboolean             public_space,
	const gchar * const *children,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* ── the app (the active account or the offline demo) ────────────────── */

void
lattice_app_get_space_hierarchy_async(
	LatticeApp          *self,
	const gchar         *space_id,
	const gchar         *from,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_app_get_space_hierarchy_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	gchar        **next_batch,
	GError       **error
);

/* ── managing a space's rooms ────────────────────────────────────────── */

gchar **
lattice_room_get_space_children(
	LatticeRoom *self
);

void
lattice_room_add_space_child_async(
	LatticeRoom         *self,
	const gchar         *child_id,
	const gchar * const *via,
	gboolean             suggested,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_remove_space_child_async(
	LatticeRoom         *self,
	const gchar         *child_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_END_DECLS

#endif /* LATTICE_SPACE_H */
