/* lattice-account-emoji.c - custom emoji: add pictures, remove one, share the user's, find doubled ones
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An image pack (MSC2545) is stored whole: whoever writes it replaces all
 * of it.  Adding emoji is therefore reading the pack there is, putting the
 * images into it and writing it back, and the care here is for the images
 * that were there before:
 *
 *   - nothing is written before the account has synced: a pack that was not
 *     read yet would look like none;
 *   - the pack is read when the pictures are uploaded, right before it is
 *     written, not when the user asked;
 *   - one change at a time per account;
 *   - the account's own pack changes in matrix-glib's copy as soon as the
 *     server took it, but a room's state only comes back with a sync, so
 *     what was sent last is remembered until then.
 *
 * Several pictures are one change: every one is read and checked before
 * the first is uploaded, and the pack is written once, with all of them or
 * not at all.
 *
 * What is put into a room's pack is switched on in every room for the user
 * who does it (`im.ponies.emote_rooms`): they lose nothing over an emoji
 * of their own.  An emoji the user has beside the room's of the same name
 * is taken out only when the bytes of both pictures are the same, and only
 * after the room's pack is on everywhere.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "media/lattice-media-private.h"

#include <matrix-glib.h>
#include <string.h>

#define EMOJI_KEY "lattice-emoji-state"

/* How long a room pack we sent stands in for the room's state. */
#define SENT_FOR_US (10 * G_USEC_PER_SEC)

/* A room's pack is one state event, and an event has at most 65536 bytes
 * with everything around its content. */
#define ROOM_PACK_MAX (62 * 1024)

/* The largest picture that is fetched to compare it. */
#define COMPARE_MAX (8 * 1024 * 1024)

typedef struct
{
	MatrixEmotePack *pack;
	gint64           until;
} Sent;

typedef struct
{
	gboolean    saving;
	GHashTable *sent;    /* "room\nstate key" -> Sent */
} EmojiState;

typedef struct
{
	gchar              *shortcode;
	gchar              *path;
	LatticeMediaUpload *upload;
	gchar              *mxc;
} EmojiPicture;

/* an emoji of the user's and the room's of the same name */
typedef struct
{
	gchar    *shortcode;
	gchar    *mine;          /* mxc:// */
	gchar    *rooms;         /* mxc:// */
	gchar    *state_key;     /* the room pack that has it */
	gint64    my_size;       /* as the packs say, 0: they do not */
	gint64    room_size;
	GBytes   *picture;       /* ours, while the room's is fetched */
	gboolean  same;
} EmojiPair;

/* what lattice_account_compare_emoji_async() answers */
typedef struct
{
	gchar **same;
	gchar **different;
} Compared;

typedef struct
{
	MatrixClient    *client;     /* ref */
	gchar           *room_id;    /* NULL: the user's own pack */
	gchar           *state_key;
	MatrixEmotePack *pack;       /* what is being written */
	GPtrArray       *pictures;   /* EmojiPicture: what is added */
	guint            at;         /* the one being prepared, then uploaded */
	gboolean         strip_metadata;
	gsize            max_size;
	GPtrArray       *enable;     /* state keys of the room's packs to switch on everywhere */
	GPtrArray       *pairs;      /* EmojiPair: what is compared, or NULL */
	gboolean         clean;      /* and the same ones are taken out of the user's pack */
} EmojiJob;

static void
sent_free(
	gpointer data
){
	Sent *sent = data;

	g_object_unref(sent->pack);
	g_free(sent);
}

static void
emoji_state_free(
	gpointer data
){
	EmojiState *st = data;

	g_hash_table_unref(st->sent);
	g_free(st);
}

static EmojiState *
emoji_state(
	LatticeAccount *account
){
	EmojiState *st = g_object_get_data(G_OBJECT(account), EMOJI_KEY);

	if (st == NULL)
	{
		st = g_new0(EmojiState, 1);
		st->sent = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, sent_free);
		g_object_set_data_full(G_OBJECT(account), EMOJI_KEY, st, emoji_state_free);
	}
	return st;
}

static void
emoji_picture_free(
	gpointer data
){
	EmojiPicture *picture = data;

	g_free(picture->shortcode);
	g_free(picture->path);
	lattice_media_upload_free(picture->upload);
	g_free(picture->mxc);
	g_free(picture);
}

static void
emoji_job_free(
	gpointer data
){
	EmojiJob *job = data;

	g_object_unref(job->client);
	g_free(job->room_id);
	g_free(job->state_key);
	g_clear_object(&job->pack);
	g_ptr_array_unref(job->pictures);
	g_ptr_array_unref(job->enable);
	g_clear_pointer(&job->pairs, g_ptr_array_unref);
	g_free(job);
}

static void
emoji_pair_free(
	gpointer data
){
	EmojiPair *pair = data;

	g_free(pair->shortcode);
	g_free(pair->mine);
	g_free(pair->rooms);
	g_free(pair->state_key);
	g_clear_pointer(&pair->picture, g_bytes_unref);
	g_free(pair);
}

static void
compared_free(
	gpointer data
){
	Compared *compared = data;

	g_strfreev(compared->same);
	g_strfreev(compared->different);
	g_free(compared);
}

/* Whether the job writes the user's own pack. */
static gboolean
writes_own(
	EmojiJob *job
){
	return job->room_id == NULL || job->clean;
}

static MatrixRoom *
job_room(
	EmojiJob *job
){
	return matrix_room_list_lookup(MATRIX_ROOM_LIST(matrix_client_get_rooms(job->client)), job->room_id);
}

/* Ends @task, which holds the account's one change: @error (taken), or done. */
static void
job_end(
	GTask  *task,
	GError *error
){
	emoji_state(g_task_get_source_object(task))->saving = FALSE;
	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static gboolean
same_pack(
	MatrixEmotePack *a,
	MatrixEmotePack *b
){
	g_autoptr(JsonNode) na = json_node_new(JSON_NODE_OBJECT);
	g_autoptr(JsonNode) nb = json_node_new(JSON_NODE_OBJECT);

	json_node_take_object(na, matrix_emote_pack_to_json(a));
	json_node_take_object(nb, matrix_emote_pack_to_json(b));
	return json_node_equal(na, nb);
}

/* The room's pack of @state_key as the room's state has it, or NULL. */
static MatrixEmotePack *
state_pack(
	EmojiJob    *job,
	const gchar *state_key
){
	MatrixRoom *room = job_room(job);
	g_autoptr(GListModel) packs = room != NULL ? matrix_room_get_emote_packs(room) : NULL;
	guint i;

	for (i = 0; packs != NULL && i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(MatrixEmotePack) pack = g_list_model_get_item(packs, i);
		const gchar *key = matrix_emote_pack_get_state_key(pack);

		if (strcmp(key != NULL ? key : "", state_key) == 0)
			return g_steal_pointer(&pack);
	}
	return NULL;
}

/* The room's pack of @state_key as it is now, or NULL when there is none:
 * what was sent a moment ago counts until the room's state says the same. */
static MatrixEmotePack *
read_room_pack(
	LatticeAccount *account,
	EmojiJob       *job,
	const gchar    *state_key
){
	EmojiState *st = emoji_state(account);
	g_autoptr(MatrixEmotePack) found = state_pack(job, state_key);
	g_autofree gchar *key = g_strconcat(job->room_id, "\n", state_key, NULL);
	Sent *sent = g_hash_table_lookup(st->sent, key);

	if (sent != NULL && g_get_monotonic_time() < sent->until && (found == NULL || !same_pack(found, sent->pack)))
	{
		g_autoptr(JsonObject) content = matrix_emote_pack_to_json(sent->pack);

		return matrix_emote_pack_new_from_json(content, NULL);
	}
	g_hash_table_remove(st->sent, key);
	return g_steal_pointer(&found);
}

/* The pack the job writes as it is now, the caller's own copy, or NULL when
 * there is none. */
static MatrixEmotePack *
read_pack(
	LatticeAccount *account,
	EmojiJob       *job
){
	if (writes_own(job))
		return matrix_client_get_user_emote_pack(job->client);
	return read_room_pack(account, job, job->state_key);
}

/* All of the room's packs as they are now: state key -> MatrixEmotePack.
 * The default one ("") comes first in @keys. */
static GHashTable *
read_room_packs(
	LatticeAccount *account,
	EmojiJob       *job,
	GPtrArray      *keys
){
	GHashTable *all = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	MatrixRoom *room = job_room(job);
	g_autoptr(GListModel) packs = room != NULL ? matrix_room_get_emote_packs(room) : NULL;
	guint i;

	g_ptr_array_add(keys, g_strdup(""));
	for (i = 0; packs != NULL && i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(MatrixEmotePack) pack = g_list_model_get_item(packs, i);
		const gchar *key = matrix_emote_pack_get_state_key(pack);

		if (key != NULL && *key != '\0')
			g_ptr_array_add(keys, g_strdup(key));
	}
	for (i = 0; i < keys->len; i++)
	{
		const gchar *key = g_ptr_array_index(keys, i);
		MatrixEmotePack *pack = read_room_pack(account, job, key);

		if (pack != NULL)
			g_hash_table_replace(all, g_strdup(key), pack);
	}
	return all;
}

static void
enable_next(
	GTask *task
);

static void
on_pack_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	EmojiJob *job = g_task_get_task_data(task);
	GError *error = NULL;

	if (writes_own(job))
		(void)matrix_client_set_user_emote_pack_finish(MATRIX_CLIENT(source), result, &error);
	else if (matrix_room_set_emote_pack_finish(MATRIX_ROOM(source), result, &error))
	{
		Sent *sent = g_new0(Sent, 1);

		sent->pack = g_object_ref(job->pack);
		sent->until = g_get_monotonic_time() + SENT_FOR_US;
		g_hash_table_replace(emoji_state(g_task_get_source_object(task))->sent,
		                     g_strconcat(job->room_id, "\n", job->state_key, NULL), sent);
	}
	/* a room's pack is there now: on everywhere for the user, too */
	if (error == NULL && !job->clean)
		enable_next(task);
	else
		job_end(task, error);
}

/* Whether the pack fits into a room's state. */
static gboolean
check_room_size(
	MatrixEmotePack  *pack,
	GError          **error
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *text = NULL;

	json_node_take_object(node, matrix_emote_pack_to_json(pack));
	text = json_to_string(node, FALSE);
	if (strlen(text) <= ROOM_PACK_MAX)
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE,
	                    "a room cannot hold that many emoji; remove some of the room's first");
	return FALSE;
}

static void
write_pack(
	GTask *task
){
	EmojiJob *job = g_task_get_task_data(task);
	MatrixRoom *room;
	GError *error = NULL;

	if (writes_own(job))
	{
		matrix_client_set_user_emote_pack_async(job->client, job->pack, g_task_get_cancellable(task),
		                                        on_pack_written, task);
		return;
	}
	room = job_room(job);
	if (room == NULL)
		job_end(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the room is gone"));
	else if (!check_room_size(job->pack, &error))
		job_end(task, error);
	else
		matrix_room_set_emote_pack_async(room, job->state_key, job->pack, g_task_get_cancellable(task),
		                                 on_pack_written, task);
}

/* ── the room's packs in every room ──────────────────────────────────── */

static void
take_out_same(
	GTask *task
);

static void
on_enabled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	EmojiJob *job = g_task_get_task_data(task);
	GError *error = NULL;

	if (!matrix_client_set_emote_room_enabled_finish(MATRIX_CLIENT(source), result, &error))
	{
		/* without it the user's own copies are still needed */
		if (job->clean)
		{
			job_end(task, error);
			return;
		}
		/* the emoji are in the room, which is what was asked for */
		g_message("emoji: a room's pack could not be switched on in every room: %s", error->message);
		g_clear_error(&error);
	}
	enable_next(task);
}

/* Switches the packs on for the user in every room, one after the other,
 * then goes on with the job. */
static void
enable_next(
	GTask *task
){
	EmojiJob *job = g_task_get_task_data(task);

	while (job->enable->len > 0)
	{
		g_autofree gchar *state_key = g_ptr_array_steal_index(job->enable, job->enable->len - 1);

		if (lattice_account_get_emote_room_enabled(g_task_get_source_object(task), job->room_id, state_key))
			continue;
		matrix_client_set_emote_room_enabled_async(job->client, job->room_id, state_key, TRUE,
		                                           g_task_get_cancellable(task), on_enabled, task);
		return;
	}
	if (job->clean)
		take_out_same(task);
	else
		job_end(task, NULL);
}

/* Whether the pack has room for the names: like a new emoji anywhere, one
 * never takes another's place.  The error names all that are taken. */
static gboolean
check_free(
	MatrixEmotePack  *pack,
	GPtrArray        *pictures,
	GError          **error
){
	g_autoptr(GString) taken = g_string_new(NULL);
	guint n = 0;
	guint i;

	for (i = 0; pack != NULL && i < pictures->len; i++)
	{
		const EmojiPicture *picture = g_ptr_array_index(pictures, i);

		if (matrix_emote_pack_lookup(pack, picture->shortcode) != NULL)
			g_string_append_printf(taken, "%s:%s:", n++ > 0 ? ", " : "", picture->shortcode);
	}
	if (n == 0)
		return TRUE;
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, n == 1
	            ? "there is already an emoji called %s; choose another name, or remove that one first"
	            : "there are already emoji called %s; choose other names, or remove those first", taken->str);
	return FALSE;
}

/* Ends @task over one picture: with several, the error says which. */
static void
picture_failed(
	GTask  *task,
	GError *error
){
	EmojiJob *job = g_task_get_task_data(task);
	const EmojiPicture *picture = g_ptr_array_index(job->pictures, job->at);

	if (job->pictures->len > 1)
		g_prefix_error(&error, ":%s: could not be added, so none was: ", picture->shortcode);
	job_end(task, error);
}

/* Every picture is on the server: into the pack with them. */
static void
add_pictures(
	GTask *task
){
	EmojiJob *job = g_task_get_task_data(task);
	GError *error = NULL;
	guint i;

	/* the pack as it is by now: another device may have changed it */
	job->pack = read_pack(g_task_get_source_object(task), job);
	if (!check_free(job->pack, job->pictures, &error))
	{
		job_end(task, error);
		return;
	}
	if (job->pack == NULL)
		job->pack = matrix_emote_pack_new(job->room_id != NULL ? "Room emoji" : "My emoji");
	for (i = 0; i < job->pictures->len; i++)
	{
		const EmojiPicture *picture = g_ptr_array_index(job->pictures, i);
		g_autoptr(JsonObject) info = json_object_new();

		json_object_set_string_member(info, "mimetype", picture->upload->mimetype);
		json_object_set_int_member(info, "size", (gint64)g_bytes_get_size(picture->upload->data));
		if (picture->upload->width > 0 && picture->upload->height > 0)
		{
			json_object_set_int_member(info, "w", picture->upload->width);
			json_object_set_int_member(info, "h", picture->upload->height);
		}
		/* an emoji also in a pack of stickers */
		if (!matrix_emote_pack_add_emote(job->pack, picture->shortcode, picture->mxc, NULL, info,
		                                 MATRIX_EMOTE_USAGE_EMOTICON, &error))
		{
			job_end(task, error);
			return;
		}
	}
	write_pack(task);
}

static void
upload_next(
	GTask *task
);

static void
on_picture_uploaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	EmojiJob *job = g_task_get_task_data(task);
	EmojiPicture *picture = g_ptr_array_index(job->pictures, job->at);
	GError *error = NULL;

	picture->mxc = matrix_media_manager_upload_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	if (picture->mxc == NULL)
	{
		picture_failed(task, error);
		return;
	}
	job->at++;
	lattice_account_emit_emoji_progress_internal(g_task_get_source_object(task), job->at, job->pictures->len);
	upload_next(task);
}

static void
upload_next(
	GTask *task
){
	EmojiJob *job = g_task_get_task_data(task);
	const EmojiPicture *picture;

	if (job->at == job->pictures->len)
	{
		add_pictures(task);
		return;
	}
	if (job->at == 0)
		lattice_account_emit_emoji_progress_internal(g_task_get_source_object(task), 0, job->pictures->len);
	picture = g_ptr_array_index(job->pictures, job->at);
	matrix_media_manager_upload_async(matrix_client_get_media_manager(job->client), picture->upload->data,
	                                  picture->upload->mimetype, picture->upload->filename,
	                                  g_task_get_cancellable(task), on_picture_uploaded, task);
}

static void
prepare_next(
	GTask *task
);

static void
on_picture_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	EmojiJob *job = g_task_get_task_data(task);
	EmojiPicture *picture = g_ptr_array_index(job->pictures, job->at);
	GError *error = NULL;

	(void)source;
	picture->upload = lattice_media_prepare_finish(result, &error);
	if (picture->upload == NULL ||
	    !lattice_media_check_upload_size(g_bytes_get_size(picture->upload->data),
	                                     lattice_account_get_upload_limit(g_task_get_source_object(task)), &error))
	{
		picture_failed(task, error);
		return;
	}
	job->at++;
	prepare_next(task);
}

/* Reads and checks one picture after the other, then uploads them. */
static void
prepare_next(
	GTask *task
){
	EmojiJob *job = g_task_get_task_data(task);
	const EmojiPicture *picture;

	if (job->at == job->pictures->len)
	{
		job->at = 0;
		upload_next(task);
		return;
	}
	picture = g_ptr_array_index(job->pictures, job->at);
	lattice_media_prepare_emoji_async(picture->path, job->strip_metadata, job->max_size,
	                                  g_task_get_cancellable(task), on_picture_prepared, task);
}

/*
 * job_start:
 *
 * What adding and removing check alike before anything is read or sent.
 * Returns %FALSE when @task was ended with the reason; else the account's
 * one change is @task's, whose data is the job.
 */
static gboolean
job_start(
	LatticeAccount *self,
	GTask          *task,
	const gchar    *room_id,
	const gchar    *state_key
){
	MatrixClient *client = lattice_account_get_client_internal(self);
	EmojiState *st = emoji_state(self);
	EmojiJob *job;
	GError *error = NULL;

	if (client == NULL)
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "the account is not signed in");
	else if (lattice_account_get_sync_state(self) != LATTICE_SYNC_STATE_ONLINE)
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                            "not connected yet: your emoji are not known until the first sync");
	else if (room_id != NULL && !lattice_account_can_publish_room_pack(self, room_id))
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                            "you are not allowed to change this room's emoji");
	else if (st->saving)
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "other emoji are still being saved");
	if (error != NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return FALSE;
	}
	st->saving = TRUE;
	job = g_new0(EmojiJob, 1);
	job->client = g_object_ref(client);
	job->room_id = g_strdup(room_id);
	job->state_key = g_strdup(state_key != NULL ? state_key : "");
	job->pictures = g_ptr_array_new_with_free_func(emoji_picture_free);
	job->enable = g_ptr_array_new_with_free_func(g_free);
	g_task_set_task_data(task, job, emoji_job_free);
	return TRUE;
}

/**
 * lattice_account_list_own_emoji:
 * @self: a #LatticeAccount
 * @room_id: (nullable): the room being written in, or %NULL
 *
 * The packs whose emoji the user may change here: their own, and the
 * room's when lattice_account_can_publish_room_pack() allows it, also with
 * `stickers.show_room_packs` off.  Unlike
 * lattice_account_get_emote_packs() the list stays as it is when packs
 * change.
 *
 * Returns: (transfer full): a #GListModel of #LatticeStickerPack
 *
 * Since: 0.67.0
 */
GListModel *
lattice_account_list_own_emoji(
	LatticeAccount *self,
	const gchar    *room_id
){
	GListStore *out;
	GListModel *packs;
	gboolean may;
	gboolean seen = FALSE;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	out = g_list_store_new(LATTICE_TYPE_STICKER_PACK);
	packs = lattice_account_get_emote_packs(self, room_id);
	may = room_id != NULL && lattice_account_can_publish_room_pack(self, room_id);
	for (i = 0; i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);

		if (lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_USER ||
		    (may && g_strcmp0(lattice_sticker_pack_get_room_id(pack), room_id) == 0))
			g_list_store_append(out, pack);
		seen = seen || (room_id != NULL && g_strcmp0(lattice_sticker_pack_get_room_id(pack), room_id) == 0);
	}
	/* kept out of the list above by the settings: still theirs to change,
	 * and an addition must build on what the pack has */
	if (may && !seen)
	{
		g_autoptr(GPtrArray) own = lattice_account_list_room_packs_internal(self, room_id);

		for (i = 0; i < own->len; i++)
			g_list_store_append(out, own->pdata[i]);
	}
	return G_LIST_MODEL(out);
}

/**
 * lattice_account_add_emoji_async: (finish-func change_emoji_finish)
 * @self: a signed-in #LatticeAccount
 * @room_id: (nullable): the room whose members get the emoji, or %NULL for
 *   the user alone (on every device)
 * @shortcode: its name, without colons
 * @path: (type filename): the picture: a PNG, JPEG, GIF or WebP file
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_change_emoji_finish()
 * @user_data: data for @callback
 *
 * Makes a custom emoji of a picture: lattice_account_add_emojis_async()
 * with one.
 *
 * Since: 0.67.0
 */
void
lattice_account_add_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *shortcode,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	const gchar *shortcodes[] = { shortcode, NULL };
	const gchar *paths[] = { path, NULL };

	g_return_if_fail(shortcode != NULL);
	g_return_if_fail(path != NULL);
	lattice_account_add_emojis_async(self, room_id, shortcodes, paths, cancellable, callback, user_data);
}

/* The names and pictures as @out, or the reason they cannot be added. */
static gboolean
read_pictures(
	const gchar * const  *shortcodes,
	const gchar * const  *paths,
	GPtrArray            *out,
	GError              **error
){
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	guint n = g_strv_length((gchar **)shortcodes);
	guint i;

	if (n == 0 || n != g_strv_length((gchar **)paths))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "every emoji needs a name and a picture");
		return FALSE;
	}
	if (n > LATTICE_ACCOUNT_MAX_NEW_EMOJI)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "at most %d emoji can be added at once",
		            LATTICE_ACCOUNT_MAX_NEW_EMOJI);
		return FALSE;
	}
	for (i = 0; i < n; i++)
	{
		EmojiPicture *picture;

		if (!lattice_sticker_validate_shortcode(shortcodes[i], error))
			return FALSE;
		if (!g_hash_table_add(seen, (gpointer)shortcodes[i]))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "two of the emoji are called :%s:",
			            shortcodes[i]);
			return FALSE;
		}
		picture = g_new0(EmojiPicture, 1);
		picture->shortcode = g_strdup(shortcodes[i]);
		picture->path = g_strdup(paths[i]);
		g_ptr_array_add(out, picture);
	}
	return TRUE;
}

/**
 * lattice_account_add_emojis_async: (finish-func change_emoji_finish)
 * @self: a signed-in #LatticeAccount
 * @room_id: (nullable): the room whose members get the emoji, or %NULL for
 *   the user alone (on every device)
 * @shortcodes: (array zero-terminated=1): their names, without colons
 * @paths: (array zero-terminated=1) (element-type filename): the picture of
 *   each: a PNG, JPEG, GIF or WebP file
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_change_emoji_finish()
 * @user_data: data for @callback
 *
 * Makes custom emoji of pictures: each scaled down to 256 pixels (an
 * animation is kept as it is), its metadata removed
 * (`media.strip_metadata`), at most `stickers.max_size_kb`, uploaded, and
 * put into the user's own pack or the room's default one (MSC2545) beside
 * what is there.  The room's is then switched on in every room for the
 * user, as lattice_account_set_emote_room_enabled_async() does, so that
 * they can use what they added wherever they write.
 *
 * It is one change: the pack gets all of them or none.  Every picture is
 * checked before the first is uploaded; #LatticeAccount::emoji-progress
 * tells how far the uploads are.  A name that is taken, or given
 * twice, and more than %LATTICE_ACCOUNT_MAX_NEW_EMOJI are refused with
 * %LATTICE_ERROR_INVALID, a room the user may not change with
 * %LATTICE_ERROR_DENIED, before anything is read or sent.
 *
 * Since: 0.67.0
 */
void
lattice_account_add_emojis_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar * const *shortcodes,
	const gchar * const *paths,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeAccountManager *manager;
	LatticeConfig *config;
	EmojiJob *job;
	GTask *task;
	GError *error = NULL;
	g_autoptr(GPtrArray) full = NULL;
	g_autoptr(GPtrArray) pictures = NULL;
	g_autoptr(MatrixEmotePack) now = NULL;
	guint i;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	g_return_if_fail(shortcodes != NULL);
	g_return_if_fail(paths != NULL);
	/* the daemon has a working directory of its own */
	full = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; paths[i] != NULL; i++)
		g_ptr_array_add(full, g_canonicalize_filename(paths[i], NULL));
	g_ptr_array_add(full, NULL);
	if (lattice_remote_ask_internal(self, self, lattice_account_add_emojis_async, NULL, NULL, cancellable, callback,
	                                user_data, "emotes.add", "room", 's', room_id, "shortcodes", 'v', shortcodes,
	                                "paths", 'v', full->pdata, NULL))
		return;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_add_emojis_async);
	pictures = g_ptr_array_new_with_free_func(emoji_picture_free);
	if (!read_pictures(shortcodes, (const gchar * const *)full->pdata, pictures, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	if (!job_start(self, task, room_id, NULL))
		return;
	job = g_task_get_task_data(task);
	g_ptr_array_unref(job->pictures);
	job->pictures = g_steal_pointer(&pictures);
	if (room_id != NULL)
		g_ptr_array_add(job->enable, g_strdup(""));
	now = read_pack(self, job);
	if (!check_free(now, job->pictures, &error))
	{
		job_end(task, error);
		return;
	}
	manager = lattice_account_get_manager_internal(self);
	config = manager != NULL ? lattice_account_manager_get_config(manager) : NULL;
	job->strip_metadata = config == NULL || lattice_config_get_boolean(config, "media.strip_metadata");
	job->max_size = (gsize)(config != NULL ? lattice_config_get_int(config, "stickers.max_size_kb") : 512) * 1024;
	prepare_next(task);
}

/**
 * lattice_account_remove_emoji_async: (finish-func change_emoji_finish)
 * @self: a signed-in #LatticeAccount
 * @room_id: (nullable): the room whose pack has the emoji, or %NULL for the
 *   user's own
 * @state_key: (nullable): the room pack's state key
 *   (lattice_sticker_pack_get_state_key(); %NULL: "")
 * @shortcode: the emoji's name, without colons
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_change_emoji_finish()
 * @user_data: data for @callback
 *
 * Takes one image out of a pack; the others stay.  Messages that used it
 * keep it.  %LATTICE_ERROR_NOT_FOUND when the pack has none of that name,
 * %LATTICE_ERROR_DENIED for a room the user may not change.
 *
 * Since: 0.67.0
 */
void
lattice_account_remove_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *state_key,
	const gchar         *shortcode,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	EmojiJob *job;
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	g_return_if_fail(shortcode != NULL);
	if (lattice_remote_ask_internal(self, self, lattice_account_remove_emoji_async, NULL, NULL, cancellable, callback,
	                                user_data, "emotes.remove", "room", 's', room_id, "state_key", 's', state_key,
	                                "shortcode", 's', shortcode, NULL))
		return;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_remove_emoji_async);
	if (!job_start(self, task, room_id, state_key))
		return;
	job = g_task_get_task_data(task);
	job->pack = read_pack(self, job);
	if (job->pack == NULL || !matrix_emote_pack_remove_emote(job->pack, shortcode))
	{
		job_end(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "there is no emoji of that name"));
		return;
	}
	write_pack(task);
}

/**
 * lattice_account_change_emoji_finish:
 * @self: a #LatticeAccount
 * @result: the result
 * @error: return location for a #GError
 *
 * Completes lattice_account_add_emoji_async(),
 * lattice_account_add_emojis_async(), lattice_account_remove_emoji_async(),
 * lattice_account_share_emoji_async() and
 * lattice_account_remove_doubled_emoji_async().
 *
 * Returns: %TRUE when the server has the changed pack
 *
 * Since: 0.67.0
 */
gboolean
lattice_account_change_emoji_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── the user's emoji for everyone in a room ─────────────────────────── */

/* The names of the user's emoji that the room's packs have (@in_room) or
 * have not. */
static gchar **
list_names(
	LatticeAccount *self,
	const gchar    *room_id,
	gboolean        in_room
){
	g_autoptr(GListModel) packs = lattice_account_list_own_emoji(self, room_id);
	g_autoptr(GHashTable) rooms = g_hash_table_new(g_str_hash, g_str_equal);
	GPtrArray *names = g_ptr_array_new();
	guint pass;
	guint i;
	guint k;

	/* the room's first, then the user's looked up among them */
	for (pass = 0; pass < 2 && room_id != NULL && lattice_account_can_publish_room_pack(self, room_id); pass++)
	{
		for (i = 0; i < g_list_model_get_n_items(packs); i++)
		{
			g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
			GListModel *stickers = lattice_sticker_pack_get_stickers(pack);

			if ((lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_ROOM) != (pass == 0))
				continue;
			for (k = 0; k < g_list_model_get_n_items(stickers); k++)
			{
				g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, k);
				const gchar *name = lattice_sticker_get_shortcode(sticker);

				/* the packs, which @packs holds, own the names */
				if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_EMOTICON) == 0 ||
				    lattice_sticker_get_url(sticker) == NULL)
					continue;
				if (pass == 0)
					g_hash_table_add(rooms, (gpointer)name);
				else if (g_hash_table_contains(rooms, name) == in_room)
					g_ptr_array_add(names, g_strdup(name));
			}
		}
	}
	g_ptr_array_add(names, NULL);
	return (gchar **)g_ptr_array_free(names, FALSE);
}

/**
 * lattice_account_list_emoji_to_share:
 * @self: a #LatticeAccount
 * @room_id: (nullable): a room
 *
 * The user's own emoji the room has none of that name of: what
 * lattice_account_share_emoji_async() would give it.  None where the user
 * may not change the room's emoji.
 *
 * Returns: (transfer full) (array zero-terminated=1): their names
 *
 * Since: 0.73.0
 */
gchar **
lattice_account_list_emoji_to_share(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return list_names(self, room_id, FALSE);
}

/**
 * lattice_account_list_doubled_emoji:
 * @self: a #LatticeAccount
 * @room_id: (nullable): a room
 *
 * The names both the user and the room have an emoji of, whether or not
 * the pictures are the same (lattice_account_compare_emoji_async() tells).
 * None where the user may not change the room's emoji.
 *
 * Returns: (transfer full) (array zero-terminated=1): the names
 *
 * Since: 0.73.0
 */
gchar **
lattice_account_list_doubled_emoji(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return list_names(self, room_id, TRUE);
}

/* The emoji of that name in one of the room's packs, with the pack's state
 * key; the one with the picture @url if there is one. */
static MatrixEmote *
find_in_room(
	GHashTable   *packs,
	GPtrArray    *keys,
	const gchar  *shortcode,
	const gchar  *url,
	const gchar **state_key
){
	MatrixEmote *found = NULL;
	guint i;

	for (i = 0; i < keys->len; i++)
	{
		const gchar *key = g_ptr_array_index(keys, i);
		MatrixEmotePack *pack = g_hash_table_lookup(packs, key);
		MatrixEmote *emote = pack != NULL ? matrix_emote_pack_lookup(pack, shortcode) : NULL;

		if (emote == NULL || (matrix_emote_get_usage(emote) & MATRIX_EMOTE_USAGE_EMOTICON) == 0)
			continue;
		if (found == NULL || g_strcmp0(matrix_emote_get_url(emote), url) == 0)
		{
			found = emote;
			*state_key = key;
		}
		if (g_strcmp0(matrix_emote_get_url(emote), url) == 0)
			break;
	}
	return found;
}

/**
 * lattice_account_share_emoji_async: (finish-func change_emoji_finish)
 * @self: a signed-in #LatticeAccount
 * @room_id: the room whose members get the emoji
 * @shortcodes: (nullable) (array zero-terminated=1): which of the user's
 *   own emoji, or %NULL for all
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_change_emoji_finish()
 * @user_data: data for @callback
 *
 * Puts the user's own emoji into the room's default pack beside what is
 * there, in one write, and switches that pack on in every room for the
 * user.  Nothing is uploaded: the pictures are on the server.  A name one
 * of the room's packs has already is left out, and so is one the user has
 * no emoji of; the user keeps their own.
 *
 * %LATTICE_ERROR_NOT_FOUND when that leaves none, %LATTICE_ERROR_DENIED for
 * a room the user may not change, %LATTICE_ERROR_TOO_LARGE when the room
 * cannot hold them all; then nothing is written.
 *
 * Since: 0.73.0
 */
void
lattice_account_share_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar * const *shortcodes,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(MatrixEmotePack) mine = NULL;
	g_autoptr(GHashTable) packs = NULL;
	g_autoptr(GPtrArray) keys = NULL;
	GError *error = NULL;
	EmojiJob *job;
	GTask *task;
	guint added = 0;
	guint i;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	g_return_if_fail(room_id != NULL);
	if (lattice_remote_ask_internal(self, self, lattice_account_share_emoji_async, NULL, NULL, cancellable, callback,
	                                user_data, "emotes.share", "room", 's', room_id, "shortcodes", 'v', shortcodes,
	                                NULL))
		return;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_share_emoji_async);
	if (!job_start(self, task, room_id, NULL))
		return;
	job = g_task_get_task_data(task);
	mine = matrix_client_get_user_emote_pack(job->client);
	keys = g_ptr_array_new_with_free_func(g_free);
	packs = read_room_packs(self, job, keys);
	job->pack = read_pack(self, job);
	if (job->pack == NULL)
		job->pack = matrix_emote_pack_new("Room emoji");
	for (i = 0; mine != NULL && i < g_list_model_get_n_items(G_LIST_MODEL(mine)); i++)
	{
		g_autoptr(MatrixEmote) emote = g_list_model_get_item(G_LIST_MODEL(mine), i);
		const gchar *name = matrix_emote_get_shortcode(emote);
		const gchar *state_key = NULL;

		if ((matrix_emote_get_usage(emote) & MATRIX_EMOTE_USAGE_EMOTICON) == 0 ||
		    (shortcodes != NULL && !g_strv_contains(shortcodes, name)) ||
		    find_in_room(packs, keys, name, NULL, &state_key) != NULL ||
		    /* a sticker there may have the name */
		    matrix_emote_pack_lookup(job->pack, name) != NULL)
			continue;
		if (!matrix_emote_pack_add_emote(job->pack, name, matrix_emote_get_url(emote), matrix_emote_get_body(emote),
		                                 matrix_emote_get_info(emote), MATRIX_EMOTE_USAGE_EMOTICON, &error))
		{
			job_end(task, error);
			return;
		}
		added++;
	}
	if (added == 0)
	{
		job_end(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                                  "this room has all of these emoji already"));
		return;
	}
	g_ptr_array_add(job->enable, g_strdup(""));
	write_pack(task);
}

/* ── emoji the user and the room both have ───────────────────────────── */

static gint64
info_size(
	MatrixEmote *emote
){
	JsonObject *info = matrix_emote_get_info(emote);
	JsonNode *node = info != NULL && json_object_has_member(info, "size") ? json_object_get_member(info, "size") : NULL;

	return node != NULL && JSON_NODE_HOLDS_VALUE(node) ? MAX(json_node_get_int(node), 0) : 0;
}

/* The user's emoji whose names the room has, too; of @shortcodes only, if
 * there are any. */
static GPtrArray *
find_pairs(
	LatticeAccount      *self,
	EmojiJob            *job,
	const gchar * const *shortcodes
){
	GPtrArray *pairs = g_ptr_array_new_with_free_func(emoji_pair_free);
	g_autoptr(MatrixEmotePack) mine = matrix_client_get_user_emote_pack(job->client);
	g_autoptr(GPtrArray) keys = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) packs = read_room_packs(self, job, keys);
	guint i;

	for (i = 0; mine != NULL && i < g_list_model_get_n_items(G_LIST_MODEL(mine)); i++)
	{
		g_autoptr(MatrixEmote) emote = g_list_model_get_item(G_LIST_MODEL(mine), i);
		const gchar *name = matrix_emote_get_shortcode(emote);
		const gchar *state_key = NULL;
		MatrixEmote *rooms;
		EmojiPair *pair;

		if ((matrix_emote_get_usage(emote) & MATRIX_EMOTE_USAGE_EMOTICON) == 0 ||
		    (shortcodes != NULL && !g_strv_contains(shortcodes, name)))
			continue;
		rooms = find_in_room(packs, keys, name, matrix_emote_get_url(emote), &state_key);
		if (rooms == NULL)
			continue;
		pair = g_new0(EmojiPair, 1);
		pair->shortcode = g_strdup(name);
		pair->mine = g_strdup(matrix_emote_get_url(emote));
		pair->rooms = g_strdup(matrix_emote_get_url(rooms));
		pair->state_key = g_strdup(state_key);
		pair->my_size = info_size(emote);
		pair->room_size = info_size(rooms);
		/* ours is a sticker as well, the room's is not: both are needed */
		if ((matrix_emote_get_usage(emote) & ~matrix_emote_get_usage(rooms)) != 0)
		{
			g_free(pair->rooms);
			pair->rooms = NULL;
		}
		g_ptr_array_add(pairs, pair);
	}
	return pairs;
}

/* Every pair is compared: the answer, or the doubled ones go. */
static void
compared(
	GTask *task
){
	EmojiJob *job = g_task_get_task_data(task);
	guint i;

	if (!job->clean)
	{
		Compared *answer = g_new0(Compared, 1);
		GPtrArray *same = g_ptr_array_new();
		GPtrArray *different = g_ptr_array_new();

		for (i = 0; i < job->pairs->len; i++)
		{
			const EmojiPair *pair = g_ptr_array_index(job->pairs, i);

			g_ptr_array_add(pair->same ? same : different, g_strdup(pair->shortcode));
		}
		g_ptr_array_add(same, NULL);
		g_ptr_array_add(different, NULL);
		answer->same = (gchar **)g_ptr_array_free(same, FALSE);
		answer->different = (gchar **)g_ptr_array_free(different, FALSE);
		emoji_state(g_task_get_source_object(task))->saving = FALSE;
		g_task_return_pointer(task, answer, compared_free);
		g_object_unref(task);
		return;
	}
	for (i = 0; i < job->pairs->len; i++)
	{
		const EmojiPair *pair = g_ptr_array_index(job->pairs, i);

		if (pair->same && !g_ptr_array_find_with_equal_func(job->enable, pair->state_key, g_str_equal, NULL))
			g_ptr_array_add(job->enable, g_strdup(pair->state_key));
	}
	enable_next(task);
}

/* The room's packs are on everywhere: the user's copies can go, those that
 * are still what was compared. */
static void
take_out_same(
	GTask *task
){
	LatticeAccount *self = g_task_get_source_object(task);
	EmojiJob *job = g_task_get_task_data(task);
	g_autoptr(GPtrArray) keys = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) packs = read_room_packs(self, job, keys);
	guint removed = 0;
	guint i;

	job->pack = read_pack(self, job);
	for (i = 0; job->pack != NULL && i < job->pairs->len; i++)
	{
		const EmojiPair *pair = g_ptr_array_index(job->pairs, i);
		MatrixEmotePack *room = g_hash_table_lookup(packs, pair->state_key);
		MatrixEmote *mine = matrix_emote_pack_lookup(job->pack, pair->shortcode);
		MatrixEmote *rooms = room != NULL ? matrix_emote_pack_lookup(room, pair->shortcode) : NULL;

		if (pair->same && mine != NULL && rooms != NULL &&
		    g_strcmp0(matrix_emote_get_url(mine), pair->mine) == 0 &&
		    g_strcmp0(matrix_emote_get_url(rooms), pair->rooms) == 0 &&
		    matrix_emote_pack_remove_emote(job->pack, pair->shortcode))
			removed++;
	}
	if (removed == 0)
		job_end(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                                  "none of these emoji is in this room with the same picture"));
	else
		write_pack(task);
}

static void
compare_next(
	GTask *task
);

static void
on_compare_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	EmojiJob *job = g_task_get_task_data(task);
	EmojiPair *pair = g_ptr_array_index(job->pairs, job->at);
	g_autoptr(GBytes) picture = NULL;
	GError *error = NULL;

	picture = matrix_media_manager_download_full_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	if (picture == NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			job_end(task, error);
			return;
		}
		/* what cannot be compared is not known to be the same */
		g_debug("emoji: a picture could not be compared: %s", error->message);
		g_error_free(error);
	}
	else if (pair->picture == NULL)
	{
		pair->picture = g_steal_pointer(&picture);
		matrix_media_manager_download_full_async(MATRIX_MEDIA_MANAGER(source), pair->rooms, COMPARE_MAX,
		                                         g_task_get_cancellable(task), on_compare_fetched, task);
		return;
	}
	else
		pair->same = g_bytes_equal(pair->picture, picture);
	g_clear_pointer(&pair->picture, g_bytes_unref);
	job->at++;
	lattice_account_emit_emoji_progress_internal(g_task_get_source_object(task), job->at, job->pairs->len);
	compare_next(task);
}

/* Compares one pair after the other.  The same file is the same picture and
 * two sizes are two pictures; else both are fetched. */
static void
compare_next(
	GTask *task
){
	EmojiJob *job = g_task_get_task_data(task);

	for (; job->at < job->pairs->len; job->at++)
	{
		EmojiPair *pair = g_ptr_array_index(job->pairs, job->at);

		pair->same = g_strcmp0(pair->mine, pair->rooms) == 0;
		if (pair->same || pair->rooms == NULL ||
		    (pair->my_size > 0 && pair->room_size > 0 && pair->my_size != pair->room_size))
			continue;
		matrix_media_manager_download_full_async(matrix_client_get_media_manager(job->client), pair->mine,
		                                         COMPARE_MAX, g_task_get_cancellable(task), on_compare_fetched, task);
		return;
	}
	compared(task);
}

static gpointer
read_compared(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	Compared *answer = g_new0(Compared, 1);

	(void)task;
	(void)error;
	answer->same = lattice_ipc_get_strv(reply, "same");
	answer->different = lattice_ipc_get_strv(reply, "different");
	if (answer->same == NULL)
		answer->same = g_new0(gchar *, 1);
	if (answer->different == NULL)
		answer->different = g_new0(gchar *, 1);
	return answer;
}

/**
 * lattice_account_compare_emoji_async:
 * @self: a signed-in #LatticeAccount
 * @room_id: the room whose emoji the user's are compared with
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_compare_emoji_finish()
 * @user_data: data for @callback
 *
 * Which of the emoji both the user and the room have
 * (lattice_account_list_doubled_emoji()) are the same picture, byte for
 * byte.  Pictures that were uploaded twice are fetched for it;
 * #LatticeAccount::emoji-progress tells how far it is.  Nothing is
 * changed.
 *
 * Since: 0.73.0
 */
void
lattice_account_compare_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	EmojiJob *job;
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	g_return_if_fail(room_id != NULL);
	if (lattice_remote_ask_internal(self, self, lattice_account_compare_emoji_async, read_compared, compared_free,
	                                cancellable, callback, user_data, "emotes.compare", "room", 's', room_id, NULL))
		return;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_compare_emoji_async);
	if (!job_start(self, task, room_id, NULL))
		return;
	job = g_task_get_task_data(task);
	job->pairs = find_pairs(self, job, NULL);
	compare_next(task);
}

/**
 * lattice_account_compare_emoji_finish:
 * @self: a #LatticeAccount
 * @result: the result
 * @same: (out) (optional) (transfer full) (array zero-terminated=1): the
 *   names whose pictures are the same
 * @different: (out) (optional) (transfer full) (array zero-terminated=1):
 *   the names whose pictures are not, or could not be compared
 * @error: return location for a #GError
 *
 * Completes lattice_account_compare_emoji_async().
 *
 * Returns: %TRUE when they were compared
 *
 * Since: 0.73.0
 */
gboolean
lattice_account_compare_emoji_finish(
	LatticeAccount   *self,
	GAsyncResult     *result,
	gchar          ***same,
	gchar          ***different,
	GError          **error
){
	Compared *answer;

	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	if (same != NULL)
		*same = NULL;
	if (different != NULL)
		*different = NULL;
	answer = g_task_propagate_pointer(G_TASK(result), error);
	if (answer == NULL)
		return FALSE;
	if (same != NULL)
		*same = g_steal_pointer(&answer->same);
	if (different != NULL)
		*different = g_steal_pointer(&answer->different);
	compared_free(answer);
	return TRUE;
}

/**
 * lattice_account_remove_doubled_emoji_async: (finish-func change_emoji_finish)
 * @self: a signed-in #LatticeAccount
 * @room_id: the room that has them, too
 * @shortcodes: (array zero-terminated=1): the names, as
 *   lattice_account_compare_emoji_finish() gave them
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_change_emoji_finish()
 * @user_data: data for @callback
 *
 * Takes the user's own copies of the room's emoji out of the user's pack.
 * The pictures are compared again: one that is not the same any more
 * stays.  Before anything is taken out, the room packs that have them are
 * switched on in every room for the user, who can then still write them
 * everywhere, as long as they are in the room and it keeps them.  When
 * that cannot be done nothing is taken out.
 *
 * %LATTICE_ERROR_NOT_FOUND when none of them is doubled,
 * %LATTICE_ERROR_DENIED for a room the user may not change.
 *
 * Since: 0.73.0
 */
void
lattice_account_remove_doubled_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar * const *shortcodes,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	EmojiJob *job;
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	g_return_if_fail(room_id != NULL);
	g_return_if_fail(shortcodes != NULL);
	if (lattice_remote_ask_internal(self, self, lattice_account_remove_doubled_emoji_async, NULL, NULL, cancellable,
	                                callback, user_data, "emotes.remove_doubled", "room", 's', room_id,
	                                "shortcodes", 'v', shortcodes, NULL))
		return;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_remove_doubled_emoji_async);
	if (!job_start(self, task, room_id, NULL))
		return;
	job = g_task_get_task_data(task);
	job->clean = TRUE;
	job->pairs = find_pairs(self, job, shortcodes);
	compare_next(task);
}
