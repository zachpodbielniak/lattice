/* lattice-room.h - one room of an account: details and management
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ROOM_H
#define LATTICE_ROOM_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "model/lattice-member.h"

G_BEGIN_DECLS

/**
 * LatticeJoinRule:
 * @LATTICE_JOIN_RULE_UNKNOWN: not set or not understood
 * @LATTICE_JOIN_RULE_PUBLIC: anyone may join
 * @LATTICE_JOIN_RULE_INVITE: invitation only
 * @LATTICE_JOIN_RULE_KNOCK: users may ask to join
 * @LATTICE_JOIN_RULE_RESTRICTED: members of given rooms or spaces may join
 * @LATTICE_JOIN_RULE_KNOCK_RESTRICTED: restricted, others may knock
 * @LATTICE_JOIN_RULE_PRIVATE: reserved by the specification
 *
 * Who may join a room.  Append-only.
 */
typedef enum
{
	LATTICE_JOIN_RULE_UNKNOWN,
	LATTICE_JOIN_RULE_PUBLIC,
	LATTICE_JOIN_RULE_INVITE,
	LATTICE_JOIN_RULE_KNOCK,
	LATTICE_JOIN_RULE_RESTRICTED,
	LATTICE_JOIN_RULE_KNOCK_RESTRICTED,
	LATTICE_JOIN_RULE_PRIVATE
} LatticeJoinRule;

GType
lattice_join_rule_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_JOIN_RULE (lattice_join_rule_get_type ())

/**
 * LatticeHistoryVisibility:
 * @LATTICE_HISTORY_VISIBILITY_SHARED: members see everything since the
 *   setting was chosen
 * @LATTICE_HISTORY_VISIBILITY_INVITED: members see history from their
 *   invitation on
 * @LATTICE_HISTORY_VISIBILITY_JOINED: members see history from joining on
 * @LATTICE_HISTORY_VISIBILITY_WORLD_READABLE: anyone may read the history
 *
 * Who may read a room's history.  Append-only.
 */
typedef enum
{
	LATTICE_HISTORY_VISIBILITY_SHARED,
	LATTICE_HISTORY_VISIBILITY_INVITED,
	LATTICE_HISTORY_VISIBILITY_JOINED,
	LATTICE_HISTORY_VISIBILITY_WORLD_READABLE
} LatticeHistoryVisibility;

GType
lattice_history_visibility_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_HISTORY_VISIBILITY (lattice_history_visibility_get_type ())

/**
 * LatticeRoomPermission:
 * @LATTICE_ROOM_PERMISSION_SET_NAME: change the name
 * @LATTICE_ROOM_PERMISSION_SET_TOPIC: change the topic
 * @LATTICE_ROOM_PERMISSION_SET_AVATAR: change the avatar
 * @LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION: turn on encryption
 * @LATTICE_ROOM_PERMISSION_SET_JOIN_RULE: change who may join
 * @LATTICE_ROOM_PERMISSION_SET_HISTORY_VISIBILITY: change who may read
 *   history
 * @LATTICE_ROOM_PERMISSION_SET_GUEST_ACCESS: allow or forbid guests
 * @LATTICE_ROOM_PERMISSION_SET_POWER_LEVELS: change power levels
 * @LATTICE_ROOM_PERMISSION_INVITE: invite users
 * @LATTICE_ROOM_PERMISSION_KICK: remove members
 * @LATTICE_ROOM_PERMISSION_BAN: ban and unban users
 * @LATTICE_ROOM_PERMISSION_REDACT_OTHERS: delete others' messages
 * @LATTICE_ROOM_PERMISSION_SEND_MESSAGE: send messages
 * @LATTICE_ROOM_PERMISSION_MANAGE_SPACE: add rooms to or remove them from
 *   this space (`m.space.child`)
 * @LATTICE_ROOM_PERMISSION_UPGRADE: upgrade the room (`m.room.tombstone`)
 * @LATTICE_ROOM_PERMISSION_SET_SERVER_ACL: change the server ACL
 * @LATTICE_ROOM_PERMISSION_PIN: pin and unpin messages
 * @LATTICE_ROOM_PERMISSION_SET_ADDRESSES: publish addresses
 *   (`m.room.canonical_alias`)
 *   (`m.room.pinned_events`)
 *
 * What the signed-in user may do in a room, per its power levels.  The
 * server has the final say.  Append-only.
 */
typedef enum
{
	LATTICE_ROOM_PERMISSION_SET_NAME,
	LATTICE_ROOM_PERMISSION_SET_TOPIC,
	LATTICE_ROOM_PERMISSION_SET_AVATAR,
	LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION,
	LATTICE_ROOM_PERMISSION_SET_JOIN_RULE,
	LATTICE_ROOM_PERMISSION_SET_HISTORY_VISIBILITY,
	LATTICE_ROOM_PERMISSION_SET_GUEST_ACCESS,
	LATTICE_ROOM_PERMISSION_SET_POWER_LEVELS,
	LATTICE_ROOM_PERMISSION_INVITE,
	LATTICE_ROOM_PERMISSION_KICK,
	LATTICE_ROOM_PERMISSION_BAN,
	LATTICE_ROOM_PERMISSION_REDACT_OTHERS,
	LATTICE_ROOM_PERMISSION_SEND_MESSAGE,
	LATTICE_ROOM_PERMISSION_MANAGE_SPACE,
	LATTICE_ROOM_PERMISSION_UPGRADE,
	LATTICE_ROOM_PERMISSION_SET_SERVER_ACL,
	LATTICE_ROOM_PERMISSION_PIN,
	LATTICE_ROOM_PERMISSION_SET_ADDRESSES
} LatticeRoomPermission;

GType
lattice_room_permission_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_ROOM_PERMISSION (lattice_room_permission_get_type ())

/* ── LatticeRoom ─────────────────────────────────────────────────────── */

#define LATTICE_TYPE_ROOM (lattice_room_get_type ())

G_DECLARE_FINAL_TYPE(LatticeRoom, lattice_room, LATTICE, ROOM, GObject)

const gchar *
lattice_room_get_room_id(
	LatticeRoom *self
);

const gchar *
lattice_room_get_display_name(
	LatticeRoom *self
);

const gchar *
lattice_room_get_name(
	LatticeRoom *self
);

const gchar *
lattice_room_get_topic(
	LatticeRoom *self
);

const gchar *
lattice_room_get_avatar_mxc(
	LatticeRoom *self
);

const gchar *
lattice_room_get_canonical_alias(
	LatticeRoom *self
);

gboolean
lattice_room_get_encrypted(
	LatticeRoom *self
);

LatticeJoinRule
lattice_room_get_join_rule(
	LatticeRoom *self
);

LatticeHistoryVisibility
lattice_room_get_history_visibility(
	LatticeRoom *self
);

gboolean
lattice_room_get_guest_access(
	LatticeRoom *self
);

LatticeMembership
lattice_room_get_membership(
	LatticeRoom *self
);

gboolean
lattice_room_get_ready(
	LatticeRoom *self
);

gboolean
lattice_room_get_is_direct(
	LatticeRoom *self
);

gboolean
lattice_room_get_is_space(
	LatticeRoom *self
);

guint
lattice_room_get_joined_member_count(
	LatticeRoom *self
);

gint64
lattice_room_get_own_power_level(
	LatticeRoom *self
);

gboolean
lattice_room_can(
	LatticeRoom           *self,
	LatticeRoomPermission  permission
);

GListModel *
lattice_room_get_members(
	LatticeRoom *self
);

/* ── addresses (lattice-room-addresses.c) ────────────────────────────── */

gchar **
lattice_room_get_other_addresses(
	LatticeRoom *self
);

gchar *
lattice_room_get_address_server(
	LatticeRoom *self
);

gchar *
lattice_room_normalize_address(
	LatticeRoom  *self,
	const gchar  *text,
	GError      **error
);

void
lattice_room_publish_addresses_async(
	LatticeRoom         *self,
	const gchar         *main_address,
	const gchar * const *others,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_add_local_address_async(
	LatticeRoom         *self,
	const gchar         *address,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_remove_local_address_async(
	LatticeRoom         *self,
	const gchar         *address,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_set_listed_async(
	LatticeRoom         *self,
	gboolean             listed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_load_local_addresses_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar **
lattice_room_load_local_addresses_finish(
	LatticeRoom   *self,
	GAsyncResult  *result,
	gboolean      *listed,
	GError       **error
);

/* Actions: each completes through lattice_room_action_finish(). */

gboolean
lattice_room_action_finish(
	LatticeRoom   *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_room_set_name_async(
	LatticeRoom         *self,
	const gchar         *name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_set_topic_async(
	LatticeRoom         *self,
	const gchar         *topic,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_set_avatar_async(
	LatticeRoom         *self,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_enable_encryption_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_set_join_rule_async(
	LatticeRoom         *self,
	LatticeJoinRule      join_rule,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_set_history_visibility_async(
	LatticeRoom              *self,
	LatticeHistoryVisibility  visibility,
	GCancellable             *cancellable,
	GAsyncReadyCallback       callback,
	gpointer                  user_data
);

void
lattice_room_set_guest_access_async(
	LatticeRoom         *self,
	gboolean             allowed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_set_power_level_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	gint64               level,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_invite_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_kick_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_ban_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_unban_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_leave_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_forget_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_accept_invite_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_room_decline_invite_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* ── LatticePublicRoom ───────────────────────────────────────────────── */

#define LATTICE_TYPE_PUBLIC_ROOM (lattice_public_room_get_type ())

G_DECLARE_FINAL_TYPE(LatticePublicRoom, lattice_public_room, LATTICE, PUBLIC_ROOM, GObject)

const gchar *
lattice_public_room_get_room_id(
	LatticePublicRoom *self
);

const gchar *
lattice_public_room_get_name(
	LatticePublicRoom *self
);

const gchar *
lattice_public_room_get_topic(
	LatticePublicRoom *self
);

const gchar *
lattice_public_room_get_canonical_alias(
	LatticePublicRoom *self
);

const gchar *
lattice_public_room_get_avatar_mxc(
	LatticePublicRoom *self
);

guint
lattice_public_room_get_member_count(
	LatticePublicRoom *self
);

gboolean
lattice_public_room_get_world_readable(
	LatticePublicRoom *self
);

/* ── pinned messages ─────────────────────────────────────────────────── */

/**
 * LATTICE_ROOM_PINNED_MAX:
 *
 * The most messages lattice keeps pinned in a room; pinning one more
 * unpins the oldest.
 */
#define LATTICE_ROOM_PINNED_MAX (100)

gchar **
lattice_room_get_pinned_events(
	LatticeRoom *self
);

gboolean
lattice_room_is_pinned(
	LatticeRoom *self,
	const gchar *event_id
);

void
lattice_room_set_pinned_async(
	LatticeRoom         *self,
	const gchar         *event_id,
	gboolean             pinned,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_END_DECLS

#endif /* LATTICE_ROOM_H */
