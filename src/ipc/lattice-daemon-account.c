/* lattice-daemon-account.c - what an account's settings pages do, for the clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Addresses, password and deactivation, push gateways, notification
 * settings, emoji and sticker packs, spaces, previews, knocking,
 * reporting and ignoring, server ACLs and room upgrades.  Each method
 * calls the function a frontend without a daemon calls and answers with
 * what it gave; every check is that function's.
 *
 * A password the server asks for in the middle is asked of the clients
 * (passphrase.ask, lattice-daemon.c).
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-daemon-private.h"

#include <string.h>

/* ── answering ───────────────────────────────────────────────────────── */

typedef gboolean (*BoolFinish)(gpointer source, GAsyncResult *result, GError **error);
typedef gchar   *(*RoomFinish)(gpointer source, GAsyncResult *result, GError **error);
typedef JsonObject *(*ObjectFinish)(gpointer source, GAsyncResult *result, GError **error);

/* A call under way, and how it ends: one of the three. */
typedef struct
{
	LatticeIpcCall *call;
	BoolFinish      ok;
	RoomFinish      room;
	ObjectFinish    object;
} Pending;

static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *p = user_data;
	g_autofree gchar *room = NULL;
	JsonObject *object = NULL;
	GError *error = NULL;
	gboolean ok;

	if (p->ok != NULL)
		ok = p->ok(source, result, &error);
	else if (p->room != NULL)
	{
		room = p->room(source, result, &error);
		ok = room != NULL;
		if (ok)
		{
			object = json_object_new();
			lattice_ipc_set_string(object, "room", room);
		}
	}
	else
	{
		object = p->object(source, result, &error);
		ok = object != NULL;
	}
	if (ok)
		lattice_ipc_call_return(p->call, object);
	else
		lattice_ipc_call_fail(p->call, error != NULL ? error : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                                                                          "it did not work"));
}

static Pending *
pending_ok(
	LatticeIpcCall *call,
	BoolFinish      finish
){
	Pending *p = g_new0(Pending, 1);

	p->call = call;
	p->ok = finish;
	return p;
}

static Pending *
pending_room(
	LatticeIpcCall *call,
	RoomFinish      finish
){
	Pending *p = g_new0(Pending, 1);

	p->call = call;
	p->room = finish;
	return p;
}

static Pending *
pending_object(
	LatticeIpcCall *call,
	ObjectFinish    finish
){
	Pending *p = g_new0(Pending, 1);

	p->call = call;
	p->object = finish;
	return p;
}

/* ── what the lists answer ───────────────────────────────────────────── */

static JsonObject *
finish_addresses(
	gpointer       source,
	GAsyncResult  *result,
	GError       **error
){
	g_autoptr(GListModel) list = lattice_account_list_3pids_finish(source, result, error);
	JsonObject *object;
	JsonArray *out;
	guint i;

	if (list == NULL)
		return NULL;
	object = json_object_new();
	out = json_array_new();
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeThirdPartyId) id = g_list_model_get_item(list, i);
		JsonObject *o = json_object_new();

		lattice_ipc_set_string(o, "medium", lattice_third_party_id_get_medium(id));
		lattice_ipc_set_string(o, "address", lattice_third_party_id_get_address(id));
		json_object_set_int_member(o, "added_at", lattice_third_party_id_get_added_at(id));
		json_object_set_int_member(o, "validated_at", lattice_third_party_id_get_validated_at(id));
		json_array_add_object_element(out, o);
	}
	json_object_set_array_member(object, "addresses", out);
	return object;
}

static JsonObject *
finish_email(
	gpointer       source,
	GAsyncResult  *result,
	GError       **error
){
	JsonObject *object;

	if (!lattice_account_admin_finish(source, result, error))
		return NULL;
	object = json_object_new();
	json_object_set_boolean_member(object, "pending", lattice_account_get_email_pending(source));
	return object;
}

static JsonObject *
finish_pushers(
	gpointer       source,
	GAsyncResult  *result,
	GError       **error
){
	g_autoptr(GListModel) list = lattice_account_get_pushers_finish(source, result, error);
	JsonObject *object;
	JsonArray *out;
	guint i;

	if (list == NULL)
		return NULL;
	object = json_object_new();
	out = json_array_new();
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticePusher) pusher = g_list_model_get_item(list, i);
		JsonObject *o = json_object_new();

		lattice_ipc_set_string(o, "app_id", lattice_pusher_get_app_id(pusher));
		lattice_ipc_set_string(o, "pushkey", lattice_pusher_get_pushkey(pusher));
		lattice_ipc_set_string(o, "kind", lattice_pusher_get_kind(pusher));
		lattice_ipc_set_string(o, "app_name", lattice_pusher_get_app_display_name(pusher));
		lattice_ipc_set_string(o, "device_name", lattice_pusher_get_device_display_name(pusher));
		lattice_ipc_set_string(o, "url", lattice_pusher_get_url(pusher));
		json_array_add_object_element(out, o);
	}
	json_object_set_array_member(object, "pushers", out);
	return object;
}

static JsonObject *
finish_preview(
	gpointer       source,
	GAsyncResult  *result,
	GError       **error
){
	g_autoptr(LatticeRoomPreview) preview = lattice_account_preview_room_finish(source, result, error);
	JsonObject *object;
	JsonObject *o;

	if (preview == NULL)
		return NULL;
	object = json_object_new();
	o = json_object_new();
	lattice_ipc_set_string(o, "room_id", lattice_room_preview_get_room_id(preview));
	lattice_ipc_set_string(o, "name", lattice_room_preview_get_name(preview));
	lattice_ipc_set_string(o, "topic", lattice_room_preview_get_topic(preview));
	lattice_ipc_set_string(o, "avatar_mxc", lattice_room_preview_get_avatar_mxc(preview));
	lattice_ipc_set_string(o, "canonical_alias", lattice_room_preview_get_canonical_alias(preview));
	lattice_ipc_set_string(o, "room_version", lattice_room_preview_get_room_version(preview));
	json_object_set_int_member(o, "members", lattice_room_preview_get_member_count(preview));
	lattice_ipc_set_enum(o, "join_rule", LATTICE_TYPE_JOIN_RULE, (gint)lattice_room_preview_get_join_rule(preview));
	lattice_ipc_set_enum(o, "membership", LATTICE_TYPE_MEMBERSHIP, (gint)lattice_room_preview_get_membership(preview));
	json_object_set_boolean_member(o, "space", lattice_room_preview_get_is_space(preview));
	json_object_set_boolean_member(o, "encrypted", lattice_room_preview_get_encrypted(preview));
	json_object_set_boolean_member(o, "world_readable", lattice_room_preview_get_world_readable(preview));
	json_object_set_boolean_member(o, "guest_can_join", lattice_room_preview_get_guest_can_join(preview));
	json_object_set_object_member(object, "preview", o);
	return object;
}

static JsonObject *
finish_children(
	gpointer       source,
	GAsyncResult  *result,
	GError       **error
){
	g_autofree gchar *next = NULL;
	g_autoptr(GListModel) list = lattice_account_get_space_hierarchy_finish(source, result, &next, error);
	JsonObject *object;
	JsonArray *out;
	guint i;

	if (list == NULL)
		return NULL;
	object = json_object_new();
	out = json_array_new();
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeSpaceChild) child = g_list_model_get_item(list, i);
		JsonObject *o = json_object_new();

		lattice_ipc_set_string(o, "room_id", lattice_space_child_get_room_id(child));
		lattice_ipc_set_string(o, "parent_id", lattice_space_child_get_parent_id(child));
		lattice_ipc_set_string(o, "name", lattice_space_child_get_name(child));
		lattice_ipc_set_string(o, "topic", lattice_space_child_get_topic(child));
		lattice_ipc_set_string(o, "canonical_alias", lattice_space_child_get_canonical_alias(child));
		lattice_ipc_set_string(o, "avatar_mxc", lattice_space_child_get_avatar_mxc(child));
		json_object_set_int_member(o, "members", lattice_space_child_get_member_count(child));
		lattice_ipc_set_enum(o, "join_rule", LATTICE_TYPE_JOIN_RULE, (gint)lattice_space_child_get_join_rule(child));
		json_object_set_boolean_member(o, "space", lattice_space_child_get_is_space(child));
		json_object_set_boolean_member(o, "suggested", lattice_space_child_get_suggested(child));
		json_object_set_boolean_member(o, "world_readable", lattice_space_child_get_world_readable(child));
		json_object_set_boolean_member(o, "joined", lattice_space_child_get_joined(child));
		lattice_ipc_set_strv(o, "via", lattice_space_child_get_via(child));
		json_array_add_object_element(out, o);
	}
	json_object_set_array_member(object, "children", out);
	lattice_ipc_set_string(object, "next", next);
	return object;
}

static JsonObject *
finish_export(
	gpointer       source,
	GAsyncResult  *result,
	GError       **error
){
	JsonObject *object;
	guint events = 0;

	if (!lattice_room_export_finish(source, result, &events, error))
		return NULL;
	object = json_object_new();
	json_object_set_int_member(object, "events", events);
	return object;
}

/* A room's history to a file, which the daemon writes as this user. */
static void
run_export(
	LatticeAccount *account,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	const gchar *path = lattice_ipc_get_string(params, "path");
	LatticeRoom *room = room_id != NULL ? lattice_account_get_room(account, room_id) : NULL;
	g_autoptr(LatticeExportOptions) options = lattice_export_options_new();
	LatticeExportFormat format;

	if (room == NULL || path == NULL || !g_path_is_absolute(path) ||
	    !lattice_export_format_from_string(lattice_ipc_get_string(params, "format"), &format))
	{
		lattice_ipc_call_fail(call, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                                                "an export needs a room, a format and an absolute path"));
		return;
	}
	lattice_export_options_set_since(options, lattice_ipc_get_int(params, "since", 0));
	lattice_export_options_set_until(options, lattice_ipc_get_int(params, "until", 0));
	lattice_export_options_set_include_media(options, lattice_ipc_get_bool(params, "media"));
	lattice_export_options_set_include_state(options, lattice_ipc_get_bool(params, "state"));
	lattice_export_options_set_confirmed(options, lattice_ipc_get_bool(params, "confirmed"));
	lattice_room_export_async(room, format, path, options, lattice_ipc_call_get_cancellable(call), on_done,
	                          pending_object(call, finish_export));
}

static JsonObject *
finish_compared(
	gpointer       source,
	GAsyncResult  *result,
	GError       **error
){
	g_auto(GStrv) same = NULL;
	g_auto(GStrv) different = NULL;
	JsonObject *object;

	if (!lattice_account_compare_emoji_finish(source, result, &same, &different, error))
		return NULL;
	object = json_object_new();
	lattice_ipc_set_strv(object, "same", (const gchar * const *)same);
	lattice_ipc_set_strv(object, "different", (const gchar * const *)different);
	return object;
}

/* ── the methods ─────────────────────────────────────────────────────── */

static gboolean
run_admin(
	LatticeWatch   *watch,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeAccount *account = lattice_watch_get_account(watch);
	GCancellable *c = lattice_ipc_call_get_cancellable(call);
	Pending *p;

	if (strcmp(method, "admin.addresses") == 0)
	{
		lattice_account_list_3pids_async(account, c, on_done, pending_object(call, finish_addresses));
		return TRUE;
	}
	if (strcmp(method, "admin.cancel_email") == 0)
	{
		lattice_account_cancel_email(account);
		lattice_watch_touch(watch);
		lattice_ipc_call_return(call, NULL);
		return TRUE;
	}
	if (strcmp(method, "admin.request_email") == 0)
	{
		lattice_account_request_email_async(account, lattice_ipc_get_string(params, "email"), c, on_done,
		                                    pending_object(call, finish_email));
		return TRUE;
	}
	if (strcmp(method, "admin.confirm_email") == 0)
	{
		lattice_account_confirm_email_async(account, c, on_done, pending_object(call, finish_email));
		return TRUE;
	}
	p = pending_ok(call, (BoolFinish)lattice_account_admin_finish);
	if (strcmp(method, "admin.remove_address") == 0)
		lattice_account_remove_3pid_async(account, lattice_ipc_get_string(params, "medium"),
		                                  lattice_ipc_get_string(params, "address"), c, on_done, p);
	else if (strcmp(method, "admin.change_password") == 0)
		lattice_account_change_password_async(account, lattice_ipc_get_string(params, "password"),
		                                      lattice_ipc_get_bool(params, "sign_out_others"), c, on_done, p);
	else if (strcmp(method, "admin.deactivate") == 0)
		lattice_account_deactivate_async(account, lattice_ipc_get_string(params, "confirmation"),
		                                 lattice_ipc_get_bool(params, "erase"), c, on_done, p);
	else
	{
		g_free(p);
		return FALSE;
	}
	return TRUE;
}

static gboolean
run_notifications(
	LatticeWatch   *watch,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeNotificationSettings *settings = lattice_account_get_notification_settings(lattice_watch_get_account(watch));
	GCancellable *c = lattice_ipc_call_get_cancellable(call);
	const gchar *keyword = lattice_ipc_get_string(params, "keyword");
	Pending *p;

	if (settings == NULL)
	{
		lattice_ipc_call_fail(call, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in"));
		return TRUE;
	}
	p = pending_ok(call, (BoolFinish)lattice_notification_settings_finish);
	if (strcmp(method, "notifications.set_enabled") == 0)
		lattice_notification_settings_set_enabled_async(settings,
			(LatticeNotificationToggle)lattice_ipc_get_enum(params, "toggle", LATTICE_TYPE_NOTIFICATION_TOGGLE, G_MAXINT),
			lattice_ipc_get_bool(params, "enabled"), c, on_done, p);
	else if (strcmp(method, "notifications.add_keyword") == 0)
		lattice_notification_settings_add_keyword_async(settings, keyword, c, on_done, p);
	else if (strcmp(method, "notifications.remove_keyword") == 0)
		lattice_notification_settings_remove_keyword_async(settings, keyword, c, on_done, p);
	else if (strcmp(method, "notifications.set_room_level") == 0)
	{
		LatticeRoomNotificationLevel level;
		GError *error = NULL;

		if (!lattice_room_notification_level_from_string(lattice_ipc_get_string(params, "level"), &level, &error))
		{
			g_free(p);
			lattice_ipc_call_fail(call, error);
			return TRUE;
		}
		lattice_notification_settings_set_room_level_async(settings, lattice_ipc_get_string(params, "room"), level, c,
		                                                   on_done, p);
	}
	else
	{
		g_free(p);
		return FALSE;
	}
	return TRUE;
}

/* Whether there are paths and none is relative: the daemon has a working
 * directory of its own. */
static gboolean
all_absolute(
	gchar **paths
){
	guint i;

	for (i = 0; paths != NULL && paths[i] != NULL; i++)
	{
		if (!g_path_is_absolute(paths[i]))
			return FALSE;
	}
	return paths != NULL;
}

static gboolean
run_emotes(
	LatticeWatch   *watch,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeAccount *account = lattice_watch_get_account(watch);
	GCancellable *c = lattice_ipc_call_get_cancellable(call);
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	const gchar *state_key = lattice_ipc_get_string(params, "state_key");
	const gchar *shortcode = lattice_ipc_get_string(params, "shortcode");
	g_auto(GStrv) shortcodes = lattice_ipc_get_strv(params, "shortcodes");
	g_auto(GStrv) paths = lattice_ipc_get_strv(params, "paths");

	if (strcmp(method, "emotes.open") == 0)
		lattice_ipc_call_return(call, lattice_watch_open_emotes(watch, room_id));
	else if (strcmp(method, "emotes.publish") == 0)
	{
		GError *error = NULL;
		g_autoptr(LatticeStickerPack) pack =
			lattice_account_emotes_read_pack_internal(lattice_ipc_get_string(params, "pack"), &error);

		if (pack == NULL)
			lattice_ipc_call_fail(call, error);
		else
			lattice_account_publish_sticker_pack_async(account, pack, room_id, state_key, c, on_done,
			                                           pending_ok(call, (BoolFinish)lattice_account_publish_sticker_pack_finish));
	}
	else if (strcmp(method, "emotes.add") == 0 && shortcodes != NULL && all_absolute(paths))
		lattice_account_add_emojis_async(account, room_id, (const gchar * const *)shortcodes,
		                                 (const gchar * const *)paths, c, on_done,
		                                 pending_ok(call, (BoolFinish)lattice_account_change_emoji_finish));
	else if (strcmp(method, "emotes.remove") == 0 && shortcode != NULL)
		lattice_account_remove_emoji_async(account, room_id, state_key, shortcode, c, on_done,
		                                   pending_ok(call, (BoolFinish)lattice_account_change_emoji_finish));
	else if (strcmp(method, "emotes.share") == 0 && room_id != NULL)
		lattice_account_share_emoji_async(account, room_id, (const gchar * const *)shortcodes, c, on_done,
		                                  pending_ok(call, (BoolFinish)lattice_account_change_emoji_finish));
	else if (strcmp(method, "emotes.compare") == 0 && room_id != NULL)
		lattice_account_compare_emoji_async(account, room_id, c, on_done, pending_object(call, finish_compared));
	else if (strcmp(method, "emotes.remove_doubled") == 0 && room_id != NULL && shortcodes != NULL)
		lattice_account_remove_doubled_emoji_async(account, room_id, (const gchar * const *)shortcodes, c, on_done,
			pending_ok(call, (BoolFinish)lattice_account_change_emoji_finish));
	else if (strcmp(method, "emotes.delete") == 0)
		lattice_account_delete_room_pack_async(account, room_id, state_key, c, on_done,
		                                       pending_ok(call, (BoolFinish)lattice_account_publish_sticker_pack_finish));
	else if (strcmp(method, "emotes.enable") == 0 && room_id != NULL)
		lattice_account_set_emote_room_enabled_async(account, room_id, state_key, lattice_ipc_get_bool(params, "enabled"),
			c, on_done, pending_ok(call, (BoolFinish)lattice_account_set_emote_room_enabled_finish));
	else
		return FALSE;
	return TRUE;
}

gboolean
lattice_daemon_account_run(
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *method = lattice_ipc_call_get_method(call);
	LatticeAccount *account = lattice_watch_get_account(watch);
	GCancellable *c = lattice_ipc_call_get_cancellable(call);
	const gchar *room = lattice_ipc_get_string(params, "room");
	const gchar *user_id = lattice_ipc_get_string(params, "user_id");
	const gchar *app_id = lattice_ipc_get_string(params, "app_id");
	const gchar *pushkey = lattice_ipc_get_string(params, "pushkey");
	g_auto(GStrv) via = lattice_ipc_get_strv(params, "via");
	g_auto(GStrv) children = lattice_ipc_get_strv(params, "children");
	const gchar * const *route = (const gchar * const *)via;

	if (g_str_has_prefix(method, "admin."))
		return run_admin(watch, method, call, params);
	if (g_str_has_prefix(method, "notifications."))
		return run_notifications(watch, method, call, params);
	if (g_str_has_prefix(method, "emotes."))
		return run_emotes(watch, method, call, params);
	if (strcmp(method, "pushers.list") == 0)
		lattice_account_get_pushers_async(account, c, on_done, pending_object(call, finish_pushers));
	else if (strcmp(method, "pushers.add") == 0)
		lattice_account_add_pusher_async(account, lattice_ipc_get_string(params, "url"), pushkey, app_id,
		                                 lattice_ipc_get_string(params, "device_name"), c, on_done,
		                                 pending_ok(call, (BoolFinish)lattice_account_pusher_finish));
	else if (strcmp(method, "pushers.remove") == 0)
		lattice_account_remove_pusher_async(account, app_id, pushkey, c, on_done,
		                                    pending_ok(call, (BoolFinish)lattice_account_pusher_finish));
	else if (strcmp(method, "room.preview") == 0)
		lattice_account_preview_room_async(account, room, route, c, on_done, pending_object(call, finish_preview));
	else if (strcmp(method, "room.export") == 0)
		run_export(account, call, params);
	else if (strcmp(method, "room.knock") == 0)
		lattice_account_knock_room_async(account, room, lattice_ipc_get_string(params, "reason"), route, c, on_done,
		                                 pending_room(call, (RoomFinish)lattice_account_room_finish));
	else if (strcmp(method, "space.children") == 0)
		lattice_account_get_space_hierarchy_async(account, room, lattice_ipc_get_string(params, "from"),
		                                          (guint)CLAMP(lattice_ipc_get_int(params, "limit", 0), 0, 1000), c,
		                                          on_done, pending_object(call, finish_children));
	else if (strcmp(method, "space.create") == 0)
		lattice_account_create_space_async(account, lattice_ipc_get_string(params, "name"),
		                                   lattice_ipc_get_string(params, "topic"), lattice_ipc_get_bool(params, "public"),
		                                   (const gchar * const *)children, c, on_done,
		                                   pending_room(call, (RoomFinish)lattice_account_room_finish));
	else if (strcmp(method, "account.report_user") == 0)
		lattice_account_report_user_async(account, user_id, lattice_ipc_get_string(params, "reason"), c, on_done,
		                                  pending_ok(call, (BoolFinish)lattice_account_moderation_finish));
	else if (strcmp(method, "account.ignore_user") == 0)
		lattice_account_ignore_user_async(account, user_id, lattice_ipc_get_bool(params, "ignore"), c, on_done,
		                                  pending_ok(call, (BoolFinish)lattice_account_moderation_finish));
	else
		return FALSE;
	return TRUE;
}

/* The addresses the own server has for a room, and whether it lists it. */
static void
on_addresses(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeIpcCall *call = user_data;
	GError *error = NULL;
	g_auto(GStrv) addresses = NULL;
	JsonObject *object;
	gboolean listed = FALSE;

	addresses = lattice_room_load_local_addresses_finish(LATTICE_ROOM(source), result, &listed, &error);
	if (addresses == NULL)
	{
		lattice_ipc_call_fail(call, error);
		return;
	}
	object = json_object_new();
	lattice_ipc_set_strv(object, "addresses", (const gchar * const *)addresses);
	json_object_set_boolean_member(object, "listed", listed);
	lattice_ipc_call_return(call, object);
}

gboolean
lattice_daemon_account_run_room(
	LatticeRoom    *room,
	const gchar    *action,
	LatticeIpcCall *call,
	JsonObject     *params
){
	static const gchar *const known[] = { "report", "report_event", "set_server_acl", "set_restricted_join", "upgrade",
	                                      "add_child", "remove_child", "publish_addresses", "add_address",
	                                      "remove_address", "set_listed", "load_addresses", NULL };
	GCancellable *c = lattice_ipc_call_get_cancellable(call);
	const gchar *text = lattice_ipc_get_string(params, "text");
	gboolean on = lattice_ipc_get_bool(params, "on");
	g_auto(GStrv) allow = lattice_ipc_get_strv(params, "allow");
	g_auto(GStrv) deny = lattice_ipc_get_strv(params, "deny");
	g_auto(GStrv) via = lattice_ipc_get_strv(params, "via");
	Pending *p;

	if (!g_strv_contains(known, action))
		return FALSE;
	if (strcmp(action, "upgrade") == 0)
	{
		lattice_room_upgrade_async(room, text, c, on_done, pending_room(call, (RoomFinish)lattice_room_upgrade_finish));
		return TRUE;
	}
	if (strcmp(action, "load_addresses") == 0)
	{
		lattice_room_load_local_addresses_async(room, c, on_addresses, call);
		return TRUE;
	}
	p = pending_ok(call, (BoolFinish)lattice_room_action_finish);
	if (strcmp(action, "publish_addresses") == 0)
	{
		g_auto(GStrv) others = lattice_ipc_get_strv(params, "others");

		lattice_room_publish_addresses_async(room, text, (const gchar * const *)others, c, on_done, p);
	}
	else if (strcmp(action, "add_address") == 0)
		lattice_room_add_local_address_async(room, text, c, on_done, p);
	else if (strcmp(action, "remove_address") == 0)
		lattice_room_remove_local_address_async(room, text, c, on_done, p);
	else if (strcmp(action, "set_listed") == 0)
		lattice_room_set_listed_async(room, on, c, on_done, p);
	else if (strcmp(action, "report") == 0)
		lattice_room_report_async(room, text, c, on_done, p);
	else if (strcmp(action, "report_event") == 0)
		lattice_room_report_event_async(room, lattice_ipc_get_string(params, "event_id"), text, c, on_done, p);
	else if (strcmp(action, "set_server_acl") == 0)
		lattice_room_set_server_acl_async(room, (const gchar * const *)allow, (const gchar * const *)deny, on, c,
		                                  on_done, p);
	else if (strcmp(action, "set_restricted_join") == 0)
		lattice_room_set_restricted_join_async(room, (const gchar * const *)allow, on, c, on_done, p);
	else if (strcmp(action, "add_child") == 0)
		lattice_room_add_space_child_async(room, text, (const gchar * const *)via, on, c, on_done, p);
	else
		lattice_room_remove_space_child_async(room, text, c, on_done, p);
	return TRUE;
}
