/* lattice-ai.h - AI features over ai-glib (a build with AI=1)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_AI_H
#define LATTICE_AI_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

#include "config/lattice-config.h"
#include "core/lattice-app.h"
#include "ai/lattice-ai-backend.h"

G_BEGIN_DECLS

/**
 * LatticeAiFeature:
 * @LATTICE_AI_FEATURE_SUMMARIZE: summarize a message, or the whole thread
 *   it is in (root and every reply)
 * @LATTICE_AI_FEATURE_SUMMARIZE_RANGE: summarize a room between two times
 * @LATTICE_AI_FEATURE_CATCH_UP: "what did I miss": every room with unread
 *   messages, in one digest
 * @LATTICE_AI_FEATURE_REPHRASE: rephrase the composer's draft
 * @LATTICE_AI_FEATURE_MEDIA_SUMMARY: summarize an audio or video message,
 *   or a video link, from a local transcription
 * @LATTICE_AI_FEATURE_ASK_HISTORY: turn a plain-English question into an
 *   LQL query (shown, never run by the model)
 * @LATTICE_AI_FEATURE_ACTION_ITEMS: to-dos, questions and dates as org
 *   TODO lines
 * @LATTICE_AI_FEATURE_DESCRIBE_IMAGE: describe an image, or suggest a
 *   caption for one being sent
 * @LATTICE_AI_FEATURE_TRIAGE: mark notifications that need a reply or
 *   look like spam
 * @LATTICE_AI_FEATURE_CALL_NOTES: speaker-labelled transcript and notes of
 *   a recording
 *
 * The AI features.  Each is allowed or refused separately for unencrypted
 * and encrypted rooms (`ai.features.<key>.unencrypted|encrypted`).  New
 * values are only ever appended.
 */
typedef enum
{
	LATTICE_AI_FEATURE_SUMMARIZE,
	LATTICE_AI_FEATURE_SUMMARIZE_RANGE,
	LATTICE_AI_FEATURE_CATCH_UP,
	LATTICE_AI_FEATURE_REPHRASE,
	LATTICE_AI_FEATURE_MEDIA_SUMMARY,
	LATTICE_AI_FEATURE_ASK_HISTORY,
	LATTICE_AI_FEATURE_ACTION_ITEMS,
	LATTICE_AI_FEATURE_DESCRIBE_IMAGE,
	LATTICE_AI_FEATURE_TRIAGE,
	LATTICE_AI_FEATURE_CALL_NOTES
} LatticeAiFeature;

GType
lattice_ai_feature_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_AI_FEATURE (lattice_ai_feature_get_type())

/**
 * LatticeAiTone:
 * @LATTICE_AI_TONE_CLEARER: clearer, same length
 * @LATTICE_AI_TONE_SHORTER: shorter
 * @LATTICE_AI_TONE_FRIENDLIER: warmer and friendlier
 * @LATTICE_AI_TONE_FORMAL: more formal
 * @LATTICE_AI_TONE_GRAMMAR: only spelling and grammar fixed
 *
 * How %LATTICE_AI_FEATURE_REPHRASE rewrites a draft.
 */
typedef enum
{
	LATTICE_AI_TONE_CLEARER,
	LATTICE_AI_TONE_SHORTER,
	LATTICE_AI_TONE_FRIENDLIER,
	LATTICE_AI_TONE_FORMAL,
	LATTICE_AI_TONE_GRAMMAR
} LatticeAiTone;

GType
lattice_ai_tone_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_AI_TONE (lattice_ai_tone_get_type())

/* number of LatticeAiFeature values; not part of the enum so GI does not
 * see a bogus member */
#define LATTICE_AI_N_FEATURES (10)

gboolean
lattice_ai_is_supported(void);

const gchar *
lattice_ai_feature_get_key(
	LatticeAiFeature feature
);

const gchar *
lattice_ai_feature_get_label(
	LatticeAiFeature feature
);

gboolean
lattice_ai_feature_from_key(
	const gchar      *key,
	LatticeAiFeature *feature
);

const gchar *
lattice_ai_tone_get_label(
	LatticeAiTone tone
);

gboolean
lattice_ai_url_is_loopback(
	const gchar *url
);

gboolean
lattice_ai_model_is_cloud(
	const gchar *model
);

/* ── LatticeAiConfirmation ───────────────────────────────────────────── */

typedef struct _LatticeAiConfirmation LatticeAiConfirmation;

GType
lattice_ai_confirmation_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_AI_CONFIRMATION (lattice_ai_confirmation_get_type())

LatticeAiConfirmation *
lattice_ai_confirmation_ref(
	LatticeAiConfirmation *self
);

void
lattice_ai_confirmation_unref(
	LatticeAiConfirmation *self
);

guint
lattice_ai_confirmation_get_n_steps(
	LatticeAiConfirmation *self
);

const gchar *
lattice_ai_confirmation_get_heading(
	LatticeAiConfirmation *self,
	guint                  step
);

const gchar *
lattice_ai_confirmation_get_body(
	LatticeAiConfirmation *self,
	guint                  step
);

const gchar *
lattice_ai_confirmation_get_accept_label(
	LatticeAiConfirmation *self,
	guint                  step
);

const gchar *
lattice_ai_confirmation_get_record(
	LatticeAiConfirmation *self
);

gboolean
lattice_ai_confirmation_get_encrypted(
	LatticeAiConfirmation *self
);

gboolean
lattice_ai_confirmation_get_remote(
	LatticeAiConfirmation *self
);

LatticeAiConfirmation *
lattice_ai_confirmation_for_change(
	LatticeConfig *config,
	const gchar   *key,
	const gchar   *new_value
);

void
lattice_ai_confirmation_accept(
	LatticeAiConfirmation *self,
	LatticeConfig         *config
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeAiConfirmation, lattice_ai_confirmation_unref)

/* ── LatticeAiRequest ────────────────────────────────────────────────── */

typedef struct _LatticeAiRequest LatticeAiRequest;

GType
lattice_ai_request_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_AI_REQUEST (lattice_ai_request_get_type())

LatticeAiRequest *
lattice_ai_request_new(
	LatticeAiFeature feature
);

LatticeAiRequest *
lattice_ai_request_ref(
	LatticeAiRequest *self
);

void
lattice_ai_request_unref(
	LatticeAiRequest *self
);

LatticeAiFeature
lattice_ai_request_get_feature(
	LatticeAiRequest *self
);

void
lattice_ai_request_set_room_id(
	LatticeAiRequest *self,
	const gchar      *room_id
);

const gchar *
lattice_ai_request_get_room_id(
	LatticeAiRequest *self
);

void
lattice_ai_request_set_event_id(
	LatticeAiRequest *self,
	const gchar      *event_id
);

const gchar *
lattice_ai_request_get_event_id(
	LatticeAiRequest *self
);

void
lattice_ai_request_set_range(
	LatticeAiRequest *self,
	gint64            from_ms,
	gint64            until_ms
);

void
lattice_ai_request_set_text(
	LatticeAiRequest *self,
	const gchar      *text
);

const gchar *
lattice_ai_request_get_text(
	LatticeAiRequest *self
);

void
lattice_ai_request_set_tone(
	LatticeAiRequest *self,
	LatticeAiTone     tone
);

void
lattice_ai_request_set_link(
	LatticeAiRequest *self,
	const gchar      *url
);

void
lattice_ai_request_set_owned_dir(
	LatticeAiRequest *self,
	const gchar      *dir
);

void
lattice_ai_request_set_file(
	LatticeAiRequest *self,
	const gchar      *path
);

void
lattice_ai_request_set_image(
	LatticeAiRequest *self,
	GBytes           *bytes,
	const gchar      *mimetype
);

void
lattice_ai_request_set_encrypted(
	LatticeAiRequest *self,
	gboolean          encrypted
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeAiRequest, lattice_ai_request_unref)

/* ── LatticeAiResult ─────────────────────────────────────────────────── */

typedef struct _LatticeAiResult LatticeAiResult;

GType
lattice_ai_result_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_AI_RESULT (lattice_ai_result_get_type())

LatticeAiResult *
lattice_ai_result_ref(
	LatticeAiResult *self
);

void
lattice_ai_result_unref(
	LatticeAiResult *self
);

LatticeAiFeature
lattice_ai_result_get_feature(
	LatticeAiResult *self
);

const gchar *
lattice_ai_result_get_text(
	LatticeAiResult *self
);

const gchar *
lattice_ai_result_get_provider(
	LatticeAiResult *self
);

const gchar *
lattice_ai_result_get_model(
	LatticeAiResult *self
);

gboolean
lattice_ai_result_get_remote(
	LatticeAiResult *self
);

const gchar *
lattice_ai_result_get_room_id(
	LatticeAiResult *self
);

const gchar *
lattice_ai_result_get_event_id(
	LatticeAiResult *self
);

const gchar *
lattice_ai_result_get_lql(
	LatticeAiResult *self
);

const gchar *
lattice_ai_result_get_transcript(
	LatticeAiResult *self
);

const gchar *
lattice_ai_result_get_notice(
	LatticeAiResult *self
);

guint
lattice_ai_result_get_n_messages(
	LatticeAiResult *self
);

gchar *
lattice_ai_result_describe_source(
	LatticeAiResult *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeAiResult, lattice_ai_result_unref)

/* ── LatticeAi ───────────────────────────────────────────────────────── */

#define LATTICE_TYPE_AI (lattice_ai_get_type())

G_DECLARE_FINAL_TYPE(LatticeAi, lattice_ai, LATTICE, AI, GObject)

LatticeAi *
lattice_app_get_ai(
	LatticeApp *self
);

LatticeAi *
lattice_ai_new(
	LatticeApp    *app,
	LatticeConfig *config
);

void
lattice_ai_set_backend(
	LatticeAi        *self,
	LatticeAiBackend *backend
);

LatticeAiBackend *
lattice_ai_get_backend(
	LatticeAi *self
);

gboolean
lattice_ai_get_enabled(
	LatticeAi *self
);

gboolean
lattice_ai_feature_allowed(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	gboolean          encrypted
);

gboolean
lattice_ai_feature_allowed_in_room(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	const gchar      *room_id
);

gboolean
lattice_ai_is_remote(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	gboolean          encrypted
);

gchar *
lattice_ai_describe_destination(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	gboolean          encrypted
);

LatticeAiConfirmation *
lattice_ai_get_confirmation(
	LatticeAi        *self,
	LatticeAiFeature  feature,
	gboolean          encrypted
);

LatticeAiConfirmation *
lattice_ai_get_pending_confirmation(
	LatticeAi        *self,
	LatticeAiRequest *request
);

gboolean
lattice_ai_check(
	LatticeAi         *self,
	LatticeAiRequest  *request,
	GError           **error
);

void
lattice_ai_run_async(
	LatticeAi           *self,
	LatticeAiRequest    *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeAiResult *
lattice_ai_run_finish(
	LatticeAi     *self,
	GAsyncResult  *result,
	GError       **error
);

LatticeAiResult *
lattice_ai_get_last_catch_up(
	LatticeAi *self,
	gint64    *at
);

void
lattice_ai_forget_catch_up(
	LatticeAi *self
);

void
lattice_ai_list_choices_async(
	LatticeAi           *self,
	const gchar         *key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GStrv
lattice_ai_list_choices_finish(
	LatticeAi     *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_ai_set_api_key_async(
	LatticeAi           *self,
	const gchar         *provider,
	const gchar         *api_key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_ai_set_api_key_finish(
	LatticeAi     *self,
	GAsyncResult  *result,
	GError       **error
);

gboolean
lattice_ai_provider_needs_key(
	const gchar *provider
);

G_END_DECLS

#endif /* LATTICE_AI_H */
