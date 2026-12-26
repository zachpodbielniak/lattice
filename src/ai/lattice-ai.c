/* lattice-ai.c - LatticeAi: the AI features
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One request runs in three steps, all on the main context and none of
 * them blocking it:
 *
 *   check    the library's gate, which no frontend can skip: AI on, the
 *            feature allowed for the room's kind, the destination agreed
 *            to (lattice-ai-policy.c);
 *   gather   what the feature works on, read from the search index over
 *            LQL (a message, its thread, a time range, every unread room)
 *            or handed in (a draft, a question, an image, a file), media
 *            transcribed locally in a private directory that is wiped
 *            afterwards;
 *   ask      one call to the backend (ai-glib by default) with the
 *            feature's system prompt and the material fenced as data, the
 *            answer cleaned before anyone sees it.
 *
 * Nothing is ever sent to a room: every answer is shown to the user, who
 * copies it, inserts it into the composer or captures it.
 */

#include "lattice.h"
#include "ai/lattice-ai-private.h"
#include "account/lattice-account-private.h"
#include "media/lattice-video.h"

#include <string.h>

/* the account name AI keys are kept under in the secret store */
#define AI_SECRET_ACCOUNT "lattice-ai"
/* the longest API key accepted */
#define AI_KEY_MAX_BYTES (4096)
/* how long a provider's model list is reused */
#define MODEL_CACHE_USEC (5 * G_TIME_SPAN_MINUTE)
/* at most this many unread messages of one room go into a catch-up */
#define CATCH_UP_PER_ROOM (60)
/* at most this many rooms go into a catch-up */
#define CATCH_UP_ROOMS (40)
/* the largest image sent for a description */
#define IMAGE_MAX_BYTES (20 * 1024 * 1024)
/* the largest media file downloaded for a transcription */
#define MEDIA_MAX_BYTES (2u * 1024u * 1024u * 1024u)

/* ── LatticeAiRequest ────────────────────────────────────────────────── */

struct _LatticeAiRequest
{
	gatomicrefcount   ref_count;
	LatticeAiFeature  feature;
	gchar            *room_id;
	gchar            *event_id;
	gint64            from_ms;
	gint64            until_ms;
	gchar            *text;
	LatticeAiTone     tone;
	gchar            *link;
	gchar            *file;
	GBytes           *image;
	gchar            *image_mimetype;
	gboolean          encrypted;
	gboolean          encrypted_set;
	gchar            *owned_dir;   /* wiped when the request goes (a call recording's) */
};

G_DEFINE_BOXED_TYPE(LatticeAiRequest, lattice_ai_request, lattice_ai_request_ref, lattice_ai_request_unref)

/**
 * lattice_ai_request_new:
 * @feature: what to do
 *
 * A request for lattice_ai_run_async().  What it needs depends on the
 * feature: a room and an event (summarize, action items, media, describe
 * image), a room and a range (summarize range), text (rephrase, ask
 * history, triage), a file (call notes, a media file), or nothing at all
 * (catch up).
 *
 * Returns: (transfer full): a new request
 */
LatticeAiRequest *
lattice_ai_request_new(
	LatticeAiFeature feature
){
	LatticeAiRequest *self = g_new0(LatticeAiRequest, 1);

	g_atomic_ref_count_init(&self->ref_count);
	self->feature = feature;
	return self;
}

/**
 * lattice_ai_request_ref:
 * @self: a #LatticeAiRequest
 *
 * Returns: (transfer full): @self
 */
LatticeAiRequest *
lattice_ai_request_ref(
	LatticeAiRequest *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_ref_count_inc(&self->ref_count);
	return self;
}

/**
 * lattice_ai_request_unref:
 * @self: (transfer full): a #LatticeAiRequest
 */
void
lattice_ai_request_unref(
	LatticeAiRequest *self
){
	if (self == NULL || !g_atomic_ref_count_dec(&self->ref_count))
		return;
	g_free(self->room_id);
	g_free(self->event_id);
	g_free(self->text);
	g_free(self->link);
	g_free(self->file);
	g_clear_pointer(&self->image, g_bytes_unref);
	g_free(self->image_mimetype);
	/* the material was ours alone: gone with the request, whatever became of it */
	if (self->owned_dir != NULL)
		lattice_file_wipe_dir_async(self->owned_dir, NULL, NULL, NULL);
	g_free(self->owned_dir);
	g_free(self);
}

/**
 * lattice_ai_request_get_feature:
 * @self: a #LatticeAiRequest
 *
 * Returns: the feature
 */
LatticeAiFeature
lattice_ai_request_get_feature(
	LatticeAiRequest *self
){
	g_return_val_if_fail(self != NULL, LATTICE_AI_FEATURE_SUMMARIZE);
	return self->feature;
}

/**
 * lattice_ai_request_set_room_id:
 * @self: a #LatticeAiRequest
 * @room_id: (nullable): the room
 */
void
lattice_ai_request_set_room_id(
	LatticeAiRequest *self,
	const gchar      *room_id
){
	g_return_if_fail(self != NULL);
	g_free(self->room_id);
	self->room_id = g_strdup(room_id);
}

/**
 * lattice_ai_request_get_room_id:
 * @self: a #LatticeAiRequest
 *
 * Returns: (transfer none) (nullable): the room
 */
const gchar *
lattice_ai_request_get_room_id(
	LatticeAiRequest *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->room_id;
}

/**
 * lattice_ai_request_set_event_id:
 * @self: a #LatticeAiRequest
 * @event_id: (nullable): the message
 */
void
lattice_ai_request_set_event_id(
	LatticeAiRequest *self,
	const gchar      *event_id
){
	g_return_if_fail(self != NULL);
	g_free(self->event_id);
	self->event_id = g_strdup(event_id);
}

/**
 * lattice_ai_request_get_event_id:
 * @self: a #LatticeAiRequest
 *
 * Returns: (transfer none) (nullable): the message
 */
const gchar *
lattice_ai_request_get_event_id(
	LatticeAiRequest *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->event_id;
}

/**
 * lattice_ai_request_set_range:
 * @self: a #LatticeAiRequest
 * @from_ms: the start, in ms since the epoch (included)
 * @until_ms: the end, in ms since the epoch (excluded); 0 for now
 */
void
lattice_ai_request_set_range(
	LatticeAiRequest *self,
	gint64            from_ms,
	gint64            until_ms
){
	g_return_if_fail(self != NULL);
	self->from_ms = from_ms;
	self->until_ms = until_ms;
}

/**
 * lattice_ai_request_set_text:
 * @self: a #LatticeAiRequest
 * @text: (nullable): the draft, the question or the message to triage
 */
void
lattice_ai_request_set_text(
	LatticeAiRequest *self,
	const gchar      *text
){
	g_return_if_fail(self != NULL);
	g_free(self->text);
	self->text = g_strdup(text);
}

/**
 * lattice_ai_request_get_text:
 * @self: a #LatticeAiRequest
 *
 * Returns: (transfer none) (nullable): the text
 */
const gchar *
lattice_ai_request_get_text(
	LatticeAiRequest *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->text;
}

/**
 * lattice_ai_request_set_tone:
 * @self: a #LatticeAiRequest
 * @tone: how to rephrase
 */
void
lattice_ai_request_set_tone(
	LatticeAiRequest *self,
	LatticeAiTone     tone
){
	g_return_if_fail(self != NULL);
	self->tone = tone;
}

/**
 * lattice_ai_request_set_link:
 * @self: a #LatticeAiRequest
 * @url: (nullable): a video page to summarize (fetched with yt-dlp)
 */
void
lattice_ai_request_set_link(
	LatticeAiRequest *self,
	const gchar      *url
){
	g_return_if_fail(self != NULL);
	g_free(self->link);
	self->link = g_strdup(url);
}

/**
 * lattice_ai_request_set_file:
 * @self: a #LatticeAiRequest
 * @path: (nullable): a local audio or video file, by its full path
 */
void
lattice_ai_request_set_file(
	LatticeAiRequest *self,
	const gchar      *path
){
	g_return_if_fail(self != NULL);
	g_free(self->file);
	self->file = g_strdup(path);
}

/**
 * lattice_ai_request_set_owned_dir:
 * @self: a #LatticeAiRequest
 * @dir: (nullable) (transfer none): a private directory (from
 *   lattice_file_make_private_dir()) holding the request's file
 *
 * Hands @dir to the request: it is wiped when the last reference to the
 * request goes -- answered, failed, cancelled or never agreed to.  A
 * call recording made for call notes is passed this way.
 */
void
lattice_ai_request_set_owned_dir(
	LatticeAiRequest *self,
	const gchar      *dir
){
	g_return_if_fail(self != NULL);
	g_free(self->owned_dir);
	self->owned_dir = g_strdup(dir);
}

/**
 * lattice_ai_request_set_image:
 * @self: a #LatticeAiRequest
 * @bytes: (nullable): an image to describe (one about to be sent)
 * @mimetype: (nullable): its type
 */
void
lattice_ai_request_set_image(
	LatticeAiRequest *self,
	GBytes           *bytes,
	const gchar      *mimetype
){
	g_return_if_fail(self != NULL);
	g_clear_pointer(&self->image, g_bytes_unref);
	g_free(self->image_mimetype);
	self->image = bytes != NULL ? g_bytes_ref(bytes) : NULL;
	self->image_mimetype = g_strdup(mimetype);
}

/**
 * lattice_ai_request_set_encrypted:
 * @self: a #LatticeAiRequest
 * @encrypted: whether to treat the material as an encrypted room's
 *
 * Says which room kind's rules and model apply when there is no room
 * (a file, a question asked from the dashboard).  A room's own state
 * always wins when the request names one, and asking for encrypted is
 * the only override that can ever apply to a room: a request cannot make
 * an encrypted room count as unencrypted.
 */
void
lattice_ai_request_set_encrypted(
	LatticeAiRequest *self,
	gboolean          encrypted
){
	g_return_if_fail(self != NULL);
	self->encrypted = encrypted;
	self->encrypted_set = TRUE;
}

/* ── LatticeAiResult ─────────────────────────────────────────────────── */

struct _LatticeAiResult
{
	gatomicrefcount   ref_count;
	LatticeAiFeature  feature;
	gchar            *text;
	gchar            *provider;
	gchar            *model;
	gboolean          remote;
	gchar            *room_id;
	gchar            *event_id;
	gchar            *lql;
	gchar            *transcript;
	gchar            *notice;
	guint             n_messages;
};

G_DEFINE_BOXED_TYPE(LatticeAiResult, lattice_ai_result, lattice_ai_result_ref, lattice_ai_result_unref)

/**
 * lattice_ai_result_ref:
 * @self: a #LatticeAiResult
 *
 * Returns: (transfer full): @self
 */
LatticeAiResult *
lattice_ai_result_ref(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_ref_count_inc(&self->ref_count);
	return self;
}

/**
 * lattice_ai_result_unref:
 * @self: (transfer full): a #LatticeAiResult
 */
void
lattice_ai_result_unref(
	LatticeAiResult *self
){
	if (self == NULL || !g_atomic_ref_count_dec(&self->ref_count))
		return;
	g_free(self->text);
	g_free(self->provider);
	g_free(self->model);
	g_free(self->room_id);
	g_free(self->event_id);
	g_free(self->lql);
	g_free(self->transcript);
	g_free(self->notice);
	g_free(self);
}

/**
 * lattice_ai_result_get_feature:
 * @self: a #LatticeAiResult
 *
 * Returns: the feature that made it
 */
LatticeAiFeature
lattice_ai_result_get_feature(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, LATTICE_AI_FEATURE_SUMMARIZE);
	return self->feature;
}

/**
 * lattice_ai_result_get_text:
 * @self: a #LatticeAiResult
 *
 * The answer as plain text: no escape sequences or control characters.
 * Show it as text, never as markup.  For triage: "reply", "spam",
 * "reply,spam" or "".
 *
 * Returns: (transfer none): the answer
 */
const gchar *
lattice_ai_result_get_text(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->text;
}

/**
 * lattice_ai_result_get_provider:
 * @self: a #LatticeAiResult
 *
 * Returns: (transfer none): the provider that answered
 */
const gchar *
lattice_ai_result_get_provider(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->provider;
}

/**
 * lattice_ai_result_get_model:
 * @self: a #LatticeAiResult
 *
 * Returns: (transfer none): the model that answered ("" for the provider's default)
 */
const gchar *
lattice_ai_result_get_model(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->model;
}

/**
 * lattice_ai_result_get_remote:
 * @self: a #LatticeAiResult
 *
 * Returns: whether the material left this computer to make it
 */
gboolean
lattice_ai_result_get_remote(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->remote;
}

/**
 * lattice_ai_result_get_room_id:
 * @self: a #LatticeAiResult
 *
 * Returns: (transfer none) (nullable): the room it is about
 */
const gchar *
lattice_ai_result_get_room_id(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->room_id;
}

/**
 * lattice_ai_result_get_event_id:
 * @self: a #LatticeAiResult
 *
 * Returns: (transfer none) (nullable): the message it is about
 */
const gchar *
lattice_ai_result_get_event_id(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->event_id;
}

/**
 * lattice_ai_result_get_lql:
 * @self: a #LatticeAiResult
 *
 * For %LATTICE_AI_FEATURE_ASK_HISTORY: the query, checked to be valid
 * LQL, for the query pane.  It has not been run.
 *
 * Returns: (transfer none) (nullable): the query
 */
const gchar *
lattice_ai_result_get_lql(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->lql;
}

/**
 * lattice_ai_result_get_transcript:
 * @self: a #LatticeAiResult
 *
 * For media summaries and call notes: the local transcript the summary
 * was made from.
 *
 * Returns: (transfer none) (nullable): the transcript
 */
const gchar *
lattice_ai_result_get_transcript(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->transcript;
}

/**
 * lattice_ai_result_get_notice:
 * @self: a #LatticeAiResult
 *
 * Something the reader should know about how the answer was made: a
 * thread cut to its newest messages, rooms left out of a catch-up.
 *
 * Returns: (transfer none) (nullable): the notice
 */
const gchar *
lattice_ai_result_get_notice(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->notice;
}

/**
 * lattice_ai_result_get_n_messages:
 * @self: a #LatticeAiResult
 *
 * Returns: how many messages went to the model
 */
guint
lattice_ai_result_get_n_messages(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->n_messages;
}

/**
 * lattice_ai_result_describe_source:
 * @self: a #LatticeAiResult
 *
 * A line for the result's header: "via Ollama · gpt-oss:20b (local)",
 * "via Claude (Anthropic) · claude-sonnet-4-5 (remote)".
 *
 * Returns: (transfer full): the line
 */
gchar *
lattice_ai_result_describe_source(
	LatticeAiResult *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return g_strdup_printf("via %s · %s (%s)", lattice_ai_provider_label(self->provider),
	                       self->model != NULL && *self->model != '\0' ? self->model : "default model",
	                       self->remote ? "remote" : "local");
}

/* ── LatticeAi ───────────────────────────────────────────────────────── */

typedef struct
{
	GStrv  names;
	gint64 when;
} ModelCache;

static void
model_cache_free(
	gpointer data
){
	ModelCache *cache = data;

	g_strfreev(cache->names);
	g_free(cache);
}

static void
free_key(
	gpointer data
){
	gchar *key = data;

	if (key != NULL)
		explicit_bzero(key, strlen(key));
	g_free(key);
}

struct _LatticeAi
{
	GObject           parent_instance;
	LatticeApp       *app;       /* weak */
	LatticeConfig    *config;
	LatticeAiBackend *backend;   /* NULL: none (AI=0 and none given) */
	GHashTable       *keys;      /* provider -> API key, read from the store */
	GHashTable       *models;    /* "provider@server" -> ModelCache */
	LatticeAiResult  *last_catch_up;     /* in memory only */
	gint64            last_catch_up_at;  /* real time, µs */
};

G_DEFINE_FINAL_TYPE(LatticeAi, lattice_ai, G_TYPE_OBJECT)

enum
{
	SIGNAL_DELTA,
	SIGNAL_CAUGHT_UP,
	N_AI_SIGNALS
};

static guint ai_signals[N_AI_SIGNALS];

/* the newest "what did I miss" digest, kept in memory for the dashboard */
static void
keep_catch_up(
	LatticeAi       *self,
	LatticeAiResult *result
){
	g_clear_pointer(&self->last_catch_up, lattice_ai_result_unref);
	self->last_catch_up = lattice_ai_result_ref(result);
	self->last_catch_up_at = g_get_real_time();
	g_signal_emit(self, ai_signals[SIGNAL_CAUGHT_UP], 0);
}

static void
lattice_ai_dispose(
	GObject *object
){
	LatticeAi *self = LATTICE_AI(object);

	if (self->app != NULL)
	{
		g_object_remove_weak_pointer(G_OBJECT(self->app), (gpointer *)&self->app);
		self->app = NULL;
	}
	g_clear_object(&self->backend);
	g_clear_object(&self->config);
	g_clear_pointer(&self->last_catch_up, lattice_ai_result_unref);
	G_OBJECT_CLASS(lattice_ai_parent_class)->dispose(object);
}

static void
lattice_ai_finalize(
	GObject *object
){
	LatticeAi *self = LATTICE_AI(object);

	g_hash_table_unref(self->keys);
	g_hash_table_unref(self->models);
	G_OBJECT_CLASS(lattice_ai_parent_class)->finalize(object);
}

static void
lattice_ai_class_init(
	LatticeAiClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_ai_dispose;
	object_class->finalize = lattice_ai_finalize;

	/**
	 * LatticeAi::delta:
	 * @self: the #LatticeAi
	 * @request: the request being answered
	 * @text: the next piece of the answer, as the model writes it (control
	 *   characters and escape sequences removed)
	 *
	 * A streamed answer arriving.  The whole, cleaned answer is in the
	 * #LatticeAiResult; a frontend shows the pieces meanwhile, as text.
	 */
	ai_signals[SIGNAL_DELTA] = g_signal_new("delta", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                        NULL, G_TYPE_NONE, 2, LATTICE_TYPE_AI_REQUEST, G_TYPE_STRING);
	/**
	 * LatticeAi::caught-up:
	 * @self: the #LatticeAi
	 *
	 * A "what did I miss" digest finished; lattice_ai_get_last_catch_up()
	 * has it (the ai.catch_up dashboard widget shows it).
	 */
	ai_signals[SIGNAL_CAUGHT_UP] = g_signal_new("caught-up", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                            NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_ai_init(
	LatticeAi *self
){
	self->keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, free_key);
	self->models = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, model_cache_free);
}

/**
 * lattice_ai_new:
 * @app: (nullable): the app whose rooms and search index it reads
 * @config: the config (ai.*)
 *
 * Usually reached through lattice_app_get_ai().  The backend is ai-glib's
 * in a build with AI=1, and none otherwise (see lattice_ai_set_backend()).
 *
 * Returns: (transfer full): a new #LatticeAi
 */
LatticeAi *
lattice_ai_new(
	LatticeApp    *app,
	LatticeConfig *config
){
	LatticeAi *self;

	g_return_val_if_fail(app == NULL || LATTICE_IS_APP(app), NULL);
	g_return_val_if_fail(LATTICE_IS_CONFIG(config), NULL);

	self = g_object_new(LATTICE_TYPE_AI, NULL);
	self->config = g_object_ref(config);
	self->backend = lattice_ai_backend_new_default();
	if (app != NULL)
	{
		self->app = app;
		g_object_add_weak_pointer(G_OBJECT(app), (gpointer *)&self->app);
	}
	return self;
}

/**
 * lattice_ai_set_backend:
 * @self: a #LatticeAi
 * @backend: (nullable): what to ask models through, or %NULL for none
 *
 * Replaces the backend (ai-glib's by default).  Tests give one that
 * records what it is asked; an embedder can give its own.
 */
void
lattice_ai_set_backend(
	LatticeAi        *self,
	LatticeAiBackend *backend
){
	g_return_if_fail(LATTICE_IS_AI(self));
	g_return_if_fail(backend == NULL || LATTICE_IS_AI_BACKEND(backend));
	g_set_object(&self->backend, backend);
	g_hash_table_remove_all(self->models);
}

/**
 * lattice_ai_get_backend:
 * @self: a #LatticeAi
 *
 * Returns: (transfer none) (nullable): the backend
 */
LatticeAiBackend *
lattice_ai_get_backend(
	LatticeAi *self
){
	g_return_val_if_fail(LATTICE_IS_AI(self), NULL);
	return self->backend;
}

/**
 * lattice_ai_get_enabled:
 * @self: a #LatticeAi
 *
 * Returns: whether ai.enabled is on and there is a backend to ask
 */
gboolean
lattice_ai_get_enabled(
	LatticeAi *self
){
	g_return_val_if_fail(LATTICE_IS_AI(self), FALSE);
	return self->backend != NULL && lattice_config_get_boolean(self->config, "ai.enabled");
}

/**
 * lattice_ai_feature_allowed:
 * @self: a #LatticeAi
 * @feature: the feature
 * @encrypted: the room kind
 *
 * Whether @feature is offered in rooms of that kind: there is a backend,
 * ai.enabled is on and the feature's switch for the kind is on.  A
 * frontend shows an AI action only when this is %TRUE; the library
 * refuses it anyway when it is not.
 *
 * Returns: %TRUE when allowed
 */
gboolean
lattice_ai_feature_allowed(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	g_return_val_if_fail(LATTICE_IS_AI(self), FALSE);
	return self->backend != NULL && lattice_ai_policy_allowed(self->config, feature, encrypted);
}

/* the kind of @room_id: encrypted when the room says so (or is unknown
 * while @fallback says so) */
static gboolean
room_is_encrypted(
	LatticeAi   *self,
	const gchar *room_id,
	gboolean     fallback
){
	LatticeRoom *room;

	if (room_id == NULL || self->app == NULL)
		return fallback;
	room = lattice_app_get_room(self->app, room_id);
	if (room == NULL)
		return fallback;
	/* the room, or the room list, saying encrypted is enough: encryption only ever turns on */
	{
		LatticeRoomListItem *item = lattice_room_list_model_lookup(lattice_app_get_rooms(self->app), room_id);

		if (item != NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
			return TRUE;
	}
	return lattice_room_get_encrypted(room) || fallback;
}

/**
 * lattice_ai_feature_allowed_in_room:
 * @self: a #LatticeAi
 * @feature: the feature
 * @room_id: the room
 *
 * lattice_ai_feature_allowed() for @room_id's kind.  An unknown room is
 * judged as encrypted, the stricter kind.
 *
 * Returns: %TRUE when allowed
 */
gboolean
lattice_ai_feature_allowed_in_room(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	const gchar      *room_id
){
	g_return_val_if_fail(LATTICE_IS_AI(self), FALSE);
	return lattice_ai_feature_allowed(self, feature, room_is_encrypted(self, room_id, self->app == NULL ||
	                                  lattice_app_get_room(self->app, room_id) == NULL));
}

/* a call for @profile with the config's bounds */
static LatticeAiCall *
call_for(
	LatticeAi              *self,
	const LatticeAiProfile *profile
){
	LatticeAiCall *call = lattice_ai_call_new(profile->provider, profile->model, profile->effort,
	                                          profile->base_url);

	lattice_ai_call_set_max_tokens(call, (gint)lattice_config_get_int(self->config, "ai.max_output_tokens"));
	lattice_ai_call_set_timeout(call, (guint)lattice_config_get_int(self->config, "ai.timeout"));
	if (!lattice_ai_profile_is_local(profile))
	{
		g_autofree gchar *proxy = lattice_config_get_string(self->config, "matrix.proxy");

		lattice_ai_call_set_proxy(call, proxy);
	}
	return call;
}

/* whether @profile keeps to matrix.proxy, as the rest of lattice does */
static gboolean
check_proxy(
	LatticeAi               *self,
	const LatticeAiProfile  *profile,
	GError                 **error
){
	g_autofree gchar *proxy = lattice_config_get_string(self->config, "matrix.proxy");

	return lattice_ai_profile_check_proxy(profile, proxy, error);
}

/* whether @profile is local: the policy's reading of the URL, and the
 * backend's own when it has one; both have to agree */
static gboolean
profile_is_local(
	LatticeAi              *self,
	const LatticeAiProfile *profile
){
	g_autoptr(LatticeAiCall) call = NULL;

	if (!lattice_ai_profile_is_local(profile))
		return FALSE;
	if (self->backend == NULL)
		return TRUE;
	call = call_for(self, profile);
	return lattice_ai_backend_is_local(self->backend, call);
}

/**
 * lattice_ai_is_remote:
 * @self: a #LatticeAi
 * @feature: the feature
 * @encrypted: the room kind
 *
 * Returns: whether @feature sends material off this computer in rooms of
 *   that kind
 */
gboolean
lattice_ai_is_remote(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	g_autoptr(LatticeAiProfile) profile = NULL;

	g_return_val_if_fail(LATTICE_IS_AI(self), TRUE);
	profile = lattice_ai_profile_resolve(self->config, feature, encrypted);
	return !profile_is_local(self, profile);
}

/**
 * lattice_ai_describe_destination:
 * @self: a #LatticeAi
 * @feature: the feature
 * @encrypted: the room kind
 *
 * Where @feature's material goes, for a menu or a header: "Ollama ·
 * gpt-oss:20b (local)".
 *
 * Returns: (transfer full): the description
 */
gchar *
lattice_ai_describe_destination(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	g_autoptr(LatticeAiProfile) profile = NULL;

	g_return_val_if_fail(LATTICE_IS_AI(self), NULL);
	profile = lattice_ai_profile_resolve(self->config, feature, encrypted);
	return g_strdup_printf("%s · %s (%s)", lattice_ai_provider_label(profile->provider),
	                       *profile->model != '\0' ? profile->model : "default model",
	                       profile_is_local(self, profile) ? "local" : "remote");
}

/**
 * lattice_ai_get_confirmation:
 * @self: a #LatticeAi
 * @feature: the feature
 * @encrypted: the room kind
 *
 * What still has to be agreed to before @feature runs in rooms of that
 * kind, or %NULL when nothing does.
 *
 * Returns: (transfer full) (nullable): the confirmation
 */
LatticeAiConfirmation *
lattice_ai_get_confirmation(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	g_return_val_if_fail(LATTICE_IS_AI(self), NULL);
	return lattice_ai_policy_confirmation(self->config, feature, encrypted);
}

/* the room kind a request runs under: the room's, the request's own
 * "encrypted" (which can only make it stricter), unencrypted otherwise */
static gboolean
request_encrypted(
	LatticeAi        *self,
	LatticeAiRequest *request
){
	gboolean asked = request->encrypted_set && request->encrypted;

	if (request->room_id != NULL)
	{
		/* a room this device does not know is judged the stricter way */
		if (self->app == NULL || lattice_app_get_room(self->app, request->room_id) == NULL)
			return request->encrypted_set ? request->encrypted : TRUE;
		return room_is_encrypted(self, request->room_id, asked);
	}
	return asked;
}

/*
 * check_kind:
 *
 * The gate for one room kind: a backend, the feature allowed, the
 * destination agreed to, and usable by the backend.
 */
static gboolean
check_kind(
	LatticeAi         *self,
	LatticeAiFeature   feature,
	gboolean           encrypted,
	GError           **error
){
	g_autoptr(LatticeAiConfirmation) pending = NULL;
	g_autoptr(LatticeAiProfile) profile = NULL;

	if (self->backend == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "this lattice was built without AI (make AI=1)");
		return FALSE;
	}
	if (!lattice_config_get_boolean(self->config, "ai.enabled"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "AI is off: turn on ai.enabled in Preferences > AI");
		return FALSE;
	}
	if (!lattice_ai_policy_allowed(self->config, feature, encrypted))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "%s is not allowed in %s rooms (ai.features.%s.%s)",
		            lattice_ai_feature_get_label(feature), encrypted ? "encrypted" : "unencrypted",
		            lattice_ai_feature_get_key(feature), encrypted ? "encrypted" : "unencrypted");
		return FALSE;
	}
	/* before the question: agreeing would not help */
	profile = lattice_ai_profile_resolve(self->config, feature, encrypted);
	if (!check_proxy(self, profile, error))
		return FALSE;
	pending = lattice_ai_policy_confirmation(self->config, feature, encrypted);
	if (pending != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION, "%s",
		            lattice_ai_confirmation_get_heading(pending, 0));
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_ai_get_pending_confirmation:
 * @self: a #LatticeAi
 * @request: the request that was refused with
 *   %LATTICE_ERROR_NEEDS_CONFIRMATION
 *
 * What to ask before @request can run: show its steps, and if every one
 * is accepted, lattice_ai_confirmation_accept() and run again.  A
 * catch-up over both room kinds may need two, one after the other.
 *
 * Returns: (transfer full) (nullable): the confirmation, or %NULL when
 *   none is pending
 */
LatticeAiConfirmation *
lattice_ai_get_pending_confirmation(
	LatticeAi        *self,
	LatticeAiRequest *request
){
	gboolean encrypted;

	g_return_val_if_fail(LATTICE_IS_AI(self), NULL);
	g_return_val_if_fail(request != NULL, NULL);

	if (request->feature == LATTICE_AI_FEATURE_CATCH_UP)
	{
		LatticeAiConfirmation *c = NULL;

		if (lattice_ai_policy_allowed(self->config, request->feature, FALSE))
			c = lattice_ai_policy_confirmation(self->config, request->feature, FALSE);
		if (c == NULL && lattice_ai_policy_allowed(self->config, request->feature, TRUE))
			c = lattice_ai_policy_confirmation(self->config, request->feature, TRUE);
		return c;
	}
	encrypted = request_encrypted(self, request);
	if (!lattice_ai_policy_allowed(self->config, request->feature, encrypted))
		return NULL;
	return lattice_ai_policy_confirmation(self->config, request->feature, encrypted);
}

/**
 * lattice_ai_check:
 * @self: a #LatticeAi
 * @request: the request
 * @error: return location for a #GError
 *
 * The gate lattice_ai_run_async() applies first, for a frontend that
 * wants to know before it gathers anything (a dialog of its own).
 * Refusals: %LATTICE_ERROR_NOT_SUPPORTED (no AI in this build),
 * %LATTICE_ERROR_DENIED (AI off, or the feature not allowed in the
 * room's kind), %LATTICE_ERROR_NEEDS_CONFIRMATION (see
 * lattice_ai_get_pending_confirmation()).
 *
 * Returns: %TRUE when @request may run
 */
gboolean
lattice_ai_check(
	LatticeAi         *self,
	LatticeAiRequest  *request,
	GError           **error
){
	g_return_val_if_fail(LATTICE_IS_AI(self), FALSE);
	g_return_val_if_fail(request != NULL, FALSE);

	if ((guint)request->feature >= LATTICE_AI_N_FEATURES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "unknown AI feature");
		return FALSE;
	}
	if (request->feature == LATTICE_AI_FEATURE_CATCH_UP)
	{
		g_autoptr(GError) plain = NULL;

		/* a catch-up runs for each kind that is allowed; one is enough */
		if (check_kind(self, request->feature, FALSE, &plain))
		{
			/* an encrypted kind allowed but not agreed to is asked about too */
			if (lattice_ai_policy_allowed(self->config, request->feature, TRUE))
				return check_kind(self, request->feature, TRUE, error);
			return TRUE;
		}
		if (g_error_matches(plain, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) ||
		    g_error_matches(plain, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED) ||
		    !lattice_ai_policy_allowed(self->config, request->feature, TRUE))
		{
			g_propagate_error(error, g_steal_pointer(&plain));
			return FALSE;
		}
		return check_kind(self, request->feature, TRUE, error);
	}
	return check_kind(self, request->feature, request_encrypted(self, request), error);
}

/* ── API keys ────────────────────────────────────────────────────────── */

static MatrixSecretStore *
secret_store(
	LatticeAi *self
){
	LatticeAccountManager *accounts;

	if (self->app == NULL)
		return NULL;
	accounts = lattice_app_get_accounts(self->app);
	return accounts != NULL ? lattice_account_manager_open_secret_store_internal(accounts) : NULL;
}

static void
on_key_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	if (g_task_get_task_data(task) != NULL)
		ok = matrix_secret_store_store_finish(MATRIX_SECRET_STORE(source), result, &error);
	else
		ok = matrix_secret_store_clear_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (!ok)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_boolean(task, TRUE);
}

/**
 * lattice_ai_set_api_key_async:
 * @self: a #LatticeAi
 * @provider: the provider ("claude", "openai", "gemini", "grok")
 * @api_key: (nullable): the key, or %NULL / "" to forget it
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when it is stored
 * @user_data: data for @callback
 *
 * Keeps a provider's API key in lattice's secret store (never in the
 * config).  It is read back only when a request goes to that provider.
 * The caller should wipe its own copy.
 */
void
lattice_ai_set_api_key_async(
	LatticeAi           *self,
	const gchar         *provider,
	const gchar         *api_key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	MatrixSecretStore *store;

	g_return_if_fail(LATTICE_IS_AI(self));
	g_return_if_fail(provider != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_ai_set_api_key_async);
	if (!lattice_ai_provider_needs_key(provider))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "%s takes no API key", lattice_ai_provider_label(provider));
		return;
	}
	if (api_key != NULL && strlen(api_key) > AI_KEY_MAX_BYTES)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the key is too long");
		return;
	}
	store = secret_store(self);
	if (store == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                        "lattice's secret store is locked: unlock lattice first");
		return;
	}
	g_hash_table_remove(self->keys, provider);
	if (api_key != NULL && *api_key != '\0')
	{
		g_autoptr(GBytes) bytes = g_bytes_new(api_key, strlen(api_key));

		g_task_set_task_data(task, GINT_TO_POINTER(1), NULL);
		matrix_secret_store_store_async(store, AI_SECRET_ACCOUNT, provider, bytes, cancellable,
		                                on_key_stored, g_steal_pointer(&task));
		return;
	}
	matrix_secret_store_clear_async(store, AI_SECRET_ACCOUNT, provider, cancellable, on_key_stored,
	                                g_steal_pointer(&task));
}

/**
 * lattice_ai_set_api_key_finish:
 * @self: a #LatticeAi
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when it was stored (or forgotten)
 */
gboolean
lattice_ai_set_api_key_finish(
	LatticeAi     *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── model and effort choices ────────────────────────────────────────── */

typedef struct
{
	gchar *cache_key;
} ChoicesData;

static void
choices_data_free(
	gpointer data
){
	ChoicesData *d = data;

	g_free(d->cache_key);
	g_free(d);
}

static void
on_models_for_choices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	LatticeAi *self = g_task_get_source_object(task);
	ChoicesData *d = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	GStrv names = lattice_ai_backend_list_models_finish(LATTICE_AI_BACKEND(source), result, &error);
	ModelCache *cache;

	if (names == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	cache = g_new0(ModelCache, 1);
	cache->names = g_strdupv(names);
	cache->when = g_get_monotonic_time();
	g_hash_table_replace(self->models, g_strdup(d->cache_key), cache);
	g_task_return_pointer(task, names, (GDestroyNotify)g_strfreev);
}

/* the profile a model or effort key belongs to */
static LatticeAiProfile *
profile_for_key(
	LatticeAi   *self,
	const gchar *key
){
	if (g_str_has_prefix(key, "ai.encrypted."))
		return lattice_ai_profile_resolve(self->config, LATTICE_AI_FEATURE_SUMMARIZE, TRUE);
	if (g_str_has_prefix(key, "ai.unencrypted."))
		return lattice_ai_profile_resolve(self->config, LATTICE_AI_FEATURE_SUMMARIZE, FALSE);
	if (g_str_has_prefix(key, "ai.media."))
		return lattice_ai_profile_resolve(self->config, LATTICE_AI_FEATURE_MEDIA_SUMMARY, FALSE);
	if (g_str_has_prefix(key, "ai.vision."))
		return lattice_ai_profile_resolve(self->config, LATTICE_AI_FEATURE_DESCRIBE_IMAGE, FALSE);
	if (g_str_has_prefix(key, "ai.triage."))
		return lattice_ai_profile_resolve(self->config, LATTICE_AI_FEATURE_TRIAGE, FALSE);
	return NULL;
}

static void
on_choices_key(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data);

/**
 * lattice_ai_list_choices_async:
 * @self: a #LatticeAi
 * @key: a %LATTICE_CONFIG_FLAG_DYNAMIC option: a `.model` key (the models
 *   the section's provider offers) or an `.effort` key (the levels its
 *   model takes, "default" first)
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the choices
 * @user_data: data for @callback
 *
 * The choices a settings view offers for a dynamic option, in a
 * drop-down: never free text.  Model lists come from the provider (the
 * Ollama server's /api/tags, a hosted API's model list) and are reused
 * for five minutes; a section that follows the room's model ("same")
 * lists that model's.  Fails when the provider cannot be reached, and the
 * view then keeps the current value.
 */
void
lattice_ai_list_choices_async(
	LatticeAi           *self,
	const gchar         *key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(LatticeAiProfile) profile = NULL;
	g_autoptr(LatticeAiCall) call = NULL;
	g_autoptr(GError) refused = NULL;
	ChoicesData *d;
	ModelCache *cache;

	g_return_if_fail(LATTICE_IS_AI(self));
	g_return_if_fail(key != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_ai_list_choices_async);
	if (self->backend == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "this lattice was built without AI (make AI=1)");
		return;
	}
	profile = profile_for_key(self, key);
	/* a provider: the schema's names, less the CLI agents that cannot run with tools off */
	if (g_str_has_suffix(key, ".provider") && profile != NULL)
	{
		const LatticeConfigOption *opt = lattice_config_schema_lookup(key);
		g_auto(GStrv) names = (opt != NULL && opt->choices != NULL) ? g_strsplit(opt->choices, "|", -1) : NULL;
		g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
		guint i;

		for (i = 0; names != NULL && names[i] != NULL; i++)
		{
			if (strcmp(names[i], "same") == 0 || lattice_ai_backend_offers(self->backend, names[i]))
				g_strv_builder_add(builder, names[i]);
		}
		g_task_return_pointer(task, g_strv_builder_end(builder), (GDestroyNotify)g_strfreev);
		return;
	}
	if (profile == NULL || (!g_str_has_suffix(key, ".model") && !g_str_has_suffix(key, ".effort")))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                        "%s has no choices to list", key);
		return;
	}
	call = call_for(self, profile);

	if (g_str_has_suffix(key, ".effort"))
	{
		g_auto(GStrv) levels = lattice_ai_backend_list_efforts(self->backend, call);
		GStrvBuilder *builder = g_strv_builder_new();

		g_strv_builder_add(builder, "default");
		g_strv_builder_addv(builder, (const gchar **)levels);
		g_task_return_pointer(task, g_strv_builder_end(builder), (GDestroyNotify)g_strfreev);
		g_strv_builder_unref(builder);
		return;
	}

	d = g_new0(ChoicesData, 1);
	d->cache_key = lattice_ai_profile_fingerprint(profile);
	g_task_set_task_data(task, d, choices_data_free);
	cache = g_hash_table_lookup(self->models, d->cache_key);
	if (cache != NULL && g_get_monotonic_time() - cache->when < MODEL_CACHE_USEC)
	{
		g_task_return_pointer(task, g_strdupv(cache->names), (GDestroyNotify)g_strfreev);
		return;
	}
	/* a list is asked of the provider, too */
	if (!check_proxy(self, profile, &refused))
	{
		g_task_return_error(task, g_steal_pointer(&refused));
		return;
	}
	if (lattice_ai_provider_needs_key(profile->provider))
	{
		/* a hosted list needs the key: read it first */
		MatrixSecretStore *store = secret_store(self);
		const gchar *known = g_hash_table_lookup(self->keys, profile->provider);

		if (known != NULL)
			lattice_ai_call_set_api_key(call, known);
		else if (store != NULL)
		{
			g_object_set_data_full(G_OBJECT(task), "call", lattice_ai_call_ref(call),
			                       (GDestroyNotify)lattice_ai_call_unref);
			matrix_secret_store_lookup_async(store, AI_SECRET_ACCOUNT, profile->provider, cancellable,
			                                 on_choices_key, g_steal_pointer(&task));
			return;
		}
	}
	lattice_ai_backend_list_models_async(self->backend, call, cancellable, on_models_for_choices,
	                                     g_steal_pointer(&task));
}

static void
on_choices_key(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	LatticeAi *self = g_task_get_source_object(task);
	LatticeAiCall *call = g_object_get_data(G_OBJECT(task), "call");
	g_autoptr(GBytes) bytes = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, NULL);
	gsize size = 0;
	const gchar *raw = bytes != NULL ? g_bytes_get_data(bytes, &size) : NULL;
	GCancellable *cancellable;

	if (raw != NULL && size > 0 && size <= AI_KEY_MAX_BYTES)
	{
		gchar *key = g_strndup(raw, size);

		lattice_ai_call_set_api_key(call, key);
		g_hash_table_replace(self->keys, g_strdup(lattice_ai_call_get_provider(call)), key);
	}
	if (self->backend == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "no AI backend");
		return;
	}
	cancellable = g_task_get_cancellable(task);
	lattice_ai_backend_list_models_async(self->backend, call, cancellable, on_models_for_choices,
	                                     g_steal_pointer(&task));
}

/**
 * lattice_ai_list_choices_finish:
 * @self: a #LatticeAi
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full): the choices, or %NULL with @error set
 */
GStrv
lattice_ai_list_choices_finish(
	LatticeAi     *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── running a request ───────────────────────────────────────────────── */

/* a catch-up's room */
typedef struct
{
	gchar   *room_id;
	gchar   *name;
	gboolean encrypted;
	gint64   unread;
} CatchRoom;

static void
catch_room_free(
	gpointer data
){
	CatchRoom *room = data;

	g_free(room->room_id);
	g_free(room->name);
	g_free(room);
}

typedef struct
{
	LatticeAi        *ai;
	LatticeAiRequest *request;
	gboolean          encrypted;
	GPtrArray        *lines;        /* LatticeAiLine, oldest first */
	gchar            *heading;
	gchar            *root_id;
	gchar            *media_url;
	gchar            *media_mimetype;
	gchar            *media_name;
	gchar            *work_dir;
	gchar            *media_path;
	gchar            *transcript;
	GBytes           *image;
	gchar            *image_mimetype;
	GString          *notice;
	/* catch-up */
	GPtrArray        *rooms;        /* CatchRoom */
	guint             room_index;
	GPtrArray        *enc_lines;    /* encrypted rooms' lines */
	guint             skipped;
	GString          *answer;
	gint              pass;         /* 0: unencrypted rooms, 1: encrypted */
	/* triage */
	gdouble           p_reply;
	/* the call being made */
	LatticeAiProfile *profile;
	LatticeAiCall    *call;
	gboolean          remote;
	guint             n_messages;
	/* streaming: where an escape sequence split across pieces stands */
	gint              delta_escape;
} Run;

static void
run_free(
	gpointer data
){
	Run *run = data;

	if (run->work_dir != NULL)
	{
		/* the media and its transcript, off the main loop */
		lattice_file_wipe_dir_async(run->work_dir, NULL, NULL, NULL);
		g_free(run->work_dir);
	}
	g_clear_object(&run->ai);
	lattice_ai_request_unref(run->request);
	g_clear_pointer(&run->lines, g_ptr_array_unref);
	g_clear_pointer(&run->enc_lines, g_ptr_array_unref);
	g_clear_pointer(&run->rooms, g_ptr_array_unref);
	g_free(run->heading);
	g_free(run->root_id);
	g_free(run->media_url);
	g_free(run->media_mimetype);
	g_free(run->media_name);
	g_free(run->media_path);
	g_free(run->transcript);
	g_clear_pointer(&run->image, g_bytes_unref);
	g_free(run->image_mimetype);
	if (run->notice != NULL)
		g_string_free(run->notice, TRUE);
	if (run->answer != NULL)
		g_string_free(run->answer, TRUE);
	lattice_ai_profile_free(run->profile);
	if (run->call != NULL)
		lattice_ai_call_unref(run->call);
	g_free(run);
}

static Run *
task_run(
	GTask *task
){
	return g_task_get_task_data(task);
}

static void
add_notice(
	Run         *run,
	const gchar *text
){
	if (run->notice == NULL)
		run->notice = g_string_new(NULL);
	if (run->notice->len > 0)
		g_string_append(run->notice, " ");
	g_string_append(run->notice, text);
}

/* an LQL string literal */
static gchar *
lql_quote(
	const gchar *text
){
	GString *out = g_string_new("\"");
	const gchar *p;

	for (p = text != NULL ? text : ""; *p != '\0'; p++)
	{
		if (*p == '"' || *p == '\\')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
	return g_string_free(out, FALSE);
}

/* an LQL timestamp for @ms */
static gchar *
lql_time(
	gint64 ms
){
	g_autoptr(GDateTime) when = g_date_time_new_from_unix_utc(ms / 1000);
	g_autofree gchar *iso = when != NULL ? g_date_time_format(when, "%Y-%m-%dT%H:%M:%SZ") : g_strdup("1970-01-01T00:00:00Z");

	return g_strdup_printf("parse_timestamp(\"%s\")", iso);
}

static LatticeQueryEngine *
engine_of(
	Run *run
){
	return run->ai->app != NULL ? lattice_app_get_query_engine(run->ai->app) : NULL;
}

/* a cell of @result as a string, or NULL */
static const gchar *
cell(
	LatticeQueryResult *result,
	guint               row,
	const gchar        *column
){
	gint c = lattice_query_result_find_column(result, column);

	if (c < 0 || lattice_query_result_is_null(result, row, (guint)c))
		return NULL;
	return lattice_query_result_get_cell(result, row, (guint)c);
}

static gint64
cell_ms(
	LatticeQueryResult *result,
	guint               row,
	const gchar        *column
){
	gint c = lattice_query_result_find_column(result, column);
	gdouble seconds = 0;

	if (c < 0 || !lattice_query_result_get_number(result, row, (guint)c, &seconds))
		return 0;
	return (gint64)(seconds * 1000.0);
}

/*
 * lines_from:
 *
 * The rows of a `messages` query as lines, oldest first (the query sorts
 * newest first so its limit keeps the newest).
 */
static GPtrArray *
lines_from(
	LatticeQueryResult *result,
	const gchar        *room_name
){
	GPtrArray *lines = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_ai_line_free);
	guint n = lattice_query_result_get_n_rows(result);
	guint i;

	for (i = n; i > 0; i--)
	{
		const gchar *body = cell(result, i - 1, "body");
		const gchar *kind = cell(result, i - 1, "kind");
		const gchar *filename = cell(result, i - 1, "filename");

		if ((body == NULL || *body == '\0') && filename != NULL)
			body = filename;
		g_ptr_array_add(lines, lattice_ai_line_new(room_name, cell(result, i - 1, "sender_name"),
		                                           body != NULL ? body : "", kind,
		                                           cell_ms(result, i - 1, "ts")));
	}
	return lines;
}

static void run_ask(GTask *task);
static void run_fail(GTask *task, GError *error);

/* the columns every message query reads */
#define MESSAGE_FIELDS "fields ts, sender_name, body, kind, filename, event_id, thread, reply_to, url, mimetype"

/* ── summarize: a message, or its whole thread ───────────────────────── */

static void
on_thread_rows(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	gint64 max = lattice_config_get_int(run->ai->config, "ai.max_input_messages");

	if (rows == NULL)
	{
		run_fail(g_steal_pointer(&task), g_steal_pointer(&error));
		return;
	}
	run->lines = lines_from(rows, NULL);
	if (run->lines->len == 0)
	{
		run_fail(g_steal_pointer(&task), g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                                                     "that message is not in the search index yet"));
		return;
	}
	if ((gint64)run->lines->len >= max)
	{
		g_autofree gchar *text = g_strdup_printf("Only the newest %" G_GINT64_FORMAT " messages were read.", max);

		add_notice(run, text);
	}
	run_ask(g_steal_pointer(&task));
}

static void
on_message_located(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	g_autofree gchar *room = lql_quote(run->request->room_id);
	g_autofree gchar *query = NULL;
	gint64 max = lattice_config_get_int(run->ai->config, "ai.max_input_messages");
	const gchar *thread;
	const gchar *reply_to;
	g_autofree gchar *event = NULL;
	GCancellable *cancellable;

	if (rows == NULL)
	{
		run_fail(g_steal_pointer(&task), g_steal_pointer(&error));
		return;
	}
	if (lattice_query_result_get_n_rows(rows) == 0)
	{
		run_fail(g_steal_pointer(&task), g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                                                     "that message is not in the search index yet"));
		return;
	}
	/* row 0 is the message itself; any other row is a reply in its thread */
	thread = cell(rows, 0, "thread");
	reply_to = cell(rows, 0, "reply_to");
	if (thread != NULL && *thread != '\0')
		run->root_id = g_strdup(thread);
	else if (lattice_query_result_get_n_rows(rows) > 1)
		run->root_id = g_strdup(run->request->event_id);

	if (run->root_id != NULL)
	{
		/* the whole thread: its root and every reply */
		g_autofree gchar *root = lql_quote(run->root_id);

		query = g_strdup_printf("messages | filter room_id == %s and (event_id == %s or thread == %s) | "
		                        "sort ts DESC | limit %" G_GINT64_FORMAT " | " MESSAGE_FIELDS,
		                        room, root, root, max);
		run->heading = g_strdup("A thread: its first message and every reply.");
	}
	else
	{
		/* one message, with the one it replies to for context */
		event = lql_quote(run->request->event_id);
		if (reply_to != NULL && *reply_to != '\0')
		{
			g_autofree gchar *parent = lql_quote(reply_to);

			query = g_strdup_printf("messages | filter room_id == %s and (event_id == %s or event_id == %s) | "
			                        "sort ts DESC | " MESSAGE_FIELDS, room, event, parent);
			run->heading = g_strdup("A message, after the one it replies to.");
		}
		else
			query = g_strdup_printf("messages | filter room_id == %s and event_id == %s | " MESSAGE_FIELDS,
			                        room, event);
	}
	/* the cancellable first: an argument list has no order of evaluation */
	cancellable = g_task_get_cancellable(task);
	lattice_query_engine_run_async(LATTICE_QUERY_ENGINE(source), query, cancellable,
	                               on_thread_rows, g_steal_pointer(&task));
}

/* finds the message and whether it is in, or starts, a thread */
static void
gather_message(
	GTask *task
){
	Run *run = task_run(task);
	g_autofree gchar *room = lql_quote(run->request->room_id);
	g_autofree gchar *event = lql_quote(run->request->event_id);
	g_autofree gchar *query = NULL;

	if (run->request->room_id == NULL || run->request->event_id == NULL || engine_of(run) == NULL)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "no message was given"));
		return;
	}
	/* the message first, then up to one reply that names it as its thread */
	query = g_strdup_printf("messages | filter room_id == %s and (event_id == %s or thread == %s) | "
	                        "sort (event_id == %s) DESC, ts ASC | limit 2 | " MESSAGE_FIELDS,
	                        room, event, event, event);
	lattice_query_engine_run_async(engine_of(run), query, g_task_get_cancellable(task), on_message_located, task);
}

/* ── a time range ────────────────────────────────────────────────────── */

static void
gather_range(
	GTask *task
){
	Run *run = task_run(task);
	g_autofree gchar *room = lql_quote(run->request->room_id);
	g_autofree gchar *from = NULL;
	g_autofree gchar *until = NULL;
	g_autofree gchar *query = NULL;
	gint64 until_ms = run->request->until_ms > 0 ? run->request->until_ms : g_get_real_time() / 1000;
	gint64 max = lattice_config_get_int(run->ai->config, "ai.max_input_messages");
	g_autoptr(GDateTime) start = NULL;
	g_autoptr(GDateTime) end = NULL;
	g_autofree gchar *start_text = NULL;
	g_autofree gchar *end_text = NULL;

	if (run->request->room_id == NULL || engine_of(run) == NULL)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "no room was given"));
		return;
	}
	if (run->request->from_ms <= 0 || run->request->from_ms >= until_ms)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                                   "the time range is empty: its start is not before its end"));
		return;
	}
	from = lql_time(run->request->from_ms);
	until = lql_time(until_ms);
	query = g_strdup_printf("messages | filter room_id == %s and ts >= %s and ts < %s | "
	                        "sort ts DESC | limit %" G_GINT64_FORMAT " | " MESSAGE_FIELDS,
	                        room, from, until, max);
	start = g_date_time_new_from_unix_local(run->request->from_ms / 1000);
	end = g_date_time_new_from_unix_local(until_ms / 1000);
	start_text = g_date_time_format(start, "%Y-%m-%d %H:%M");
	end_text = g_date_time_format(end, "%Y-%m-%d %H:%M");
	run->heading = g_strdup_printf("Messages from %s to %s.", start_text, end_text);
	lattice_query_engine_run_async(engine_of(run), query, g_task_get_cancellable(task), on_thread_rows, task);
}

/* ── what did I miss ─────────────────────────────────────────────────── */

static void catch_up_next(GTask *task);

static void
on_catch_room(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	CatchRoom *room = g_ptr_array_index(run->rooms, run->room_index);
	g_autoptr(GPtrArray) lines = NULL;
	GPtrArray *into;

	if (rows == NULL)
	{
		run_fail(g_steal_pointer(&task), g_steal_pointer(&error));
		return;
	}
	lines = lines_from(rows, room->name);
	into = room->encrypted ? run->enc_lines : run->lines;
	g_ptr_array_extend_and_steal(into, g_steal_pointer(&lines));
	run->room_index++;
	catch_up_next(g_steal_pointer(&task));
}

static void
catch_up_next(
	GTask *task
){
	Run *run = task_run(task);
	CatchRoom *room;
	g_autofree gchar *id = NULL;
	g_autofree gchar *query = NULL;

	if (run->room_index >= run->rooms->len)
	{
		if (run->lines->len == 0 && run->enc_lines->len == 0)
		{
			LatticeAiResult *result = g_new0(LatticeAiResult, 1);

			g_atomic_ref_count_init(&result->ref_count);
			result->feature = LATTICE_AI_FEATURE_CATCH_UP;
			result->text = g_strdup("Nothing unread.");
			result->provider = g_strdup("");
			result->model = g_strdup("");
			if (run->notice != NULL)
				result->notice = g_strdup(run->notice->str);
			keep_catch_up(run->ai, result);
			g_task_return_pointer(task, result, (GDestroyNotify)lattice_ai_result_unref);
			g_object_unref(task);
			return;
		}
		run->heading = g_strdup("The unread messages, room by room.");
		run_ask(task);
		return;
	}
	room = g_ptr_array_index(run->rooms, run->room_index);
	id = lql_quote(room->room_id);
	query = g_strdup_printf("messages | filter room_id == %s | sort ts DESC | limit %" G_GINT64_FORMAT " | "
	                        MESSAGE_FIELDS, id, MIN(room->unread, (gint64)CATCH_UP_PER_ROOM));
	lattice_query_engine_run_async(engine_of(run), query, g_task_get_cancellable(task), on_catch_room, task);
}

static void
on_unread_rooms(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	guint skipped_kind = 0;
	guint n;
	guint i;

	if (rows == NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	n = lattice_query_result_get_n_rows(rows);
	for (i = 0; i < n; i++)
	{
		CatchRoom *room = g_new0(CatchRoom, 1);
		gdouble unread = 0;
		gint c = lattice_query_result_find_column(rows, "unread");
		const gchar *enc = cell(rows, i, "encrypted");
		LatticeAiConfirmation *pending;

		room->room_id = g_strdup(cell(rows, i, "room_id"));
		room->name = g_strdup(cell(rows, i, "name") != NULL ? cell(rows, i, "name") : room->room_id);
		room->encrypted = room_is_encrypted(run->ai, room->room_id, g_strcmp0(enc, "true") == 0);
		if (c >= 0)
			lattice_query_result_get_number(rows, i, (guint)c, &unread);
		room->unread = (gint64)unread;
		/* a kind that is not allowed, or not agreed to, is left out and said so */
		pending = lattice_ai_policy_confirmation(run->ai->config, LATTICE_AI_FEATURE_CATCH_UP, room->encrypted);
		if (!lattice_ai_policy_allowed(run->ai->config, LATTICE_AI_FEATURE_CATCH_UP, room->encrypted) ||
		    pending != NULL)
		{
			g_clear_pointer(&pending, lattice_ai_confirmation_unref);
			skipped_kind++;
			catch_room_free(room);
			continue;
		}
		if (run->rooms->len >= CATCH_UP_ROOMS)
		{
			run->skipped++;
			catch_room_free(room);
			continue;
		}
		g_ptr_array_add(run->rooms, room);
	}
	if (skipped_kind > 0)
	{
		g_autofree gchar *text = g_strdup_printf("%u room%s left out: AI is not allowed there "
		                                         "(Preferences > AI).", skipped_kind, skipped_kind == 1 ? "" : "s");

		add_notice(run, text);
	}
	if (run->skipped > 0)
	{
		g_autofree gchar *text = g_strdup_printf("Only the %u most recently active rooms were read.",
		                                         (guint)CATCH_UP_ROOMS);

		add_notice(run, text);
	}
	catch_up_next(task);
}

static void
gather_catch_up(
	GTask *task
){
	Run *run = task_run(task);

	if (engine_of(run) == NULL)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "no rooms to read"));
		return;
	}
	run->rooms = g_ptr_array_new_with_free_func(catch_room_free);
	run->lines = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_ai_line_free);
	run->enc_lines = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_ai_line_free);
	lattice_query_engine_run_async(engine_of(run),
	                               "rooms | filter unread > 0 and not space and not invite | "
	                               "sort last_activity DESC | fields room_id, name, encrypted, unread",
	                               g_task_get_cancellable(task), on_unread_rooms, task);
}

/* ── media: download, transcribe ─────────────────────────────────────── */

static void
on_transcribed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;

	run->transcript = lattice_ai_transcribe_finish(result, &error);
	if (run->transcript == NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	if (*run->transcript == '\0')
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA,
		                                   "the transcription found no speech"));
		return;
	}
	run_ask(task);
}

static void
transcribe(
	GTask       *task,
	const gchar *path
){
	Run *run = task_run(task);

	/* call notes are about who said what: speakers labelled, always */
	lattice_ai_transcribe_async(run->ai->config, path, run->work_dir,
	                            run->request->feature == LATTICE_AI_FEATURE_CALL_NOTES,
	                            g_task_get_cancellable(task), on_transcribed, task);
}

static void
on_media_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;

	if (!lattice_file_write_finish(result, &error))
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	transcribe(task, run->media_path);
}

static void
on_media_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *mimetype = NULL;
	g_autoptr(GBytes) bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, &mimetype, &error);

	if (bytes == NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	if (run->request->feature == LATTICE_AI_FEATURE_DESCRIBE_IMAGE)
	{
		if (g_bytes_get_size(bytes) > IMAGE_MAX_BYTES)
		{
			run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the image is too large"));
			return;
		}
		run->image = g_bytes_ref(bytes);
		run->image_mimetype = g_strdup(mimetype != NULL ? mimetype : run->media_mimetype);
		run_ask(task);
		return;
	}
	if (g_bytes_get_size(bytes) > MEDIA_MAX_BYTES)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the file is too large"));
		return;
	}
	run->media_path = g_build_filename(run->work_dir, "media", NULL);
	lattice_file_write_async(run->media_path, bytes, 0600, g_task_get_cancellable(task), on_media_written, task);
}

static void
on_link_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = lattice_video_download_finish(result, &error);

	if (path == NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	g_free(run->media_path);
	run->media_path = g_steal_pointer(&path);
	transcribe(task, run->media_path);
}

/* the media to fetch is known: get it into the private directory */
static void
fetch_media(
	GTask *task
){
	Run *run = task_run(task);

	if (run->request->file != NULL)
	{
		transcribe(task, run->request->file);
		return;
	}
	if (run->media_url != NULL && g_str_has_prefix(run->media_url, "mxc://"))
	{
		lattice_app_download_media_async(run->ai->app, run->media_url, 0, 0, g_task_get_cancellable(task),
		                                 on_media_downloaded, task);
		return;
	}
	if (run->media_url != NULL && run->ai->app != NULL)
	{
		run->media_path = g_build_filename(run->work_dir, "link", NULL);
		lattice_video_download_async(run->ai->app, run->media_url, run->media_path,
		                             g_task_get_cancellable(task), on_link_downloaded, task);
		return;
	}
	run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA,
	                                   "that message has no audio, video or video link"));
}

static void
make_dir_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	GError *error = NULL;
	gchar *dir = lattice_file_make_private_dir("lattice-ai", &error);

	if (dir == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, dir, g_free);
}

static void
on_dir_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;

	run->work_dir = g_task_propagate_pointer(G_TASK(result), &error);
	if (run->work_dir == NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	fetch_media(task);
}

/* a 0700 directory for the media and its transcript, made off the main loop */
static void
with_private_dir(
	GTask *task
){
	g_autoptr(GTask) mk = g_task_new(NULL, g_task_get_cancellable(task), on_dir_made, task);

	g_task_run_in_thread(mk, make_dir_thread);
}

static void
on_media_message(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	const gchar *url;
	const gchar *body;

	if (rows == NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	if (lattice_query_result_get_n_rows(rows) == 0)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                                   "that message is not in the search index yet"));
		return;
	}
	url = cell(rows, 0, "url");
	body = cell(rows, 0, "body");
	run->media_mimetype = g_strdup(cell(rows, 0, "mimetype"));
	run->media_name = g_strdup(cell(rows, 0, "filename"));
	if (url != NULL && *url != '\0')
		run->media_url = g_strdup(url);
	else if (body != NULL && run->request->feature == LATTICE_AI_FEATURE_MEDIA_SUMMARY)
	{
		g_auto(GStrv) sites = lattice_config_get_string_list(run->ai->config, "media.video.sites");

		run->media_url = lattice_video_link_find(body, (const gchar * const *)sites);
	}
	if (run->media_url == NULL)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA,
		                                   run->request->feature == LATTICE_AI_FEATURE_DESCRIBE_IMAGE ?
		                                   "that message has no image" :
		                                   "that message has no audio, video or video link"));
		return;
	}
	if (run->request->feature == LATTICE_AI_FEATURE_DESCRIBE_IMAGE)
	{
		if (run->media_mimetype != NULL && !g_str_has_prefix(run->media_mimetype, "image/"))
		{
			run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA, "that file is not an image"));
			return;
		}
		lattice_app_download_media_async(run->ai->app, run->media_url, 0, 0, g_task_get_cancellable(task),
		                                 on_media_downloaded, task);
		return;
	}
	with_private_dir(task);
}

static void
gather_media(
	GTask *task
){
	Run *run = task_run(task);
	g_autofree gchar *room = NULL;
	g_autofree gchar *event = NULL;
	g_autofree gchar *query = NULL;

	/* given directly: an image about to be sent, a file, a link */
	if (run->request->image != NULL)
	{
		if (g_bytes_get_size(run->request->image) > IMAGE_MAX_BYTES)
		{
			run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the image is too large"));
			return;
		}
		run->image = g_bytes_ref(run->request->image);
		run->image_mimetype = g_strdup(run->request->image_mimetype);
		run_ask(task);
		return;
	}
	if (run->request->file != NULL)
	{
		if (!g_path_is_absolute(run->request->file))
		{
			run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                                   "give the recording by its full path"));
			return;
		}
		with_private_dir(task);
		return;
	}
	if (run->request->link != NULL)
	{
		run->media_url = g_strdup(run->request->link);
		with_private_dir(task);
		return;
	}
	if (run->request->room_id == NULL || run->request->event_id == NULL || engine_of(run) == NULL)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "no message was given"));
		return;
	}
	room = lql_quote(run->request->room_id);
	event = lql_quote(run->request->event_id);
	query = g_strdup_printf("messages | filter room_id == %s and event_id == %s | " MESSAGE_FIELDS, room, event);
	lattice_query_engine_run_async(engine_of(run), query, g_task_get_cancellable(task), on_media_message, task);
}

/* ── triage ──────────────────────────────────────────────────────────── */

static void on_triage_spam(GObject *source, GAsyncResult *result, gpointer data);

static void
on_triage_reply(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;

	run->p_reply = lattice_ai_backend_decide_finish(LATTICE_AI_BACKEND(source), result, &error);
	if (error != NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	lattice_ai_call_set_system_prompt(run->call,
		"The message is spam, a scam, phishing, or an unsolicited advertisement.");
	lattice_ai_backend_decide_async(LATTICE_AI_BACKEND(source), run->call, g_task_get_cancellable(task),
	                                on_triage_spam, task);
}

static void
on_triage_spam(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	gdouble p_spam = lattice_ai_backend_decide_finish(LATTICE_AI_BACKEND(source), result, &error);
	LatticeAiResult *out;
	GString *marks;

	if (error != NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	marks = g_string_new(NULL);
	if (run->p_reply >= 0.6)
		g_string_append(marks, "reply");
	if (p_spam >= 0.6)
		g_string_append(marks, marks->len > 0 ? ",spam" : "spam");
	out = g_new0(LatticeAiResult, 1);
	g_atomic_ref_count_init(&out->ref_count);
	out->feature = LATTICE_AI_FEATURE_TRIAGE;
	out->text = g_string_free(marks, FALSE);
	out->provider = g_strdup(lattice_ai_call_get_provider(run->call));
	out->model = g_strdup(lattice_ai_call_get_model(run->call));
	out->remote = run->remote;
	out->room_id = g_strdup(run->request->room_id);
	out->event_id = g_strdup(run->request->event_id);
	out->n_messages = 1;
	g_task_return_pointer(task, out, (GDestroyNotify)lattice_ai_result_unref);
	g_object_unref(task);
}

/*
 * lattice_ai_mark_room_internal:
 *
 * Puts triage's mark on the room in the room list, when the list shown is
 * the account the notification came for (or the demo).  The mark clears
 * itself when the room is read.
 */
void
lattice_ai_mark_room_internal(
	LatticeAi   *self,
	const gchar *account_id,
	const gchar *room_id,
	const gchar *mark
){
	LatticeAccount *active;

	if (self->app == NULL || room_id == NULL || mark == NULL || *mark == '\0')
		return;
	active = lattice_account_manager_get_active(lattice_app_get_accounts(self->app));
	if (!lattice_app_get_demo(self->app) &&
	    (active == NULL || g_strcmp0(lattice_account_get_user_id(active), account_id) != 0))
		return;
	lattice_room_list_model_set_ai_mark(lattice_app_get_rooms(self->app), room_id, mark);
}

/* ── asking the model ────────────────────────────────────────────────── */

static void
run_fail(
	GTask  *task,
	GError *error
){
	g_task_return_error(task, error);
	g_object_unref(task);
}

static void on_answer(GObject *source, GAsyncResult *result, gpointer data);

/* the reader, for action items: their user id */
static const gchar *
own_user(
	Run *run
){
	return run->ai->app != NULL ? lattice_app_get_own_user_id(run->ai->app) : NULL;
}

/*
 * build_prompt:
 *
 * The call's system prompt and its fenced material, for the lines or text
 * gathered for the feature.
 */
static void
build_prompt(
	Run         *run,
	GPtrArray   *lines
){
	LatticeAiFeature feature = run->request->feature;
	g_autofree gchar *nonce = lattice_ai_prompt_nonce();
	g_autofree gchar *system = NULL;
	g_autofree gchar *prompt = NULL;
	g_autofree gchar *extra = NULL;

	if (feature == LATTICE_AI_FEATURE_ASK_HISTORY && run->ai->app != NULL)
	{
		g_autofree gchar *described = lattice_query_engine_describe(lattice_app_get_query_engine(run->ai->app));

		extra = g_strdup_printf(
			"%s\n\nExamples:\n"
			"Q: every image Alice sent\n"
			"A: attachments | filter sender == user(\"alice\") and kind == \"image\" | sort ts DESC\n"
			"Q: who talked most this week\n"
			"A: messages | filter ts > ago(7d) | summarize n = count(), by: {sender_name} | sort n DESC | limit 10\n"
			"Q: messages mentioning the release in the last month\n"
			"A: messages | filter ts > ago(30d) and contains(lower(body), \"release\") | sort ts DESC\n",
			described != NULL ? described : "");
	}
	else if (feature == LATTICE_AI_FEATURE_DESCRIBE_IMAGE && run->request->image != NULL)
		extra = g_strdup("caption");

	system = lattice_ai_prompt_system(feature, run->request->tone, nonce, own_user(run), extra);

	switch (feature)
	{
		case LATTICE_AI_FEATURE_REPHRASE:
			prompt = lattice_ai_prompt_text(run->request->text, nonce, "The draft:");
			break;
		case LATTICE_AI_FEATURE_ASK_HISTORY:
			prompt = lattice_ai_prompt_text(run->request->text, nonce, "The question:");
			break;
		case LATTICE_AI_FEATURE_MEDIA_SUMMARY:
		case LATTICE_AI_FEATURE_CALL_NOTES:
			prompt = lattice_ai_prompt_text(run->transcript, nonce, "The transcript:");
			break;
		case LATTICE_AI_FEATURE_DESCRIBE_IMAGE:
			prompt = run->media_name != NULL ?
			         lattice_ai_prompt_text(run->media_name, nonce, "The image's file name or caption:") :
			         g_strdup("Describe the image.");
			break;
		default:
			prompt = lattice_ai_prompt_data(lines, nonce, run->heading);
			break;
	}
	lattice_ai_call_set_system_prompt(run->call, system);
	lattice_ai_call_set_prompt(run->call, prompt);
	if (run->image != NULL)
		lattice_ai_call_set_image(run->call, run->image, run->image_mimetype);
}

/* where on_delta() stands in a terminal escape sequence */
enum
{
	DELTA_TEXT,      /* plain text */
	DELTA_ESC,       /* after ESC */
	DELTA_CSI,       /* in ESC [ ... */
	DELTA_OSC,       /* in ESC ] ..., up to BEL or ESC \ */
	DELTA_OSC_ESC    /* an ESC inside an OSC */
};

/*
 * delta_escape_step:
 *
 * One character of a streamed answer through the escape-sequence filter.
 * The same sequences lattice_ai_output_clean() removes (CSI, OSC and the
 * two-character ESC ones) are dropped whole, whichever pieces they are
 * split across; @state carries over from one piece to the next.
 *
 * Returns: %TRUE when @c is text to show (control characters are still
 *   the caller's to drop)
 */
static gboolean
delta_escape_step(
	gint     *state,
	gunichar  c
){
	switch (*state)
	{
		case DELTA_ESC:
			if (c == '[')
			{
				*state = DELTA_CSI;
				return FALSE;
			}
			if (c == ']')
			{
				*state = DELTA_OSC;
				return FALSE;
			}
			*state = DELTA_TEXT;
			/* the two-character ones: ESC @ to ESC Z, ESC \\ to ESC _ */
			if ((c >= '@' && c <= 'Z') || (c >= '\\' && c <= '_'))
				return FALSE;
			break;
		case DELTA_CSI:
			/* parameters and intermediates, then one final byte */
			if (c >= 0x20 && c <= 0x3f)
				return FALSE;
			*state = DELTA_TEXT;
			if (c >= 0x40 && c <= 0x7e)
				return FALSE;
			break;
		case DELTA_OSC:
			if (c == 0x07)
				*state = DELTA_TEXT;
			else if (c == 0x1b)
				*state = DELTA_OSC_ESC;
			return FALSE;
		case DELTA_OSC_ESC:
			if (c == '\\')
			{
				*state = DELTA_TEXT;
				return FALSE;
			}
			/* not a terminator: this ESC starts a sequence of its own */
			*state = DELTA_ESC;
			return delta_escape_step(state, c);
		default:
			break;
	}
	if (c == 0x1b)
	{
		*state = DELTA_ESC;
		return FALSE;
	}
	return TRUE;
}

/*
 * on_delta:
 *
 * A piece of the answer, passed on as LatticeAi::delta once anything that
 * could act on a terminal (escape sequences, control characters) is gone.
 * A sequence split across pieces is dropped whole, so what is shown while
 * the answer streams is what lattice_ai_output_clean() leaves at the end.
 * The whole answer is cleaned again at the end.
 */
static void
on_delta(
	const gchar *text,
	gpointer     data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autofree gchar *valid = g_utf8_make_valid(text, -1);
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (!delta_escape_step(&run->delta_escape, c))
			continue;
		if (c == '\n' || c == '\t' || !g_unichar_iscntrl(c))
			g_string_append_unichar(out, c);
	}
	if (out->len > 0)
		g_signal_emit(run->ai, ai_signals[SIGNAL_DELTA], 0, run->request, out->str);
	g_string_free(out, TRUE);
}

static void
ask_backend(
	GTask *task
){
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	LatticeAiBackend *backend = run->ai->backend;

	if (backend == NULL)
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                                   "this lattice was built without AI (make AI=1)"));
		return;
	}
	/* a provider settings would not offer (a CLI agent that cannot run with
	 * every tool off), named by hand in config.yaml: refused, not run */
	if (!lattice_ai_backend_offers(backend, lattice_ai_call_get_provider(run->call)))
	{
		run_fail(task, g_error_new(LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                           "%s cannot be run with its tools turned off, so lattice does not use it",
		                           lattice_ai_provider_label(lattice_ai_call_get_provider(run->call))));
		return;
	}
	/* the room may have turned encrypted while its messages were gathered:
	 * judged again before anything leaves, and refused rather than sent
	 * under the unencrypted rules (encryption never turns off again) */
	if (run->request->room_id != NULL && !run->encrypted && request_encrypted(run->ai, run->request))
	{
		run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                                   "the room became encrypted while this was being prepared; nothing was "
		                                   "sent (ask again for the encrypted rules)"));
		return;
	}
	/* the settings may have changed while the material was gathered */
	if (!check_proxy(run->ai, run->profile, &error) || !lattice_ai_backend_can_use(backend, run->call, &error))
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	if (run->request->feature == LATTICE_AI_FEATURE_TRIAGE)
	{
		lattice_ai_call_set_prompt(run->call, run->request->text != NULL ? run->request->text : "");
		lattice_ai_call_set_system_prompt(run->call,
			"The message asks the reader a question, requests something from them, or otherwise needs "
			"their reply.");
		lattice_ai_backend_decide_async(backend, run->call, g_task_get_cancellable(task), on_triage_reply, task);
		return;
	}
	lattice_ai_backend_chat_stream_async(backend, run->call, on_delta, task, g_task_get_cancellable(task),
	                                     on_answer, task);
}

static void
on_key_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GBytes) bytes = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, NULL);
	gsize size = 0;
	const gchar *raw = bytes != NULL ? g_bytes_get_data(bytes, &size) : NULL;

	if (raw != NULL && size > 0 && size <= AI_KEY_MAX_BYTES)
	{
		gchar *key = g_strndup(raw, size);

		lattice_ai_call_set_api_key(run->call, key);
		g_hash_table_replace(run->ai->keys, g_strdup(run->profile->provider), key);
	}
	ask_backend(task);
}

/*
 * run_ask:
 *
 * The model for the request's room kind (or, in a catch-up, the current
 * pass's kind), its key from the secret store when it needs one, then
 * the call.
 */
static void
run_ask(
	GTask *task
){
	Run *run = task_run(task);
	GPtrArray *lines = run->lines;
	gboolean encrypted = run->encrypted;
	MatrixSecretStore *store;
	const gchar *known;

	if (run->request->feature == LATTICE_AI_FEATURE_CATCH_UP)
	{
		/* one call per room kind, each to that kind's model */
		while (run->pass < 2 && (run->pass == 0 ? run->lines->len : run->enc_lines->len) == 0)
			run->pass++;
		if (run->pass >= 2)
		{
			LatticeAiResult *out = g_new0(LatticeAiResult, 1);

			g_atomic_ref_count_init(&out->ref_count);
			out->feature = LATTICE_AI_FEATURE_CATCH_UP;
			out->text = g_strdup(run->answer != NULL ? run->answer->str : "");
			out->provider = g_strdup(run->profile != NULL ? run->profile->provider : "");
			out->model = g_strdup(run->profile != NULL ? run->profile->model : "");
			out->remote = run->remote;
			out->n_messages = run->n_messages;
			if (run->notice != NULL)
				out->notice = g_strdup(run->notice->str);
			keep_catch_up(run->ai, out);
			g_task_return_pointer(task, out, (GDestroyNotify)lattice_ai_result_unref);
			g_object_unref(task);
			return;
		}
		encrypted = run->pass == 1;
		lines = encrypted ? run->enc_lines : run->lines;
	}

	lattice_ai_profile_free(run->profile);
	run->profile = lattice_ai_profile_resolve(run->ai->config, run->request->feature, encrypted);
	/* a remote model anywhere in the answer makes the whole answer remote */
	run->remote = run->remote || !profile_is_local(run->ai, run->profile);
	if (run->call != NULL)
		lattice_ai_call_unref(run->call);
	run->call = call_for(run->ai, run->profile);
	if (lines != NULL)
		run->n_messages += lines->len;
	else if (run->request->feature != LATTICE_AI_FEATURE_TRIAGE)
		run->n_messages = MAX(run->n_messages, 1);
	if (run->request->feature != LATTICE_AI_FEATURE_TRIAGE)
		build_prompt(run, lines);

	if (!lattice_ai_provider_needs_key(run->profile->provider))
	{
		ask_backend(task);
		return;
	}
	known = g_hash_table_lookup(run->ai->keys, run->profile->provider);
	if (known != NULL)
	{
		lattice_ai_call_set_api_key(run->call, known);
		ask_backend(task);
		return;
	}
	store = secret_store(run->ai);
	if (store == NULL)
	{
		ask_backend(task);  /* the backend says the key is missing */
		return;
	}
	matrix_secret_store_lookup_async(store, AI_SECRET_ACCOUNT, run->profile->provider,
	                                 g_task_get_cancellable(task), on_key_read, task);
}

static void
on_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Run *run = task_run(task);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *raw = lattice_ai_backend_chat_stream_finish(LATTICE_AI_BACKEND(source), result, &error);
	g_autofree gchar *text = NULL;
	LatticeAiResult *out;

	if (raw == NULL)
	{
		run_fail(task, g_steal_pointer(&error));
		return;
	}
	text = lattice_ai_output_clean(raw);
	if (lattice_ai_call_get_cut_off(run->call) != NULL)
		add_notice(run, lattice_ai_call_get_cut_off(run->call));

	if (run->request->feature == LATTICE_AI_FEATURE_CATCH_UP)
	{
		if (run->answer == NULL)
			run->answer = g_string_new(NULL);
		/* both kinds answered: say which part is which */
		if (run->pass == 0 && run->enc_lines->len > 0)
			g_string_append(run->answer, "Unencrypted rooms\n\n");
		else if (run->pass == 1 && run->lines->len > 0)
			g_string_append(run->answer, "\n\nEncrypted rooms\n\n");
		g_string_append(run->answer, text);
		run->pass++;
		run_ask(task);
		return;
	}

	out = g_new0(LatticeAiResult, 1);
	g_atomic_ref_count_init(&out->ref_count);
	out->feature = run->request->feature;
	out->provider = g_strdup(run->profile->provider);
	out->model = g_strdup(run->profile->model);
	out->remote = run->remote;
	out->room_id = g_strdup(run->request->room_id);
	out->event_id = g_strdup(run->request->event_id);
	out->transcript = g_strdup(run->transcript);
	out->n_messages = run->n_messages;
	if (run->notice != NULL)
		out->notice = g_strdup(run->notice->str);

	if (run->request->feature == LATTICE_AI_FEATURE_ASK_HISTORY)
	{
		/* only a query that checks out as LQL goes back; the model never sees results */
		g_autofree gchar *lql = lattice_ai_extract_lql(text);
		g_autoptr(GError) check = NULL;

		if (lql == NULL || run->ai->app == NULL ||
		    !lattice_query_engine_check(lattice_app_get_query_engine(run->ai->app), lql, &check))
		{
			lattice_ai_result_unref(out);
			run_fail(task, g_error_new(LATTICE_ERROR, LATTICE_ERROR_QUERY,
			                           "the model did not write a valid query%s%s",
			                           check != NULL ? ": " : "", check != NULL ? check->message : ""));
			return;
		}
		out->lql = g_steal_pointer(&lql);
		out->text = g_strdup(out->lql);
	}
	else
		out->text = g_steal_pointer(&text);

	g_task_return_pointer(task, out, (GDestroyNotify)lattice_ai_result_unref);
	g_object_unref(task);
}

/**
 * lattice_ai_get_last_catch_up:
 * @self: a #LatticeAi
 * @at: (out) (optional): when it finished, real time in microseconds
 *
 * The newest "what did I miss" digest of this run of lattice.  It is
 * kept in memory only, and dropped when the app lock closes.
 *
 * Returns: (transfer full) (nullable): the digest, or %NULL
 */
LatticeAiResult *
lattice_ai_get_last_catch_up(
	LatticeAi *self,
	gint64    *at
){
	g_return_val_if_fail(LATTICE_IS_AI(self), NULL);
	if (at != NULL)
		*at = self->last_catch_up_at;
	return self->last_catch_up != NULL ? lattice_ai_result_ref(self->last_catch_up) : NULL;
}

/**
 * lattice_ai_forget_catch_up:
 * @self: a #LatticeAi
 *
 * Drops the kept digest (the app lock closing calls this).
 */
void
lattice_ai_forget_catch_up(
	LatticeAi *self
){
	g_return_if_fail(LATTICE_IS_AI(self));
	if (self->last_catch_up == NULL)
		return;
	g_clear_pointer(&self->last_catch_up, lattice_ai_result_unref);
	self->last_catch_up_at = 0;
	g_signal_emit(self, ai_signals[SIGNAL_CAUGHT_UP], 0);
}

/**
 * lattice_ai_run_async:
 * @self: a #LatticeAi
 * @request: what to do
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the result
 * @user_data: data for @callback
 *
 * Runs @request: the gate (lattice_ai_check()), gathering the material,
 * one call to the model.  Nothing is sent to any room.  A refusal with
 * %LATTICE_ERROR_NEEDS_CONFIRMATION is answered by showing
 * lattice_ai_get_pending_confirmation() and running again once it is
 * accepted.
 *
 * |[<!-- language="C" -->
 * g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
 *
 * lattice_ai_request_set_room_id(request, room_id);
 * lattice_ai_request_set_event_id(request, event_id);
 * lattice_ai_run_async(lattice_app_get_ai(app), request, NULL, on_summary, self);
 * ]|
 */
void
lattice_ai_run_async(
	LatticeAi           *self,
	LatticeAiRequest    *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	Run *run;
	GError *error = NULL;

	g_return_if_fail(LATTICE_IS_AI(self));
	g_return_if_fail(request != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_ai_run_async);
	if (!lattice_ai_check(self, request, &error))
	{
		run_fail(task, error);
		return;
	}

	run = g_new0(Run, 1);
	run->ai = g_object_ref(self);
	run->request = lattice_ai_request_ref(request);
	run->encrypted = request_encrypted(self, request);
	g_task_set_task_data(task, run, run_free);

	switch (request->feature)
	{
		case LATTICE_AI_FEATURE_SUMMARIZE:
			gather_message(task);
			break;
		case LATTICE_AI_FEATURE_ACTION_ITEMS:
			if (request->from_ms > 0)
				gather_range(task);
			else
				gather_message(task);
			break;
		case LATTICE_AI_FEATURE_SUMMARIZE_RANGE:
			gather_range(task);
			break;
		case LATTICE_AI_FEATURE_CATCH_UP:
			gather_catch_up(task);
			break;
		case LATTICE_AI_FEATURE_MEDIA_SUMMARY:
		case LATTICE_AI_FEATURE_DESCRIBE_IMAGE:
		case LATTICE_AI_FEATURE_CALL_NOTES:
			if (request->feature == LATTICE_AI_FEATURE_CALL_NOTES && request->file == NULL)
			{
				run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID,
				                                   "call notes need a recording file"));
				return;
			}
			gather_media(task);
			break;
		case LATTICE_AI_FEATURE_REPHRASE:
		case LATTICE_AI_FEATURE_ASK_HISTORY:
		case LATTICE_AI_FEATURE_TRIAGE:
			if (request->text == NULL || strspn(request->text, " \t\r\n") == strlen(request->text))
			{
				run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID,
				                                   request->feature == LATTICE_AI_FEATURE_REPHRASE ?
				                                   "the draft is empty" : "there is no text"));
				return;
			}
			run_ask(task);
			break;
		default:
			run_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "unknown AI feature"));
			break;
	}
}

/**
 * lattice_ai_run_finish:
 * @self: a #LatticeAi
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full): the result, or %NULL with @error set
 */
LatticeAiResult *
lattice_ai_run_finish(
	LatticeAi     *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_ai_get_config_internal: (skip)
 */
LatticeConfig *
lattice_ai_get_config_internal(
	LatticeAi *self
){
	return self->config;
}
