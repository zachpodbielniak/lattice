/* lattice-room-list-model.h - the sorted, filtered room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ROOM_LIST_MODEL_H
#define LATTICE_ROOM_LIST_MODEL_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "model/lattice-room-list-item.h"

G_BEGIN_DECLS

/**
 * LatticeRoomFilter:
 * @LATTICE_ROOM_FILTER_ALL: every room that is not a space
 * @LATTICE_ROOM_FILTER_DMS: direct chats
 * @LATTICE_ROOM_FILTER_GROUPS: rooms that are not direct chats
 * @LATTICE_ROOM_FILTER_UNREAD: rooms with unread notifications
 * @LATTICE_ROOM_FILTER_FAVOURITES: favourites
 * @LATTICE_ROOM_FILTER_INVITES: invitations
 * @LATTICE_ROOM_FILTER_SPACES: spaces only
 *
 * Which rooms the list shows.  Values are append-only.
 */
typedef enum
{
	LATTICE_ROOM_FILTER_ALL,
	LATTICE_ROOM_FILTER_DMS,
	LATTICE_ROOM_FILTER_GROUPS,
	LATTICE_ROOM_FILTER_UNREAD,
	LATTICE_ROOM_FILTER_FAVOURITES,
	LATTICE_ROOM_FILTER_INVITES,
	LATTICE_ROOM_FILTER_SPACES
} LatticeRoomFilter;

GType
lattice_room_filter_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_ROOM_FILTER (lattice_room_filter_get_type ())

#define LATTICE_TYPE_ROOM_LIST_MODEL (lattice_room_list_model_get_type ())

G_DECLARE_FINAL_TYPE(LatticeRoomListModel, lattice_room_list_model, LATTICE, ROOM_LIST_MODEL, GObject)

LatticeRoomListModel *
lattice_room_list_model_new(void);

void
lattice_room_list_model_update_room(
	LatticeRoomListModel  *self,
	const LatticeRoomData *data
);

gboolean
lattice_room_list_model_remove_room(
	LatticeRoomListModel *self,
	const gchar          *room_id
);

void
lattice_room_list_model_set_smart_folders(
	LatticeRoomListModel *self,
	GPtrArray            *folders
);

guint
lattice_room_list_model_get_n_smart_folders(
	LatticeRoomListModel *self
);

LatticeRoomListItem *
lattice_room_list_model_lookup(
	LatticeRoomListModel *self,
	const gchar          *room_id
);

guint
lattice_room_list_model_get_n_rooms(
	LatticeRoomListModel *self
);

void
lattice_room_list_model_set_filter_text(
	LatticeRoomListModel *self,
	const gchar          *text
);

const gchar *
lattice_room_list_model_get_filter_text(
	LatticeRoomListModel *self
);

void
lattice_room_list_model_set_filter(
	LatticeRoomListModel *self,
	LatticeRoomFilter     filter
);

LatticeRoomFilter
lattice_room_list_model_get_filter(
	LatticeRoomListModel *self
);

void
lattice_room_list_model_set_space(
	LatticeRoomListModel *self,
	const gchar          *space_id
);

const gchar *
lattice_room_list_model_get_space(
	LatticeRoomListModel *self
);

gboolean
lattice_room_list_model_set_presence(
	LatticeRoomListModel *self,
	const gchar          *room_id,
	LatticePresence       presence,
	const gchar          *status
);

gboolean
lattice_room_list_model_set_ai_mark(
	LatticeRoomListModel *self,
	const gchar          *room_id,
	const gchar          *mark
);

guint
lattice_room_list_model_get_total_unread(
	LatticeRoomListModel *self
);

gboolean
lattice_room_list_model_room_in_space(
	LatticeRoomListModel *self,
	const gchar          *room_id,
	const gchar          *space_id
);

GListModel *
lattice_room_list_model_list_spaces(
	LatticeRoomListModel *self
);

GListModel *
lattice_room_list_model_list_rooms(
	LatticeRoomListModel *self
);

GListModel *
lattice_room_list_model_list_in_space(
	LatticeRoomListModel *self,
	const gchar          *space_id,
	gboolean              direct
);

guint
lattice_room_list_model_get_space_unread(
	LatticeRoomListModel *self,
	const gchar          *space_id
);

void
lattice_room_list_model_set_group_order(
	LatticeRoomListModel *self,
	const gchar * const  *order
);

const gchar * const *
lattice_room_list_model_get_group_order(
	LatticeRoomListModel *self
);

GListModel *
lattice_room_list_model_list_groups(
	LatticeRoomListModel *self
);

const gchar *
lattice_room_list_model_get_group_id(
	LatticeRoomListModel *self,
	const gchar          *room_id
);

void
lattice_room_list_model_set_collapsed_groups(
	LatticeRoomListModel *self,
	const gchar * const  *ids
);

const gchar * const *
lattice_room_list_model_get_collapsed_groups(
	LatticeRoomListModel *self
);

gboolean
lattice_room_list_model_get_group_collapsed(
	LatticeRoomListModel *self,
	const gchar          *group_id
);

gboolean
lattice_room_list_model_get_group_folded(
	LatticeRoomListModel *self,
	const gchar          *group_id
);

gboolean
lattice_room_list_model_get_group_summary(
	LatticeRoomListModel *self,
	const gchar          *group_id,
	guint                *out_rooms,
	guint                *out_unread,
	guint                *out_highlights
);

GListModel *
lattice_room_list_model_list_present_groups(
	LatticeRoomListModel *self
);

const gchar *
lattice_room_list_model_get_section(
	LatticeRoomListModel *self,
	guint                 position,
	guint                *out_start,
	guint                *out_end
);

G_END_DECLS

#endif /* LATTICE_ROOM_LIST_MODEL_H */
