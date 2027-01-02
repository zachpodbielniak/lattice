/* lattice-account-emotes.c - an account's emote and sticker packs, and its upload limit
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Image packs (MSC2545) live in three places on the server: the user's
 * own pack (`im.ponies.user_emotes` account data), packs published in a
 * room (`im.ponies.room_emotes` state, one per state key) and the room
 * packs the user enabled everywhere (`im.ponies.emote_rooms`).
 * matrix-glib parses and validates them (MatrixEmotePack); this file
 * turns each into lattice's own LatticeStickerPack, recording where it
 * came from, so frontends never see a matrix-glib type:
 *
 *   lattice_account_get_emote_packs(room)  a live GListModel per room:
 *                                          the user's pack, then (with
 *                                          stickers.show_room_packs) the
 *                                          room's packs and the enabled
 *                                          ones, refreshed in place when
 *                                          account data or a room's pack
 *                                          state changes
 *   lattice_account_publish_sticker_pack_async()  a local pack to the
 *                                          account or a room (power
 *                                          checked first; local images
 *                                          uploaded once, deduplicated
 *                                          with the sticker uploads)
 *   lattice_account_set_emote_room_enabled_async()  im.ponies.emote_rooms
 *
 * Remote images stay mxc:// URLs: LatticeStickerPack refuses anything
 * else, and images are fetched only through matrix-glib's authenticated
 * media path at display size.
 *
 * The upload limit.  Once per sign-in the account asks the server's
 * media configuration (`m.upload.size`); controllers attached to the
 * account then refuse larger attachments and stickers before anything
 * is queued (LATTICE_ERROR_TOO_LARGE), and matrix-glib enforces it again
 * on every upload.
 *
 * State lives on the account as object data ("lattice-account-emotes"),
 * created on first use and kept for the account's lifetime, so the live
 * models frontends hold survive signing out (they are emptied) and in.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-matrix-bridge-private.h"
#include "media/lattice-media-private.h"
#include "sticker/lattice-sticker-private.h"

#include <string.h>

#define EMOTES_KEY        "lattice-account-emotes"
#define TYPE_USER_EMOTES  LATTICE_STICKER_EVENT_USER_EMOTES
#define TYPE_ROOM_EMOTES  LATTICE_STICKER_EVENT_ROOM_EMOTES
#define TYPE_EMOTE_ROOMS  LATTICE_STICKER_EVENT_EMOTE_ROOMS

typedef struct
{
	MatrixRoom *room;  /* ref */
	gulong      state_id;
} RoomWatch;

typedef struct
{
	LatticeAccount *account;          /* owner, not a reference */
	MatrixClient   *client;           /* ref while signed in */
	gulong          account_data_id;
	GHashTable     *models;           /* room id ("" none) -> GListStore of LatticeStickerPack */
	GHashTable     *watches;          /* room id -> RoomWatch */
	GPtrArray      *controllers;      /* weak: told the upload limit */
	gboolean        config_requested;
} EmoteState;

static void on_controller_gone(gpointer data, GObject *where);

static void
room_watch_free(
	gpointer data
){
	RoomWatch *w;

	w = data;
	g_clear_signal_handler(&w->state_id, w->room);
	g_clear_object(&w->room);
	g_free(w);
}

static void
emote_state_free(
	gpointer data
){
	EmoteState *st;
	guint i;

	st = data;
	if (st->client != NULL)
		g_clear_signal_handler(&st->account_data_id, st->client);
	g_clear_object(&st->client);
	g_hash_table_unref(st->watches);
	g_hash_table_unref(st->models);
	for (i = 0; i < st->controllers->len; i++)
		g_object_weak_unref(g_ptr_array_index(st->controllers, i), on_controller_gone, st);
	g_ptr_array_unref(st->controllers);
	g_free(st);
}

static EmoteState *
emote_state(
	LatticeAccount *account
){
	EmoteState *st;

	st = g_object_get_data(G_OBJECT(account), EMOTES_KEY);
	if (st == NULL)
	{
		st = g_new0(EmoteState, 1);
		st->account = account;
		st->models = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
		st->watches = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, room_watch_free);
		st->controllers = g_ptr_array_new();
		g_object_set_data_full(G_OBJECT(account), EMOTES_KEY, st, emote_state_free);
	}
	return st;
}

static gboolean
show_room_packs(
	LatticeAccount *account
){
	LatticeAccountManager *manager;
	LatticeConfig *config;

	manager = lattice_account_get_manager_internal(account);
	config = (manager != NULL) ? lattice_account_manager_get_config(manager) : NULL;
	return (config != NULL) ? lattice_config_get_boolean(config, "stickers.show_room_packs") : TRUE;
}

static MatrixRoom *
find_room(
	MatrixClient *client,
	const gchar  *room_id
){
	if (client == NULL || room_id == NULL || *room_id == '\0')
		return NULL;
	return matrix_room_list_lookup(MATRIX_ROOM_LIST(matrix_client_get_rooms(client)), room_id);
}

/* ── MatrixEmotePack -> LatticeStickerPack ───────────────────────────── */

/*
 * convert_pack:
 *
 * The pack as lattice's own type: its content (already validated by
 * matrix-glib) parsed again by LatticeStickerPack, which keeps mxc://
 * images only, and its source recorded.  Room packs get a stable id
 * from a hash of room id and state key.
 */
static LatticeStickerPack *
convert_pack(
	MatrixEmotePack *mpack
){
	g_autoptr(JsonObject) content = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *id = NULL;
	g_autoptr(GError) error = NULL;
	LatticeStickerPack *pack;
	const gchar *room_id;
	const gchar *state_key;

	room_id = matrix_emote_pack_get_room_id(mpack);
	state_key = matrix_emote_pack_get_state_key(mpack);
	if (room_id != NULL)
	{
		g_autofree gchar *key = g_strconcat(room_id, "\n", state_key != NULL ? state_key : "", NULL);
		g_autofree gchar *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);

		id = g_strdup_printf("room-%.16s", hash);
	}
	else
		id = g_strdup("user");

	content = matrix_emote_pack_to_json(mpack);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, content);
	json = json_to_string(node, FALSE);
	pack = lattice_sticker_pack_new_from_msc2545_json(id, json, &error);
	if (pack == NULL)
	{
		g_debug("emote pack skipped: %s", error->message);
		return NULL;
	}
	if (room_id != NULL)
		lattice_sticker_pack_set_source_internal(pack, LATTICE_STICKER_PACK_SOURCE_ROOM, room_id,
		                                         state_key != NULL ? state_key : "");
	else
		lattice_sticker_pack_set_source_internal(pack, LATTICE_STICKER_PACK_SOURCE_USER, NULL, NULL);
	return pack;
}

/*
 * add_builtin:
 *
 * lattice's own emoji, last: a name the user's or the room's have too
 * stays theirs.
 */
static void
add_builtin(
	GPtrArray *packs
){
	LatticeStickerPack *pack = lattice_sticker_pack_get_builtin();

	if (pack != NULL)
		g_ptr_array_add(packs, g_object_ref(pack));
}

/*
 * refresh_model:
 *
 * Rebuilds one room's list in place: the user's pack, then (when
 * stickers.show_room_packs is on) the room's packs and the packs enabled
 * everywhere, in matrix-glib's order and de-duplicated by it, then
 * lattice's own.
 */
static void
refresh_model(
	EmoteState  *st,
	const gchar *room_id,
	GListStore  *store
){
	g_autoptr(GPtrArray) packs = NULL;
	guint n;
	guint i;

	packs = g_ptr_array_new_with_free_func(g_object_unref);
	if (st->client != NULL)
	{
		if (show_room_packs(st->account))
		{
			g_autoptr(GListModel) mpacks = NULL;

			mpacks = matrix_client_get_emote_packs(st->client, find_room(st->client, room_id),
			                                       MATRIX_EMOTE_USAGE_EMOTICON | MATRIX_EMOTE_USAGE_STICKER);
			n = g_list_model_get_n_items(mpacks);
			for (i = 0; i < n; i++)
			{
				g_autoptr(MatrixEmotePack) mpack = g_list_model_get_item(mpacks, i);
				LatticeStickerPack *pack = convert_pack(mpack);

				if (pack != NULL)
					g_ptr_array_add(packs, pack);
			}
		}
		else
		{
			g_autoptr(MatrixEmotePack) mpack = matrix_client_get_user_emote_pack(st->client);
			LatticeStickerPack *pack = (mpack != NULL) ? convert_pack(mpack) : NULL;

			if (pack != NULL)
				g_ptr_array_add(packs, pack);
		}
		add_builtin(packs);
	}
	g_list_store_splice(store, 0, g_list_model_get_n_items(G_LIST_MODEL(store)), packs->pdata, packs->len);
}

static void
refresh_all(
	EmoteState *st
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_hash_table_iter_init(&iter, st->models);
	while (g_hash_table_iter_next(&iter, &key, &value))
		refresh_model(st, key, value);
}

static void
on_account_data_changed(
	MatrixClient *client,
	const gchar  *event_type,
	gpointer      user_data
){
	(void)client;
	if (g_strcmp0(event_type, TYPE_USER_EMOTES) == 0 || g_strcmp0(event_type, TYPE_EMOTE_ROOMS) == 0)
		refresh_all(user_data);
}

static void
on_room_state_changed(
	MatrixRoom  *room,
	const gchar *event_type,
	const gchar *state_key,
	gpointer     user_data
){
	(void)room;
	(void)state_key;
	if (g_strcmp0(event_type, TYPE_ROOM_EMOTES) == 0)
		refresh_all(user_data);
}

/* Follows @room_id's pack state while signed in. */
static void
watch_room(
	EmoteState  *st,
	const gchar *room_id
){
	MatrixRoom *room;
	RoomWatch *w;

	if (g_hash_table_contains(st->watches, room_id))
		return;
	room = find_room(st->client, room_id);
	if (room == NULL)
		return;
	w = g_new0(RoomWatch, 1);
	w->room = g_object_ref(room);
	w->state_id = g_signal_connect(room, "state-changed", G_CALLBACK(on_room_state_changed), st);
	g_hash_table_insert(st->watches, g_strdup(room_id), w);
}

/* ── the upload limit ────────────────────────────────────────────────── */

static void
on_controller_gone(
	gpointer  data,
	GObject  *where
){
	EmoteState *st;

	st = data;
	g_ptr_array_remove(st->controllers, where);
}

static void
push_upload_limit(
	EmoteState *st
){
	guint64 limit;
	guint i;

	limit = lattice_account_get_upload_limit(st->account);
	for (i = 0; i < st->controllers->len; i++)
		lattice_chat_controller_set_upload_limit(g_ptr_array_index(st->controllers, i), limit);
}

static void
on_media_config(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccount *account;
	EmoteState *st;
	g_autoptr(GError) error = NULL;

	account = LATTICE_ACCOUNT(user_data);
	if (!matrix_media_manager_get_config_finish(MATRIX_MEDIA_MANAGER(source), result, &error))
		g_debug("media config: %s", error->message);
	st = g_object_get_data(G_OBJECT(account), EMOTES_KEY);
	if (st != NULL)
		push_upload_limit(st);
	g_object_unref(account);
}

/* ── a client of the daemon ──────────────────────────────────────────── */

#define ENABLED_KEY "lattice-emote-enabled"
#define PUBLISH_KEY "lattice-emote-publish"
#define HIDDEN_KEY  "lattice-emote-hidden"

/* Packs as the daemon described them. */
static GPtrArray *
read_pack_list(
	JsonArray *list
){
	GPtrArray *packs = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		LatticeStickerPack *pack;

		if (o == NULL || lattice_ipc_get_string(o, "id") == NULL || lattice_ipc_get_string(o, "content") == NULL)
			continue;
		pack = lattice_sticker_pack_new_from_msc2545_json(lattice_ipc_get_string(o, "id"),
		                                                  lattice_ipc_get_string(o, "content"), NULL);
		if (pack == NULL)
			continue;
		lattice_sticker_pack_set_source_internal(pack,
			lattice_ipc_get_string(o, "room") != NULL ? LATTICE_STICKER_PACK_SOURCE_ROOM : LATTICE_STICKER_PACK_SOURCE_USER,
			lattice_ipc_get_string(o, "room"), lattice_ipc_get_string(o, "state_key"));
		g_ptr_array_add(packs, pack);
	}
	return packs;
}

/*
 * lattice_account_list_room_packs_internal:
 *
 * The packs @room_id itself has, whatever stickers.show_room_packs says:
 * who may change them has to see them.
 */
GPtrArray *
lattice_account_list_room_packs_internal(
	LatticeAccount *account,
	const gchar    *room_id
){
	GPtrArray *packs = g_ptr_array_new_with_free_func(g_object_unref);
	EmoteState *st = emote_state(account);
	GListStore *store = g_hash_table_lookup(st->models, room_id);
	GPtrArray *hidden = store != NULL ? g_object_get_data(G_OBJECT(store), HIDDEN_KEY) : NULL;
	MatrixRoom *room = find_room(st->client, room_id);
	guint i;

	/* a client of the daemon: what it sent beside the list */
	for (i = 0; hidden != NULL && i < hidden->len; i++)
		g_ptr_array_add(packs, g_object_ref(hidden->pdata[i]));
	if (room != NULL)
	{
		g_autoptr(GListModel) mpacks = matrix_room_get_emote_packs(room);

		for (i = 0; i < g_list_model_get_n_items(mpacks); i++)
		{
			g_autoptr(MatrixEmotePack) mpack = g_list_model_get_item(mpacks, i);
			LatticeStickerPack *pack = convert_pack(mpack);

			if (pack != NULL)
				g_ptr_array_add(packs, pack);
		}
	}
	return packs;
}

/* What the daemon has for one room ("": the account's own). */
static void
take_packs(
	LatticeAccount *account,
	JsonObject     *params
){
	EmoteState *st = emote_state(account);
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	JsonArray *list = lattice_ipc_get_array(params, "packs");
	GListStore *store = room_id != NULL ? g_hash_table_lookup(st->models, room_id) : NULL;
	g_autoptr(GPtrArray) packs = NULL;

	if (store == NULL || list == NULL)
		return;
	packs = read_pack_list(list);
	add_builtin(packs);
	/* before the list: who hears of it asks at once */
	g_object_set_data(G_OBJECT(store), PUBLISH_KEY, GINT_TO_POINTER(lattice_ipc_get_bool(params, "can_publish")));
	g_object_set_data_full(G_OBJECT(store), ENABLED_KEY, lattice_ipc_get_strv(params, "enabled"),
	                       (GDestroyNotify)g_strfreev);
	g_object_set_data_full(G_OBJECT(store), HIDDEN_KEY, read_pack_list(lattice_ipc_get_array(params, "hidden")),
	                       (GDestroyNotify)g_ptr_array_unref);
	g_list_store_splice(store, 0, g_list_model_get_n_items(G_LIST_MODEL(store)), packs->pdata, packs->len);
}

static gpointer
read_packs(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	(void)error;
	take_packs(LATTICE_ACCOUNT(g_task_get_source_object(task)), reply);
	return NULL;
}

static void
on_packs_asked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)user_data;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
		g_debug("emoji packs from the daemon: %s", error->message);
}

/* Once asked, the daemon goes on telling (emotes.changed). */
static void
ask_packs(
	LatticeAccount *account,
	const gchar    *room_id
){
	lattice_remote_ask_internal(account, account, ask_packs, read_packs, NULL, NULL,
	                            on_packs_asked, NULL, "emotes.open", "room", 's', room_id, NULL);
}

void
lattice_account_emotes_remote_changed_internal(
	LatticeAccount *account,
	JsonObject     *params
){
	take_packs(account, params);
}

void
lattice_account_emotes_reopen_remote_internal(
	LatticeAccount *account
){
	EmoteState *st = g_object_get_data(G_OBJECT(account), EMOTES_KEY);
	GHashTableIter iter;
	gpointer key;

	if (st == NULL)
		return;
	g_hash_table_iter_init(&iter, st->models);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		ask_packs(account, key);
}

/* One pack for a client, or NULL. */
static JsonObject *
describe_pack(
	LatticeStickerPack *pack
){
	g_autofree gchar *content = lattice_sticker_pack_to_msc2545_json(pack, NULL);
	JsonObject *o;

	if (content == NULL)
		return NULL;
	o = json_object_new();
	lattice_ipc_set_string(o, "id", lattice_sticker_pack_get_id(pack));
	lattice_ipc_set_string(o, "content", content);
	if (lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_ROOM)
	{
		lattice_ipc_set_string(o, "room", lattice_sticker_pack_get_room_id(pack));
		lattice_ipc_set_string(o, "state_key", lattice_sticker_pack_get_state_key(pack));
	}
	return o;
}

/* What lattice_account_get_emote_packs() has for @room_id, for a client;
 * "hidden": the room's own packs where the settings keep them out of it. */
JsonObject *
lattice_account_emotes_describe_internal(
	LatticeAccount *account,
	const gchar    *room_id
){
	JsonObject *object = json_object_new();
	JsonArray *list = json_array_new();
	g_autoptr(GPtrArray) enabled = g_ptr_array_new_with_free_func(g_free);
	GListModel *packs = lattice_account_get_emote_packs(account, *room_id != '\0' ? room_id : NULL);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
		JsonObject *o;

		/* the client has its own */
		if (lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_BUILTIN)
			continue;
		o = describe_pack(pack);
		if (o == NULL)
			continue;
		if (lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_ROOM &&
		    lattice_account_get_emote_room_enabled(account, lattice_sticker_pack_get_room_id(pack),
		                                           lattice_sticker_pack_get_state_key(pack)))
			g_ptr_array_add(enabled, g_strdup_printf("%s\n%s", lattice_sticker_pack_get_room_id(pack),
			                                         lattice_sticker_pack_get_state_key(pack)));
		json_array_add_object_element(list, o);
	}
	if (*room_id != '\0' && !show_room_packs(account))
	{
		g_autoptr(GPtrArray) own = lattice_account_list_room_packs_internal(account, room_id);
		JsonArray *hidden = json_array_new();

		for (i = 0; i < own->len; i++)
		{
			JsonObject *o = describe_pack(own->pdata[i]);

			if (o != NULL)
				json_array_add_object_element(hidden, o);
		}
		json_object_set_array_member(object, "hidden", hidden);
	}
	g_ptr_array_add(enabled, NULL);
	lattice_ipc_set_string(object, "room", room_id);
	json_object_set_array_member(object, "packs", list);
	lattice_ipc_set_strv(object, "enabled", (const gchar * const *)enabled->pdata);
	json_object_set_boolean_member(object, "can_publish", *room_id != '\0' &&
	                               lattice_account_can_publish_room_pack(account, room_id));
	return object;
}

/* The pack to publish, for the daemon: images are files it reads itself
 * (it runs on this machine as this user), or already on the server. */
static gchar *
pack_to_publish(
	LatticeStickerPack *pack
){
	g_autoptr(JsonObject) object = json_object_new();
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	JsonArray *list = json_array_new();
	GListModel *stickers = lattice_sticker_pack_get_stickers(pack);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(stickers); i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, i);
		JsonObject *o = json_object_new();

		lattice_ipc_set_string(o, "shortcode", lattice_sticker_get_shortcode(sticker));
		lattice_ipc_set_string(o, "body", lattice_sticker_get_body(sticker));
		lattice_ipc_set_string(o, "url", lattice_sticker_get_url(sticker));
		if (lattice_sticker_get_path(sticker) != NULL)
		{
			g_autofree gchar *full = g_canonicalize_filename(lattice_sticker_get_path(sticker), NULL);

			lattice_ipc_set_string(o, "path", full);
		}
		lattice_ipc_set_string(o, "mimetype", lattice_sticker_get_mimetype(sticker));
		json_object_set_int_member(o, "width", lattice_sticker_get_width(sticker));
		json_object_set_int_member(o, "height", lattice_sticker_get_height(sticker));
		json_object_set_int_member(o, "size", lattice_sticker_get_size(sticker));
		json_object_set_int_member(o, "usage", (gint64)lattice_sticker_get_usage(sticker));
		json_array_add_object_element(list, o);
	}
	lattice_ipc_set_string(object, "id", lattice_sticker_pack_get_id(pack));
	lattice_ipc_set_string(object, "name", lattice_sticker_pack_get_display_name(pack));
	lattice_ipc_set_string(object, "avatar", lattice_sticker_pack_get_avatar(pack));
	json_object_set_int_member(object, "usage", (gint64)lattice_sticker_pack_get_usage(pack));
	json_object_set_array_member(object, "stickers", list);
	json_node_set_object(node, object);
	return json_to_string(node, FALSE);
}

LatticeStickerPack *
lattice_account_emotes_read_pack_internal(
	const gchar  *text,
	GError      **error
){
	g_autoptr(JsonNode) node = text != NULL ? json_from_string(text, error) : NULL;
	JsonObject *object = node != NULL && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
	g_autoptr(LatticeStickerPack) pack = NULL;
	JsonArray *list;
	guint i;

	if (object == NULL)
	{
		g_clear_error(error);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no pack to publish");
		return NULL;
	}
	pack = lattice_sticker_pack_new(lattice_ipc_get_string(object, "id") != NULL ? lattice_ipc_get_string(object, "id")
	                                                                             : "pack",
	                                lattice_ipc_get_string(object, "name"), error);
	if (pack == NULL)
		return NULL;
	lattice_sticker_pack_set_avatar(pack, lattice_ipc_get_string(object, "avatar"));
	lattice_sticker_pack_set_usage(pack, (LatticeStickerUsage)(lattice_ipc_get_int(object, "usage", 0) & 3));
	list = lattice_ipc_get_array(object, "stickers");
	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *item = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(item) ? json_node_get_object(item) : NULL;
		const gchar *path = o != NULL ? lattice_ipc_get_string(o, "path") : NULL;
		const gchar *url = o != NULL ? lattice_ipc_get_string(o, "url") : NULL;
		const gchar *shortcode = o != NULL ? lattice_ipc_get_string(o, "shortcode") : NULL;
		g_autoptr(LatticeSticker) sticker = lattice_sticker_new(shortcode != NULL ? shortcode : "", error);

		if (sticker == NULL || (url != NULL && !lattice_sticker_set_url(sticker, url, error)))
			return NULL;
		if (path != NULL && g_path_is_absolute(path))
			lattice_sticker_set_path(sticker, path);
		lattice_sticker_set_body(sticker, lattice_ipc_get_string(o, "body"));
		lattice_sticker_set_info(sticker, lattice_ipc_get_string(o, "mimetype"),
		                         (gint)CLAMP(lattice_ipc_get_int(o, "width", 0), 0, 65535),
		                         (gint)CLAMP(lattice_ipc_get_int(o, "height", 0), 0, 65535),
		                         MAX(lattice_ipc_get_int(o, "size", 0), 0));
		lattice_sticker_set_usage(sticker, (LatticeStickerUsage)(lattice_ipc_get_int(o, "usage", 0) & 3));
		if (!lattice_sticker_pack_add_sticker(pack, sticker, error))
			return NULL;
	}
	return g_steal_pointer(&pack);
}

/* ── internal hooks (lattice-account.c) ──────────────────────────────── */

/*
 * lattice_account_emotes_adopt_internal:
 *
 * The account's client is signed in: follow its account data, fill the
 * models frontends already hold and ask the media configuration (the
 * upload limit) once.
 */
void
lattice_account_emotes_adopt_internal(
	LatticeAccount *account
){
	EmoteState *st;
	MatrixClient *client;
	GHashTableIter iter;
	gpointer key;

	client = lattice_account_get_client_internal(account);
	if (client == NULL)
		return;
	st = emote_state(account);
	if (st->client != client)
	{
		if (st->client != NULL)
			g_clear_signal_handler(&st->account_data_id, st->client);
		g_set_object(&st->client, client);
		st->account_data_id = g_signal_connect(client, "account-data-changed", G_CALLBACK(on_account_data_changed),
		                                       st);
		st->config_requested = FALSE;
	}
	g_hash_table_iter_init(&iter, st->models);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		watch_room(st, key);
	refresh_all(st);
	if (!st->config_requested)
	{
		st->config_requested = TRUE;
		matrix_media_manager_get_config_async(matrix_client_get_media_manager(client), NULL, on_media_config,
		                                      g_object_ref(account));
	}
}

/*
 * lattice_account_emotes_release_internal:
 *
 * Signed out: the models stay (frontends hold them) but empty.
 */
void
lattice_account_emotes_release_internal(
	LatticeAccount *account
){
	EmoteState *st;

	st = g_object_get_data(G_OBJECT(account), EMOTES_KEY);
	if (st == NULL)
		return;
	g_hash_table_remove_all(st->watches);
	if (st->client != NULL)
		g_clear_signal_handler(&st->account_data_id, st->client);
	g_clear_object(&st->client);
	st->config_requested = FALSE;
	refresh_all(st);
}

/*
 * lattice_account_emotes_attach_internal:
 *
 * A controller for one of the account's rooms: it completes and sends
 * that room's custom emoji and knows the upload limit.
 */
void
lattice_account_emotes_attach_internal(
	LatticeAccount        *account,
	LatticeChatController *controller
){
	EmoteState *st;

	st = emote_state(account);
	if (!g_ptr_array_find(st->controllers, controller, NULL))
	{
		g_ptr_array_add(st->controllers, controller);
		g_object_weak_ref(G_OBJECT(controller), on_controller_gone, st);
	}
	lattice_chat_controller_set_custom_emoji(controller,
	                                         lattice_account_get_emote_packs(account,
	                                                 lattice_chat_controller_get_room_id(controller)));
	lattice_chat_controller_set_upload_limit(controller, lattice_account_get_upload_limit(account));
}

/* ── public API ──────────────────────────────────────────────────────── */

/**
 * lattice_account_get_upload_limit:
 * @self: a #LatticeAccount
 *
 * The homeserver's upload limit (`m.upload.size` from its media
 * configuration, asked once after signing in).  Larger attachments,
 * stickers and avatars are refused with %LATTICE_ERROR_TOO_LARGE before
 * anything is uploaded.
 *
 * Returns: the limit in bytes, 0 while unknown (or signed out)
 */
guint64
lattice_account_get_upload_limit(
	LatticeAccount *self
){
	MatrixClient *client;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), 0);
	if (lattice_account_get_remote_internal(self) != NULL)
		return lattice_account_get_remote_upload_limit_internal(self);
	client = lattice_account_get_client_internal(self);
	if (client == NULL)
		return 0;
	return matrix_media_manager_get_server_upload_limit(matrix_client_get_media_manager(client));
}

/**
 * lattice_account_get_emote_packs:
 * @self: a #LatticeAccount
 * @room_id: (nullable): the room being written in, or %NULL
 *
 * The image packs usable in @room_id, as lattice's own
 * #LatticeStickerPack objects (lattice_sticker_pack_get_source() says
 * where each came from): the user's personal pack, then, when
 * `stickers.show_room_packs` is on, the room's packs and the room packs
 * the user enabled everywhere.  The list is made on first use, kept,
 * and updated in place when the packs change on the server; it is empty
 * while signed out.  Images are `mxc://` URLs only.
 *
 * Returns: (transfer none): a #GListModel of #LatticeStickerPack
 */
GListModel *
lattice_account_get_emote_packs(
	LatticeAccount *self,
	const gchar    *room_id
){
	EmoteState *st;
	GListStore *store;
	const gchar *key;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	st = emote_state(self);
	key = (room_id != NULL) ? room_id : "";
	store = g_hash_table_lookup(st->models, key);
	if (store == NULL)
	{
		store = g_list_store_new(LATTICE_TYPE_STICKER_PACK);
		g_hash_table_insert(st->models, g_strdup(key), store);
		if (lattice_account_get_remote_internal(self) != NULL)
		{
			ask_packs(self, key);
			return G_LIST_MODEL(store);
		}
		if (st->client != NULL)
			watch_room(st, key);
		refresh_model(st, key, store);
	}
	return G_LIST_MODEL(store);
}

/**
 * lattice_account_get_emote_room_enabled:
 * @self: a #LatticeAccount
 * @room_id: a room id
 * @state_key: the pack's state key ("" for the default pack)
 *
 * Whether the room pack is enabled everywhere (`im.ponies.emote_rooms`).
 *
 * Returns: %TRUE if the pack is offered in every room
 */
gboolean
lattice_account_get_emote_room_enabled(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *state_key
){
	MatrixClient *client;
	JsonObject *content;
	JsonObject *rooms;
	JsonNode *node;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (lattice_account_get_remote_internal(self) != NULL)
	{
		EmoteState *st = emote_state(self);
		g_autofree gchar *wanted = g_strdup_printf("%s\n%s", room_id != NULL ? room_id : "",
		                                           state_key != NULL ? state_key : "");
		GHashTableIter iter;
		gpointer model;

		/* any list that has the pack says so; the room's own has them all */
		if (room_id != NULL)
			(void)lattice_account_get_emote_packs(self, room_id);
		g_hash_table_iter_init(&iter, st->models);
		while (g_hash_table_iter_next(&iter, NULL, &model))
		{
			const gchar * const *enabled = g_object_get_data(model, ENABLED_KEY);

			if (enabled != NULL && g_strv_contains(enabled, wanted))
				return TRUE;
		}
		return FALSE;
	}
	client = lattice_account_get_client_internal(self);
	if (client == NULL || room_id == NULL)
		return FALSE;
	content = matrix_client_get_account_data(client, TYPE_EMOTE_ROOMS);
	if (content == NULL || !json_object_has_member(content, "rooms"))
		return FALSE;
	node = json_object_get_member(content, "rooms");
	if (!JSON_NODE_HOLDS_OBJECT(node))
		return FALSE;
	rooms = json_node_get_object(node);
	node = json_object_has_member(rooms, room_id) ? json_object_get_member(rooms, room_id) : NULL;
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return FALSE;
	return json_object_has_member(json_node_get_object(node), state_key != NULL ? state_key : "");
}

/**
 * lattice_account_can_publish_room_pack:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * Whether the user may publish an image pack in @room_id: a joined room
 * where their power level allows `im.ponies.room_emotes` state.
 *
 * Returns: %TRUE if publishing would be allowed
 */
gboolean
lattice_account_can_publish_room_pack(
	LatticeAccount *self,
	const gchar    *room_id
){
	MatrixClient *client;
	MatrixRoom *room;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (lattice_account_get_remote_internal(self) != NULL)
		return room_id != NULL &&
		       g_object_get_data(G_OBJECT(lattice_account_get_emote_packs(self, room_id)), PUBLISH_KEY) != NULL;
	client = lattice_account_get_client_internal(self);
	room = find_room(client, room_id);
	if (room == NULL || matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
		return FALSE;
	return matrix_room_can_user(room, lattice_account_get_user_id(self), MATRIX_ROOM_ACTION_SEND_STATE,
	                            TYPE_ROOM_EMOTES);
}

/* ── publishing ──────────────────────────────────────────────────────── */

typedef struct
{
	LatticeAccount     *account;    /* ref */
	MatrixClient       *client;     /* ref */
	LatticeStickerPack *pack;       /* ref: what is published */
	MatrixEmotePack    *out;        /* being built */
	gchar              *room_id;    /* NULL: the user's pack */
	gchar              *state_key;
	guint               next;       /* the next sticker to add */
	gchar              *sha;        /* the image being uploaded */
	gboolean            hashed;     /* sha is computed for sticker @next */
	LatticeMediaUpload *upload;
	gboolean            strip;
} PublishData;

static void
publish_data_free(
	PublishData *p
){
	g_object_unref(p->account);
	g_object_unref(p->client);
	g_object_unref(p->pack);
	g_clear_object(&p->out);
	g_free(p->room_id);
	g_free(p->state_key);
	g_free(p->sha);
	lattice_media_upload_free(p->upload);
	g_free(p);
}

static void publish_next(GTask *task);

/* The current image's hash is known: back into the loop. */
static void
on_image_hashed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);   /* the chain's one reference */
	PublishData *p = g_task_get_task_data(task);

	(void)source;
	g_free(p->sha);
	p->sha = lattice_file_sha256_finish(result, NULL);
	p->hashed = TRUE;
	if (g_task_return_error_if_cancelled(task))
	{
		g_object_unref(task);
		return;
	}
	publish_next(task);
}

/* The image's ImageInfo for the pack content. */
static JsonObject *
image_info(
	const gchar *mimetype,
	gint         width,
	gint         height,
	gint64       size
){
	JsonObject *info;

	info = json_object_new();
	if (mimetype != NULL)
		json_object_set_string_member(info, "mimetype", mimetype);
	if (width > 0 && height > 0)
	{
		json_object_set_int_member(info, "w", width);
		json_object_set_int_member(info, "h", height);
	}
	if (size > 0)
		json_object_set_int_member(info, "size", size);
	return info;
}

/* Adds sticker @index of the pack to the output with the image at @mxc. */
static gboolean
add_to_output(
	PublishData  *p,
	guint         index,
	const gchar  *mxc,
	const gchar  *mimetype,
	gint          width,
	gint          height,
	gint64        size,
	GError      **error
){
	g_autoptr(LatticeSticker) sticker = NULL;
	g_autoptr(JsonObject) info = NULL;

	sticker = g_list_model_get_item(lattice_sticker_pack_get_stickers(p->pack), index);
	info = image_info(mimetype, width, height, size);
	return matrix_emote_pack_add_emote(p->out, lattice_sticker_get_shortcode(sticker), mxc,
	                                   lattice_sticker_get_body(sticker), info,
	                                   (MatrixEmoteUsage)lattice_sticker_get_usage(sticker), error);
}

static void
on_pack_published(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;
	gboolean ok;

	task = G_TASK(user_data);
	error = NULL;
	if (MATRIX_IS_ROOM(source))
		ok = matrix_room_set_emote_pack_finish(MATRIX_ROOM(source), result, &error);
	else
		ok = matrix_client_set_user_emote_pack_finish(MATRIX_CLIENT(source), result, &error);
	if (ok)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
	g_object_unref(task);
}

static void
on_image_uploaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	PublishData *p;
	g_autofree gchar *mxc = NULL;
	GError *error;
	LatticeMatrixBridge *bridge;

	task = G_TASK(user_data);
	p = g_task_get_task_data(task);
	error = NULL;
	mxc = matrix_media_manager_upload_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	if (mxc == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	/* the same image sent as a sticker later reuses this upload */
	bridge = lattice_account_get_bridge_internal(p->account);
	if (bridge != NULL && p->sha != NULL)
		lattice_matrix_bridge_remember_upload(bridge, p->sha, mxc);
	if (!add_to_output(p, p->next, mxc, p->upload->mimetype, (gint)p->upload->width, (gint)p->upload->height,
	                   (gint64)g_bytes_get_size(p->upload->data), &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	g_clear_pointer(&p->upload, lattice_media_upload_free);
	g_clear_pointer(&p->sha, g_free);
	p->next++;
	publish_next(task);
}

static void
on_image_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	PublishData *p;
	GError *error;

	(void)source;
	task = G_TASK(user_data);
	p = g_task_get_task_data(task);
	error = NULL;
	p->upload = lattice_media_prepare_finish(result, &error);
	if (p->upload == NULL ||
	    !lattice_media_check_upload_size(g_bytes_get_size(p->upload->data),
	                                     lattice_account_get_upload_limit(p->account), &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	matrix_media_manager_upload_async(matrix_client_get_media_manager(p->client), p->upload->data,
	                                  p->upload->mimetype, p->upload->filename, g_task_get_cancellable(task),
	                                  on_image_uploaded, task);
}

/*
 * publish_next:
 *
 * Adds the pack's images one by one: an mxc:// URL as it is, a local
 * image after uploading it (metadata stripped, the server's size limit
 * checked first, an image this session already uploaded reused); then
 * sends the pack to the account data or the room.
 */
static void
publish_next(
	GTask *task
){
	PublishData *p;
	GListModel *stickers;
	GError *error;

	p = g_task_get_task_data(task);
	stickers = lattice_sticker_pack_get_stickers(p->pack);
	error = NULL;
	while (p->next < g_list_model_get_n_items(stickers))
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, p->next);
		LatticeMatrixBridge *bridge;
		const gchar *known;

		if (lattice_sticker_get_url(sticker) != NULL)
		{
			if (!add_to_output(p, p->next, lattice_sticker_get_url(sticker), lattice_sticker_get_mimetype(sticker),
			                   lattice_sticker_get_width(sticker), lattice_sticker_get_height(sticker),
			                   lattice_sticker_get_size(sticker), &error))
				goto fail;
			p->next++;
			continue;
		}
		if (lattice_sticker_get_path(sticker) == NULL)
		{
			p->next++;
			continue;
		}
		/* the hash names an earlier upload of the same file; it is read
		 * on a worker thread, and the loop comes back here with it */
		if (!p->hashed)
		{
			lattice_file_sha256_async(lattice_sticker_get_path(sticker), g_task_get_cancellable(task),
			                          on_image_hashed, task);
			return;
		}
		p->hashed = FALSE;
		bridge = lattice_account_get_bridge_internal(p->account);
		known = (bridge != NULL && p->sha != NULL) ? lattice_matrix_bridge_lookup_upload(bridge, p->sha) : NULL;
		if (known != NULL)
		{
			if (!add_to_output(p, p->next, known, lattice_sticker_get_mimetype(sticker),
			                   lattice_sticker_get_width(sticker), lattice_sticker_get_height(sticker),
			                   lattice_sticker_get_size(sticker), &error))
				goto fail;
			g_clear_pointer(&p->sha, g_free);
			p->next++;
			continue;
		}
		lattice_media_prepare_async(lattice_sticker_get_path(sticker), p->strip, FALSE,
		                            g_task_get_cancellable(task), on_image_prepared, task);
		return;
	}

	if (g_list_model_get_n_items(G_LIST_MODEL(p->out)) == 0)
	{
		g_set_error_literal(&error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the pack has no images to publish");
		goto fail;
	}
	if (p->room_id != NULL)
	{
		MatrixRoom *room = find_room(p->client, p->room_id);

		if (room == NULL)
		{
			g_set_error_literal(&error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the room is gone");
			goto fail;
		}
		matrix_room_set_emote_pack_async(room, p->state_key, p->out, g_task_get_cancellable(task),
		                                 on_pack_published, task);
	}
	else
		matrix_client_set_user_emote_pack_async(p->client, p->out, g_task_get_cancellable(task),
		                                        on_pack_published, task);
	return;

fail:
	g_task_return_error(task, error);
	g_object_unref(task);
}

/**
 * lattice_account_publish_sticker_pack_async:
 * @self: a signed-in #LatticeAccount
 * @pack: the pack to publish (usually a local one)
 * @room_id: (nullable): the room to publish in, or %NULL for the user's
 *   personal pack (account data)
 * @state_key: (nullable): the room pack's state key (%NULL: "")
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_publish_sticker_pack_finish()
 * @user_data: data for @callback
 *
 * Publishes @pack as an MSC2545 image pack.  A room pack needs the power
 * to send `im.ponies.room_emotes` state: without it the call fails with
 * %LATTICE_ERROR_DENIED before anything is uploaded.  Local images are
 * uploaded first (metadata stripped per `media.strip_metadata`, refused
 * over the server's upload limit), each at most once per session.
 * Publishing replaces the pack with the same state key (or the user's
 * pack) on the server.
 */
void
lattice_account_publish_sticker_pack_async(
	LatticeAccount      *self,
	LatticeStickerPack  *pack,
	const gchar         *room_id,
	const gchar         *state_key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	PublishData *p;
	MatrixClient *client;
	LatticeAccountManager *manager;
	LatticeConfig *config;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	g_return_if_fail(LATTICE_IS_STICKER_PACK(pack));
	if (lattice_account_get_remote_internal(self) != NULL)
	{
		g_autofree gchar *text = pack_to_publish(pack);

		lattice_remote_ask_internal(self, self, lattice_account_publish_sticker_pack_async, NULL, NULL, cancellable,
		                            callback, user_data, "emotes.publish", "pack", 's', text, "room", 's', room_id,
		                            "state_key", 's', state_key, NULL);
		return;
	}

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_publish_sticker_pack_async);
	client = lattice_account_get_client_internal(self);
	if (client == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the account is not signed in");
		g_object_unref(task);
		return;
	}
	if (room_id != NULL && !lattice_account_can_publish_room_pack(self, room_id))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "you are not allowed to change this room's image packs");
		g_object_unref(task);
		return;
	}
	manager = lattice_account_get_manager_internal(self);
	config = (manager != NULL) ? lattice_account_manager_get_config(manager) : NULL;

	p = g_new0(PublishData, 1);
	p->account = g_object_ref(self);
	p->client = g_object_ref(client);
	p->pack = g_object_ref(pack);
	p->out = matrix_emote_pack_new(lattice_sticker_pack_get_display_name(pack));
	matrix_emote_pack_set_usage(p->out, (MatrixEmoteUsage)lattice_sticker_pack_get_usage(pack));
	if (lattice_sticker_pack_get_avatar(pack) != NULL &&
	    lattice_sticker_validate_mxc_uri(lattice_sticker_pack_get_avatar(pack), NULL))
		matrix_emote_pack_set_avatar_url(p->out, lattice_sticker_pack_get_avatar(pack), NULL);
	p->room_id = g_strdup(room_id);
	p->state_key = g_strdup(state_key != NULL ? state_key : "");
	p->strip = (config != NULL) ? lattice_config_get_boolean(config, "media.strip_metadata") : TRUE;
	g_task_set_task_data(task, p, (GDestroyNotify)publish_data_free);
	publish_next(task);
}

static void
on_room_pack_deleted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;
	g_autofree gchar *event_id = NULL;

	task = G_TASK(user_data);
	error = NULL;
	event_id = matrix_room_send_state_event_finish(MATRIX_ROOM(source), result, &error);
	if (event_id != NULL)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error != NULL ? error
		                                        : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "not deleted"));
	g_object_unref(task);
}

/**
 * lattice_account_delete_room_pack_async: (finish-func publish_sticker_pack_finish)
 * @self: a signed-in #LatticeAccount
 * @room_id: the room holding the pack
 * @state_key: the pack's state key (lattice_sticker_pack_get_state_key();
 *   "" for the default pack)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_publish_sticker_pack_finish()
 * @user_data: data for @callback
 *
 * Deletes a room's image pack: its `im.ponies.room_emotes` state is
 * replaced by an empty content (state cannot be removed; MSC2545 clients
 * read an empty pack as none).  Needs the same power as publishing:
 * without it %LATTICE_ERROR_DENIED before anything is sent;
 * %LATTICE_ERROR_INVALID for a malformed state key.
 */
void
lattice_account_delete_room_pack_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *state_key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixClient *client;
	MatrixRoom *room;
	g_autoptr(JsonObject) empty = NULL;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_delete_room_pack_async, NULL, NULL, cancellable, callback, user_data,
	                                "emotes.delete",
	                                "room", 's', room_id,
	                                "state_key", 's', state_key, NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_delete_room_pack_async);
	client = lattice_account_get_client_internal(self);
	if (client == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the account is not signed in");
		g_object_unref(task);
		return;
	}
	if (state_key == NULL || strlen(state_key) > 255 || !g_utf8_validate(state_key, -1, NULL))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a pack's state key");
		g_object_unref(task);
		return;
	}
	if (room_id == NULL || !lattice_account_can_publish_room_pack(self, room_id) ||
	    (room = find_room(client, room_id)) == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "you are not allowed to change this room's image packs");
		g_object_unref(task);
		return;
	}
	empty = json_object_new();
	matrix_room_send_state_event_async(room, MATRIX_EMOTE_PACK_ROOM_TYPE, state_key, empty, cancellable,
	                                   on_room_pack_deleted, task);
}

static void
on_room_enabled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (matrix_client_set_emote_room_enabled_finish(MATRIX_CLIENT(source), result, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
	g_object_unref(task);
}

/**
 * lattice_account_set_emote_room_enabled_async:
 * @self: a signed-in #LatticeAccount
 * @room_id: the room the pack is published in
 * @state_key: (nullable): its state key (%NULL: "")
 * @enabled: whether to offer the pack in every room
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_set_emote_room_enabled_finish()
 * @user_data: data for @callback
 *
 * Enables or disables a room pack everywhere (`im.ponies.emote_rooms`).
 */
void
lattice_account_set_emote_room_enabled_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *state_key,
	gboolean             enabled,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixClient *client;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	g_return_if_fail(room_id != NULL);
	if (lattice_remote_ask_internal(self, self, lattice_account_set_emote_room_enabled_async, NULL, NULL, cancellable, callback, user_data,
	                                "emotes.enable",
	                                "room", 's', room_id,
	                                "state_key", 's', state_key,
	                                "enabled", 'b', enabled, NULL))
		return;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_set_emote_room_enabled_async);
	client = lattice_account_get_client_internal(self);
	if (client == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the account is not signed in");
		g_object_unref(task);
		return;
	}
	matrix_client_set_emote_room_enabled_async(client, room_id, state_key != NULL ? state_key : "", enabled,
	                                           cancellable, on_room_enabled, task);
}

/**
 * lattice_account_publish_sticker_pack_finish:
 * @self: a #LatticeAccount
 * @result: the result
 * @error: return location for a #GError
 *
 * Completes lattice_account_publish_sticker_pack_async().
 *
 * Returns: %TRUE when the pack was published
 */
gboolean
lattice_account_publish_sticker_pack_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_account_set_emote_room_enabled_finish:
 * @self: a #LatticeAccount
 * @result: the result
 * @error: return location for a #GError
 *
 * Completes lattice_account_set_emote_room_enabled_async().
 *
 * Returns: %TRUE when the account data was written
 */
gboolean
lattice_account_set_emote_room_enabled_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}
