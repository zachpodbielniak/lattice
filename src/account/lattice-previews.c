/* lattice-previews.c - what a push notification says, read on the device
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * With `notifications.push_previews` the homeserver sends the push gateway
 * whole events, and the gateway (data/push/lattice_push.py) encrypts who
 * wrote and what to a key of this device, so that Apple reads neither.  On
 * the phone a helper process opens it, before the notification shows, also
 * while the phone is locked and lattice is not running.
 *
 * That helper gets one file, lattice_previews_export_async(): the device's key,
 * and for the messages of encrypted rooms the room keys that were in use
 * last, each moved on past the newest message read
 * (matrix_crypto_machine_export_next_room_key()).  The file opens no older
 * message, and the store, the login and the identity keys stay out of it.
 *
 * The scheme is the one of the Matrix key backup
 * (m.megolm_backup.v1.curve25519-aes-sha2), as matrix-glib has it.  It does
 * not say who encrypted: a gateway could tell of a message that was never
 * sent, as it can without previews.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

/* what goes into the file: the helper has little memory */
#define MAX_KEYS          (2000)
#define MAX_KEYS_PER_ROOM (12)
#define MAX_EVENTS        (200)
#define MAX_NAME          (80)
#define SLICE_US          (4000)
#define MAX_BODY          (300)
#define MEGOLM            "m.megolm.v1.aes-sha2"

static MatrixPkDecryption *
open_key(
	const gchar  *key,
	GError      **error
){
	g_autoptr(GBytes) secret = NULL;
	guchar *bytes;
	gsize length = 0;

	bytes = g_base64_decode(key, &length);
	secret = g_bytes_new_with_free_func(bytes, length, g_free, bytes);
	if (length != 32)
	{
		explicit_bzero(bytes, length);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a preview key");
		return NULL;
	}
	return matrix_crypto_provider_create_pk_decryption(matrix_crypto_provider_get_default(), secret, error);
}

/**
 * lattice_preview_key_new:
 * @public_key: (out) (transfer full): what the push gateway encrypts to
 * @error: return location for a #GError
 *
 * Makes a device's key for previews.
 *
 * Returns: (transfer full) (nullable): the secret half
 */
gchar *
lattice_preview_key_new(
	gchar  **public_key,
	GError **error
){
	g_autoptr(MatrixPkDecryption) pk = NULL;
	g_autoptr(GBytes) secret = NULL;

	g_return_val_if_fail(public_key != NULL, NULL);
	pk = matrix_crypto_provider_create_pk_decryption(matrix_crypto_provider_get_default(), NULL, error);
	secret = pk != NULL ? matrix_pk_decryption_get_secret_key(pk, error) : NULL;
	if (secret == NULL)
		return NULL;
	*public_key = matrix_pk_decryption_get_public_key(pk);
	return g_base64_encode(g_bytes_get_data(secret, NULL), g_bytes_get_size(secret));
}

/**
 * lattice_preview_key_get_public:
 * @key: the secret half
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the public half
 */
gchar *
lattice_preview_key_get_public(
	const gchar  *key,
	GError      **error
){
	g_autoptr(MatrixPkDecryption) pk = NULL;

	g_return_val_if_fail(key != NULL, NULL);
	pk = open_key(key, error);
	return pk != NULL ? matrix_pk_decryption_get_public_key(pk) : NULL;
}

/* The room keys that the newest messages of @room came with. */
static void
export_room(
	MatrixCryptoMachine *machine,
	MatrixRoom          *room,
	JsonObject          *sessions
){
	GListModel *timeline = G_LIST_MODEL(matrix_room_get_timeline(room));
	const gchar *room_id = matrix_room_get_room_id(room);
	guint n = g_list_model_get_n_items(timeline);
	guint found = 0;
	guint i;

	for (i = 0; i < MIN(n, MAX_EVENTS) && found < MAX_KEYS_PER_ROOM && json_object_get_size(sessions) < MAX_KEYS; i++)
	{
		g_autoptr(MatrixEvent) event = g_list_model_get_item(timeline, n - 1 - i);
		g_autofree gchar *name = NULL;
		const gchar *session_id;
		gchar *key;

		if (!MATRIX_IS_ENCRYPTED_EVENT(event))
			continue;
		session_id = matrix_encrypted_event_get_session_id(MATRIX_ENCRYPTED_EVENT(event));
		if (session_id == NULL)
			continue;
		name = g_strconcat(room_id, "|", session_id, NULL);
		if (json_object_has_member(sessions, name))
			continue;
		key = matrix_crypto_machine_export_next_room_key(machine, room_id, session_id, NULL);
		if (key == NULL)
			continue;
		json_object_set_string_member(sessions, name, key);
		matrix_secure_free_string(key);
		found++;
	}
}

typedef struct
{
	MatrixCryptoMachine *machine;
	MatrixRoom          *room;
} ExportRoom;

typedef struct
{
	GArray     *rooms;     /* of ExportRoom, each a ref */
	guint       next;
	JsonObject *object;
	JsonObject *sessions;  /* in @object */
} Export;

static void
export_room_clear(
	gpointer data
){
	ExportRoom *entry = data;

	g_object_unref(entry->machine);
	g_object_unref(entry->room);
}

static void
export_free(
	gpointer data
){
	Export *export = data;

	g_array_unref(export->rooms);
	json_object_unref(export->object);
	g_free(export);
}

/* A few rooms at a time, and only when nothing else is to be done: moving a
 * room key on takes a while, and there can be thousands. */
static gboolean
export_some(
	gpointer user_data
){
	GTask *task = user_data;
	Export *export = g_task_get_task_data(task);
	gint64 until = g_get_monotonic_time() + SLICE_US;
	JsonNode *node;

	if (g_task_return_error_if_cancelled(task))
		return G_SOURCE_REMOVE;
	while (export->next < export->rooms->len)
	{
		ExportRoom *entry = &g_array_index(export->rooms, ExportRoom, export->next++);

		export_room(entry->machine, entry->room, export->sessions);
		if (g_get_monotonic_time() >= until)
			return G_SOURCE_CONTINUE;
	}
	node = json_node_init_object(json_node_alloc(), export->object);
	g_task_return_pointer(task, json_to_string(node, FALSE), g_free);
	json_node_unref(node);
	return G_SOURCE_REMOVE;
}

/**
 * lattice_previews_export_async: (finish-func previews_export_finish)
 * @accounts: the #LatticeAccount of this device
 * @key: the device's key, of lattice_preview_key_new()
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_previews_export_finish()
 * @user_data: data for @callback
 *
 * Collects what the helper needs to read the messages that come from now on.
 */
void
lattice_previews_export_async(
	GListModel          *accounts,
	const gchar         *key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	Export *export;
	GTask *task;
	guint i;
	guint j;

	g_return_if_fail(G_IS_LIST_MODEL(accounts));
	g_return_if_fail(key != NULL);
	export = g_new0(Export, 1);
	export->rooms = g_array_new(FALSE, FALSE, sizeof(ExportRoom));
	g_array_set_clear_func(export->rooms, export_room_clear);
	export->object = json_object_new();
	export->sessions = json_object_new();
	json_object_set_string_member(export->object, "key", key);
	json_object_set_object_member(export->object, "sessions", export->sessions);
	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		MatrixClient *client = lattice_account_get_client_internal(account);
		MatrixCryptoMachine *machine = lattice_account_get_crypto_internal(account);
		GListModel *rooms = client != NULL && machine != NULL ? G_LIST_MODEL(matrix_client_get_rooms(client)) : NULL;

		for (j = 0; rooms != NULL && j < g_list_model_get_n_items(rooms); j++)
		{
			ExportRoom entry = { g_object_ref(machine), g_list_model_get_item(rooms, j) };

			g_array_append_val(export->rooms, entry);
		}
	}
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_previews_export_async);
	g_task_set_task_data(task, export, export_free);
	g_idle_add_full(G_PRIORITY_LOW, export_some, task, g_object_unref);
}

/**
 * lattice_previews_export_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a JSON object.  It is a secret: write
 *   it where only the helper reads it.
 */
gchar *
lattice_previews_export_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── in the helper ───────────────────────────────────────────────────── */

static JsonObject *
parse(
	const gchar *text,
	gssize       length
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode *root;

	if (text == NULL || !json_parser_load_from_data(parser, text, length, NULL))
		return NULL;
	root = json_parser_get_root(parser);
	return root != NULL && JSON_NODE_HOLDS_OBJECT(root) ? json_object_ref(json_node_get_object(root)) : NULL;
}

static JsonObject *
object_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static const gchar *
string_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING ?
	       json_node_get_string(node) : NULL;
}

/* What the gateway encrypted, or NULL. */
static JsonObject *
open_sealed(
	JsonObject  *sealed,
	const gchar *key
){
	const gchar *ciphertext = string_member(sealed, "ciphertext");
	const gchar *mac = string_member(sealed, "mac");
	const gchar *ephemeral = string_member(sealed, "ephemeral");
	g_autoptr(MatrixPkDecryption) pk = NULL;
	g_autoptr(GBytes) plain = NULL;

	if (ciphertext == NULL || mac == NULL || ephemeral == NULL || key == NULL)
		return NULL;
	pk = open_key(key, NULL);
	plain = pk != NULL ? matrix_pk_decryption_decrypt(pk, ciphertext, mac, ephemeral, NULL) : NULL;
	return plain != NULL ? parse(g_bytes_get_data(plain, NULL), (gssize)g_bytes_get_size(plain)) : NULL;
}

/* The event inside an encrypted one, or NULL. */
static JsonObject *
open_encrypted(
	JsonObject  *content,
	const gchar *room_id,
	JsonObject  *sessions
){
	const gchar *ciphertext = string_member(content, "ciphertext");
	const gchar *session_id = string_member(content, "session_id");
	g_autoptr(MatrixMegolmInboundSession) session = NULL;
	g_autoptr(JsonObject) event = NULL;
	g_autoptr(GBytes) plain = NULL;
	g_autofree gchar *name = NULL;
	const gchar *key;
	guint32 index = 0;

	if (g_strcmp0(string_member(content, "algorithm"), MEGOLM) != 0 || ciphertext == NULL || session_id == NULL)
		return NULL;
	name = g_strconcat(room_id, "|", session_id, NULL);
	key = string_member(sessions, name);
	if (key == NULL)
		return NULL;
	session = matrix_crypto_provider_import_megolm_inbound_session(matrix_crypto_provider_get_default(), key, NULL);
	plain = session != NULL ? matrix_megolm_inbound_session_decrypt(session, ciphertext, &index, NULL) : NULL;
	event = plain != NULL ? parse(g_bytes_get_data(plain, NULL), (gssize)g_bytes_get_size(plain)) : NULL;
	/* one of another room, sent here again */
	if (event == NULL || g_strcmp0(string_member(event, "room_id"), room_id) != 0)
		return NULL;
	return g_steal_pointer(&event);
}

/* What a message says in a line, or NULL when there is nothing to say. */
static gchar *
say(
	const gchar *type,
	JsonObject  *content
){
	static const gchar *const kinds[][2] = {
		{ "m.image", "Sent an image" }, { "m.video", "Sent a video" }, { "m.audio", "Sent an audio file" },
		{ "m.file", "Sent a file" }, { "m.location", "Shared a location" }
	};
	JsonObject *edited = object_member(content, "m.new_content");
	g_autofree gchar *body = NULL;
	const gchar *msgtype;
	guint i;

	if (g_strcmp0(type, "m.sticker") == 0)
		return g_strdup("Sent a sticker");
	if (g_strcmp0(type, "m.room.message") != 0)
		return NULL;
	if (edited != NULL)
		content = edited;
	msgtype = string_member(content, "msgtype");
	if (g_strcmp0(msgtype, "m.audio") == 0 && json_object_has_member(content, "org.matrix.msc3245.voice"))
		return g_strdup("Sent a voice message");
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
		if (g_strcmp0(msgtype, kinds[i][0]) == 0)
			return g_strdup(kinds[i][1]);
	body = g_strdup(string_member(content, "body"));
	/* a clean line is the first of several: here they are one */
	return body != NULL ? lattice_convert_clean_line(g_strdelimit(body, "\r\n", ' '), MAX_BODY) : NULL;
}

/**
 * lattice_previews_get_key:
 * @keys: (nullable): the file of lattice_previews_export_finish()
 *
 * Returns: (transfer full) (nullable): the device's key in it, or %NULL when
 *   there is none that can be used
 */
gchar *
lattice_previews_get_key(
	const gchar *keys
){
	g_autoptr(JsonObject) held = parse(keys, -1);
	const gchar *key = string_member(held, "key");
	g_autofree gchar *public_key = key != NULL ? lattice_preview_key_get_public(key, NULL) : NULL;

	return public_key != NULL ? g_strdup(key) : NULL;
}

/**
 * lattice_preview_open:
 * @message: the notification, as the gateway sent it
 * @keys: the file of lattice_previews_export_finish()
 *
 * What the notification is to say: "title", who wrote; "subtitle", the room
 * when it has another name; "body", the message, left out when this device
 * cannot read it yet; "thread", the room's id.  Neither @message nor @keys
 * is trusted.  It uses no main loop, no store and no network.
 *
 * Returns: (transfer full) (nullable): a JSON object, or %NULL when
 *   @message has nothing for this device
 */
gchar *
lattice_preview_open(
	const gchar *message,
	const gchar *keys
){
	g_autoptr(JsonObject) outer = parse(message, -1);
	g_autoptr(JsonObject) held = parse(keys, -1);
	g_autoptr(JsonObject) event = NULL;
	g_autoptr(JsonObject) inner = NULL;
	g_autoptr(JsonObject) answer = NULL;
	g_autofree gchar *who = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *body = NULL;
	const gchar *room_id = string_member(outer, "room_id");
	const gchar *name;
	JsonNode *node;
	gchar *text;

	if (outer == NULL || held == NULL || room_id == NULL)
		return NULL;
	event = open_sealed(object_member(outer, "org.lattice.sealed"), string_member(held, "key"));
	if (event == NULL)
		return NULL;
	name = string_member(event, "sender_display_name");
	if (name == NULL || *name == '\0')
		name = string_member(event, "sender");
	if (name == NULL)
		return NULL;
	who = lattice_convert_clean_line(name, MAX_NAME);
	if (string_member(event, "room_name") != NULL)
		room = lattice_convert_clean_line(string_member(event, "room_name"), MAX_NAME);
	if (g_strcmp0(string_member(event, "type"), "m.room.encrypted") == 0)
	{
		inner = open_encrypted(object_member(event, "content"), room_id, object_member(held, "sessions"));
		if (inner != NULL)
			body = say(string_member(inner, "type"), object_member(inner, "content"));
	}
	else
		body = say(string_member(event, "type"), object_member(event, "content"));

	answer = json_object_new();
	json_object_set_string_member(answer, "title", who);
	if (room != NULL && *room != '\0' && strcmp(room, who) != 0)
		json_object_set_string_member(answer, "subtitle", room);
	if (body != NULL && *body != '\0')
		json_object_set_string_member(answer, "body", body);
	json_object_set_string_member(answer, "thread", room_id);
	node = json_node_init_object(json_node_alloc(), answer);
	text = json_to_string(node, FALSE);
	json_node_unref(node);
	return text;
}
