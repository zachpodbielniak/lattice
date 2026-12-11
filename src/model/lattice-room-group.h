/* lattice-room-group.h - one group of the room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ROOM_GROUP_H
#define LATTICE_ROOM_GROUP_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_ROOM_GROUP_INVITES:
 *
 * The id of the invitations group: always first, never reordered.
 */
#define LATTICE_ROOM_GROUP_INVITES "invites"

/**
 * LATTICE_ROOM_GROUP_SMART_FOLDERS:
 *
 * The smart folders (#LatticeSmartFolders), drawn above every other
 * group.  Never ordered and never a room's group: it holds only the
 * folders' rows (lattice_room_list_model_set_smart_folders()).
 */
#define LATTICE_ROOM_GROUP_SMART_FOLDERS "smart_folders"

/**
 * LATTICE_ROOM_GROUP_FAVOURITES:
 *
 * The id of the favourites group: the spec's `m.favourite` tag.
 */
#define LATTICE_ROOM_GROUP_FAVOURITES "m.favourite"

/**
 * LATTICE_ROOM_GROUP_PEOPLE:
 *
 * The id of the people group: direct chats in no other group.
 */
#define LATTICE_ROOM_GROUP_PEOPLE "people"

/**
 * LATTICE_ROOM_GROUP_ROOMS:
 *
 * The id of the rooms group: every other room in no other group.
 */
#define LATTICE_ROOM_GROUP_ROOMS "rooms"

/**
 * LATTICE_ROOM_GROUP_LOW_PRIORITY:
 *
 * The id of the low priority group: the spec's `m.lowpriority` tag.
 */
#define LATTICE_ROOM_GROUP_LOW_PRIORITY "m.lowpriority"

/**
 * LATTICE_ROOM_GROUPS_EVENT:
 *
 * The account data type the order of the groups is stored in, as
 * `{"order": ["m.favourite", "people", "u.Work", "rooms", "m.lowpriority"]}`.
 */
#define LATTICE_ROOM_GROUPS_EVENT "org.lattice.room_groups"

/**
 * LATTICE_ROOM_GROUP_MAX_GROUPS:
 *
 * The most groups an order holds (built-ins included).
 */
#define LATTICE_ROOM_GROUP_MAX_GROUPS (64)

/**
 * LATTICE_ROOM_GROUP_MAX_NAME_CHARS:
 *
 * The longest name a group of the user's may have, in characters.
 */
#define LATTICE_ROOM_GROUP_MAX_NAME_CHARS (64)

/**
 * LatticeRoomGroupKind:
 * @LATTICE_ROOM_GROUP_KIND_INVITES: invitations
 * @LATTICE_ROOM_GROUP_KIND_FAVOURITES: `m.favourite`
 * @LATTICE_ROOM_GROUP_KIND_PEOPLE: direct chats in no other group
 * @LATTICE_ROOM_GROUP_KIND_ROOMS: other rooms in no other group
 * @LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY: `m.lowpriority`
 * @LATTICE_ROOM_GROUP_KIND_CUSTOM: one of the user's (a `u.*` tag)
 * @LATTICE_ROOM_GROUP_KIND_SMART_FOLDERS: the smart folders
 *   (%LATTICE_ROOM_GROUP_SMART_FOLDERS)
 *
 * What a group of the room list is.  Append-only.
 */
typedef enum
{
	LATTICE_ROOM_GROUP_KIND_INVITES,
	LATTICE_ROOM_GROUP_KIND_FAVOURITES,
	LATTICE_ROOM_GROUP_KIND_PEOPLE,
	LATTICE_ROOM_GROUP_KIND_ROOMS,
	LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY,
	LATTICE_ROOM_GROUP_KIND_CUSTOM,
	LATTICE_ROOM_GROUP_KIND_SMART_FOLDERS
} LatticeRoomGroupKind;

GType
lattice_room_group_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_ROOM_GROUP_KIND (lattice_room_group_kind_get_type ())

#define LATTICE_TYPE_ROOM_GROUP (lattice_room_group_get_type ())
G_DECLARE_FINAL_TYPE(LatticeRoomGroup, lattice_room_group, LATTICE, ROOM_GROUP, GObject)

LatticeRoomGroup *
lattice_room_group_new(
	const gchar *id
);

const gchar *
lattice_room_group_get_id(
	LatticeRoomGroup *self
);

const gchar *
lattice_room_group_get_name(
	LatticeRoomGroup *self
);

LatticeRoomGroupKind
lattice_room_group_get_kind(
	LatticeRoomGroup *self
);

gboolean
lattice_room_group_id_is_valid(
	const gchar *id
);

LatticeRoomGroupKind
lattice_room_group_kind_for_id(
	const gchar *id
);

gchar *
lattice_room_group_name_for_id(
	const gchar *id
);

gchar *
lattice_room_group_id_for_name(
	const gchar  *name,
	GError      **error
);

gchar **
lattice_room_group_normalize_order(
	const gchar * const *ids
);

G_END_DECLS

#endif /* LATTICE_ROOM_GROUP_H */
