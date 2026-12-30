/* lattice-room.c - one room of an account: details and management
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeRoom is what a room settings page, a member list or a slash
 * command acts on: the room's details (re-notified whenever matrix-glib's
 * MatrixRoom changes), what the signed-in user may do (power levels), and
 * every management action as an async call completed by
 * lattice_room_action_finish().  Identifiers are validated by matrix-glib
 * before any request; the server has the final word on permissions.
 *
 * Turning encryption on is irreversible (matrix-glib refuses to turn it
 * off again, stricter than the specification); a frontend must say so
 * before calling lattice_room_enable_encryption_async().
 *
 * LatticePublicRoom is one entry of the public room directory, built from
 * the server's untrusted JSON with every field checked.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

/* ── enums ───────────────────────────────────────────────────────────── */

GType
lattice_join_rule_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_JOIN_RULE_UNKNOWN, "LATTICE_JOIN_RULE_UNKNOWN", "unknown" },
		{ LATTICE_JOIN_RULE_PUBLIC, "LATTICE_JOIN_RULE_PUBLIC", "public" },
		{ LATTICE_JOIN_RULE_INVITE, "LATTICE_JOIN_RULE_INVITE", "invite" },
		{ LATTICE_JOIN_RULE_KNOCK, "LATTICE_JOIN_RULE_KNOCK", "knock" },
		{ LATTICE_JOIN_RULE_RESTRICTED, "LATTICE_JOIN_RULE_RESTRICTED", "restricted" },
		{ LATTICE_JOIN_RULE_KNOCK_RESTRICTED, "LATTICE_JOIN_RULE_KNOCK_RESTRICTED", "knock-restricted" },
		{ LATTICE_JOIN_RULE_PRIVATE, "LATTICE_JOIN_RULE_PRIVATE", "private" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeJoinRule"), values));
	return type_id;
}

GType
lattice_history_visibility_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_HISTORY_VISIBILITY_SHARED, "LATTICE_HISTORY_VISIBILITY_SHARED", "shared" },
		{ LATTICE_HISTORY_VISIBILITY_INVITED, "LATTICE_HISTORY_VISIBILITY_INVITED", "invited" },
		{ LATTICE_HISTORY_VISIBILITY_JOINED, "LATTICE_HISTORY_VISIBILITY_JOINED", "joined" },
		{ LATTICE_HISTORY_VISIBILITY_WORLD_READABLE, "LATTICE_HISTORY_VISIBILITY_WORLD_READABLE", "world-readable" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeHistoryVisibility"),
		                                                   values));
	return type_id;
}

GType
lattice_room_permission_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_ROOM_PERMISSION_SET_NAME, "LATTICE_ROOM_PERMISSION_SET_NAME", "set-name" },
		{ LATTICE_ROOM_PERMISSION_SET_TOPIC, "LATTICE_ROOM_PERMISSION_SET_TOPIC", "set-topic" },
		{ LATTICE_ROOM_PERMISSION_SET_AVATAR, "LATTICE_ROOM_PERMISSION_SET_AVATAR", "set-avatar" },
		{ LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION, "LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION",
		  "enable-encryption" },
		{ LATTICE_ROOM_PERMISSION_SET_JOIN_RULE, "LATTICE_ROOM_PERMISSION_SET_JOIN_RULE", "set-join-rule" },
		{ LATTICE_ROOM_PERMISSION_SET_HISTORY_VISIBILITY, "LATTICE_ROOM_PERMISSION_SET_HISTORY_VISIBILITY",
		  "set-history-visibility" },
		{ LATTICE_ROOM_PERMISSION_SET_GUEST_ACCESS, "LATTICE_ROOM_PERMISSION_SET_GUEST_ACCESS",
		  "set-guest-access" },
		{ LATTICE_ROOM_PERMISSION_SET_POWER_LEVELS, "LATTICE_ROOM_PERMISSION_SET_POWER_LEVELS",
		  "set-power-levels" },
		{ LATTICE_ROOM_PERMISSION_INVITE, "LATTICE_ROOM_PERMISSION_INVITE", "invite" },
		{ LATTICE_ROOM_PERMISSION_KICK, "LATTICE_ROOM_PERMISSION_KICK", "kick" },
		{ LATTICE_ROOM_PERMISSION_BAN, "LATTICE_ROOM_PERMISSION_BAN", "ban" },
		{ LATTICE_ROOM_PERMISSION_REDACT_OTHERS, "LATTICE_ROOM_PERMISSION_REDACT_OTHERS", "redact-others" },
		{ LATTICE_ROOM_PERMISSION_SEND_MESSAGE, "LATTICE_ROOM_PERMISSION_SEND_MESSAGE", "send-message" },
		{ LATTICE_ROOM_PERMISSION_MANAGE_SPACE, "LATTICE_ROOM_PERMISSION_MANAGE_SPACE", "manage-space" },
		{ LATTICE_ROOM_PERMISSION_UPGRADE, "LATTICE_ROOM_PERMISSION_UPGRADE", "upgrade" },
		{ LATTICE_ROOM_PERMISSION_SET_SERVER_ACL, "LATTICE_ROOM_PERMISSION_SET_SERVER_ACL", "set-server-acl" },
		{ LATTICE_ROOM_PERMISSION_PIN, "LATTICE_ROOM_PERMISSION_PIN", "pin" },
		{ LATTICE_ROOM_PERMISSION_SET_ADDRESSES, "LATTICE_ROOM_PERMISSION_SET_ADDRESSES", "set-addresses" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeRoomPermission"),
		                                                   values));
	return type_id;
}

/* matrix-glib's membership, in lattice's terms. */
LatticeMembership
lattice_membership_from_matrix(
	MatrixMembership membership
){
	switch (membership)
	{
	case MATRIX_MEMBERSHIP_JOIN:
		return LATTICE_MEMBERSHIP_JOIN;
	case MATRIX_MEMBERSHIP_INVITE:
		return LATTICE_MEMBERSHIP_INVITE;
	case MATRIX_MEMBERSHIP_LEAVE:
		return LATTICE_MEMBERSHIP_LEAVE;
	case MATRIX_MEMBERSHIP_BAN:
		return LATTICE_MEMBERSHIP_BAN;
	case MATRIX_MEMBERSHIP_KNOCK:
		return LATTICE_MEMBERSHIP_KNOCK;
	case MATRIX_MEMBERSHIP_NONE:
	default:
		return LATTICE_MEMBERSHIP_NONE;
	}
}

/* ── LatticeRoom ─────────────────────────────────────────────────────── */

/**
 * LatticeRoom:
 *
 * A room of a signed-in account, for settings and moderation.  Get one
 * with lattice_account_get_room().
 */
struct _LatticeRoom
{
	GObject         parent_instance;

	LatticeAccount *account;   /* weak: the account outlives its rooms */
	MatrixRoom     *room;      /* ref; NULL for an offline (demo) room */
	GListModel     *members;   /* ref */
	gulong          notify_id;
	gulong          state_id;
	gchar          *display_name;

	/* an offline room (the demo account): fixed details, no actions */
	gchar          *off_id;
	gchar          *off_name;
	gchar          *off_alias;
	gchar          *off_topic;
	LatticeRoomFlags off_flags;
	LatticeTimelineModel *off_timeline;  /* ref: what an export reads */
	GStrv           off_pinned;          /* the demo's pins (kept here) */
	LatticeDemoSource    *off_demo;      /* weak: the demo's media */

	/* a room of an account the daemon has: @room is NULL here too, the
	 * details are the daemon's and the actions go there */
	JsonObject     *details;
};

G_DEFINE_FINAL_TYPE(LatticeRoom, lattice_room, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ROOM_ID,
	PROP_DISPLAY_NAME,
	PROP_NAME,
	PROP_TOPIC,
	PROP_AVATAR_MXC,
	PROP_CANONICAL_ALIAS,
	PROP_ENCRYPTED,
	PROP_JOIN_RULE,
	PROP_HISTORY_VISIBILITY,
	PROP_GUEST_ACCESS,
	PROP_MEMBERSHIP,
	PROP_IS_DIRECT,
	PROP_IS_SPACE,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* An enum value's nick, as the daemon's messages name it. */
static const gchar *
nick_of(
	GType type,
	gint  value
){
	GEnumClass *klass = g_type_class_ref(type);
	GEnumValue *found = g_enum_get_value(klass, value);
	/* the class of a static type stays: so does the nick */
	const gchar *nick = found != NULL ? found->value_nick : NULL;

	g_type_class_unref(klass);
	return nick;
}

/* The daemon runs @action when it has the room; FALSE otherwise. */
static gboolean
remote_action(
	LatticeRoom         *self,
	const gchar         *action,
	const gchar         *text,
	const gchar         *user_id,
	gint64               level,
	gboolean             on,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeRemoteAccount *remote = self->account != NULL ? lattice_account_get_remote_internal(self->account) : NULL;
	JsonObject *params;
	GTask *task;

	if (self->details == NULL)
		return FALSE;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_room_action_finish);
	if (remote == NULL || !lattice_room_get_ready(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s",
		                        remote == NULL ? "not signed in" : "this room is still loading");
		g_object_unref(task);
		return TRUE;
	}
	params = json_object_new();
	lattice_ipc_set_string(params, "room", self->off_id);
	lattice_ipc_set_string(params, "action", action);
	lattice_ipc_set_string(params, "text", text);
	lattice_ipc_set_string(params, "user_id", user_id);
	json_object_set_int_member(params, "level", level);
	json_object_set_boolean_member(params, "on", on);
	lattice_remote_account_run(remote, "room.action", params, task);
	return TRUE;
}

static void
lattice_room_dispose(
	GObject *object
){
	LatticeRoom *self;

	self = LATTICE_ROOM(object);
	if (self->room != NULL)
	{
		g_clear_signal_handler(&self->notify_id, self->room);
		g_clear_signal_handler(&self->state_id, self->room);
	}
	if (self->account != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->account), (gpointer *)&self->account);
	self->account = NULL;
	if (self->off_demo != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->off_demo), (gpointer *)&self->off_demo);
	self->off_demo = NULL;
	g_clear_pointer(&self->details, json_object_unref);
	g_clear_object(&self->off_timeline);
	g_clear_object(&self->room);
	g_clear_object(&self->members);
	G_OBJECT_CLASS(lattice_room_parent_class)->dispose(object);
}

static void
lattice_room_finalize(
	GObject *object
){
	LatticeRoom *self = LATTICE_ROOM(object);

	g_free(self->off_id);
	g_free(self->off_name);
	g_free(self->off_alias);
	g_free(self->off_topic);
	g_strfreev(self->off_pinned);
	g_free(self->display_name);
	G_OBJECT_CLASS(lattice_room_parent_class)->finalize(object);
}

static void
lattice_room_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeRoom *self;

	self = LATTICE_ROOM(object);
	switch (prop_id)
	{
	case PROP_ROOM_ID:
		g_value_set_string(value, lattice_room_get_room_id(self));
		break;
	case PROP_DISPLAY_NAME:
		g_value_set_string(value, lattice_room_get_display_name(self));
		break;
	case PROP_NAME:
		g_value_set_string(value, lattice_room_get_name(self));
		break;
	case PROP_TOPIC:
		g_value_set_string(value, lattice_room_get_topic(self));
		break;
	case PROP_AVATAR_MXC:
		g_value_set_string(value, lattice_room_get_avatar_mxc(self));
		break;
	case PROP_CANONICAL_ALIAS:
		g_value_set_string(value, lattice_room_get_canonical_alias(self));
		break;
	case PROP_ENCRYPTED:
		g_value_set_boolean(value, lattice_room_get_encrypted(self));
		break;
	case PROP_JOIN_RULE:
		g_value_set_enum(value, lattice_room_get_join_rule(self));
		break;
	case PROP_HISTORY_VISIBILITY:
		g_value_set_enum(value, lattice_room_get_history_visibility(self));
		break;
	case PROP_GUEST_ACCESS:
		g_value_set_boolean(value, lattice_room_get_guest_access(self));
		break;
	case PROP_MEMBERSHIP:
		g_value_set_enum(value, lattice_room_get_membership(self));
		break;
	case PROP_IS_DIRECT:
		g_value_set_boolean(value, lattice_room_get_is_direct(self));
		break;
	case PROP_IS_SPACE:
		g_value_set_boolean(value, lattice_room_get_is_space(self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_room_class_init(
	LatticeRoomClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_room_dispose;
	object_class->finalize = lattice_room_finalize;
	object_class->get_property = lattice_room_get_property;

	/**
	 * LatticeRoom:room-id:
	 *
	 * The room id.
	 */
	props[PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeRoom:display-name:
	 *
	 * The name to show (name, alias or members), one clean line.
	 */
	props[PROP_DISPLAY_NAME] = g_param_spec_string("display-name", NULL, NULL, NULL, ro);
	/**
	 * LatticeRoom:name:
	 *
	 * The `m.room.name`, or %NULL.
	 */
	props[PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL, ro);
	/**
	 * LatticeRoom:topic:
	 *
	 * The topic (untrusted plain text), or %NULL.
	 */
	props[PROP_TOPIC] = g_param_spec_string("topic", NULL, NULL, NULL, ro);
	/**
	 * LatticeRoom:avatar-mxc:
	 *
	 * The room avatar's `mxc://` URI, or %NULL.
	 */
	props[PROP_AVATAR_MXC] = g_param_spec_string("avatar-mxc", NULL, NULL, NULL, ro);
	/**
	 * LatticeRoom:canonical-alias:
	 *
	 * The main address, or %NULL.
	 */
	props[PROP_CANONICAL_ALIAS] = g_param_spec_string("canonical-alias", NULL, NULL, NULL, ro);
	/**
	 * LatticeRoom:encrypted:
	 *
	 * Whether the room is end-to-end encrypted (never turns off again).
	 */
	props[PROP_ENCRYPTED] = g_param_spec_boolean("encrypted", NULL, NULL, FALSE, ro);
	/**
	 * LatticeRoom:join-rule:
	 *
	 * Who may join.
	 */
	props[PROP_JOIN_RULE] = g_param_spec_enum("join-rule", NULL, NULL, LATTICE_TYPE_JOIN_RULE,
	                                          LATTICE_JOIN_RULE_UNKNOWN, ro);
	/**
	 * LatticeRoom:history-visibility:
	 *
	 * Who may read the history.
	 */
	props[PROP_HISTORY_VISIBILITY] = g_param_spec_enum("history-visibility", NULL, NULL,
	                                                   LATTICE_TYPE_HISTORY_VISIBILITY,
	                                                   LATTICE_HISTORY_VISIBILITY_SHARED, ro);
	/**
	 * LatticeRoom:guest-access:
	 *
	 * Whether guests may join.
	 */
	props[PROP_GUEST_ACCESS] = g_param_spec_boolean("guest-access", NULL, NULL, FALSE, ro);
	/**
	 * LatticeRoom:membership:
	 *
	 * The signed-in user's membership.
	 */
	props[PROP_MEMBERSHIP] = g_param_spec_enum("membership", NULL, NULL, LATTICE_TYPE_MEMBERSHIP,
	                                           LATTICE_MEMBERSHIP_NONE, ro);
	/**
	 * LatticeRoom:is-direct:
	 *
	 * Whether this is a direct chat (`m.direct`).
	 */
	props[PROP_IS_DIRECT] = g_param_spec_boolean("is-direct", NULL, NULL, FALSE, ro);
	/**
	 * LatticeRoom:is-space:
	 *
	 * Whether this is a space.
	 */
	props[PROP_IS_SPACE] = g_param_spec_boolean("is-space", NULL, NULL, FALSE, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeRoom::changed:
	 * @self: the room
	 *
	 * Room state changed (power levels, members, settings): permission
	 * checks may answer differently now.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                       NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_room_init(
	LatticeRoom *self
){
	(void)self;
}

/* MatrixRoom property names, and ours. */
static void
on_matrix_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeRoom *self;
	const gchar *name;
	static const struct
	{
		const gchar *matrix;
		guint        prop;
	} map[] = {
		{ "display-name", PROP_DISPLAY_NAME },
		{ "name", PROP_NAME },
		{ "topic", PROP_TOPIC },
		{ "avatar-url", PROP_AVATAR_MXC },
		{ "canonical-alias", PROP_CANONICAL_ALIAS },
		{ "encrypted", PROP_ENCRYPTED },
		{ "join-rule", PROP_JOIN_RULE },
		{ "history-visibility", PROP_HISTORY_VISIBILITY },
		{ "guest-access", PROP_GUEST_ACCESS },
		{ "membership", PROP_MEMBERSHIP },
		{ "is-direct", PROP_IS_DIRECT },
		{ "is-space", PROP_IS_SPACE },
	};
	guint i;

	(void)object;
	self = LATTICE_ROOM(user_data);
	name = g_param_spec_get_name(pspec);
	for (i = 0; i < G_N_ELEMENTS(map); i++)
		if (g_strcmp0(name, map[i].matrix) == 0)
			g_object_notify_by_pspec(G_OBJECT(self), props[map[i].prop]);
}

static void
on_matrix_state(
	MatrixRoom  *room,
	const gchar *event_type,
	const gchar *state_key,
	gpointer     user_data
){
	(void)room;
	(void)event_type;
	(void)state_key;
	g_signal_emit(user_data, signals[SIGNAL_CHANGED], 0);
}

LatticeRoom *
lattice_room_new_internal(
	LatticeAccount *account,
	MatrixRoom     *room,
	GListModel     *members
){
	LatticeRoom *self;

	self = g_object_new(LATTICE_TYPE_ROOM, NULL);
	self->account = account;
	g_object_add_weak_pointer(G_OBJECT(account), (gpointer *)&self->account);
	self->room = g_object_ref(room);
	self->members = (members != NULL) ? g_object_ref(members) : G_LIST_MODEL(g_list_store_new(LATTICE_TYPE_MEMBER));
	self->notify_id = g_signal_connect(room, "notify", G_CALLBACK(on_matrix_notify), self);
	self->state_id = g_signal_connect(room, "state-changed", G_CALLBACK(on_matrix_state), self);
	return self;
}

MatrixRoom *
lattice_room_get_matrix_room_internal(
	LatticeRoom *self
){
	return self->room;
}

/* The signed-in account the room belongs to; NULL for an offline room. */
LatticeAccount *
lattice_room_get_account_internal(
	LatticeRoom *self
){
	return self->account;
}

/*
 * lattice_room_set_offline_source_internal:
 *
 * Where an offline (demo) room's history and media come from, for
 * lattice_room_export_async(): the timeline is held, the demo source
 * only watched (it owns the room).
 */
void
lattice_room_set_offline_source_internal(
	LatticeRoom          *self,
	LatticeTimelineModel *timeline,
	LatticeDemoSource    *demo
){
	g_set_object(&self->off_timeline, timeline);
	if (self->off_demo != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->off_demo), (gpointer *)&self->off_demo);
	self->off_demo = demo;
	if (demo != NULL)
		g_object_add_weak_pointer(G_OBJECT(demo), (gpointer *)&self->off_demo);
}

LatticeTimelineModel *
lattice_room_get_offline_timeline_internal(
	LatticeRoom *self
){
	return self->off_timeline;
}

LatticeDemoSource *
lattice_room_get_offline_demo_internal(
	LatticeRoom *self
){
	return self->off_demo;
}

/*
 * lattice_room_new_offline_internal:
 *
 * A room with fixed details and no server behind it (the offline demo
 * account): getters answer from what was given, the user may do
 * everything, and every action fails with LATTICE_ERROR_NOT_SUPPORTED.
 */
LatticeRoom *
lattice_room_new_offline_internal(
	const gchar      *room_id,
	const gchar      *name,
	const gchar      *alias,
	const gchar      *topic,
	LatticeRoomFlags  flags,
	GListModel       *members
){
	LatticeRoom *self;

	self = g_object_new(LATTICE_TYPE_ROOM, NULL);
	self->off_id = g_strdup(room_id);
	self->off_name = g_strdup(name);
	self->off_alias = g_strdup(alias);
	self->off_topic = g_strdup(topic);
	self->off_flags = flags;
	self->members = (members != NULL) ? g_object_ref(members) : G_LIST_MODEL(g_list_store_new(LATTICE_TYPE_MEMBER));
	return self;
}

/**
 * lattice_room_get_room_id:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none): the room id
 */
const gchar *
lattice_room_get_room_id(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (self->room == NULL)
		return self->off_id;
	return matrix_room_get_room_id(self->room);
}

/**
 * lattice_room_get_display_name:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none): the name to show, one line of plain text
 */
const gchar *
lattice_room_get_display_name(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	g_free(self->display_name);
	self->display_name = lattice_convert_clean_line(self->room != NULL ? matrix_room_get_display_name(self->room)
	                                                : self->details != NULL
	                                                ? lattice_ipc_get_string(self->details, "display_name")
	                                                : self->off_name, 256);
	return self->display_name;
}

/**
 * lattice_room_get_name:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none) (nullable): the room name, if one is set
 */
const gchar *
lattice_room_get_name(
	LatticeRoom *self
){
	const gchar *name;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (self->details != NULL)
		return lattice_ipc_get_string(self->details, "name");
	name = (self->room != NULL) ? matrix_room_get_name(self->room) : self->off_name;
	return (name != NULL && *name != '\0') ? name : NULL;
}

/**
 * lattice_room_get_topic:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none) (nullable): the topic (untrusted plain text)
 */
const gchar *
lattice_room_get_topic(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (self->details != NULL)
		return lattice_ipc_get_string(self->details, "topic");
	return (self->room != NULL) ? matrix_room_get_topic(self->room) : self->off_topic;
}

/**
 * lattice_room_get_avatar_mxc:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none) (nullable): the avatar's `mxc://` URI
 */
const gchar *
lattice_room_get_avatar_mxc(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (self->details != NULL)
		return lattice_ipc_get_string(self->details, "avatar_mxc");
	return (self->room != NULL) ? matrix_room_get_avatar_url(self->room) : NULL;
}

/**
 * lattice_room_get_canonical_alias:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none) (nullable): the main address
 */
const gchar *
lattice_room_get_canonical_alias(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (self->details != NULL)
		return lattice_ipc_get_string(self->details, "canonical_alias");
	return (self->room != NULL) ? matrix_room_get_canonical_alias(self->room) : self->off_alias;
}

/**
 * lattice_room_get_encrypted:
 * @self: a #LatticeRoom
 *
 * Returns: whether the room is end-to-end encrypted
 */
gboolean
lattice_room_get_encrypted(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	if (self->details != NULL)
		return lattice_ipc_get_bool(self->details, "encrypted");
	if (self->room == NULL)
		return (self->off_flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0;
	return matrix_room_is_encrypted(self->room);
}

/**
 * lattice_room_get_join_rule:
 * @self: a #LatticeRoom
 *
 * Returns: who may join
 */
LatticeJoinRule
lattice_room_get_join_rule(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), LATTICE_JOIN_RULE_UNKNOWN);
	if (self->details != NULL)
		return (LatticeJoinRule)lattice_ipc_get_enum(self->details, "join_rule", LATTICE_TYPE_JOIN_RULE,
		                                             LATTICE_JOIN_RULE_UNKNOWN);
	if (self->room == NULL)
		return (self->off_flags & LATTICE_ROOM_FLAGS_DM) ? LATTICE_JOIN_RULE_INVITE : LATTICE_JOIN_RULE_PUBLIC;
	switch (matrix_room_get_join_rule(self->room))
	{
	case MATRIX_JOIN_RULE_PUBLIC:
		return LATTICE_JOIN_RULE_PUBLIC;
	case MATRIX_JOIN_RULE_INVITE:
		return LATTICE_JOIN_RULE_INVITE;
	case MATRIX_JOIN_RULE_KNOCK:
		return LATTICE_JOIN_RULE_KNOCK;
	case MATRIX_JOIN_RULE_RESTRICTED:
		return LATTICE_JOIN_RULE_RESTRICTED;
	case MATRIX_JOIN_RULE_KNOCK_RESTRICTED:
		return LATTICE_JOIN_RULE_KNOCK_RESTRICTED;
	case MATRIX_JOIN_RULE_PRIVATE:
		return LATTICE_JOIN_RULE_PRIVATE;
	case MATRIX_JOIN_RULE_UNKNOWN:
	default:
		return LATTICE_JOIN_RULE_UNKNOWN;
	}
}

/**
 * lattice_room_get_history_visibility:
 * @self: a #LatticeRoom
 *
 * Returns: who may read the history
 */
LatticeHistoryVisibility
lattice_room_get_history_visibility(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), LATTICE_HISTORY_VISIBILITY_SHARED);
	if (self->details != NULL)
		return (LatticeHistoryVisibility)lattice_ipc_get_enum(self->details, "history_visibility",
		                                                      LATTICE_TYPE_HISTORY_VISIBILITY,
		                                                      LATTICE_HISTORY_VISIBILITY_SHARED);
	if (self->room == NULL)
		return LATTICE_HISTORY_VISIBILITY_SHARED;
	switch (matrix_room_get_history_visibility(self->room))
	{
	case MATRIX_HISTORY_VISIBILITY_INVITED:
		return LATTICE_HISTORY_VISIBILITY_INVITED;
	case MATRIX_HISTORY_VISIBILITY_JOINED:
		return LATTICE_HISTORY_VISIBILITY_JOINED;
	case MATRIX_HISTORY_VISIBILITY_WORLD_READABLE:
		return LATTICE_HISTORY_VISIBILITY_WORLD_READABLE;
	case MATRIX_HISTORY_VISIBILITY_SHARED:
	default:
		return LATTICE_HISTORY_VISIBILITY_SHARED;
	}
}

/**
 * lattice_room_get_guest_access:
 * @self: a #LatticeRoom
 *
 * Returns: whether guests may join
 */
gboolean
lattice_room_get_guest_access(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	if (self->details != NULL)
		return lattice_ipc_get_bool(self->details, "guest_access");
	if (self->room == NULL)
		return FALSE;
	return matrix_room_get_guest_access(self->room) == MATRIX_GUEST_ACCESS_CAN_JOIN;
}

/**
 * lattice_room_get_membership:
 * @self: a #LatticeRoom
 *
 * Returns: the signed-in user's membership
 */
LatticeMembership
lattice_room_get_membership(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), LATTICE_MEMBERSHIP_NONE);
	if (self->details != NULL)
		return (LatticeMembership)lattice_ipc_get_enum(self->details, "membership", LATTICE_TYPE_MEMBERSHIP,
		                                               LATTICE_MEMBERSHIP_NONE);
	if (self->room == NULL)
		return (self->off_flags & LATTICE_ROOM_FLAGS_INVITE) ? LATTICE_MEMBERSHIP_INVITE : LATTICE_MEMBERSHIP_JOIN;
	return lattice_membership_from_matrix(matrix_room_get_membership(self->room));
}

/**
 * lattice_room_get_is_direct:
 * @self: a #LatticeRoom
 *
 * Returns: whether this is a direct chat
 */
gboolean
lattice_room_get_is_direct(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	if (self->details != NULL)
		return lattice_ipc_get_bool(self->details, "direct");
	if (self->room == NULL)
		return (self->off_flags & LATTICE_ROOM_FLAGS_DM) != 0;
	return matrix_room_is_direct(self->room);
}

/**
 * lattice_room_get_is_space:
 * @self: a #LatticeRoom
 *
 * Returns: whether this is a space
 */
gboolean
lattice_room_get_is_space(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	if (self->details != NULL)
		return lattice_ipc_get_bool(self->details, "space");
	if (self->room == NULL)
		return (self->off_flags & LATTICE_ROOM_FLAGS_SPACE) != 0;
	return matrix_room_is_space(self->room);
}

/**
 * lattice_room_get_joined_member_count:
 * @self: a #LatticeRoom
 *
 * Returns: how many members have joined (the server's summary)
 */
guint
lattice_room_get_joined_member_count(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), 0);
	if (self->details != NULL && json_object_has_member(self->details, "joined_members"))
		return (guint)CLAMP(lattice_ipc_get_int(self->details, "joined_members", 0), 0, G_MAXINT);
	if (self->room == NULL)
		return g_list_model_get_n_items(self->members);
	return matrix_room_get_joined_member_count(self->room);
}

static const gchar *
own_id(
	LatticeRoom *self
){
	return (self->account != NULL) ? lattice_account_get_user_id(self->account) : NULL;
}

/**
 * lattice_room_get_own_power_level:
 * @self: a #LatticeRoom
 *
 * Returns: the signed-in user's power level
 */
gint64
lattice_room_get_own_power_level(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), 0);
	if (self->details != NULL)
		return lattice_ipc_get_int(self->details, "own_power_level", 0);
	if (self->room == NULL)
		return 100;
	if (own_id(self) == NULL)
		return 0;
	return matrix_room_get_user_power_level(self->room, own_id(self));
}

/**
 * lattice_room_can:
 * @self: a #LatticeRoom
 * @permission: what to check
 *
 * Whether the signed-in user may do @permission according to the room's
 * power levels (a UI hint; the server enforces).  Enabling encryption is
 * never allowed in a room that is already encrypted.
 *
 * Returns: %TRUE if allowed
 */
gboolean
lattice_room_can(
	LatticeRoom           *self,
	LatticeRoomPermission  permission
){
	const gchar *user;
	const gchar *state_type;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	/* what the daemon said the account may do: nothing before it did */
	if (self->details != NULL)
	{
		g_auto(GStrv) can = lattice_ipc_get_strv(self->details, "can");
		const gchar *nick = nick_of(LATTICE_TYPE_ROOM_PERMISSION, (gint)permission);

		return can != NULL && nick != NULL && g_strv_contains((const gchar * const *)can, nick);
	}
	if (self->room == NULL)
		return !(permission == LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION && lattice_room_get_encrypted(self));
	user = own_id(self);
	if (user == NULL)
		return FALSE;
	state_type = NULL;
	switch (permission)
	{
	case LATTICE_ROOM_PERMISSION_INVITE:
		return matrix_room_can_user(self->room, user, MATRIX_ROOM_ACTION_INVITE, NULL);
	case LATTICE_ROOM_PERMISSION_KICK:
		return matrix_room_can_user(self->room, user, MATRIX_ROOM_ACTION_KICK, NULL);
	case LATTICE_ROOM_PERMISSION_BAN:
		return matrix_room_can_user(self->room, user, MATRIX_ROOM_ACTION_BAN, NULL);
	case LATTICE_ROOM_PERMISSION_REDACT_OTHERS:
		return matrix_room_can_user(self->room, user, MATRIX_ROOM_ACTION_REDACT_OTHERS, NULL);
	case LATTICE_ROOM_PERMISSION_SEND_MESSAGE:
		return matrix_room_can_user(self->room, user, MATRIX_ROOM_ACTION_SEND_MESSAGE, "m.room.message");
	case LATTICE_ROOM_PERMISSION_SET_NAME:
		state_type = "m.room.name";
		break;
	case LATTICE_ROOM_PERMISSION_SET_TOPIC:
		state_type = "m.room.topic";
		break;
	case LATTICE_ROOM_PERMISSION_SET_AVATAR:
		state_type = "m.room.avatar";
		break;
	case LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION:
		if (matrix_room_is_encrypted(self->room))
			return FALSE;
		state_type = "m.room.encryption";
		break;
	case LATTICE_ROOM_PERMISSION_SET_JOIN_RULE:
		state_type = "m.room.join_rules";
		break;
	case LATTICE_ROOM_PERMISSION_SET_HISTORY_VISIBILITY:
		state_type = "m.room.history_visibility";
		break;
	case LATTICE_ROOM_PERMISSION_SET_GUEST_ACCESS:
		state_type = "m.room.guest_access";
		break;
	case LATTICE_ROOM_PERMISSION_SET_POWER_LEVELS:
		state_type = "m.room.power_levels";
		break;
	case LATTICE_ROOM_PERMISSION_MANAGE_SPACE:
		if (!matrix_room_is_space(self->room))
			return FALSE;
		state_type = "m.space.child";
		break;
	case LATTICE_ROOM_PERMISSION_UPGRADE:
		state_type = "m.room.tombstone";
		break;
	case LATTICE_ROOM_PERMISSION_SET_SERVER_ACL:
		state_type = "m.room.server_acl";
		break;
	case LATTICE_ROOM_PERMISSION_PIN:
		state_type = "m.room.pinned_events";
		break;
	case LATTICE_ROOM_PERMISSION_SET_ADDRESSES:
		state_type = "m.room.canonical_alias";
		break;
	default:
		return FALSE;
	}
	return matrix_room_can_user(self->room, user, MATRIX_ROOM_ACTION_SEND_STATE, state_type);
}

/**
 * lattice_room_get_members:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none): a #GListModel of #LatticeMember (with
 *   membership and power level), kept up to date
 */
GListModel *
lattice_room_get_members(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	return self->members;
}

/* ── actions ─────────────────────────────────────────────────────────── */

typedef gboolean (*RoomFinishFunc)(MatrixRoom *room, GAsyncResult *result, GError **error);

typedef struct
{
	RoomFinishFunc finish;
} ActionData;

/* A task for one action; @finish completes matrix-glib's call. */
static GTask *
action_task(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data,
	RoomFinishFunc       finish
){
	GTask *task;
	ActionData *data;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_room_action_finish);
	data = g_new0(ActionData, 1);
	data->finish = finish;
	g_task_set_task_data(task, data, g_free);
	if (self->room == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the offline demo cannot change rooms");
		g_object_unref(task);
		return NULL;
	}
	return task;
}

static void
on_action_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	ActionData *data;
	GError *error;

	task = G_TASK(user_data);
	data = g_task_get_task_data(task);
	error = NULL;
	if (!data->finish(MATRIX_ROOM(source), result, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/**
 * lattice_room_action_finish:
 * @self: a #LatticeRoom
 * @result: the #GAsyncResult of any lattice_room_*_async() action
 * @error: return location for a #GError
 *
 * Completes a room action.
 *
 * Returns: %TRUE if the server accepted it
 */
gboolean
lattice_room_action_finish(
	LatticeRoom   *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* Text fields: valid UTF-8, bounded, before anything is sent. */
static gboolean
check_text(
	GTask       *task,
	const gchar *text,
	gsize        max_bytes
){
	if (text == NULL || !g_utf8_validate(text, -1, NULL) || strlen(text) > max_bytes)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid or too long");
		g_object_unref(task);
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_room_set_name_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @name: the new name (empty removes it)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Renames the room.
 */
void
lattice_room_set_name_async(
	LatticeRoom         *self,
	const gchar         *name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "set_name", name, NULL, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_set_name_finish);
	if (task == NULL)
		return;
	if (!check_text(task, name, 255 * 4))
		return;
	matrix_room_set_name_async(self->room, name, cancellable, on_action_done, task);
}

/**
 * lattice_room_set_topic_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @topic: the new topic (empty removes it)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Changes the topic.
 */
void
lattice_room_set_topic_async(
	LatticeRoom         *self,
	const gchar         *topic,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "set_topic", topic, NULL, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_set_topic_finish);
	if (task == NULL)
		return;
	if (!check_text(task, topic, 16 * 1024))
		return;
	matrix_room_set_topic_async(self->room, topic, cancellable, on_action_done, task);
}

static void
on_avatar_uploaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeRoom *self;
	g_autofree gchar *mxc = NULL;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	mxc = lattice_account_upload_file_finish(LATTICE_ACCOUNT(source), result, &error);
	if (mxc == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	matrix_room_set_avatar_async(self->room, mxc, g_task_get_cancellable(task), on_action_done, task);
}

/**
 * lattice_room_set_avatar_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @path: (nullable): a local image (metadata stripped before upload), or
 *   %NULL to remove the avatar
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Changes the room avatar.
 */
void
lattice_room_set_avatar_async(
	LatticeRoom         *self,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "set_avatar", path, NULL, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_set_avatar_finish);
	if (task == NULL)
		return;
	if (path == NULL)
	{
		matrix_room_set_avatar_async(self->room, NULL, cancellable, on_action_done, task);
		return;
	}
	if (self->account == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the account is gone");
		g_object_unref(task);
		return;
	}
	lattice_account_upload_file_async(self->account, path, cancellable, on_avatar_uploaded, task);
}

/**
 * lattice_room_enable_encryption_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Turns on end-to-end encryption (Megolm).  This cannot be undone: the
 * frontend must warn before calling it.
 */
void
lattice_room_enable_encryption_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "enable_encryption", NULL, NULL, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_enable_encryption_finish);
	if (task == NULL)
		return;
	matrix_room_enable_encryption_async(self->room, cancellable, on_action_done, task);
}

/**
 * lattice_room_set_join_rule_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @join_rule: public, invite or knock (restricted rules need room lists
 *   and are not set from here)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Changes who may join.
 */
void
lattice_room_set_join_rule_async(
	LatticeRoom         *self,
	LatticeJoinRule      join_rule,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixJoinRule rule;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "set_join_rule", nick_of(LATTICE_TYPE_JOIN_RULE, (gint)join_rule), NULL, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_set_join_rule_finish);
	if (task == NULL)
		return;
	switch (join_rule)
	{
	case LATTICE_JOIN_RULE_PUBLIC:
		rule = MATRIX_JOIN_RULE_PUBLIC;
		break;
	case LATTICE_JOIN_RULE_INVITE:
		rule = MATRIX_JOIN_RULE_INVITE;
		break;
	case LATTICE_JOIN_RULE_KNOCK:
		rule = MATRIX_JOIN_RULE_KNOCK;
		break;
	default:
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "only public, invite and knock can be set here");
		g_object_unref(task);
		return;
	}
	matrix_room_set_join_rule_async(self->room, rule, cancellable, on_action_done, task);
}

/**
 * lattice_room_set_history_visibility_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @visibility: the new setting
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Changes who may read the history (from now on).
 */
void
lattice_room_set_history_visibility_async(
	LatticeRoom              *self,
	LatticeHistoryVisibility  visibility,
	GCancellable             *cancellable,
	GAsyncReadyCallback       callback,
	gpointer                  user_data
){
	GTask *task;
	MatrixHistoryVisibility value;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "set_history_visibility", nick_of(LATTICE_TYPE_HISTORY_VISIBILITY, (gint)visibility), NULL,
	                  0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_set_history_visibility_finish);
	if (task == NULL)
		return;
	switch (visibility)
	{
	case LATTICE_HISTORY_VISIBILITY_INVITED:
		value = MATRIX_HISTORY_VISIBILITY_INVITED;
		break;
	case LATTICE_HISTORY_VISIBILITY_JOINED:
		value = MATRIX_HISTORY_VISIBILITY_JOINED;
		break;
	case LATTICE_HISTORY_VISIBILITY_WORLD_READABLE:
		value = MATRIX_HISTORY_VISIBILITY_WORLD_READABLE;
		break;
	case LATTICE_HISTORY_VISIBILITY_SHARED:
	default:
		value = MATRIX_HISTORY_VISIBILITY_SHARED;
		break;
	}
	matrix_room_set_history_visibility_async(self->room, value, cancellable, on_action_done, task);
}

/**
 * lattice_room_set_guest_access_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @allowed: whether guests may join
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Allows or forbids guest access.
 */
void
lattice_room_set_guest_access_async(
	LatticeRoom         *self,
	gboolean             allowed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "set_guest_access", NULL, NULL, 0, allowed, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_set_guest_access_finish);
	if (task == NULL)
		return;
	matrix_room_set_guest_access_async(self->room, allowed ? MATRIX_GUEST_ACCESS_CAN_JOIN
	                                   : MATRIX_GUEST_ACCESS_FORBIDDEN, cancellable, on_action_done, task);
}

/**
 * lattice_room_set_power_level_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @user_id: a member
 * @level: the new power level (0 user, 50 moderator, 100 admin)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Changes one user's power level (the rest of the levels are kept).
 */
void
lattice_room_set_power_level_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	gint64               level,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "set_power_level", NULL, user_id, level, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_set_user_power_level_finish);
	if (task == NULL)
		return;
	matrix_room_set_user_power_level_async(self->room, user_id, level, cancellable, on_action_done, task);
}

/**
 * lattice_room_invite_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @user_id: whom to invite
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Invites a user.
 */
void
lattice_room_invite_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "invite", NULL, user_id, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_invite_finish);
	if (task == NULL)
		return;
	matrix_room_invite_async(self->room, user_id, NULL, cancellable, on_action_done, task);
}

/**
 * lattice_room_kick_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @user_id: whom to remove
 * @reason: (nullable): why
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Removes a member.
 */
void
lattice_room_kick_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "kick", reason, user_id, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_kick_finish);
	if (task == NULL)
		return;
	matrix_room_kick_async(self->room, user_id, reason, cancellable, on_action_done, task);
}

/**
 * lattice_room_ban_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @user_id: whom to ban
 * @reason: (nullable): why
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Bans a user.
 */
void
lattice_room_ban_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "ban", reason, user_id, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_ban_finish);
	if (task == NULL)
		return;
	matrix_room_ban_async(self->room, user_id, reason, cancellable, on_action_done, task);
}

/**
 * lattice_room_unban_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @user_id: whom to unban
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Lifts a ban.
 */
void
lattice_room_unban_async(
	LatticeRoom         *self,
	const gchar         *user_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "unban", NULL, user_id, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_unban_finish);
	if (task == NULL)
		return;
	matrix_room_unban_async(self->room, user_id, NULL, cancellable, on_action_done, task);
}

/**
 * lattice_room_leave_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Leaves the room.
 */
void
lattice_room_leave_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "leave", NULL, NULL, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_leave_finish);
	if (task == NULL)
		return;
	matrix_room_leave_async(self->room, NULL, cancellable, on_action_done, task);
}

/**
 * lattice_room_forget_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Forgets a room the user has left (it disappears from the list).
 */
void
lattice_room_forget_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "forget", NULL, NULL, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_forget_finish);
	if (task == NULL)
		return;
	matrix_room_forget_async(self->room, cancellable, on_action_done, task);
}

static void
on_invite_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *room_id = NULL;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	room_id = matrix_client_join_room_finish(MATRIX_CLIENT(source), result, &error);
	if (room_id == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/**
 * lattice_room_accept_invite_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Joins a room the user was invited to.
 */
void
lattice_room_accept_invite_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixClient *client;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "accept_invite", NULL, NULL, 0, FALSE, cancellable, callback, user_data))
		return;
	task = action_task(self, cancellable, callback, user_data, matrix_room_leave_finish);
	if (task == NULL)
		return;
	client = (self->account != NULL) ? lattice_account_get_client_internal(self->account) : NULL;
	if (client == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		g_object_unref(task);
		return;
	}
	matrix_client_join_room_async(client, matrix_room_get_room_id(self->room), NULL, cancellable,
	                              on_invite_joined, task);
}

/**
 * lattice_room_decline_invite_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Declines an invitation (leaves the room).
 */
void
lattice_room_decline_invite_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	lattice_room_leave_async(self, cancellable, callback, user_data);
}

/* ── LatticePublicRoom ───────────────────────────────────────────────── */

/**
 * LatticePublicRoom:
 *
 * One room of the public room directory.  Every field came from the
 * server and is untrusted plain text.
 */
struct _LatticePublicRoom
{
	GObject   parent_instance;

	gchar    *room_id;
	gchar    *name;
	gchar    *topic;
	gchar    *alias;
	gchar    *avatar_mxc;
	guint     members;
	gboolean  world_readable;
};

G_DEFINE_FINAL_TYPE(LatticePublicRoom, lattice_public_room, G_TYPE_OBJECT)

static void
lattice_public_room_finalize(
	GObject *object
){
	LatticePublicRoom *self;

	self = LATTICE_PUBLIC_ROOM(object);
	g_free(self->room_id);
	g_free(self->name);
	g_free(self->topic);
	g_free(self->alias);
	g_free(self->avatar_mxc);
	G_OBJECT_CLASS(lattice_public_room_parent_class)->finalize(object);
}

static void
lattice_public_room_class_init(
	LatticePublicRoomClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_public_room_finalize;
}

static void
lattice_public_room_init(
	LatticePublicRoom *self
){
	(void)self;
}

static const gchar *
chunk_string(
	JsonObject  *chunk,
	const gchar *member
){
	JsonNode *node;

	if (!json_object_has_member(chunk, member))
		return NULL;
	node = json_object_get_member(chunk, member);
	if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/* An entry from a /publicRooms chunk, or NULL when it is malformed. */
LatticePublicRoom *
lattice_public_room_new_from_json_internal(
	JsonObject *chunk
){
	LatticePublicRoom *self;
	const gchar *room_id;
	const gchar *value;
	JsonNode *node;

	room_id = chunk_string(chunk, "room_id");
	if (room_id == NULL || !matrix_id_is_valid_room_id(room_id))
		return NULL;
	self = g_object_new(LATTICE_TYPE_PUBLIC_ROOM, NULL);
	self->room_id = g_strdup(room_id);
	value = chunk_string(chunk, "name");
	self->name = (value != NULL) ? lattice_convert_clean_line(value, 128) : NULL;
	value = chunk_string(chunk, "topic");
	self->topic = (value != NULL) ? lattice_convert_clean_line(value, 300) : NULL;
	value = chunk_string(chunk, "canonical_alias");
	self->alias = (value != NULL && matrix_id_is_valid_room_alias(value)) ? g_strdup(value) : NULL;
	value = chunk_string(chunk, "avatar_url");
	self->avatar_mxc = (value != NULL && matrix_mxc_uri_is_valid(value)) ? g_strdup(value) : NULL;
	node = json_object_has_member(chunk, "num_joined_members")
	       ? json_object_get_member(chunk, "num_joined_members") : NULL;
	if (node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_INT64)
		self->members = (guint)CLAMP(json_node_get_int(node), 0, G_MAXUINT);
	node = json_object_has_member(chunk, "world_readable") ? json_object_get_member(chunk, "world_readable") : NULL;
	if (node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_BOOLEAN)
		self->world_readable = json_node_get_boolean(node);
	return self;
}

/**
 * lattice_public_room_get_room_id:
 * @self: a #LatticePublicRoom
 *
 * Returns: (transfer none): the room id
 */
const gchar *
lattice_public_room_get_room_id(
	LatticePublicRoom *self
){
	g_return_val_if_fail(LATTICE_IS_PUBLIC_ROOM(self), NULL);
	return self->room_id;
}

/**
 * lattice_public_room_get_name:
 * @self: a #LatticePublicRoom
 *
 * Returns: (transfer none) (nullable): the name, one clean line
 */
const gchar *
lattice_public_room_get_name(
	LatticePublicRoom *self
){
	g_return_val_if_fail(LATTICE_IS_PUBLIC_ROOM(self), NULL);
	return self->name;
}

/**
 * lattice_public_room_get_topic:
 * @self: a #LatticePublicRoom
 *
 * Returns: (transfer none) (nullable): the topic, one clean line
 */
const gchar *
lattice_public_room_get_topic(
	LatticePublicRoom *self
){
	g_return_val_if_fail(LATTICE_IS_PUBLIC_ROOM(self), NULL);
	return self->topic;
}

/**
 * lattice_public_room_get_canonical_alias:
 * @self: a #LatticePublicRoom
 *
 * Returns: (transfer none) (nullable): the main address (validated)
 */
const gchar *
lattice_public_room_get_canonical_alias(
	LatticePublicRoom *self
){
	g_return_val_if_fail(LATTICE_IS_PUBLIC_ROOM(self), NULL);
	return self->alias;
}

/**
 * lattice_public_room_get_avatar_mxc:
 * @self: a #LatticePublicRoom
 *
 * Returns: (transfer none) (nullable): the avatar (a validated `mxc://`)
 */
const gchar *
lattice_public_room_get_avatar_mxc(
	LatticePublicRoom *self
){
	g_return_val_if_fail(LATTICE_IS_PUBLIC_ROOM(self), NULL);
	return self->avatar_mxc;
}

/**
 * lattice_public_room_get_member_count:
 * @self: a #LatticePublicRoom
 *
 * Returns: the joined member count the server reported
 */
guint
lattice_public_room_get_member_count(
	LatticePublicRoom *self
){
	g_return_val_if_fail(LATTICE_IS_PUBLIC_ROOM(self), 0);
	return self->members;
}

/**
 * lattice_public_room_get_world_readable:
 * @self: a #LatticePublicRoom
 *
 * Returns: whether anyone may read the history without joining
 */
gboolean
lattice_public_room_get_world_readable(
	LatticePublicRoom *self
){
	g_return_val_if_fail(LATTICE_IS_PUBLIC_ROOM(self), FALSE);
	return self->world_readable;
}

/* ── pinned messages ─────────────────────────────────────────────────── */

/**
 * lattice_room_get_other_addresses:
 * @self: a #LatticeRoom
 *
 * The published addresses beside the main one
 * (lattice_room_get_canonical_alias()): `alt_aliases` of
 * `m.room.canonical_alias`.
 *
 * Returns: (transfer full) (array zero-terminated=1): the addresses,
 *   empty when there are none
 *
 * Since: 0.67.7
 */
gchar **
lattice_room_get_other_addresses(
	LatticeRoom *self
){
	gchar **others = NULL;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (self->details != NULL)
		others = lattice_ipc_get_strv(self->details, "other_addresses");
	else if (self->room != NULL)
		others = matrix_room_get_alt_aliases(self->room);
	return others != NULL ? others : g_new0(gchar *, 1);
}

/**
 * lattice_room_get_pinned_events:
 * @self: a #LatticeRoom
 *
 * The room's pinned messages (`m.room.pinned_events`), oldest first.
 *
 * Returns: (transfer full) (array zero-terminated=1): their event ids
 */
gchar **
lattice_room_get_pinned_events(
	LatticeRoom *self
){
	gchar **pins;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (self->details != NULL)
	{
		pins = lattice_ipc_get_strv(self->details, "pinned");
		return pins != NULL ? pins : g_new0(gchar *, 1);
	}
	if (self->room == NULL)
		return self->off_pinned != NULL ? g_strdupv(self->off_pinned) : g_new0(gchar *, 1);
	pins = matrix_room_get_pinned_events(self->room);
	return pins != NULL ? pins : g_new0(gchar *, 1);
}

/**
 * lattice_room_is_pinned:
 * @self: a #LatticeRoom
 * @event_id: (nullable): a message
 *
 * Returns: whether @event_id is pinned in the room
 */
gboolean
lattice_room_is_pinned(
	LatticeRoom *self,
	const gchar *event_id
){
	g_auto(GStrv) pins = NULL;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	if (event_id == NULL)
		return FALSE;
	pins = lattice_room_get_pinned_events(self);
	return g_strv_contains((const gchar * const *)pins, event_id);
}

/* the pinned list with @event_id added (last; the oldest dropped past
 * LATTICE_ROOM_PINNED_MAX) or removed */
static GStrv
pins_with(
	const gchar * const *pins,
	const gchar         *event_id,
	gboolean             pinned
){
	GStrvBuilder *builder = g_strv_builder_new();
	GStrv out;
	guint n = pins != NULL ? g_strv_length((gchar **)pins) : 0;
	guint skip = 0;
	guint i;

	if (pinned && n + 1 > LATTICE_ROOM_PINNED_MAX)
		skip = n + 1 - LATTICE_ROOM_PINNED_MAX;
	for (i = 0; i < n; i++)
		if (strcmp(pins[i], event_id) != 0 && (i >= skip || !pinned))
			g_strv_builder_add(builder, pins[i]);
	if (pinned)
		g_strv_builder_add(builder, event_id);
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/**
 * lattice_room_set_pinned_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @event_id: a message of the room (an event id)
 * @pinned: pin it (%TRUE) or unpin it
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Pins or unpins a message (`m.room.pinned_events`; needs
 * %LATTICE_ROOM_PERMISSION_PIN).  At most %LATTICE_ROOM_PINNED_MAX stay
 * pinned: pinning one more unpins the oldest.  In the offline demo the
 * pins are kept by the room itself (#LatticeRoom::changed tells).
 */
void
lattice_room_set_pinned_async(
	LatticeRoom         *self,
	const gchar         *event_id,
	gboolean             pinned,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_auto(GStrv) pins = NULL;
	g_auto(GStrv) next = NULL;
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (remote_action(self, "pin", event_id, NULL, 0, pinned, cancellable, callback, user_data))
		return;
	g_return_if_fail(event_id != NULL);
	if (!g_str_has_prefix(event_id, "$") || strlen(event_id) > 255 || !g_utf8_validate(event_id, -1, NULL))
	{
		task = g_task_new(self, cancellable, callback, user_data);
		g_task_set_source_tag(task, lattice_room_action_finish);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "only a sent message can be pinned");
		g_object_unref(task);
		return;
	}
	pins = lattice_room_get_pinned_events(self);
	next = pins_with((const gchar * const *)pins, event_id, pinned);
	if (self->room == NULL)
	{
		/* the demo: kept here */
		task = g_task_new(self, cancellable, callback, user_data);
		g_task_set_source_tag(task, lattice_room_action_finish);
		g_strfreev(self->off_pinned);
		self->off_pinned = g_steal_pointer(&next);
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	task = action_task(self, cancellable, callback, user_data, matrix_room_set_pinned_events_finish);
	if (task == NULL)
		return;
	matrix_room_set_pinned_events_async(self->room, (const gchar * const *)next, cancellable, on_action_done, task);
}

/**
 * lattice_room_get_ready:
 * @self: a #LatticeRoom
 *
 * Whether the room's details are known.  Only a client of the lattice
 * daemon ever sees %FALSE: the first time it asks for a room the daemon
 * has not answered yet, and #LatticeRoom::changed says when it has.  A
 * form that is filled in from the room waits for that, or it would save
 * its empty fields over what the room has.
 *
 * Returns: %TRUE when the details are there
 */
gboolean
lattice_room_get_ready(
	LatticeRoom *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	return self->details == NULL || json_object_has_member(self->details, "room_id");
}

/* ── a room of an account the daemon has ─────────────────────────────── */

LatticeRoom *
lattice_room_new_remote_internal(
	LatticeAccount *account,
	const gchar    *room_id,
	GListModel     *members
){
	LatticeRoom *self = g_object_new(LATTICE_TYPE_ROOM, NULL);

	self->account = account;
	g_object_add_weak_pointer(G_OBJECT(account), (gpointer *)&self->account);
	self->off_id = g_strdup(room_id);
	self->members = (members != NULL) ? g_object_ref(members) : G_LIST_MODEL(g_list_store_new(LATTICE_TYPE_MEMBER));
	self->details = json_object_new();
	return self;
}

void
lattice_room_set_details_internal(
	LatticeRoom *self,
	JsonObject  *details
){
	guint i;

	if (details == NULL || self->details == NULL)
		return;
	json_object_ref(details);
	json_object_unref(self->details);
	self->details = details;
	g_object_freeze_notify(G_OBJECT(self));
	for (i = PROP_ROOM_ID; i < N_PROPS; i++)
		g_object_notify_by_pspec(G_OBJECT(self), props[i]);
	g_object_thaw_notify(G_OBJECT(self));
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

JsonObject *
lattice_room_get_details_internal(
	LatticeRoom *self
){
	return self->details;
}
