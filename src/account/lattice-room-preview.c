/* lattice-room-preview.c - what a room is before joining it, and knocking
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Before joining a room from an invitation, a space hierarchy or an
 * address the user typed, a frontend shows its preview: name, topic,
 * avatar, members, who may join, whether it is encrypted.  matrix-glib
 * fetches it (MSC3266 room summary, the stable path with the unstable
 * fallback) and already strips bidi overrides and control characters and
 * keeps avatars mxc:// only; lattice cleans names and topics again to one
 * bounded line, because they are a stranger's text and end up in labels.
 *
 * A room whose join rule is knock (or knock_restricted) can be asked to
 * join with a reason: lattice_account_knock_room_async().  The reason is
 * sent as the user wrote it (bounded, valid UTF-8) and never logged.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

/**
 * LatticeRoomPreview:
 *
 * A room as seen from outside, before joining.
 */
struct _LatticeRoomPreview
{
	GObject            parent_instance;

	gchar             *room_id;
	gchar             *name;
	gchar             *topic;
	gchar             *avatar_mxc;
	gchar             *alias;
	gchar             *version;
	guint              members;
	LatticeJoinRule    join_rule;
	gboolean           is_space;
	gboolean           encrypted;
	gboolean           world_readable;
	gboolean           guest_can_join;
	LatticeMembership  membership;
};

G_DEFINE_FINAL_TYPE(LatticeRoomPreview, lattice_room_preview, G_TYPE_OBJECT)

static void
lattice_room_preview_finalize(
	GObject *object
){
	LatticeRoomPreview *self;

	self = LATTICE_ROOM_PREVIEW(object);
	g_free(self->room_id);
	g_free(self->name);
	g_free(self->topic);
	g_free(self->avatar_mxc);
	g_free(self->alias);
	g_free(self->version);
	G_OBJECT_CLASS(lattice_room_preview_parent_class)->finalize(object);
}

static void
lattice_room_preview_class_init(
	LatticeRoomPreviewClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_room_preview_finalize;
}

static void
lattice_room_preview_init(
	LatticeRoomPreview *self
){
	(void)self;
}

/**
 * lattice_room_preview_new:
 * @room_id: the room id
 * @name: (nullable): the name
 * @topic: (nullable): the topic
 * @member_count: joined members
 * @join_rule: who may join
 *
 * A preview with the given details (cleaned to one line each), for
 * offline sources and tests; real previews come from
 * lattice_account_preview_room_async().
 *
 * Returns: (transfer full): the preview
 */
LatticeRoomPreview *
lattice_room_preview_new(
	const gchar     *room_id,
	const gchar     *name,
	const gchar     *topic,
	guint            member_count,
	LatticeJoinRule  join_rule
){
	LatticeRoomPreview *self;

	g_return_val_if_fail(room_id != NULL, NULL);
	self = g_object_new(LATTICE_TYPE_ROOM_PREVIEW, NULL);
	self->room_id = g_strdup(room_id);
	self->name = (name != NULL && *name != '\0') ? lattice_convert_clean_line(name, 128) : NULL;
	self->topic = (topic != NULL && *topic != '\0') ? lattice_convert_clean_line(topic, 300) : NULL;
	self->members = member_count;
	self->join_rule = join_rule;
	return self;
}

/* matrix-glib's preview, cleaned again for lattice's labels. */
static LatticeRoomPreview *
preview_from_matrix(
	MatrixRoomPreview *preview
){
	LatticeRoomPreview *self;
	const gchar *value;

	self = lattice_room_preview_new(matrix_room_preview_get_room_id(preview),
	                                matrix_room_preview_get_name(preview),
	                                matrix_room_preview_get_topic(preview),
	                                matrix_room_preview_get_num_joined_members(preview),
	                                LATTICE_JOIN_RULE_UNKNOWN);
	switch (matrix_room_preview_get_join_rule(preview))
	{
	case MATRIX_JOIN_RULE_PUBLIC:
		self->join_rule = LATTICE_JOIN_RULE_PUBLIC;
		break;
	case MATRIX_JOIN_RULE_INVITE:
		self->join_rule = LATTICE_JOIN_RULE_INVITE;
		break;
	case MATRIX_JOIN_RULE_KNOCK:
		self->join_rule = LATTICE_JOIN_RULE_KNOCK;
		break;
	case MATRIX_JOIN_RULE_RESTRICTED:
		self->join_rule = LATTICE_JOIN_RULE_RESTRICTED;
		break;
	case MATRIX_JOIN_RULE_KNOCK_RESTRICTED:
		self->join_rule = LATTICE_JOIN_RULE_KNOCK_RESTRICTED;
		break;
	case MATRIX_JOIN_RULE_PRIVATE:
		self->join_rule = LATTICE_JOIN_RULE_PRIVATE;
		break;
	case MATRIX_JOIN_RULE_UNKNOWN:
	default:
		self->join_rule = LATTICE_JOIN_RULE_UNKNOWN;
		break;
	}
	value = matrix_room_preview_get_avatar_url(preview);
	self->avatar_mxc = (value != NULL && matrix_mxc_uri_is_valid(value)) ? g_strdup(value) : NULL;
	value = matrix_room_preview_get_canonical_alias(preview);
	self->alias = (value != NULL && matrix_id_is_valid_room_alias(value)) ? g_strdup(value) : NULL;
	value = matrix_room_preview_get_room_version(preview);
	self->version = (value != NULL) ? lattice_convert_clean_line(value, 32) : NULL;
	self->is_space = g_strcmp0(matrix_room_preview_get_room_type(preview), "m.space") == 0;
	self->encrypted = matrix_room_preview_is_encrypted(preview);
	self->world_readable = matrix_room_preview_is_world_readable(preview);
	self->guest_can_join = matrix_room_preview_get_guest_can_join(preview);
	self->membership = lattice_membership_from_matrix(matrix_room_preview_get_membership(preview));
	return self;
}

/**
 * lattice_room_preview_get_room_id:
 * @self: a #LatticeRoomPreview
 *
 * Returns: (transfer none): the room id
 */
const gchar *
lattice_room_preview_get_room_id(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), NULL);
	return self->room_id;
}

/**
 * lattice_room_preview_get_name:
 * @self: a #LatticeRoomPreview
 *
 * Returns: (transfer none) (nullable): the name (one clean line)
 */
const gchar *
lattice_room_preview_get_name(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), NULL);
	return self->name;
}

/**
 * lattice_room_preview_get_topic:
 * @self: a #LatticeRoomPreview
 *
 * Returns: (transfer none) (nullable): the topic (one clean line)
 */
const gchar *
lattice_room_preview_get_topic(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), NULL);
	return self->topic;
}

/**
 * lattice_room_preview_get_avatar_mxc:
 * @self: a #LatticeRoomPreview
 *
 * Returns: (transfer none) (nullable): the avatar (`mxc://` only)
 */
const gchar *
lattice_room_preview_get_avatar_mxc(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), NULL);
	return self->avatar_mxc;
}

/**
 * lattice_room_preview_get_canonical_alias:
 * @self: a #LatticeRoomPreview
 *
 * Returns: (transfer none) (nullable): the canonical alias
 */
const gchar *
lattice_room_preview_get_canonical_alias(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), NULL);
	return self->alias;
}

/**
 * lattice_room_preview_get_member_count:
 * @self: a #LatticeRoomPreview
 *
 * Returns: the joined members
 */
guint
lattice_room_preview_get_member_count(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), 0);
	return self->members;
}

/**
 * lattice_room_preview_get_join_rule:
 * @self: a #LatticeRoomPreview
 *
 * Returns: who may join
 */
LatticeJoinRule
lattice_room_preview_get_join_rule(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), LATTICE_JOIN_RULE_UNKNOWN);
	return self->join_rule;
}

/**
 * lattice_room_preview_get_is_space:
 * @self: a #LatticeRoomPreview
 *
 * Returns: whether the room is a space
 */
gboolean
lattice_room_preview_get_is_space(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), FALSE);
	return self->is_space;
}

/**
 * lattice_room_preview_get_room_version:
 * @self: a #LatticeRoomPreview
 *
 * Returns: (transfer none) (nullable): the room version
 */
const gchar *
lattice_room_preview_get_room_version(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), NULL);
	return self->version;
}

/**
 * lattice_room_preview_get_encrypted:
 * @self: a #LatticeRoomPreview
 *
 * Returns: whether the room is end-to-end encrypted
 */
gboolean
lattice_room_preview_get_encrypted(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), FALSE);
	return self->encrypted;
}

/**
 * lattice_room_preview_get_world_readable:
 * @self: a #LatticeRoomPreview
 *
 * Returns: whether anyone may read the history
 */
gboolean
lattice_room_preview_get_world_readable(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), FALSE);
	return self->world_readable;
}

/**
 * lattice_room_preview_get_guest_can_join:
 * @self: a #LatticeRoomPreview
 *
 * Returns: whether guests may join
 */
gboolean
lattice_room_preview_get_guest_can_join(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), FALSE);
	return self->guest_can_join;
}

/**
 * lattice_room_preview_get_membership:
 * @self: a #LatticeRoomPreview
 *
 * Returns: the user's membership in the room (invited, knocked, ...)
 */
LatticeMembership
lattice_room_preview_get_membership(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), LATTICE_MEMBERSHIP_NONE);
	return self->membership;
}

/**
 * lattice_room_preview_get_can_join:
 * @self: a #LatticeRoomPreview
 *
 * Whether "Join" is worth offering: a public room, or an invitation the
 * user holds.  Restricted rooms are offered too (the server decides
 * whether the user's spaces qualify).
 *
 * Returns: %TRUE to offer joining
 */
gboolean
lattice_room_preview_get_can_join(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), FALSE);
	if (self->membership == LATTICE_MEMBERSHIP_JOIN || self->membership == LATTICE_MEMBERSHIP_BAN)
		return FALSE;
	return self->membership == LATTICE_MEMBERSHIP_INVITE || self->join_rule == LATTICE_JOIN_RULE_PUBLIC ||
	       self->join_rule == LATTICE_JOIN_RULE_RESTRICTED || self->join_rule == LATTICE_JOIN_RULE_KNOCK_RESTRICTED;
}

/**
 * lattice_room_preview_get_can_knock:
 * @self: a #LatticeRoomPreview
 *
 * Returns: whether the user may ask to join (knock): the join rule
 *   allows it and they are not a member, invited, banned or already
 *   knocking
 */
gboolean
lattice_room_preview_get_can_knock(
	LatticeRoomPreview *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), FALSE);
	if (self->membership != LATTICE_MEMBERSHIP_NONE && self->membership != LATTICE_MEMBERSHIP_LEAVE)
		return FALSE;
	return self->join_rule == LATTICE_JOIN_RULE_KNOCK || self->join_rule == LATTICE_JOIN_RULE_KNOCK_RESTRICTED;
}

/**
 * lattice_room_preview_describe:
 * @self: a #LatticeRoomPreview
 *
 * One plain-text line about the room: "Space · 42 members · encrypted ·
 * ask to join".
 *
 * Returns: (transfer full): the description
 */
gchar *
lattice_room_preview_describe(
	LatticeRoomPreview *self
){
	GString *out;

	g_return_val_if_fail(LATTICE_IS_ROOM_PREVIEW(self), NULL);
	out = g_string_new(self->is_space ? "Space" : "Room");
	g_string_append_printf(out, " \xc2\xb7 %u member%s", self->members, self->members == 1 ? "" : "s");
	if (self->encrypted)
		g_string_append(out, " \xc2\xb7 encrypted");
	switch (self->join_rule)
	{
	case LATTICE_JOIN_RULE_PUBLIC:
		g_string_append(out, " \xc2\xb7 public");
		break;
	case LATTICE_JOIN_RULE_KNOCK:
	case LATTICE_JOIN_RULE_KNOCK_RESTRICTED:
		g_string_append(out, " \xc2\xb7 ask to join");
		break;
	case LATTICE_JOIN_RULE_RESTRICTED:
		g_string_append(out, " \xc2\xb7 members of a space may join");
		break;
	case LATTICE_JOIN_RULE_INVITE:
		g_string_append(out, " \xc2\xb7 invite only");
		break;
	case LATTICE_JOIN_RULE_UNKNOWN:
	case LATTICE_JOIN_RULE_PRIVATE:
	default:
		break;
	}
	if (self->membership == LATTICE_MEMBERSHIP_INVITE)
		g_string_append(out, " \xc2\xb7 you are invited");
	else if (self->membership == LATTICE_MEMBERSHIP_KNOCK)
		g_string_append(out, " \xc2\xb7 you asked to join");
	return g_string_free(out, FALSE);
}

/* ── accounts ────────────────────────────────────────────────────────── */

/* A task on the account's client, or NULL once answered (not signed in). */
static GTask *
client_task(
	LatticeAccount      *self,
	gpointer             tag,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	if (lattice_account_get_client_internal(self) == NULL || !lattice_account_get_signed_in(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", lattice_account_describe_no_client_internal(self));
		g_object_unref(task);
		return NULL;
	}
	return task;
}

/* A room id or alias the user typed: checked before any request. */
static gboolean
target_valid(
	const gchar *target
){
	return target != NULL && (matrix_id_is_valid_room_id(target) || matrix_id_is_valid_room_alias(target));
}

static gboolean
via_valid(
	const gchar * const *via
){
	guint i;

	for (i = 0; via != NULL && via[i] != NULL; i++)
		if (i >= LATTICE_SPACE_MAX_VIA || !matrix_id_is_valid_server_name(via[i]))
			return FALSE;
	return TRUE;
}

static gpointer
read_preview(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	JsonObject *o = lattice_ipc_get_object(reply, "preview");
	LatticeRoomPreview *self;

	(void)task;
	(void)error;
	if (o == NULL || lattice_ipc_get_string(o, "room_id") == NULL)
		return NULL;
	self = lattice_room_preview_new(lattice_ipc_get_string(o, "room_id"), lattice_ipc_get_string(o, "name"),
	                                lattice_ipc_get_string(o, "topic"),
	                                (guint)CLAMP(lattice_ipc_get_int(o, "members", 0), 0, G_MAXINT),
	                                (LatticeJoinRule)lattice_ipc_get_enum(o, "join_rule", LATTICE_TYPE_JOIN_RULE,
	                                                                      LATTICE_JOIN_RULE_UNKNOWN));
	self->avatar_mxc = g_strdup(lattice_ipc_get_string(o, "avatar_mxc"));
	self->alias = g_strdup(lattice_ipc_get_string(o, "canonical_alias"));
	self->version = g_strdup(lattice_ipc_get_string(o, "room_version"));
	self->is_space = lattice_ipc_get_bool(o, "space");
	self->encrypted = lattice_ipc_get_bool(o, "encrypted");
	self->world_readable = lattice_ipc_get_bool(o, "world_readable");
	self->guest_can_join = lattice_ipc_get_bool(o, "guest_can_join");
	self->membership = (LatticeMembership)lattice_ipc_get_enum(o, "membership", LATTICE_TYPE_MEMBERSHIP,
	                                                           LATTICE_MEMBERSHIP_NONE);
	return self;
}

static void
on_summary(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(MatrixRoomPreview) preview = NULL;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	preview = matrix_client_get_room_summary_finish(MATRIX_CLIENT(source), result, &error);
	if (preview == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, preview_from_matrix(preview), g_object_unref);
}

/**
 * lattice_account_preview_room_async:
 * @self: a #LatticeAccount
 * @room_id_or_alias: the room
 * @via: (nullable) (array zero-terminated=1): servers that know it
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_preview_room_finish()
 * @user_data: data for @callback
 *
 * Asks the server what a room is (the room summary) before joining.
 * %LATTICE_ERROR_INVALID, with nothing sent, for something that is not a
 * room id or alias.
 */
void
lattice_account_preview_room_async(
	LatticeAccount      *self,
	const gchar         *room_id_or_alias,
	const gchar * const *via,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_preview_room_async, read_preview, g_object_unref, cancellable, callback, user_data,
	                                "room.preview",
	                                "room", 's', room_id_or_alias,
	                                "via", 'v', via, NULL))
		return;
	task = client_task(self, lattice_account_preview_room_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!target_valid(room_id_or_alias) || !via_valid(via))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a room id or address");
		g_object_unref(task);
		return;
	}
	matrix_client_get_room_summary_async(lattice_account_get_client_internal(self), room_id_or_alias, via,
	                                     cancellable, on_summary, task);
}

/**
 * lattice_account_preview_room_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the preview
 */
LatticeRoomPreview *
lattice_account_preview_room_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_knocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	gchar *room_id;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	room_id = matrix_client_knock_room_finish(MATRIX_CLIENT(source), result, &error);
	if (room_id == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, room_id, g_free);
}

/**
 * lattice_account_knock_room_async: (finish-func room_finish)
 * @self: a #LatticeAccount
 * @room_id_or_alias: the room
 * @reason: (nullable): why the user wants to join (shown to the room's
 *   moderators; at most %LATTICE_KNOCK_REASON_MAX bytes)
 * @via: (nullable) (array zero-terminated=1): servers that know it
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_room_finish()
 * @user_data: data for @callback
 *
 * Asks to join a room whose join rule is knock.  The room then appears
 * in the room list as knocked until a moderator invites the user.
 */
void
lattice_account_knock_room_async(
	LatticeAccount      *self,
	const gchar         *room_id_or_alias,
	const gchar         *reason,
	const gchar * const *via,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_knock_room_async, lattice_remote_read_room, g_free, cancellable, callback, user_data,
	                                "room.knock",
	                                "room", 's', room_id_or_alias,
	                                "reason", 's', reason,
	                                "via", 'v', via, NULL))
		return;
	task = client_task(self, lattice_account_knock_room_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!target_valid(room_id_or_alias) || !via_valid(via) ||
	    (reason != NULL && (!g_utf8_validate(reason, -1, NULL) || strlen(reason) > LATTICE_KNOCK_REASON_MAX)))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid room or reason");
		g_object_unref(task);
		return;
	}
	matrix_client_knock_room_async(lattice_account_get_client_internal(self), room_id_or_alias,
	                               (reason != NULL && *reason != '\0') ? reason : NULL, via, cancellable,
	                               on_knocked, task);
}

/* ── the app ─────────────────────────────────────────────────────────── */

static void
on_app_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	LatticeRoomPreview *preview;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	preview = lattice_account_preview_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (preview == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, preview, g_object_unref);
}

/**
 * lattice_app_preview_room_async:
 * @self: a #LatticeApp
 * @room_id_or_alias: the room
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_preview_room_finish()
 * @user_data: data for @callback
 *
 * lattice_account_preview_room_async() on the active account; the
 * offline demo previews its own rooms from the room list.
 */
void
lattice_app_preview_room_async(
	LatticeApp          *self,
	const gchar         *room_id_or_alias,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_preview_room_async);
	if (lattice_app_get_demo(self))
	{
		LatticeRoomListItem *item = (room_id_or_alias != NULL)
		                            ? lattice_room_list_model_lookup(lattice_app_get_rooms(self), room_id_or_alias)
		                            : NULL;
		LatticeRoomPreview *preview;

		if (item == NULL)
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such room in the demo");
			g_object_unref(task);
			return;
		}
		preview = lattice_room_preview_new(room_id_or_alias, lattice_room_list_item_get_name(item),
		                                   lattice_room_list_item_get_topic(item), 4, LATTICE_JOIN_RULE_INVITE);
		preview->alias = g_strdup(lattice_room_list_item_get_canonical_alias(item));
		preview->is_space = (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_SPACE) != 0;
		preview->encrypted = (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0;
		preview->membership = (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE)
		                      ? LATTICE_MEMBERSHIP_INVITE : LATTICE_MEMBERSHIP_JOIN;
		g_task_return_pointer(task, preview, g_object_unref);
		g_object_unref(task);
		return;
	}
	account = lattice_app_get_active_account(self);
	if (account == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		g_object_unref(task);
		return;
	}
	lattice_account_preview_room_async(account, room_id_or_alias, NULL, cancellable, on_app_preview, task);
}

/**
 * lattice_app_preview_room_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the preview
 */
LatticeRoomPreview *
lattice_app_preview_room_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
