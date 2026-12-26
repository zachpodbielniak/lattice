/* lattice-ai-private.h - the parts of src/ai/ shared inside liblattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Three layers, so most of the rules hold and are tested in a build
 * without ai-glib (AI=0):
 *
 *   lattice-ai-policy.c     which model a feature uses, whether it is
 *                           local, whether it is allowed, what has to be
 *                           confirmed first (config only);
 *   lattice-ai-prompts.c    what is sent: system prompts, the fenced data
 *                           block, cleaning what comes back;
 *   lattice-ai-transcribe.c local speech-to-text (emacsctl, whisper.cpp,
 *                           a command of the user's), no shell ever;
 *   lattice-ai.c            the LatticeAi object: gathering messages over
 *                           LQL and talking to ai-glib (AI=1 only).
 */

#ifndef LATTICE_AI_PRIVATE_H
#define LATTICE_AI_PRIVATE_H

#include "ai/lattice-ai.h"

G_BEGIN_DECLS

/* ── policy ──────────────────────────────────────────────────────────── */

/*
 * LatticeAiProfile:
 *
 * The model one request goes to, resolved from the config for a feature
 * and a room kind: the room kind's own section (ai.unencrypted,
 * ai.encrypted), or ai.media / ai.vision when they name a provider of
 * their own, or the fixed local triage model.
 */
typedef struct
{
	gchar *section;   /* "ai.encrypted", "ai.media", ... */
	gchar *provider;  /* "ollama", "claude", ... */
	gchar *model;     /* "" for the provider's default */
	gchar *effort;    /* "default", "low", ... */
	gchar *base_url;  /* the server for ollama / openai-compatible, else NULL */
} LatticeAiProfile;

LatticeAiProfile *lattice_ai_profile_resolve(LatticeConfig *config, LatticeAiFeature feature, gboolean encrypted);
void              lattice_ai_profile_free(LatticeAiProfile *profile);
gboolean          lattice_ai_profile_is_local(const LatticeAiProfile *profile);
gboolean          lattice_ai_profile_check_proxy(const LatticeAiProfile *profile, const gchar *proxy, GError **error);
gchar            *lattice_ai_profile_fingerprint(const LatticeAiProfile *profile);
gchar            *lattice_ai_record_for(gboolean encrypted, const LatticeAiProfile *profile);
gboolean          lattice_ai_config_has_record(LatticeConfig *config, const gchar *record);
gboolean          lattice_ai_policy_allowed(LatticeConfig *config, LatticeAiFeature feature, gboolean encrypted);
LatticeAiConfirmation *lattice_ai_policy_confirmation(LatticeConfig *config, LatticeAiFeature feature,
                                                      gboolean encrypted);
const gchar      *lattice_ai_provider_label(const gchar *provider);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeAiProfile, lattice_ai_profile_free)

/* ── prompts ─────────────────────────────────────────────────────────── */

/*
 * LatticeAiLine:
 *
 * One message as the model sees it.
 */
typedef struct
{
	gchar  *room;
	gchar  *sender;
	gchar  *body;
	gchar  *kind;     /* NULL for text, "image", "file", ... */
	gint64  ts_ms;
} LatticeAiLine;

LatticeAiLine *lattice_ai_line_new(const gchar *room, const gchar *sender, const gchar *body,
                                   const gchar *kind, gint64 ts_ms);
void           lattice_ai_line_free(LatticeAiLine *line);

gchar *lattice_ai_prompt_nonce(void);
gchar *lattice_ai_prompt_system(LatticeAiFeature feature, LatticeAiTone tone, const gchar *nonce,
                                const gchar *own_user, const gchar *extra);
gchar *lattice_ai_prompt_data(GPtrArray *lines, const gchar *nonce, const gchar *heading);
gchar *lattice_ai_prompt_text(const gchar *text, const gchar *nonce, const gchar *heading);
gchar *lattice_ai_output_clean(const gchar *text);
gchar *lattice_ai_extract_lql(const gchar *text);
gboolean lattice_ai_output_has_actions(const gchar *text);

/* ── transcription ───────────────────────────────────────────────────── */

gchar *lattice_ai_transcribe_backend(LatticeConfig *config);
GStrv  lattice_ai_transcribe_argv(LatticeConfig *config, const gchar *backend, const gchar *path,
                                  const gchar *wav, const gchar *out, gboolean diarize, GError **error);
GStrv  lattice_ai_transcribe_ffmpeg_argv(LatticeConfig *config, const gchar *input, const gchar *wav,
                                         GError **error);
void   lattice_ai_transcribe_async(LatticeConfig *config, const gchar *path, const gchar *work_dir, gboolean diarize,
                                   GCancellable *cancellable, GAsyncReadyCallback callback,
                                   gpointer user_data);
gchar *lattice_ai_transcribe_finish(GAsyncResult *result, GError **error);

/* ── LatticeAi internals ─────────────────────────────────────────────── */

LatticeConfig   *lattice_ai_get_config_internal(LatticeAi *self);
LatticeNotifier *lattice_ai_triage_notifier_new_internal(LatticeAi *ai, LatticeNotifier *wrapped);

/* triage's verdict on the room list of the account it came for */
void lattice_ai_mark_room_internal(LatticeAi *self, const gchar *account_id, const gchar *room_id,
                                   const gchar *mark);

G_END_DECLS

#endif /* LATTICE_AI_PRIVATE_H */
