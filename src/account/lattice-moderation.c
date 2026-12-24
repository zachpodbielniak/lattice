/* lattice-moderation.c - reports, server ACLs, restricted joins, upgrades, ignoring
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The moderation half of a room and an account that the room settings
 * page, the member list, the timeline's context menu and slash commands
 * share (docs/accounts/index.org, "Moderation"):
 *
 *   reports      a message, a whole room or a user, with a reason, to the
 *                homeserver's administrators (matrix-glib: report_event,
 *                MSC4151 room reports, user reports)
 *   server ACL   m.room.server_acl: entries are checked here before
 *                anything is sent (server names with glob characters, no
 *                whitespace or control characters, bounded); matrix-glib
 *                refuses an ACL that would deny the user's own homeserver
 *                (nothing is sent) and lattice says so in plain words
 *   restricted   m.room.join_rules restricted / knock_restricted with the
 *                spaces whose members may join; an old room version is
 *                NOT_SUPPORTED before anything is sent
 *   upgrades     m.room.tombstone: upgrading needs the power to send it;
 *                successor and predecessor are offered as links only when
 *                matrix-glib validated both sides (a room cannot claim to
 *                replace an unrelated one)
 *   ignoring     m.ignored_user_list; matrix-glib drops the ignored
 *                users' events from loaded timelines and new syncs, and
 *                the bridge removes their rows from lattice's models
 *
 * Reasons go to the server as the user wrote them (valid UTF-8, bounded)
 * and are never logged.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

/* ── shared helpers ──────────────────────────────────────────────────── */

typedef gboolean (*RoomFinish)(MatrixRoom *room, GAsyncResult *result, GError **error);

/* A reason the user typed: optional, valid UTF-8, bounded. */
static gboolean
reason_valid(
	const gchar *reason
){
	return reason == NULL || (g_utf8_validate(reason, -1, NULL) && strlen(reason) <= LATTICE_KNOCK_REASON_MAX);
}

/* A task on a real room, or NULL once answered (the offline demo). */
static GTask *
room_task(
	LatticeRoom         *self,
	gpointer             tag,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	if (lattice_room_get_matrix_room_internal(self) == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the offline demo cannot change rooms");
		g_object_unref(task);
		return NULL;
	}
	return task;
}

/* Answers @task with a LatticeError and drops it. */
static void
refuse(
	GTask        *task,
	LatticeError  code,
	const gchar  *message
){
	g_task_return_new_error(task, LATTICE_ERROR, code, "%s", message);
	g_object_unref(task);
}

/* Completes a matrix-glib room call whose finish function is the task data. */
static void
on_room_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	RoomFinish finish;
	GError *error;

	task = G_TASK(user_data);
	finish = (RoomFinish)g_task_get_task_data(task);
	error = NULL;
	if (!finish(MATRIX_ROOM(source), result, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/* ── reporting ───────────────────────────────────────────────────────── */

/**
 * lattice_room_report_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @reason: (nullable): why (sent to the server's administrators)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Reports the whole room to the homeserver's administrators.
 */
void
lattice_room_report_async(
	LatticeRoom         *self,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL, cancellable, callback, user_data,
	                                "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "report",
	                                "text", 's', reason, NULL))
		return;
	task = room_task(self, lattice_room_action_finish, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!reason_valid(reason))
	{
		refuse(task, LATTICE_ERROR_INVALID, "the reason is too long");
		return;
	}
	g_task_set_task_data(task, (gpointer)matrix_room_report_finish, NULL);
	matrix_room_report_async(lattice_room_get_matrix_room_internal(self), reason, cancellable, on_room_done, task);
}

/**
 * lattice_room_report_event_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @event_id: the message
 * @reason: (nullable): why
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Reports one message to the homeserver's administrators.
 */
void
lattice_room_report_event_async(
	LatticeRoom         *self,
	const gchar         *event_id,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL, cancellable, callback, user_data,
	                                "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "report_event",
	                                "event_id", 's', event_id,
	                                "text", 's', reason, NULL))
		return;
	task = room_task(self, lattice_room_action_finish, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (event_id == NULL || !matrix_id_is_valid_event_id(event_id) || !reason_valid(reason))
	{
		refuse(task, LATTICE_ERROR_INVALID, "not a message that can be reported");
		return;
	}
	g_task_set_task_data(task, (gpointer)matrix_room_report_event_finish, NULL);
	matrix_room_report_event_async(lattice_room_get_matrix_room_internal(self), event_id, reason, cancellable,
	                               on_room_done, task);
}

/* An account call: the task, or NULL once answered (not signed in). */
static GTask *
account_task(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_moderation_finish);
	if (lattice_account_get_client_internal(self) == NULL || !lattice_account_get_signed_in(self))
	{
		refuse(task, LATTICE_ERROR_FAILED, lattice_account_describe_no_client_internal(self));
		return NULL;
	}
	return task;
}

static void
on_user_reported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!matrix_client_report_user_finish(MATRIX_CLIENT(source), result, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/**
 * lattice_account_report_user_async: (finish-func moderation_finish)
 * @self: a #LatticeAccount
 * @user_id: whom to report
 * @reason: (nullable): why
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_moderation_finish()
 * @user_data: data for @callback
 *
 * Reports a user to the homeserver's administrators.
 */
void
lattice_account_report_user_async(
	LatticeAccount      *self,
	const gchar         *user_id,
	const gchar         *reason,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_moderation_finish, NULL, NULL, cancellable, callback, user_data,
	                                "account.report_user",
	                                "user_id", 's', user_id,
	                                "reason", 's', reason, NULL))
		return;
	task = account_task(self, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (user_id == NULL || !matrix_id_is_valid_user_id(user_id) || !reason_valid(reason))
	{
		refuse(task, LATTICE_ERROR_INVALID, "not a user that can be reported");
		return;
	}
	matrix_client_report_user_async(lattice_account_get_client_internal(self), user_id, reason, cancellable,
	                                on_user_reported, task);
}

/**
 * lattice_account_moderation_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult of lattice_account_report_user_async() or
 *   lattice_account_ignore_user_async()
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the server accepted it
 */
gboolean
lattice_account_moderation_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── server ACLs ─────────────────────────────────────────────────────── */

/**
 * lattice_server_acl_check_entry:
 * @entry: one allow or deny entry
 * @error: return location for a #GError
 *
 * Whether @entry can stand in a server ACL: a server name (punycode for
 * international names) with an optional port, IPv6 literals in brackets,
 * and the glob characters `*` and `?`; 1 to 255 bytes, no whitespace,
 * control characters or anything else.
 *
 * Returns: %TRUE if valid; %FALSE with %LATTICE_ERROR_INVALID
 */
gboolean
lattice_server_acl_check_entry(
	const gchar  *entry,
	GError      **error
){
	const gchar *p;

	if (entry == NULL || *entry == '\0' || strlen(entry) > 255)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a server entry must be 1 to 255 characters");
		return FALSE;
	}
	for (p = entry; *p != '\0'; p++)
	{
		if (g_ascii_isalnum(*p) || strchr(".-_*?:[]", *p) != NULL)
			continue;
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "a server entry may hold only letters, digits, '.', '-', '_', ':', '[', ']', '*' and '?'");
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_server_acl_parse_list:
 * @text: entries separated by commas, spaces or new lines (an editor's
 *   text)
 * @error: return location for a #GError
 *
 * Splits and checks an ACL list as typed in an editor.  The error names
 * the first bad entry (shortened, plain text).
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the
 *   entries, or %NULL with @error
 */
gchar **
lattice_server_acl_parse_list(
	const gchar  *text,
	GError      **error
){
	g_autoptr(GPtrArray) out = NULL;
	g_auto(GStrv) parts = NULL;
	guint i;

	out = g_ptr_array_new_with_free_func(g_free);
	parts = g_regex_split_simple("[\\s,]+", text != NULL ? text : "", 0, 0);
	for (i = 0; parts != NULL && parts[i] != NULL; i++)
	{
		g_autoptr(GError) local = NULL;

		if (*parts[i] == '\0')
			continue;
		if (!lattice_server_acl_check_entry(parts[i], &local))
		{
			g_autofree gchar *shown = lattice_convert_clean_line(parts[i], 40);

			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "\"%s\": %s", shown, local->message);
			return NULL;
		}
		if (out->len >= LATTICE_SERVER_ACL_MAX_ENTRIES)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "too many entries (at most %u)",
			            (guint)LATTICE_SERVER_ACL_MAX_ENTRIES);
			return NULL;
		}
		g_ptr_array_add(out, g_strdup(parts[i]));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

/**
 * lattice_room_get_server_acl:
 * @self: a #LatticeRoom
 * @allow: (out) (optional) (transfer full) (array zero-terminated=1):
 *   the allowed servers
 * @deny: (out) (optional) (transfer full) (array zero-terminated=1): the
 *   denied servers
 * @allow_ip_literals: (out) (optional): whether IP addresses may take
 *   part
 *
 * The room's server ACL.  Without one every server may take part: @allow
 * is `*`, @deny empty, IP literals allowed.
 *
 * Returns: %TRUE if the room has an ACL
 */
gboolean
lattice_room_get_server_acl(
	LatticeRoom   *self,
	gchar       ***allow,
	gchar       ***deny,
	gboolean      *allow_ip_literals
){
	MatrixRoom *room;
	gchar **a;
	gchar **d;
	gboolean ip;
	gboolean found;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	room = lattice_room_get_matrix_room_internal(self);
	a = NULL;
	d = NULL;
	ip = TRUE;
	found = (room != NULL) && matrix_room_get_server_acl(room, &a, &d, &ip);
	if (lattice_room_get_details_internal(self) != NULL)
	{
		JsonObject *acl = lattice_ipc_get_object(lattice_room_get_details_internal(self), "server_acl");

		found = acl != NULL;
		if (found)
		{
			a = lattice_ipc_get_strv(acl, "allow");
			d = lattice_ipc_get_strv(acl, "deny");
			ip = lattice_ipc_get_bool(acl, "ip_literals");
		}
	}
	if (!found)
	{
		const gchar *everyone[] = { "*", NULL };

		g_strfreev(a);
		g_strfreev(d);
		a = g_strdupv((gchar **)everyone);
		d = g_new0(gchar *, 1);
		ip = TRUE;
	}
	if (a == NULL)
		a = g_new0(gchar *, 1);
	if (d == NULL)
		d = g_new0(gchar *, 1);
	if (allow != NULL)
		*allow = a;
	else
		g_strfreev(a);
	if (deny != NULL)
		*deny = d;
	else
		g_strfreev(d);
	if (allow_ip_literals != NULL)
		*allow_ip_literals = ip;
	return found;
}

static void
on_acl_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;

	task = G_TASK(user_data);
	if (matrix_room_set_server_acl_finish(MATRIX_ROOM(source), result, &error))
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_INVALID_ARGUMENT))
	{
		/* matrix-glib checked the ACL against our own server: nothing was sent */
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "This ACL would lock your own server out of the room; nothing was changed");
		return;
	}
	g_task_return_error(task, g_steal_pointer(&error));
}

/* Every entry of @list valid, and not too many. */
static gboolean
acl_list_valid(
	const gchar * const  *list,
	GError              **error
){
	guint i;

	for (i = 0; list != NULL && list[i] != NULL; i++)
	{
		if (i >= LATTICE_SERVER_ACL_MAX_ENTRIES)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "too many entries");
			return FALSE;
		}
		if (!lattice_server_acl_check_entry(list[i], error))
			return FALSE;
	}
	return TRUE;
}

/**
 * lattice_room_set_server_acl_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @allow: (array zero-terminated=1): servers that may take part (globs)
 * @deny: (nullable) (array zero-terminated=1): servers that may not
 * @allow_ip_literals: whether servers named by IP address may take part
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Replaces the room's server ACL.  Refused before anything is sent:
 * without the power to change it (%LATTICE_ERROR_DENIED), with an
 * invalid entry, and when the ACL would deny the user's own homeserver
 * (%LATTICE_ERROR_INVALID; that check is matrix-glib's).
 */
void
lattice_room_set_server_acl_async(
	LatticeRoom         *self,
	const gchar * const *allow,
	const gchar * const *deny,
	gboolean             allow_ip_literals,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	GError *error;
	const gchar *none[] = { NULL };

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL, cancellable, callback, user_data,
	                                "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "set_server_acl",
	                                "allow", 'v', allow,
	                                "deny", 'v', deny,
	                                "on", 'b', allow_ip_literals, NULL))
		return;
	task = room_task(self, lattice_room_action_finish, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!lattice_room_can(self, LATTICE_ROOM_PERMISSION_SET_SERVER_ACL))
	{
		refuse(task, LATTICE_ERROR_DENIED, "you may not change this room's server access list");
		return;
	}
	error = NULL;
	if (!acl_list_valid(allow, &error) || !acl_list_valid(deny, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	matrix_room_set_server_acl_async(lattice_room_get_matrix_room_internal(self), allow != NULL ? allow : none,
	                                 deny != NULL ? deny : none, allow_ip_literals, cancellable, on_acl_set, task);
}

/* ── restricted join rules ───────────────────────────────────────────── */

/**
 * lattice_room_get_allowed_rooms:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer full) (array zero-terminated=1): the rooms and
 *   spaces whose members may join under a restricted join rule (empty
 *   otherwise)
 */
gchar **
lattice_room_get_allowed_rooms(
	LatticeRoom *self
){
	MatrixRoom *room;
	gchar **rooms;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (lattice_room_get_details_internal(self) != NULL)
	{
		rooms = lattice_ipc_get_strv(lattice_room_get_details_internal(self), "allowed_rooms");
		return rooms != NULL ? rooms : g_new0(gchar *, 1);
	}
	room = lattice_room_get_matrix_room_internal(self);
	rooms = (room != NULL) ? matrix_room_get_join_rule_allow_rooms(room) : NULL;
	return (rooms != NULL) ? rooms : g_new0(gchar *, 1);
}

static void
on_restricted_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;

	task = G_TASK(user_data);
	if (matrix_room_set_restricted_join_rule_finish(MATRIX_ROOM(source), result, &error))
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_NOT_SUPPORTED))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "This room's version cannot limit joining to space members; "
		                        "upgrade the room first");
		return;
	}
	g_task_return_error(task, g_steal_pointer(&error));
}

/**
 * lattice_room_set_restricted_join_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @allow_rooms: (array zero-terminated=1): rooms or spaces whose members
 *   may join (at least one)
 * @allow_knock: also let everyone else ask to join (knock_restricted)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Lets members of the given spaces join without an invitation.  Refused
 * before sending without the power to change the join rule
 * (%LATTICE_ERROR_DENIED), with no or invalid room ids
 * (%LATTICE_ERROR_INVALID), and for a room version without the rule
 * (%LATTICE_ERROR_NOT_SUPPORTED).
 */
void
lattice_room_set_restricted_join_async(
	LatticeRoom         *self,
	const gchar * const *allow_rooms,
	gboolean             allow_knock,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	guint i;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL, cancellable, callback, user_data,
	                                "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "set_restricted_join",
	                                "allow", 'v', allow_rooms,
	                                "on", 'b', allow_knock, NULL))
		return;
	task = room_task(self, lattice_room_action_finish, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!lattice_room_can(self, LATTICE_ROOM_PERMISSION_SET_JOIN_RULE))
	{
		refuse(task, LATTICE_ERROR_DENIED, "you may not change who may join");
		return;
	}
	if (allow_rooms == NULL || allow_rooms[0] == NULL)
	{
		refuse(task, LATTICE_ERROR_INVALID, "name at least one space whose members may join");
		return;
	}
	for (i = 0; allow_rooms[i] != NULL; i++)
	{
		if (i >= 100 || !matrix_id_is_valid_room_id(allow_rooms[i]))
		{
			refuse(task, LATTICE_ERROR_INVALID, "not a room id");
			return;
		}
	}
	matrix_room_set_restricted_join_rule_async(lattice_room_get_matrix_room_internal(self), allow_rooms,
	                                           allow_knock, cancellable, on_restricted_set, task);
}

/* ── upgrades and tombstones ─────────────────────────────────────────── */

/**
 * lattice_room_get_tombstoned:
 * @self: a #LatticeRoom
 *
 * Returns: whether the room was replaced (it has a tombstone), whether or
 *   not the successor is known
 */
gboolean
lattice_room_get_tombstoned(
	LatticeRoom *self
){
	MatrixRoom *room;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), FALSE);
	if (lattice_room_get_details_internal(self) != NULL)
		return lattice_ipc_get_bool(lattice_room_get_details_internal(self), "tombstoned");
	room = lattice_room_get_matrix_room_internal(self);
	return room != NULL && matrix_room_get_tombstone_replacement(room) != NULL;
}

/**
 * lattice_room_get_tombstone_message:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none) (nullable): the tombstone's message, as
 *   matrix-glib cleaned it (plain text)
 */
const gchar *
lattice_room_get_tombstone_message(
	LatticeRoom *self
){
	MatrixRoom *room;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (lattice_room_get_details_internal(self) != NULL)
		return lattice_ipc_get_string(lattice_room_get_details_internal(self), "tombstone");
	room = lattice_room_get_matrix_room_internal(self);
	return (room != NULL) ? matrix_room_get_tombstone_body(room) : NULL;
}

/**
 * lattice_room_get_successor_id:
 * @self: a #LatticeRoom
 *
 * The room that replaced this one, only when the account knows it and it
 * names this room as its predecessor (matrix-glib checks both sides).  A
 * tombstone pointing elsewhere gives %NULL: show the banner without a
 * link.
 *
 * Returns: (transfer none) (nullable): the new room's id
 */
const gchar *
lattice_room_get_successor_id(
	LatticeRoom *self
){
	MatrixRoom *room;
	MatrixRoom *successor;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (lattice_room_get_details_internal(self) != NULL)
		return lattice_ipc_get_string(lattice_room_get_details_internal(self), "successor");
	room = lattice_room_get_matrix_room_internal(self);
	successor = (room != NULL) ? matrix_room_get_successor_room(room) : NULL;
	return (successor != NULL) ? matrix_room_get_room_id(successor) : NULL;
}

/**
 * lattice_room_get_predecessor_id:
 * @self: a #LatticeRoom
 *
 * The older room this one continues, only when the account knows it and
 * its tombstone names this room (validated both ways by matrix-glib).
 *
 * Returns: (transfer none) (nullable): the old room's id
 */
const gchar *
lattice_room_get_predecessor_id(
	LatticeRoom *self
){
	MatrixRoom *room;
	MatrixRoom *predecessor;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (lattice_room_get_details_internal(self) != NULL)
		return lattice_ipc_get_string(lattice_room_get_details_internal(self), "predecessor");
	room = lattice_room_get_matrix_room_internal(self);
	predecessor = (room != NULL) ? matrix_room_get_predecessor_room(room) : NULL;
	return (predecessor != NULL) ? matrix_room_get_room_id(predecessor) : NULL;
}

/**
 * lattice_room_get_room_version:
 * @self: a #LatticeRoom
 *
 * Returns: (transfer none) (nullable): the room version
 */
const gchar *
lattice_room_get_room_version(
	LatticeRoom *self
){
	MatrixRoom *room;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (lattice_room_get_details_internal(self) != NULL)
		return lattice_ipc_get_string(lattice_room_get_details_internal(self), "version");
	room = lattice_room_get_matrix_room_internal(self);
	return (room != NULL) ? matrix_room_get_room_version(room) : NULL;
}

static void
on_upgraded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	gchar *room_id;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	room_id = matrix_room_upgrade_finish(MATRIX_ROOM(source), result, &error);
	if (room_id == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, room_id, g_free);
}

/**
 * lattice_room_upgrade_async:
 * @self: a #LatticeRoom
 * @new_version: the room version to upgrade to (e.g. "11")
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_upgrade_finish()
 * @user_data: data for @callback
 *
 * Upgrades the room: the server makes a new room and tombstones this
 * one.  Irreversible; a frontend asks first.  Refused before sending
 * without the power to send the tombstone (%LATTICE_ERROR_DENIED) or
 * with a malformed version (%LATTICE_ERROR_INVALID).
 */
void
lattice_room_upgrade_async(
	LatticeRoom         *self,
	const gchar         *new_version,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	const gchar *p;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_upgrade_async, lattice_remote_read_room, g_free, cancellable, callback, user_data,
	                                "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "upgrade",
	                                "text", 's', new_version, NULL))
		return;
	task = room_task(self, lattice_room_upgrade_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!lattice_room_can(self, LATTICE_ROOM_PERMISSION_UPGRADE))
	{
		refuse(task, LATTICE_ERROR_DENIED, "you may not upgrade this room");
		return;
	}
	if (new_version == NULL || *new_version == '\0' || strlen(new_version) > 32)
	{
		refuse(task, LATTICE_ERROR_INVALID, "not a room version");
		return;
	}
	for (p = new_version; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-')
		{
			refuse(task, LATTICE_ERROR_INVALID, "not a room version");
			return;
		}
	}
	matrix_room_upgrade_async(lattice_room_get_matrix_room_internal(self), new_version, cancellable, on_upgraded,
	                          task);
}

/**
 * lattice_room_upgrade_finish:
 * @self: a #LatticeRoom
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the new room's id
 */
gchar *
lattice_room_upgrade_finish(
	LatticeRoom   *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── ignoring users ──────────────────────────────────────────────────── */

/**
 * lattice_account_is_user_ignored:
 * @self: a #LatticeAccount
 * @user_id: a user id
 *
 * Returns: whether @user_id is on the account's ignore list
 */
gboolean
lattice_account_is_user_ignored(
	LatticeAccount *self,
	const gchar    *user_id
){
	MatrixClient *client;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (lattice_account_get_remote_internal(self) != NULL)
	{
		g_auto(GStrv) users = lattice_account_get_ignored_users(self);

		return user_id != NULL && g_strv_contains((const gchar * const *)users, user_id);
	}
	client = lattice_account_get_client_internal(self);
	return client != NULL && user_id != NULL && matrix_client_is_user_ignored(client, user_id);
}

/**
 * lattice_account_get_ignored_users:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer full) (array zero-terminated=1): the ignored users
 *   (empty while signed out)
 */
gchar **
lattice_account_get_ignored_users(
	LatticeAccount *self
){
	MatrixClient *client;
	gchar **users;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (lattice_account_get_remote_internal(self) != NULL)
		return lattice_account_dup_remote_ignored_internal(self);
	client = lattice_account_get_client_internal(self);
	users = (client != NULL) ? matrix_client_get_ignored_users(client) : NULL;
	return (users != NULL) ? users : g_new0(gchar *, 1);
}

static void
on_ignored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!matrix_client_ignore_user_finish(MATRIX_CLIENT(source), result, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/**
 * lattice_account_ignore_user_async: (finish-func moderation_finish)
 * @self: a #LatticeAccount
 * @user_id: the user
 * @ignore: %TRUE to ignore, %FALSE to stop ignoring
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_moderation_finish()
 * @user_data: data for @callback
 *
 * Adds a user to the ignore list (or removes them).  Their messages
 * disappear from every room once the server confirms the new list
 * (matrix-glib filters them; the bridge drops their rows).  The user's
 * own id is refused.
 */
void
lattice_account_ignore_user_async(
	LatticeAccount      *self,
	const gchar         *user_id,
	gboolean             ignore,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_moderation_finish, NULL, NULL, cancellable, callback, user_data,
	                                "account.ignore_user",
	                                "user_id", 's', user_id,
	                                "ignore", 'b', ignore, NULL))
		return;
	task = account_task(self, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (user_id == NULL || !matrix_id_is_valid_user_id(user_id) ||
	    g_strcmp0(user_id, lattice_account_get_user_id(self)) == 0)
	{
		refuse(task, LATTICE_ERROR_INVALID, "not a user that can be ignored");
		return;
	}
	matrix_client_ignore_user_async(lattice_account_get_client_internal(self), user_id, ignore, cancellable,
	                                on_ignored, task);
}

/* ── slash commands ──────────────────────────────────────────────────── */

/* What a command's completion reports on failure. */
typedef struct
{
	LatticeAccount *account;
	gchar          *what;
} CommandWait;

static CommandWait *
command_wait_new(
	LatticeAccount *account,
	const gchar    *what
){
	CommandWait *w;

	w = g_new0(CommandWait, 1);
	w->account = g_object_ref(account);
	w->what = g_strdup(what);
	return w;
}

static void
command_wait_finish(
	CommandWait  *w,
	const GError *error
){
	if (error != NULL)
	{
		g_autofree gchar *line = lattice_convert_clean_line(error->message, 160);
		g_autofree gchar *text = g_strdup_printf("%s: %s", w->what, line);

		lattice_account_report_internal(w->account, text);
	}
	g_object_unref(w->account);
	g_free(w->what);
	g_free(w);
}

static void
on_command_room_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	lattice_room_action_finish(LATTICE_ROOM(source), result, &error);
	command_wait_finish(user_data, error);
}

static void
on_command_account_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	lattice_account_moderation_finish(LATTICE_ACCOUNT(source), result, &error);
	command_wait_finish(user_data, error);
}

static void
on_command_knocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	command_wait_finish(user_data, error);
}

/*
 * lattice_moderation_room_command_internal:
 *
 * The moderation slash commands, run by the sync bridge for the room
 * @room_id is typed in:
 *
 *   /knock #room:server [reason]     ask to join
 *   /report [reason]                 report this room
 *   /report @user:server [reason]    report a user
 *   /report $event [reason]          report a message of this room
 *   /ignore @user:server             ignore a user (everywhere)
 *   /unignore @user:server           stop ignoring
 *
 * Returns FALSE for commands that are not these.  Failures (refusals
 * included) are reported through LatticeAccount::action-failed.
 */
gboolean
lattice_moderation_room_command_internal(
	LatticeAccount *account,
	const gchar    *room_id,
	const gchar    *command,
	const gchar    *argument
){
	g_auto(GStrv) words = NULL;
	g_autofree gchar *what = NULL;
	g_autofree gchar *text = NULL;
	const gchar *target;
	const gchar *rest;
	LatticeRoom *room;

	if (g_strcmp0(command, "knock") != 0 && g_strcmp0(command, "report") != 0 &&
	    g_strcmp0(command, "ignore") != 0 && g_strcmp0(command, "unignore") != 0)
		return FALSE;
	what = g_strdup_printf("/%s", command);
	text = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	words = g_strsplit(text, " ", 2);
	target = (words[0] != NULL) ? words[0] : "";
	rest = (words[0] != NULL && words[1] != NULL && *words[1] != '\0') ? words[1] : NULL;

	if (g_strcmp0(command, "knock") == 0)
	{
		lattice_account_knock_room_async(account, target, rest, NULL, NULL, on_command_knocked,
		                                 command_wait_new(account, what));
		return TRUE;
	}
	if (g_strcmp0(command, "ignore") == 0 || g_strcmp0(command, "unignore") == 0)
	{
		lattice_account_ignore_user_async(account, target, g_strcmp0(command, "ignore") == 0, NULL,
		                                  on_command_account_done, command_wait_new(account, what));
		return TRUE;
	}

	/* /report: a user, a message, or the room itself */
	if (*target == '@')
	{
		lattice_account_report_user_async(account, target, rest, NULL, on_command_account_done,
		                                  command_wait_new(account, what));
		return TRUE;
	}
	room = (room_id != NULL) ? lattice_account_get_room(account, room_id) : NULL;
	if (room == NULL)
		return FALSE;
	if (*target == '$')
		lattice_room_report_event_async(room, target, rest, NULL, on_command_room_done,
		                                command_wait_new(account, what));
	else
		lattice_room_report_async(room, (*text != '\0') ? text : NULL, NULL,
		                          on_command_room_done, command_wait_new(account, what));
	return TRUE;
}
