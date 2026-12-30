/* lattice-account-emoji.c - custom emoji: add pictures, remove one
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
	g_free(job);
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

/*
 * read_pack:
 *
 * The pack as it is now, the caller's own copy, or NULL when there is
 * none.  For a room, what was sent a moment ago counts until the room's
 * state says the same.
 */
static MatrixEmotePack *
read_pack(
	LatticeAccount *account,
	EmojiJob       *job
){
	EmojiState *st = emoji_state(account);
	g_autoptr(GListModel) packs = NULL;
	g_autoptr(MatrixEmotePack) found = NULL;
	g_autofree gchar *key = NULL;
	MatrixRoom *room;
	Sent *sent;
	guint i;

	if (job->room_id == NULL)
		return matrix_client_get_user_emote_pack(job->client);
	room = job_room(job);
	packs = room != NULL ? matrix_room_get_emote_packs(room) : NULL;
	for (i = 0; packs != NULL && found == NULL && i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(MatrixEmotePack) pack = g_list_model_get_item(packs, i);
		const gchar *state_key = matrix_emote_pack_get_state_key(pack);

		if (strcmp(state_key != NULL ? state_key : "", job->state_key) == 0)
			found = g_steal_pointer(&pack);
	}
	key = g_strconcat(job->room_id, "\n", job->state_key, NULL);
	sent = g_hash_table_lookup(st->sent, key);
	if (sent != NULL && g_get_monotonic_time() < sent->until && (found == NULL || !same_pack(found, sent->pack)))
	{
		g_autoptr(JsonObject) content = matrix_emote_pack_to_json(sent->pack);

		return matrix_emote_pack_new_from_json(content, NULL);
	}
	g_hash_table_remove(st->sent, key);
	return g_steal_pointer(&found);
}

static void
on_pack_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	EmojiJob *job = g_task_get_task_data(task);
	GError *error = NULL;

	if (job->room_id == NULL)
		(void)matrix_client_set_user_emote_pack_finish(MATRIX_CLIENT(source), result, &error);
	else if (matrix_room_set_emote_pack_finish(MATRIX_ROOM(source), result, &error))
	{
		Sent *sent = g_new0(Sent, 1);

		sent->pack = g_object_ref(job->pack);
		sent->until = g_get_monotonic_time() + SENT_FOR_US;
		g_hash_table_replace(emoji_state(g_task_get_source_object(task))->sent,
		                     g_strconcat(job->room_id, "\n", job->state_key, NULL), sent);
	}
	job_end(task, error);
}

static void
write_pack(
	GTask *task
){
	EmojiJob *job = g_task_get_task_data(task);
	MatrixRoom *room;

	if (job->room_id == NULL)
	{
		matrix_client_set_user_emote_pack_async(job->client, job->pack, g_task_get_cancellable(task),
		                                        on_pack_written, task);
		return;
	}
	room = job_room(job);
	if (room == NULL)
		job_end(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the room is gone"));
	else
		matrix_room_set_emote_pack_async(room, job->state_key, job->pack, g_task_get_cancellable(task),
		                                 on_pack_written, task);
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
	g_task_set_task_data(task, job, emoji_job_free);
	return TRUE;
}

/**
 * lattice_account_list_own_emoji:
 * @self: a #LatticeAccount
 * @room_id: (nullable): the room being written in, or %NULL
 *
 * The packs whose emoji the user may change here: their own, and the
 * room's when lattice_account_can_publish_room_pack() allows it.  Unlike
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
 * what is there.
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
 * lattice_account_add_emojis_async() and
 * lattice_account_remove_emoji_async().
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
