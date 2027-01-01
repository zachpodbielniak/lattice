/* lattice-pushers.c - push gateways (HTTP pushers, UnifiedPush)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A pusher tells the homeserver to forward notifications to a push
 * gateway (`POST /pushers/set`, matrix-glib's MatrixPusher).  A desktop
 * client has no platform push service of its own, but a user with a
 * UnifiedPush distributor (ntfy, NextPush) or a self-hosted gateway can
 * register one: the gateway URL (https, ending in
 * /_matrix/push/v1/notify; matrix-glib refuses anything else, http only
 * for loopback) and the push key (for UnifiedPush, the distributor's
 * endpoint).  lattice lists, adds and removes them; it never acts as a
 * gateway itself.
 *
 * Everything the server lists is cleaned before it is kept (one line,
 * bounded); the push key is shown shortened (it is a capability URL for
 * UnifiedPush) by lattice_pusher_describe().
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

struct _LatticePusher
{
	GObject  parent_instance;

	gchar   *app_id;
	gchar   *pushkey;
	gchar   *kind;
	gchar   *app_display_name;
	gchar   *device_display_name;
	gchar   *url;
};

G_DEFINE_FINAL_TYPE(LatticePusher, lattice_pusher, G_TYPE_OBJECT)

static void
lattice_pusher_finalize(
	GObject *object
){
	LatticePusher *self;

	self = LATTICE_PUSHER(object);
	g_free(self->app_id);
	g_free(self->pushkey);
	g_free(self->kind);
	g_free(self->app_display_name);
	g_free(self->device_display_name);
	g_free(self->url);
	G_OBJECT_CLASS(lattice_pusher_parent_class)->finalize(object);
}

static void
lattice_pusher_class_init(
	LatticePusherClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_pusher_finalize;
}

static void
lattice_pusher_init(
	LatticePusher *self
){
}

/**
 * lattice_pusher_get_app_id:
 * @self: a #LatticePusher
 *
 * Returns: (transfer none): the app id it was registered under
 */
const gchar *
lattice_pusher_get_app_id(
	LatticePusher *self
){
	g_return_val_if_fail(LATTICE_IS_PUSHER(self), NULL);
	return self->app_id;
}

/**
 * lattice_pusher_get_pushkey:
 * @self: a #LatticePusher
 *
 * Returns: (transfer none): the push key (UnifiedPush: the endpoint)
 */
const gchar *
lattice_pusher_get_pushkey(
	LatticePusher *self
){
	g_return_val_if_fail(LATTICE_IS_PUSHER(self), NULL);
	return self->pushkey;
}

/**
 * lattice_pusher_get_kind:
 * @self: a #LatticePusher
 *
 * Returns: (transfer none): `http` (or `email`, set up elsewhere)
 */
const gchar *
lattice_pusher_get_kind(
	LatticePusher *self
){
	g_return_val_if_fail(LATTICE_IS_PUSHER(self), NULL);
	return self->kind;
}

/**
 * lattice_pusher_get_app_display_name:
 * @self: a #LatticePusher
 *
 * Returns: (transfer none) (nullable): the application's name
 */
const gchar *
lattice_pusher_get_app_display_name(
	LatticePusher *self
){
	g_return_val_if_fail(LATTICE_IS_PUSHER(self), NULL);
	return self->app_display_name;
}

/**
 * lattice_pusher_get_device_display_name:
 * @self: a #LatticePusher
 *
 * Returns: (transfer none) (nullable): the device's name
 */
const gchar *
lattice_pusher_get_device_display_name(
	LatticePusher *self
){
	g_return_val_if_fail(LATTICE_IS_PUSHER(self), NULL);
	return self->device_display_name;
}

/**
 * lattice_pusher_get_url:
 * @self: a #LatticePusher
 *
 * Returns: (transfer none) (nullable): the push gateway (HTTP pushers)
 */
const gchar *
lattice_pusher_get_url(
	LatticePusher *self
){
	g_return_val_if_fail(LATTICE_IS_PUSHER(self), NULL);
	return self->url;
}

/**
 * lattice_pusher_describe:
 * @self: a #LatticePusher
 *
 * One line for a list: the device, the gateway's host and the start of
 * the push key ("Laptop · ntfy.sh · https://ntfy.sh/up…").
 *
 * Returns: (transfer full): the line
 */
gchar *
lattice_pusher_describe(
	LatticePusher *self
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *key = NULL;
	const gchar *host = NULL;

	g_return_val_if_fail(LATTICE_IS_PUSHER(self), NULL);
	if (self->url != NULL)
		uri = g_uri_parse(self->url, G_URI_FLAGS_NONE, NULL);
	if (uri != NULL)
		host = g_uri_get_host(uri);
	key = (g_utf8_strlen(self->pushkey, -1) > 24) ? g_strdup_printf("%.24s\xe2\x80\xa6", self->pushkey)
	                                              : g_strdup(self->pushkey);
	return g_strdup_printf("%s \xc2\xb7 %s \xc2\xb7 %s",
	                       self->device_display_name != NULL ? self->device_display_name : self->app_id,
	                       host != NULL ? host : self->kind, key);
}

/* The pusher matrix-glib would send, or NULL with INVALID. */
static MatrixPusher *
build_pusher(
	const gchar  *url,
	const gchar  *pushkey,
	const gchar  *app_id,
	const gchar  *device,
	GError      **error
){
	MatrixPusher *pusher;
	g_autoptr(GError) matrix_error = NULL;

	pusher = matrix_pusher_new_http(pushkey != NULL ? pushkey : "",
	                                (app_id != NULL && *app_id != '\0') ? app_id : LATTICE_PUSHER_DEFAULT_APP_ID,
	                                "lattice", (device != NULL && *device != '\0') ? device : "lattice", NULL,
	                                url != NULL ? url : "", NULL, &matrix_error);
	if (pusher == NULL)
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid pusher: %s",
		            matrix_error != NULL ? matrix_error->message : "rejected");
	return pusher;
}

/**
 * lattice_pusher_check:
 * @url: the push gateway (https, ending in /_matrix/push/v1/notify)
 * @pushkey: the push key (UnifiedPush: the distributor's endpoint)
 * @app_id: (nullable): the app id (%LATTICE_PUSHER_DEFAULT_APP_ID when
 *   %NULL or empty)
 * @error: return location for a #GError
 *
 * Validates a pusher exactly as lattice_account_add_pusher_async() will
 * (matrix-glib's rules), for a form to say what is wrong before sending.
 *
 * Returns: %TRUE when it is acceptable
 */
gboolean
lattice_pusher_check(
	const gchar  *url,
	const gchar  *pushkey,
	const gchar  *app_id,
	GError      **error
){
	g_autoptr(MatrixPusher) pusher = build_pusher(url, pushkey, app_id, NULL, error);

	return pusher != NULL;
}

/* ── the account's pushers ───────────────────────────────────────────── */

static void
on_pushers(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GListModel) list = NULL;
	GListStore *store;
	GError *error;
	guint i;

	task = G_TASK(user_data);
	error = NULL;
	list = matrix_client_get_pushers_finish(MATRIX_CLIENT(source), result, &error);
	if (list == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	store = g_list_store_new(LATTICE_TYPE_PUSHER);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(MatrixPusher) item = g_list_model_get_item(list, i);
		g_autoptr(LatticePusher) pusher = g_object_new(LATTICE_TYPE_PUSHER, NULL);

		/* a stranger's server may list anything: one clean, bounded line each */
		pusher->app_id = lattice_convert_clean_line(matrix_pusher_get_app_id(item), 64);
		pusher->pushkey = lattice_convert_clean_line(matrix_pusher_get_pushkey(item), 512);
		pusher->kind = lattice_convert_clean_line(matrix_pusher_get_kind(item), 16);
		pusher->app_display_name = lattice_convert_clean_line(matrix_pusher_get_app_display_name(item), 64);
		pusher->device_display_name = lattice_convert_clean_line(matrix_pusher_get_device_display_name(item), 64);
		pusher->url = lattice_convert_clean_line(matrix_pusher_get_url(item), 512);
		if (pusher->app_id == NULL || pusher->pushkey == NULL)
			continue;
		if (pusher->kind == NULL)
			pusher->kind = g_strdup("http");
		g_list_store_append(store, pusher);
	}
	g_task_return_pointer(task, store, g_object_unref);
}

static gpointer
read_pushers(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	JsonArray *list = lattice_ipc_get_array(reply, "pushers");
	GListStore *store = g_list_store_new(LATTICE_TYPE_PUSHER);
	guint i;

	(void)task;
	(void)error;
	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		g_autoptr(LatticePusher) pusher = NULL;

		if (o == NULL)
			continue;
		pusher = g_object_new(LATTICE_TYPE_PUSHER, NULL);
		pusher->app_id = g_strdup(lattice_ipc_get_string(o, "app_id"));
		pusher->pushkey = g_strdup(lattice_ipc_get_string(o, "pushkey"));
		pusher->kind = g_strdup(lattice_ipc_get_string(o, "kind"));
		pusher->app_display_name = g_strdup(lattice_ipc_get_string(o, "app_name"));
		pusher->device_display_name = g_strdup(lattice_ipc_get_string(o, "device_name"));
		pusher->url = g_strdup(lattice_ipc_get_string(o, "url"));
		g_list_store_append(store, pusher);
	}
	return store;
}

/* A task that needs the signed-in client, or NULL (already failed). */
static GTask *
pusher_task(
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

/**
 * lattice_account_get_pushers_async: (finish-func get_pushers_finish)
 * @self: a #LatticeAccount
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_get_pushers_finish()
 * @user_data: data for @callback
 *
 * Lists the account's pushers (`GET /pushers`), every session's.
 */
void
lattice_account_get_pushers_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_get_pushers_async, read_pushers, g_object_unref, cancellable, callback, user_data,
	                                "pushers.list", NULL))
		return;
	task = pusher_task(self, lattice_account_get_pushers_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	matrix_client_get_pushers_async(lattice_account_get_client_internal(self), cancellable, on_pushers, task);
}

/**
 * lattice_account_get_pushers_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a #GListModel of #LatticePusher
 */
GListModel *
lattice_account_get_pushers_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_pusher_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error;
	gboolean ok;

	task = G_TASK(user_data);
	error = NULL;
	if (g_task_get_source_tag(task) == lattice_account_remove_pusher_async)
		ok = matrix_client_remove_pusher_finish(MATRIX_CLIENT(source), result, &error);
	else
		ok = matrix_client_set_pusher_finish(MATRIX_CLIENT(source), result, &error);
	if (!ok)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/**
 * lattice_account_add_pusher_async: (finish-func pusher_finish)
 * @self: a #LatticeAccount
 * @url: the push gateway: https, ending in `/_matrix/push/v1/notify`
 *   (http only to a loopback host)
 * @pushkey: the push key (UnifiedPush: the distributor's endpoint)
 * @app_id: (nullable): the app id (%LATTICE_PUSHER_DEFAULT_APP_ID)
 * @device_display_name: (nullable): this device's name
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_pusher_finish()
 * @user_data: data for @callback
 *
 * Registers an HTTP pusher (`POST /pushers/set`, appended to the
 * existing ones).  A gateway or key matrix-glib refuses is
 * %LATTICE_ERROR_INVALID before anything is sent.
 */
void
lattice_account_add_pusher_async(
	LatticeAccount      *self,
	const gchar         *url,
	const gchar         *pushkey,
	const gchar         *app_id,
	const gchar         *device_display_name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	g_autoptr(MatrixPusher) pusher = NULL;
	GError *error = NULL;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_add_pusher_async, NULL, NULL, cancellable, callback, user_data,
	                                "pushers.add",
	                                "url", 's', url,
	                                "pushkey", 's', pushkey,
	                                "app_id", 's', app_id,
	                                "device_name", 's', device_display_name, NULL))
		return;
	task = pusher_task(self, lattice_account_add_pusher_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	pusher = build_pusher(url, pushkey, app_id, device_display_name, &error);
	if (pusher == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	matrix_client_set_pusher_async(lattice_account_get_client_internal(self), pusher, TRUE, cancellable,
	                               on_pusher_set, task);
}

/* ── Apple's push service ────────────────────────────────────────────── */

typedef struct
{
	gchar    *url;
	JsonNode *body;
} ApplePusher;

static void
apple_pusher_free(
	gpointer data
){
	ApplePusher *apple = data;

	g_free(apple->url);
	json_node_unref(apple->body);
	g_free(apple);
}

static void
on_apple_pusher_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	g_autoptr(JsonNode) reply = NULL;
	GError *error = NULL;

	reply = matrix_http_request_finish(MATRIX_HTTP(source), result, NULL, &error);
	if (reply == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/* A homeserver takes any address, and then its notifications go nowhere:
 * so the gateway is looked for first.  One refuses a GET (405), another
 * program does not know the path. */
static void
on_gateway_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GError) error = NULL;
	ApplePusher *apple = g_task_get_task_data(task);
	guint status = 0;

	reply = matrix_http_request_url_finish(MATRIX_HTTP(source), result, &status, &error);
	if (g_task_return_error_if_cancelled(task))
		return;
	if (status == 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the push gateway does not answer: %s",
		                        error != NULL ? error->message : "no reply");
		return;
	}
	if (status == 404)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "there is no push gateway at %s",
		                        apple->url);
		return;
	}
	matrix_http_request_async(MATRIX_HTTP(source), "POST", "/_matrix/client/v3/pushers/set", NULL, apple->body,
	                          MATRIX_HTTP_FLAG_NONE, g_task_get_cancellable(task), on_apple_pusher_set,
	                          g_object_ref(task));
}

/* What Apple shows: the same words for every message.  The gateway adds the
 * room id, the event id and the unread count, and nothing else. */
static JsonObject *
apple_payload(
	gboolean sound
){
	JsonObject *payload = json_object_new();
	JsonObject *aps = json_object_new();
	JsonObject *alert = json_object_new();

	json_object_set_string_member(alert, "body", "New message");
	json_object_set_object_member(aps, "alert", alert);
	if (sound)
		json_object_set_string_member(aps, "sound", "default");
	json_object_set_object_member(payload, "aps", aps);
	return payload;
}

/* only a gateway that encrypts knows an app by a name like this */
#define PREVIEW_APP_ID ".preview"

/* ── bridges muted on this device ────────────────────────────────────── */

/* Who made @room_id; %NULL while that is not known. */
static const gchar *
room_creator(
	MatrixClient *client,
	const gchar  *room_id
){
	MatrixRoom *room = matrix_client_get_room(client, room_id);
	MatrixEvent *create = room != NULL ? matrix_room_get_state_event(room, "m.room.create", "") : NULL;

	return create != NULL ? matrix_event_get_sender(create) : NULL;
}

/* "@NAME_" of a bridge whose bot is @bot, "@NAMEbot:SERVER" with the
 * account's own @server: the names that mautrix' bridges and those like them
 * give to the people of the other network begin with it.  %NULL for another. */
static gchar *
bridge_prefix(
	const gchar *bot,
	const gchar *server
){
	const gchar *colon = bot != NULL ? strchr(bot, ':') : NULL;
	gsize n;

	if (colon == NULL || *bot != '@' || server == NULL || strcmp(colon + 1, server) != 0)
		return NULL;
	n = (gsize)(colon - bot);
	if (n < 4 || strncmp(colon - 3, "bot", 3) != 0)
		return NULL;
	for (n -= 3; n > 1 && strchr("_-.", bot[n - 1]) != NULL; n--);
	return n >= 3 ? g_strdup_printf("%.*s_", (gint)n, bot) : NULL;
}

static gboolean
from_bridge(
	const gchar *user_id,
	const gchar *prefix,
	const gchar *server
){
	const gchar *colon = user_id != NULL ? strchr(user_id, ':') : NULL;

	return colon != NULL && g_str_has_prefix(user_id, prefix) && strcmp(colon + 1, server) == 0;
}

/* Whether somebody of the bridge made @room_id or is in it. */
static gboolean
bridge_room(
	MatrixClient *client,
	const gchar  *room_id,
	const gchar  *prefix,
	const gchar  *server
){
	MatrixRoom *room = matrix_client_get_room(client, room_id);
	GListModel *members;
	guint i;

	if (room == NULL)
		return FALSE;
	if (from_bridge(room_creator(client, room_id), prefix, server))
		return TRUE;
	members = matrix_room_get_members(room);
	for (i = 0; members != NULL && i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(MatrixRoomMember) member = g_list_model_get_item(members, i);

		if (from_bridge(matrix_room_member_get_user_id(member), prefix, server))
			return TRUE;
	}
	return FALSE;
}

/* Whether @space_id is one of @muted, or inside one. */
static gboolean
space_muted(
	LatticeRoomListModel *rooms,
	const gchar          *space_id,
	const gchar * const  *muted
){
	guint i;

	for (i = 0; muted[i] != NULL; i++)
	{
		if (strcmp(muted[i], space_id) == 0 || lattice_room_list_model_room_in_space(rooms, space_id, muted[i]))
			return TRUE;
	}
	return FALSE;
}

/**
 * lattice_account_dup_muted_bridges:
 * @self: a #LatticeAccount
 * @muted_spaces: (nullable) (array zero-terminated=1): the spaces muted on
 *   this device
 * @muted_rooms: (nullable) (array zero-terminated=1): every room muted on
 *   it, those of the spaces among them
 *
 * A bridge makes a room when somebody writes for the first time, and a
 * device that is not running cannot name that room to the push gateway.  So
 * where a muted space is a bridge's own, the gateway is told whom the bridge
 * speaks for.  A space is that when a bot of the account's homeserver made
 * it (`@NAMEbot`) and one of its rooms has somebody named `@NAME_...`.
 *
 * Returns: (transfer full) (nullable): for
 *   lattice_account_add_apple_pusher_async(), a JSON array of objects with
 *   `prefix` and `server` of the user ids and `except`, the bridge's rooms
 *   that are not muted; %NULL when there is none
 *
 * Since: 0.75.0
 */
gchar *
lattice_account_dup_muted_bridges(
	LatticeAccount      *self,
	const gchar * const *muted_spaces,
	const gchar * const *muted_rooms
){
	g_autoptr(JsonArray) bridges = json_array_new();
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GListModel) spaces = NULL;
	g_autoptr(GListModel) list = NULL;
	LatticeRoomListModel *rooms;
	MatrixClient *client;
	const gchar *server;
	guint i;
	guint j;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	rooms = lattice_account_get_rooms(self);
	client = lattice_account_get_client_internal(self);
	server = lattice_account_get_user_id(self);
	server = server != NULL ? strchr(server, ':') : NULL;
	if (muted_spaces == NULL || muted_spaces[0] == NULL || rooms == NULL || client == NULL || server == NULL)
		return NULL;
	server++;
	spaces = lattice_room_list_model_list_spaces(rooms);
	list = lattice_room_list_model_list_rooms(rooms);
	for (i = 0; i < g_list_model_get_n_items(spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) space = g_list_model_get_item(spaces, i);
		const gchar *space_id = lattice_room_list_item_get_room_id(space);
		g_autofree gchar *prefix = NULL;
		g_autoptr(JsonArray) except = NULL;
		gboolean found = FALSE;
		JsonObject *bridge;

		if (!space_muted(rooms, space_id, muted_spaces))
			continue;
		prefix = bridge_prefix(room_creator(client, space_id), server);
		if (prefix == NULL || g_hash_table_contains(seen, prefix))
			continue;
		except = json_array_new();
		for (j = 0; j < g_list_model_get_n_items(list); j++)
		{
			g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(list, j);
			const gchar *room_id = lattice_room_list_item_get_room_id(item);

			if ((lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_SPACE) != 0 ||
			    !bridge_room(client, room_id, prefix, server))
				continue;
			found = found || lattice_room_list_model_room_in_space(rooms, room_id, space_id);
			if (muted_rooms == NULL || !g_strv_contains(muted_rooms, room_id))
				json_array_add_string_element(except, room_id);
		}
		if (!found)
			continue;
		bridge = json_object_new();
		json_object_set_string_member(bridge, "prefix", prefix);
		json_object_set_string_member(bridge, "server", server);
		json_object_set_array_member(bridge, "except", g_steal_pointer(&except));
		json_array_add_object_element(bridges, bridge);
		g_hash_table_add(seen, g_steal_pointer(&prefix));
	}
	if (json_array_get_length(bridges) == 0)
		return NULL;
	node = json_node_init_array(json_node_alloc(), bridges);
	return json_to_string(node, FALSE);
}

/**
 * lattice_account_add_apple_pusher_async: (finish-func pusher_finish)
 * @self: a #LatticeAccount
 * @url: the push gateway, which holds the app's key for Apple: https, ending
 *   in `/_matrix/push/v1/notify`
 * @token: the token Apple gave this device, in hexadecimal
 * @app_id: the app's name at the gateway
 * @device_display_name: (nullable): this device's name
 * @sound: whether a notification plays a sound
 * @muted_rooms: (nullable) (array zero-terminated=1): the rooms this device
 *   is not told of
 * @muted_bridges: (nullable): the bridges it is not told of, from
 *   lattice_account_dup_muted_bridges()
 * @preview_key: (nullable): this device's key, of lattice_preview_key_new()
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_pusher_finish()
 * @user_data: data for @callback
 *
 * Registers this device for notifications through Apple.  Without
 * @preview_key the pusher asks the homeserver for ids alone
 * (`event_id_only`), so no text and no name goes to the gateway or to Apple;
 * the notification says "New message".
 *
 * A homeserver mutes a room for the whole account or not at all, so
 * @muted_rooms goes along as the pusher's `org.lattice.muted_rooms`, for a
 * gateway that knows it (data/push/lattice_push.py); others ignore it.
 * @muted_bridges is `org.lattice.muted_bridges`, for the rooms this device
 * has not seen yet.  The gateway goes by the sender there, whom it is told
 * only with @preview_key.
 *
 * With @preview_key the homeserver sends the gateway whole events, and the
 * gateway encrypts them to that key before they go to Apple.  One that does
 * not know that would pass them on as they are, so @app_id must then end in
 * `.preview`, which only a gateway that does is set up for;
 * %LATTICE_ERROR_INVALID otherwise.
 *
 * %LATTICE_ERROR_NOT_SUPPORTED when there is no gateway at @url, and with a
 * daemon (no app has one).
 */
void
lattice_account_add_apple_pusher_async(
	LatticeAccount      *self,
	const gchar         *url,
	const gchar         *token,
	const gchar         *app_id,
	const gchar         *device_display_name,
	gboolean             sound,
	const gchar * const *muted_rooms,
	const gchar         *muted_bridges,
	const gchar         *preview_key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	g_autoptr(MatrixPusher) pusher = NULL;
	g_autoptr(GError) error = NULL;
	JsonArray *muted;
	guint i;
	JsonObject *body;
	JsonObject *data;
	ApplePusher *apple;
	const gchar *device = (device_display_name != NULL && *device_display_name != '\0') ? device_display_name : "lattice";

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	task = pusher_task(self, lattice_account_add_apple_pusher_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (preview_key != NULL && (app_id == NULL || !g_str_has_suffix(app_id, PREVIEW_APP_ID)))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "invalid pusher: the app id of one with previews ends in " PREVIEW_APP_ID);
		g_object_unref(task);
		return;
	}
	pusher = matrix_pusher_new_http(token != NULL ? token : "", app_id != NULL ? app_id : "", "lattice", device, NULL,
	                                url != NULL ? url : "", preview_key != NULL ? NULL : "event_id_only", &error);
	if (pusher == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid pusher: %s", error->message);
		g_object_unref(task);
		return;
	}
	/* matrix-glib has no default_payload, which is the gateway's own */
	body = matrix_pusher_to_json(pusher);
	data = json_object_get_object_member(body, "data");
	json_object_set_object_member(data, "default_payload", apple_payload(sound));
	if (preview_key != NULL)
		json_object_set_string_member(data, "org.lattice.preview_key", preview_key);
	if (muted_rooms != NULL && muted_rooms[0] != NULL)
	{
		muted = json_array_new();
		for (i = 0; muted_rooms[i] != NULL; i++)
			json_array_add_string_element(muted, muted_rooms[i]);
		json_object_set_array_member(data, "org.lattice.muted_rooms", muted);
	}
	/* of no use without the senders, so not told then */
	if (muted_bridges != NULL && preview_key != NULL)
	{
		JsonNode *bridges = json_from_string(muted_bridges, NULL);

		if (bridges != NULL && JSON_NODE_HOLDS_ARRAY(bridges))
			json_object_set_member(data, "org.lattice.muted_bridges", g_steal_pointer(&bridges));
		g_clear_pointer(&bridges, json_node_unref);
	}
	/* another account on this device keeps its own */
	json_object_set_boolean_member(body, "append", TRUE);
	apple = g_new0(ApplePusher, 1);
	apple->url = g_strdup(url);
	apple->body = json_node_init_object(json_node_alloc(), body);
	json_object_unref(body);
	g_task_set_task_data(task, apple, apple_pusher_free);
	matrix_http_request_url_async(matrix_client_get_http(lattice_account_get_client_internal(self)), "GET", url, NULL,
	                              NULL, MATRIX_HTTP_FLAG_NO_AUTH | MATRIX_HTTP_FLAG_NO_RETRY, cancellable,
	                              on_gateway_answered, task);
}

/* ── UnifiedPush ─────────────────────────────────────────────────────── */

/* what a push gateway says of itself when it is asked with a GET */
#define GATEWAY_PATH "/_matrix/push/v1/notify"
/* and the id of the device: a pusher of each, not one for all of them */
#define UNIFIED_APP_ID "org.lattice.android"

typedef struct
{
	gchar        *app_id;
	gchar        *endpoint;   /* NULL: no pusher any more */
	MatrixPusher *pusher;     /* the one that is wanted, NULL with endpoint */
	GPtrArray    *old;        /* push keys of ours to take away */
	gboolean      there;      /* the homeserver has the wanted one already */
} UnifiedPush;

static void
unified_push_free(
	gpointer data
){
	UnifiedPush *unified = data;

	g_free(unified->app_id);
	g_free(unified->endpoint);
	g_clear_object(&unified->pusher);
	g_ptr_array_unref(unified->old);
	g_free(unified);
}

static void
on_unified_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	GError *error = NULL;

	if (!matrix_client_set_pusher_finish(MATRIX_CLIENT(source), result, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

static void unified_next(GTask *task, MatrixClient *client);

static void
on_unified_removed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	GError *error = NULL;

	if (!matrix_client_remove_pusher_finish(MATRIX_CLIENT(source), result, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	unified_next(task, MATRIX_CLIENT(source));
}

/* Takes away an old one, and after the last of them adds the wanted one. */
static void
unified_next(
	GTask        *task,
	MatrixClient *client
){
	UnifiedPush *unified = g_task_get_task_data(task);

	if (unified->old->len > 0)
	{
		g_autofree gchar *pushkey = g_ptr_array_steal_index(unified->old, unified->old->len - 1);

		matrix_client_remove_pusher_async(client, unified->app_id, pushkey, g_task_get_cancellable(task),
		                                  on_unified_removed, g_object_ref(task));
		return;
	}
	if (unified->pusher == NULL || unified->there)
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	/* appended: another account on this device has the same endpoint */
	matrix_client_set_pusher_async(client, unified->pusher, TRUE, g_task_get_cancellable(task), on_unified_set,
	                               g_object_ref(task));
}

static void
on_unified_pushers(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	g_autoptr(GListModel) list = NULL;
	UnifiedPush *unified = g_task_get_task_data(task);
	GError *error = NULL;
	guint i;

	list = matrix_client_get_pushers_finish(MATRIX_CLIENT(source), result, &error);
	if (list == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(MatrixPusher) item = g_list_model_get_item(list, i);
		const gchar *pushkey = matrix_pusher_get_pushkey(item);

		if (g_strcmp0(matrix_pusher_get_app_id(item), unified->app_id) != 0 || pushkey == NULL)
			continue;
		if (g_strcmp0(pushkey, unified->endpoint) != 0)
			g_ptr_array_add(unified->old, g_strdup(pushkey));
		else if (g_strcmp0(matrix_pusher_get_url(item), matrix_pusher_get_url(unified->pusher)) == 0 &&
		         g_strcmp0(matrix_pusher_get_format(item), matrix_pusher_get_format(unified->pusher)) == 0)
			unified->there = TRUE;
	}
	unified_next(task, MATRIX_CLIENT(source));
}

static void
list_unified(
	GTask *task
){
	MatrixClient *client = lattice_account_get_client_internal(g_task_get_source_object(task));

	if (client == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the account was signed out");
		return;
	}
	matrix_client_get_pushers_async(client, g_task_get_cancellable(task), on_unified_pushers, g_object_ref(task));
}

/* The server of the distributor: whether it passes on what a homeserver
 * says.  A homeserver takes any address, and then nothing ever comes. */
static void
on_unified_gateway(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *object = NULL;
	guint status = 0;

	reply = matrix_http_request_url_finish(MATRIX_HTTP(source), result, &status, &error);
	if (g_task_return_error_if_cancelled(task))
		return;
	if (status == 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the push server does not answer: %s",
		                        error != NULL ? error->message : "no reply");
		return;
	}
	if (reply != NULL && JSON_NODE_HOLDS_OBJECT(reply))
		object = lattice_ipc_get_object(json_node_get_object(reply), "unifiedpush");
	if (object == NULL || g_strcmp0(lattice_ipc_get_string(object, "gateway"), "matrix") != 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the server of your push app does not take messages from Matrix: set notifications.push_gateway "
		                        "to a gateway that does");
		return;
	}
	list_unified(task);
}

/* The gateway beside @endpoint: the same server. */
static gchar *
gateway_beside(
	const gchar *endpoint
){
	g_autoptr(GUri) uri = g_uri_parse(endpoint, G_URI_FLAGS_NONE, NULL);

	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return NULL;
	return g_uri_join(G_URI_FLAGS_NONE, g_uri_get_scheme(uri), NULL, g_uri_get_host(uri), g_uri_get_port(uri),
	                  GATEWAY_PATH, NULL, NULL);
}

/**
 * lattice_account_set_unified_push_async: (finish-func pusher_finish)
 * @self: a #LatticeAccount
 * @endpoint: (nullable): where the distributor of this device takes
 *   messages, or %NULL to end it
 * @gateway: (nullable): the push gateway; %NULL or empty for the one on the
 *   server of @endpoint
 * @device_display_name: (nullable): this device's name
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_pusher_finish()
 * @user_data: data for @callback
 *
 * Has the homeserver tell this device of new messages through UnifiedPush:
 * one pusher for it, in the place of an older one with another endpoint.
 * The pusher asks for ids alone (`event_id_only`), so no text and no name
 * goes to the push server.
 *
 * Without @gateway the server of @endpoint is asked whether it is one, with
 * no access token.  %LATTICE_ERROR_NOT_SUPPORTED when it is none, and
 * %LATTICE_ERROR_INVALID for an address that cannot be; nothing is
 * registered then.  Not with a daemon: that runs on.
 *
 * Since: 0.74.0
 */
void
lattice_account_set_unified_push_async(
	LatticeAccount      *self,
	const gchar         *endpoint,
	const gchar         *gateway,
	const gchar         *device_display_name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *beside = NULL;
	MatrixClient *client;
	UnifiedPush *unified;
	const gchar *device_id;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	task = pusher_task(self, lattice_account_set_unified_push_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	client = lattice_account_get_client_internal(self);
	device_id = matrix_client_get_device_id(client);
	unified = g_new0(UnifiedPush, 1);
	unified->old = g_ptr_array_new_with_free_func(g_free);
	unified->endpoint = g_strdup(endpoint);
	unified->app_id = g_strdup_printf(UNIFIED_APP_ID ".%.40s", device_id != NULL ? device_id : "");
	g_task_set_task_data(task, unified, unified_push_free);
	if (endpoint == NULL)
	{
		list_unified(task);
		return;
	}
	beside = gateway_beside(endpoint);
	if (beside == NULL)
	{
		g_task_return_new_error_literal(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                                "the push app gave an address that is none");
		return;
	}
	if (gateway != NULL && *gateway == '\0')
		gateway = NULL;
	unified->pusher = matrix_pusher_new_http(endpoint, unified->app_id, "lattice",
	                                         (device_display_name != NULL && *device_display_name != '\0')
	                                         ? device_display_name : "lattice", NULL,
	                                         gateway != NULL ? gateway : beside, "event_id_only", &error);
	if (unified->pusher == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid pusher: %s", error->message);
		return;
	}
	if (gateway != NULL)
	{
		list_unified(task);
		return;
	}
	matrix_http_request_url_async(matrix_client_get_http(client), "GET", beside, NULL, NULL,
	                              MATRIX_HTTP_FLAG_NO_AUTH | MATRIX_HTTP_FLAG_NO_RETRY, cancellable,
	                              on_unified_gateway, g_object_ref(task));
}

/**
 * lattice_account_remove_pusher_async: (finish-func pusher_finish)
 * @self: a #LatticeAccount
 * @app_id: the pusher's app id
 * @pushkey: its push key
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_pusher_finish()
 * @user_data: data for @callback
 *
 * Removes a pusher (`POST /pushers/set` with `kind: null`).
 */
void
lattice_account_remove_pusher_async(
	LatticeAccount      *self,
	const gchar         *app_id,
	const gchar         *pushkey,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_remove_pusher_async, NULL, NULL, cancellable, callback, user_data,
	                                "pushers.remove",
	                                "app_id", 's', app_id,
	                                "pushkey", 's', pushkey, NULL))
		return;
	task = pusher_task(self, lattice_account_remove_pusher_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (app_id == NULL || *app_id == '\0' || pushkey == NULL || *pushkey == '\0')
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "which pusher?");
		g_object_unref(task);
		return;
	}
	matrix_client_remove_pusher_async(lattice_account_get_client_internal(self), app_id, pushkey, cancellable,
	                                  on_pusher_set, task);
}

/**
 * lattice_account_pusher_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Completes lattice_account_add_pusher_async(),
 * lattice_account_set_unified_push_async() and
 * lattice_account_remove_pusher_async().
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_account_pusher_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}
