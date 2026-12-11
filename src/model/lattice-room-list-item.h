/* lattice-room-list-item.h - one room of the room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ROOM_LIST_ITEM_H
#define LATTICE_ROOM_LIST_ITEM_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "model/lattice-event-data.h"

G_BEGIN_DECLS

/**
 * LatticeRoomFlags:
 * @LATTICE_ROOM_FLAGS_NONE: none
 * @LATTICE_ROOM_FLAGS_DM: a direct chat (`m.direct`)
 * @LATTICE_ROOM_FLAGS_FAVOURITE: tagged `m.favourite`
 * @LATTICE_ROOM_FLAGS_LOW_PRIORITY: tagged `m.lowpriority`
 * @LATTICE_ROOM_FLAGS_INVITE: an invitation not yet accepted
 * @LATTICE_ROOM_FLAGS_ENCRYPTED: end-to-end encrypted
 * @LATTICE_ROOM_FLAGS_SPACE: a space, not a chat
 * @LATTICE_ROOM_FLAGS_UNVERIFIED: encrypted, and some member session is
 *   not verified
 * @LATTICE_ROOM_FLAGS_VERIFIED: encrypted, and every member session is
 *   verified
 * @LATTICE_ROOM_FLAGS_IDENTITY_CHANGED: a member's encryption identity was
 *   reset
 * @LATTICE_ROOM_FLAGS_CALL: a call is in progress (someone holds a
 *   MatrixRTC membership)
 * @LATTICE_ROOM_FLAGS_SMART_FOLDER: not a room: a smart folder's row
 *   (lattice_room_list_item_get_smart_folder_id())
 *
 * Room properties, combined bitwise.  Values are append-only.
 */
typedef enum /*< flags >*/
{
	LATTICE_ROOM_FLAGS_NONE         = 0,
	LATTICE_ROOM_FLAGS_DM           = 1 << 0,
	LATTICE_ROOM_FLAGS_FAVOURITE    = 1 << 1,
	LATTICE_ROOM_FLAGS_LOW_PRIORITY = 1 << 2,
	LATTICE_ROOM_FLAGS_INVITE       = 1 << 3,
	LATTICE_ROOM_FLAGS_ENCRYPTED    = 1 << 4,
	LATTICE_ROOM_FLAGS_SPACE        = 1 << 5,
	LATTICE_ROOM_FLAGS_UNVERIFIED   = 1 << 6,
	LATTICE_ROOM_FLAGS_VERIFIED     = 1 << 7,
	LATTICE_ROOM_FLAGS_IDENTITY_CHANGED = 1 << 8,
	LATTICE_ROOM_FLAGS_CALL         = 1 << 9,
	LATTICE_ROOM_FLAGS_SMART_FOLDER = 1 << 10
} LatticeRoomFlags;

GType
lattice_room_flags_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_ROOM_FLAGS (lattice_room_flags_get_type ())

/**
 * LatticePresence:
 * @LATTICE_PRESENCE_UNKNOWN: nothing known, not a direct chat, or
 *   `security.show_presence` is off
 * @LATTICE_PRESENCE_OFFLINE: offline
 * @LATTICE_PRESENCE_UNAVAILABLE: away (idle)
 * @LATTICE_PRESENCE_ONLINE: online
 *
 * The other person's presence in a direct chat
 * (#LatticeRoomListItem:presence).
 */
typedef enum
{
	LATTICE_PRESENCE_UNKNOWN,
	LATTICE_PRESENCE_OFFLINE,
	LATTICE_PRESENCE_UNAVAILABLE,
	LATTICE_PRESENCE_ONLINE
} LatticePresence;

GType
lattice_presence_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_PRESENCE (lattice_presence_get_type ())

/* ── LatticeRoomData ─────────────────────────────────────────────────── */

typedef struct _LatticeRoomData LatticeRoomData;

/**
 * LatticeRoomData:
 * @room_id: the room id
 * @name: (nullable): the computed display name
 * @canonical_alias: (nullable): `#alias:server`
 * @avatar_mxc: (nullable): the room avatar
 * @topic: (nullable): the topic
 * @last_message: (nullable): a plain-text preview of the latest message
 * @last_activity_ms: timestamp of the latest activity
 * @unread_count: unread notifications
 * @highlight_count: unread highlights (mentions)
 * @flags: #LatticeRoomFlags
 * @spaces: (array zero-terminated=1) (nullable): the spaces the room is in
 * @tags: (array zero-terminated=1) (nullable): the room's tags (`m.tag`):
 *   `m.favourite`, `m.lowpriority` and `u.*` decide its group
 *
 * One room as the room list model takes it: plain data, filled by the
 * matrix-glib bridge.
 */
struct _LatticeRoomData
{
	gchar            *room_id;
	gchar            *name;
	gchar            *canonical_alias;
	gchar            *avatar_mxc;
	gchar            *topic;
	gchar            *last_message;
	gint64            last_activity_ms;
	guint             unread_count;
	guint             highlight_count;
	LatticeRoomFlags  flags;
	gchar           **spaces;
	gchar           **tags;
};

GType
lattice_room_data_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_ROOM_DATA (lattice_room_data_get_type ())

LatticeRoomData *
lattice_room_data_new(
	const gchar *room_id,
	const gchar *name
);

LatticeRoomData *
lattice_room_data_copy(
	const LatticeRoomData *data
);

void
lattice_room_data_free(
	LatticeRoomData *data
);

void
lattice_room_data_set_alias(
	LatticeRoomData *data,
	const gchar     *canonical_alias
);

void
lattice_room_data_set_details(
	LatticeRoomData *data,
	const gchar     *avatar_mxc,
	const gchar     *topic
);

void
lattice_room_data_set_activity(
	LatticeRoomData *data,
	gint64           last_activity_ms,
	const gchar     *last_message
);

void
lattice_room_data_set_counts(
	LatticeRoomData *data,
	guint            unread_count,
	guint            highlight_count
);

void
lattice_room_data_set_flags(
	LatticeRoomData  *data,
	LatticeRoomFlags  flags
);

void
lattice_room_data_set_spaces(
	LatticeRoomData     *data,
	const gchar * const *spaces
);

void
lattice_room_data_set_tags(
	LatticeRoomData     *data,
	const gchar * const *tags
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeRoomData, lattice_room_data_free)

/* ── LatticeRoomListItem ─────────────────────────────────────────────── */

#define LATTICE_TYPE_ROOM_LIST_ITEM (lattice_room_list_item_get_type ())

G_DECLARE_FINAL_TYPE(LatticeRoomListItem, lattice_room_list_item, LATTICE, ROOM_LIST_ITEM, GObject)

const gchar *
lattice_room_list_item_get_room_id(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_name(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_canonical_alias(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_avatar_mxc(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_topic(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_last_message(
	LatticeRoomListItem *self
);

gint64
lattice_room_list_item_get_last_activity(
	LatticeRoomListItem *self
);

guint
lattice_room_list_item_get_unread_count(
	LatticeRoomListItem *self
);

guint
lattice_room_list_item_get_highlight_count(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_ai_mark(
	LatticeRoomListItem *self
);

LatticePresence
lattice_room_list_item_get_presence(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_status_message(
	LatticeRoomListItem *self
);

LatticeRoomFlags
lattice_room_list_item_get_flags(
	LatticeRoomListItem *self
);

const gchar * const *
lattice_room_list_item_get_spaces(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_smart_folder_id(
	LatticeRoomListItem *self
);

const gchar * const *
lattice_room_list_item_get_tags(
	LatticeRoomListItem *self
);

gboolean
lattice_room_list_item_in_space(
	LatticeRoomListItem *self,
	const gchar         *space_id
);

LatticeTrustLevel
lattice_room_flags_get_trust(
	LatticeRoomFlags flags
);

G_END_DECLS

#endif /* LATTICE_ROOM_LIST_ITEM_H */
