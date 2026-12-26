/* lattice-ai-policy.c - which model, whether it is local, whether allowed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything here reads only the config, so it holds in every build (AI=0
 * too) and is the one place the rules live:
 *
 *   - a feature is allowed in a room kind when ai.enabled and its
 *     ai.features.<key>.<kind> switch are both on;
 *   - the model is the room kind's (ai.unencrypted / ai.encrypted), or
 *     ai.media / ai.vision when those name a provider of their own, or
 *     the local triage model;
 *   - a model is local only on Ollama or an OpenAI-compatible server at a
 *     loopback address, decided from the URL without resolving a name;
 *   - sending to a remote model, or decrypted text to any model, needs the
 *     user's agreement first: one step, or two (the second headed "ARE YOU
 *     REALLY SURE!?") for an encrypted room and a remote model.  The
 *     agreement is a record in ai.confirmed naming the room kind and the
 *     destination, so a new provider or host is asked about again.
 */

#include "lattice.h"
#include "ai/lattice-ai-private.h"

#include <string.h>

/* ── features and tones ──────────────────────────────────────────────── */

typedef struct
{
	const gchar *key;
	const gchar *label;
} FeatureInfo;

static const FeatureInfo features[LATTICE_AI_N_FEATURES] = {
	{ "summarize", "Summarize" },
	{ "summarize_range", "Summarize a time range" },
	{ "catch_up", "What did I miss" },
	{ "rephrase", "Rephrase" },
	{ "media_summary", "Summarize audio or video" },
	{ "ask_history", "Ask your history" },
	{ "action_items", "Action items" },
	{ "describe_image", "Describe image" },
	{ "triage", "Notification triage" },
	{ "call_notes", "Call notes" },
};

static const GEnumValue feature_values[] = {
	{ LATTICE_AI_FEATURE_SUMMARIZE, "LATTICE_AI_FEATURE_SUMMARIZE", "summarize" },
	{ LATTICE_AI_FEATURE_SUMMARIZE_RANGE, "LATTICE_AI_FEATURE_SUMMARIZE_RANGE", "summarize-range" },
	{ LATTICE_AI_FEATURE_CATCH_UP, "LATTICE_AI_FEATURE_CATCH_UP", "catch-up" },
	{ LATTICE_AI_FEATURE_REPHRASE, "LATTICE_AI_FEATURE_REPHRASE", "rephrase" },
	{ LATTICE_AI_FEATURE_MEDIA_SUMMARY, "LATTICE_AI_FEATURE_MEDIA_SUMMARY", "media-summary" },
	{ LATTICE_AI_FEATURE_ASK_HISTORY, "LATTICE_AI_FEATURE_ASK_HISTORY", "ask-history" },
	{ LATTICE_AI_FEATURE_ACTION_ITEMS, "LATTICE_AI_FEATURE_ACTION_ITEMS", "action-items" },
	{ LATTICE_AI_FEATURE_DESCRIBE_IMAGE, "LATTICE_AI_FEATURE_DESCRIBE_IMAGE", "describe-image" },
	{ LATTICE_AI_FEATURE_TRIAGE, "LATTICE_AI_FEATURE_TRIAGE", "triage" },
	{ LATTICE_AI_FEATURE_CALL_NOTES, "LATTICE_AI_FEATURE_CALL_NOTES", "call-notes" },
	{ 0, NULL, NULL }
};

static const GEnumValue tone_values[] = {
	{ LATTICE_AI_TONE_CLEARER, "LATTICE_AI_TONE_CLEARER", "clearer" },
	{ LATTICE_AI_TONE_SHORTER, "LATTICE_AI_TONE_SHORTER", "shorter" },
	{ LATTICE_AI_TONE_FRIENDLIER, "LATTICE_AI_TONE_FRIENDLIER", "friendlier" },
	{ LATTICE_AI_TONE_FORMAL, "LATTICE_AI_TONE_FORMAL", "formal" },
	{ LATTICE_AI_TONE_GRAMMAR, "LATTICE_AI_TONE_GRAMMAR", "grammar" },
	{ 0, NULL, NULL }
};

/**
 * lattice_ai_feature_get_type:
 *
 * Returns: the #GType of #LatticeAiFeature
 */
GType
lattice_ai_feature_get_type(void)
{
	static GType type = 0;

	if (g_once_init_enter(&type))
		g_once_init_leave(&type, g_enum_register_static("LatticeAiFeature", feature_values));
	return type;
}

/**
 * lattice_ai_tone_get_type:
 *
 * Returns: the #GType of #LatticeAiTone
 */
GType
lattice_ai_tone_get_type(void)
{
	static GType type = 0;

	if (g_once_init_enter(&type))
		g_once_init_leave(&type, g_enum_register_static("LatticeAiTone", tone_values));
	return type;
}

/**
 * lattice_ai_feature_get_key:
 * @feature: a #LatticeAiFeature
 *
 * The feature's name in the config (`ai.features.<key>`): "summarize",
 * "summarize_range", "catch_up", ...
 *
 * Returns: (transfer none): the key, or %NULL for a value out of range
 */
const gchar *
lattice_ai_feature_get_key(
	LatticeAiFeature feature
){
	if ((guint)feature >= LATTICE_AI_N_FEATURES)
		return NULL;
	return features[feature].key;
}

/**
 * lattice_ai_feature_get_label:
 * @feature: a #LatticeAiFeature
 *
 * The feature's name for people ("Summarize", "What did I miss").
 *
 * Returns: (transfer none): the label, or %NULL for a value out of range
 */
const gchar *
lattice_ai_feature_get_label(
	LatticeAiFeature feature
){
	if ((guint)feature >= LATTICE_AI_N_FEATURES)
		return NULL;
	return features[feature].label;
}

/**
 * lattice_ai_feature_from_key:
 * @key: a key as lattice_ai_feature_get_key() gives it
 * @feature: (out): the feature
 *
 * Returns: %TRUE when @key names a feature
 */
gboolean
lattice_ai_feature_from_key(
	const gchar      *key,
	LatticeAiFeature *feature
){
	guint i;

	if (key == NULL)
		return FALSE;
	for (i = 0; i < LATTICE_AI_N_FEATURES; i++)
	{
		if (g_strcmp0(key, features[i].key) == 0)
		{
			if (feature != NULL)
				*feature = (LatticeAiFeature)i;
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * lattice_ai_tone_get_label:
 * @tone: a #LatticeAiTone
 *
 * Returns: (transfer none): the tone's name for people ("Shorter")
 */
const gchar *
lattice_ai_tone_get_label(
	LatticeAiTone tone
){
	switch (tone)
	{
		case LATTICE_AI_TONE_CLEARER:    return "Clearer";
		case LATTICE_AI_TONE_SHORTER:    return "Shorter";
		case LATTICE_AI_TONE_FRIENDLIER: return "Friendlier";
		case LATTICE_AI_TONE_FORMAL:     return "More formal";
		case LATTICE_AI_TONE_GRAMMAR:    return "Fix grammar only";
		default:                         return NULL;
	}
}

/**
 * lattice_ai_provider_label:
 * @provider: a provider name from the config ("claude", "ollama", ...)
 *
 * Returns: (transfer none): the provider's name for people ("Claude (Anthropic)")
 */
const gchar *
lattice_ai_provider_label(
	const gchar *provider
){
	static const struct { const gchar *name; const gchar *label; } labels[] = {
		{ "ollama", "Ollama" },
		{ "openai-compatible", "an OpenAI-compatible server" },
		{ "claude", "Claude (Anthropic)" },
		{ "openai", "OpenAI" },
		{ "gemini", "Gemini (Google)" },
		{ "grok", "Grok (xAI)" },
		{ "claude-code", "Claude Code (Anthropic)" },
		{ "opencode", "OpenCode" },
		{ "claude-tmux", "Claude Code in tmux (Anthropic)" },
		{ "codex", "Codex (OpenAI)" },
		{ "cursor", "Cursor Agent" },
		{ "grok-build", "Grok Build (xAI)" },
		{ "antigravity", "Antigravity (Google)" },
		{ "acp", "an ACP agent" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(labels); i++)
	{
		if (g_strcmp0(provider, labels[i].name) == 0)
			return labels[i].label;
	}
	return provider != NULL ? provider : "an unknown provider";
}

/**
 * lattice_ai_provider_needs_key:
 * @provider: a provider name from the config
 *
 * Whether @provider needs an API key (kept in lattice's secret store, see
 * lattice_ai_set_api_key_async()): the hosted HTTP APIs do; Ollama, an
 * OpenAI-compatible server and Claude Code (which uses its own login) do
 * not.
 *
 * Returns: %TRUE when a key must be saved before the provider is used
 */
gboolean
lattice_ai_provider_needs_key(
	const gchar *provider
){
	return g_strcmp0(provider, "claude") == 0 || g_strcmp0(provider, "openai") == 0 ||
	       g_strcmp0(provider, "gemini") == 0 || g_strcmp0(provider, "grok") == 0;
}

/* ── loopback ────────────────────────────────────────────────────────── */

/**
 * lattice_ai_url_is_loopback:
 * @url: (nullable): a server URL such as "http://localhost:11434"
 *
 * Whether @url names this computer: `localhost`, a name under
 * `.localhost`, 127.0.0.0/8 or ::1.  A name is never resolved, so one
 * that only resolves to a loopback address still counts as remote: the
 * direction to err in when the answer decides whether to warn.
 *
 * Returns: %TRUE for a loopback URL
 */
gboolean
lattice_ai_url_is_loopback(
	const gchar *url
){
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GInetAddress) address = NULL;
	g_autofree gchar *host = NULL;
	const gchar *raw;
	gsize len;

	if (url == NULL || *url == '\0')
		return FALSE;
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL)
		return FALSE;
	raw = g_uri_get_host(uri);
	if (raw == NULL || *raw == '\0')
		return FALSE;
	len = strlen(raw);
	if (raw[0] == '[' && len > 2 && raw[len - 1] == ']')
		host = g_strndup(raw + 1, len - 2);
	else
		host = g_ascii_strdown(raw, -1);
	if (g_strcmp0(host, "localhost") == 0 || g_str_has_suffix(host, ".localhost"))
		return TRUE;
	address = g_inet_address_new_from_string(host);
	return address != NULL && g_inet_address_get_is_loopback(address);
}

/* ── a view of the config, with one key changed ──────────────────────── */

/*
 * View:
 *
 * The config as it is, or as it would be with @key set to @value: the
 * confirmation for a change has to judge the settings after it.
 */
typedef struct
{
	LatticeConfig *config;
	const gchar   *key;
	const gchar   *value;
} View;

static gchar *
view_string(
	const View  *view,
	const gchar *key
){
	if (view->key != NULL && g_strcmp0(view->key, key) == 0)
		return g_strdup(view->value != NULL ? view->value : "");
	return lattice_config_get_string(view->config, key);
}

static gboolean
view_boolean(
	const View  *view,
	const gchar *key
){
	if (view->key != NULL && g_strcmp0(view->key, key) == 0)
		return view->value != NULL && (g_ascii_strcasecmp(view->value, "true") == 0 ||
		                               g_strcmp0(view->value, "1") == 0);
	return lattice_config_get_boolean(view->config, key);
}

/* ── profiles ────────────────────────────────────────────────────────── */

static LatticeAiProfile *
profile_from_section(
	const View  *view,
	const gchar *section,
	const gchar *provider
){
	LatticeAiProfile *profile;
	g_autofree gchar *model_key = g_strdup_printf("%s.model", section);
	g_autofree gchar *effort_key = g_strdup_printf("%s.effort", section);

	profile = g_new0(LatticeAiProfile, 1);
	profile->section = g_strdup(section);
	profile->provider = g_strdup(provider);
	profile->model = view_string(view, model_key);
	/* the triage decision model has no effort */
	profile->effort = g_strcmp0(section, "ai.triage") != 0 ? view_string(view, effort_key) : NULL;
	if (profile->model == NULL)
		profile->model = g_strdup("");
	if (profile->effort == NULL || *profile->effort == '\0')
	{
		g_free(profile->effort);
		profile->effort = g_strdup("default");
	}
	if (g_strcmp0(provider, "ollama") == 0)
		profile->base_url = view_string(view, "ai.ollama_host");
	else if (g_strcmp0(provider, "openai-compatible") == 0)
		profile->base_url = view_string(view, "ai.openai_compatible_url");
	return profile;
}

static LatticeAiProfile *
view_profile(
	const View       *view,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	const gchar *room_section = encrypted ? "ai.encrypted" : "ai.unencrypted";
	const gchar *override = NULL;
	g_autofree gchar *room_provider = NULL;

	/* triage is a decision model on the local Ollama, whatever else is set */
	if (feature == LATTICE_AI_FEATURE_TRIAGE)
	{
		LatticeAiProfile *profile = profile_from_section(view, "ai.triage", "ollama");

		g_free(profile->effort);
		profile->effort = g_strdup("default");
		return profile;
	}

	if (feature == LATTICE_AI_FEATURE_MEDIA_SUMMARY || feature == LATTICE_AI_FEATURE_CALL_NOTES)
		override = "ai.media";
	else if (feature == LATTICE_AI_FEATURE_DESCRIBE_IMAGE)
		override = "ai.vision";

	if (override != NULL)
	{
		g_autofree gchar *key = g_strdup_printf("%s.provider", override);
		g_autofree gchar *provider = view_string(view, key);

		if (provider != NULL && *provider != '\0' && g_strcmp0(provider, "same") != 0)
			return profile_from_section(view, override, provider);
	}

	{
		g_autofree gchar *key = g_strdup_printf("%s.provider", room_section);

		room_provider = view_string(view, key);
	}
	if (room_provider == NULL || *room_provider == '\0')
	{
		g_free(room_provider);
		room_provider = g_strdup("ollama");
	}
	return profile_from_section(view, room_section, room_provider);
}

/**
 * lattice_ai_profile_resolve: (skip)
 *
 * The model @feature uses in a room of kind @encrypted.
 */
LatticeAiProfile *
lattice_ai_profile_resolve(
	LatticeConfig    *config,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	View view = { config, NULL, NULL };

	g_return_val_if_fail(LATTICE_IS_CONFIG(config), NULL);
	return view_profile(&view, feature, encrypted);
}

/**
 * lattice_ai_profile_free: (skip)
 */
void
lattice_ai_profile_free(
	LatticeAiProfile *profile
){
	if (profile == NULL)
		return;
	g_free(profile->section);
	g_free(profile->provider);
	g_free(profile->model);
	g_free(profile->effort);
	g_free(profile->base_url);
	g_free(profile);
}

/**
 * lattice_ai_model_is_cloud:
 * @model: (nullable): an Ollama model name
 *
 * Whether @model is one of Ollama's cloud models ("kimi-k3:cloud",
 * "gemma4:31b-cloud"): the local server sends their prompts on to
 * ollama.com, so they are remote even on a loopback address.
 *
 * Returns: %TRUE for a cloud model
 */
gboolean
lattice_ai_model_is_cloud(
	const gchar *model
){
	g_autofree gchar *lower = NULL;

	if (model == NULL || *model == '\0')
		return FALSE;
	lower = g_ascii_strdown(model, -1);
	return g_str_has_suffix(lower, ":cloud") || g_str_has_suffix(lower, "-cloud");
}

/**
 * lattice_ai_profile_is_local: (skip)
 *
 * Whether nothing @profile is sent leaves the computer: Ollama or an
 * OpenAI-compatible server, at a loopback address, and not one of
 * Ollama's cloud models (which the local server forwards to ollama.com).
 * Hosted APIs and Claude Code (which sends to Anthropic) are remote.
 */
gboolean
lattice_ai_profile_is_local(
	const LatticeAiProfile *profile
){
	if (profile == NULL)
		return FALSE;
	if (g_strcmp0(profile->provider, "ollama") != 0 &&
	    g_strcmp0(profile->provider, "openai-compatible") != 0)
		return FALSE;
	if (lattice_ai_model_is_cloud(profile->model))
		return FALSE;
	return lattice_ai_url_is_loopback(profile->base_url);
}

/**
 * lattice_ai_profile_check_proxy: (skip)
 *
 * Whether @profile can keep to `matrix.proxy` (@proxy; "" or %NULL: none is
 * set).  What stays on this computer needs no proxy.  The hosted APIs go
 * through it.  A CLI agent and an Ollama that forwards to its cloud connect
 * by themselves, around it, so they are refused while it is set.
 */
gboolean
lattice_ai_profile_check_proxy(
	const LatticeAiProfile  *profile,
	const gchar             *proxy,
	GError                 **error
){
	static const gchar *const over_http[] = {
		"ollama", "openai-compatible", "claude", "openai", "gemini", "grok", NULL
	};

	if (proxy == NULL || *proxy == '\0' || lattice_ai_profile_is_local(profile))
		return TRUE;
	if (!g_str_has_prefix(proxy, "http://") && !g_str_has_prefix(proxy, "https://") &&
	    !g_str_has_prefix(proxy, "socks5://"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		                    "matrix.proxy is not a usable proxy address; nothing is sent without it");
		return FALSE;
	}
	if (lattice_ai_model_is_cloud(profile->model) && lattice_ai_url_is_loopback(profile->base_url))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "a proxy is set (matrix.proxy), but Ollama sends %s's prompts to its cloud by itself, around the "
		            "proxy: nothing was sent (choose a local model)", profile->model);
		return FALSE;
	}
	if (!g_strv_contains(over_http, profile->provider))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "a proxy is set (matrix.proxy), but %s is a program that connects by itself, around the proxy: "
		            "nothing was sent (choose another provider)", lattice_ai_provider_label(profile->provider));
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_ai_profile_fingerprint: (skip)
 *
 * The destination as a confirmation names it: the provider, and for a
 * provider with a server of the user's choosing, that server
 * ("ollama@http://localhost:11434").
 */
gchar *
lattice_ai_profile_fingerprint(
	const LatticeAiProfile *profile
){
	/* a cloud model is a destination of its own: agreeing to the local
	 * server does not agree to what it forwards to ollama.com */
	if (lattice_ai_model_is_cloud(profile->model))
		return g_strdup_printf("%s@%s#%s", profile->provider, profile->base_url != NULL ? profile->base_url : "",
		                       profile->model);
	if (profile->base_url != NULL)
		return g_strdup_printf("%s@%s", profile->provider, profile->base_url);
	return g_strdup(profile->provider);
}

/**
 * lattice_ai_record_for: (skip)
 *
 * The ai.confirmed entry that agrees to @profile for a room kind.
 */
gchar *
lattice_ai_record_for(
	gboolean                encrypted,
	const LatticeAiProfile *profile
){
	g_autofree gchar *fingerprint = lattice_ai_profile_fingerprint(profile);

	return g_strdup_printf("%s:%s", encrypted ? "encrypted" : "unencrypted", fingerprint);
}

/**
 * lattice_ai_config_has_record: (skip)
 */
gboolean
lattice_ai_config_has_record(
	LatticeConfig *config,
	const gchar   *record
){
	g_auto(GStrv) records = lattice_config_get_string_list(config, "ai.confirmed");

	return records != NULL && g_strv_contains((const gchar * const *)records, record);
}

/* ── allowed ─────────────────────────────────────────────────────────── */

static gboolean
view_allowed(
	const View       *view,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	g_autofree gchar *key = NULL;

	if ((guint)feature >= LATTICE_AI_N_FEATURES)
		return FALSE;
	if (!view_boolean(view, "ai.enabled"))
		return FALSE;
	key = g_strdup_printf("ai.features.%s.%s", features[feature].key,
	                      encrypted ? "encrypted" : "unencrypted");
	return view_boolean(view, key);
}

/**
 * lattice_ai_policy_allowed: (skip)
 *
 * ai.enabled and the feature's switch for the room kind.
 */
gboolean
lattice_ai_policy_allowed(
	LatticeConfig    *config,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	View view = { config, NULL, NULL };

	return view_allowed(&view, feature, encrypted);
}

/* ── LatticeAiConfirmation ───────────────────────────────────────────── */

struct _LatticeAiConfirmation
{
	gatomicrefcount  ref_count;
	guint            n_steps;
	gchar           *heading[2];
	gchar           *body[2];
	gchar           *accept[2];
	gchar           *record;
	gboolean         encrypted;
	gboolean         remote;
};

G_DEFINE_BOXED_TYPE(LatticeAiConfirmation, lattice_ai_confirmation, lattice_ai_confirmation_ref,
                    lattice_ai_confirmation_unref)

/**
 * lattice_ai_confirmation_ref:
 * @self: a #LatticeAiConfirmation
 *
 * Returns: (transfer full): @self
 */
LatticeAiConfirmation *
lattice_ai_confirmation_ref(
	LatticeAiConfirmation *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_ref_count_inc(&self->ref_count);
	return self;
}

/**
 * lattice_ai_confirmation_unref:
 * @self: (transfer full): a #LatticeAiConfirmation
 */
void
lattice_ai_confirmation_unref(
	LatticeAiConfirmation *self
){
	guint i;

	if (self == NULL || !g_atomic_ref_count_dec(&self->ref_count))
		return;
	for (i = 0; i < 2; i++)
	{
		g_free(self->heading[i]);
		g_free(self->body[i]);
		g_free(self->accept[i]);
	}
	g_free(self->record);
	g_free(self);
}

/**
 * lattice_ai_confirmation_get_n_steps:
 * @self: a #LatticeAiConfirmation
 *
 * How many dialogs to show, one after the other: 1, or 2 when an encrypted
 * room's messages would go to a remote model.  Declining any step declines
 * the whole confirmation.
 *
 * Returns: 1 or 2
 */
guint
lattice_ai_confirmation_get_n_steps(
	LatticeAiConfirmation *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->n_steps;
}

/**
 * lattice_ai_confirmation_get_heading:
 * @self: a #LatticeAiConfirmation
 * @step: 0 for the first dialog, 1 for the second
 *
 * The dialog's heading.  The second step's is always "ARE YOU REALLY
 * SURE!?".
 *
 * Returns: (transfer none) (nullable): the heading, or %NULL past the last step
 */
const gchar *
lattice_ai_confirmation_get_heading(
	LatticeAiConfirmation *self,
	guint                  step
){
	g_return_val_if_fail(self != NULL, NULL);
	return step < self->n_steps ? self->heading[step] : NULL;
}

/**
 * lattice_ai_confirmation_get_body:
 * @self: a #LatticeAiConfirmation
 * @step: the step
 *
 * The dialog's text.  The second step's starts with "ARE YOU REALLY
 * SURE!?" too, for a frontend that shows only the body.
 *
 * Returns: (transfer none) (nullable): the text, or %NULL past the last step
 */
const gchar *
lattice_ai_confirmation_get_body(
	LatticeAiConfirmation *self,
	guint                  step
){
	g_return_val_if_fail(self != NULL, NULL);
	return step < self->n_steps ? self->body[step] : NULL;
}

/**
 * lattice_ai_confirmation_get_accept_label:
 * @self: a #LatticeAiConfirmation
 * @step: the step
 *
 * The label of the button that agrees.  The one that declines is the
 * frontend's ("Cancel"), and is the default.
 *
 * Returns: (transfer none) (nullable): the label, or %NULL past the last step
 */
const gchar *
lattice_ai_confirmation_get_accept_label(
	LatticeAiConfirmation *self,
	guint                  step
){
	g_return_val_if_fail(self != NULL, NULL);
	return step < self->n_steps ? self->accept[step] : NULL;
}

/**
 * lattice_ai_confirmation_get_record:
 * @self: a #LatticeAiConfirmation
 *
 * The entry lattice_ai_confirmation_accept() adds to ai.confirmed
 * ("encrypted:claude").
 *
 * Returns: (transfer none): the record
 */
const gchar *
lattice_ai_confirmation_get_record(
	LatticeAiConfirmation *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->record;
}

/**
 * lattice_ai_confirmation_get_encrypted:
 * @self: a #LatticeAiConfirmation
 *
 * Returns: whether it is about encrypted rooms
 */
gboolean
lattice_ai_confirmation_get_encrypted(
	LatticeAiConfirmation *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->encrypted;
}

/**
 * lattice_ai_confirmation_get_remote:
 * @self: a #LatticeAiConfirmation
 *
 * Returns: whether the model it is about is outside this computer
 */
gboolean
lattice_ai_confirmation_get_remote(
	LatticeAiConfirmation *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->remote;
}

/*
 * confirmation_build:
 *
 * What to ask before @profile gets text from a room of kind @encrypted,
 * or NULL when nothing needs asking (an unencrypted room and a local
 * model).
 */
static LatticeAiConfirmation *
confirmation_build(
	gboolean                encrypted,
	const LatticeAiProfile *profile
){
	LatticeAiConfirmation *self;
	const gchar *who = lattice_ai_provider_label(profile->provider);
	gboolean remote = !lattice_ai_profile_is_local(profile);
	g_autofree gchar *where = NULL;

	if (!encrypted && !remote)
		return NULL;

	self = g_new0(LatticeAiConfirmation, 1);
	g_atomic_ref_count_init(&self->ref_count);
	self->encrypted = encrypted;
	self->remote = remote;
	self->record = lattice_ai_record_for(encrypted, profile);

	if (lattice_ai_model_is_cloud(profile->model))
		where = g_strdup_printf("Ollama's cloud (the model %s, through %s)", profile->model,
		                        profile->base_url != NULL ? profile->base_url : "Ollama");
	else if (profile->base_url != NULL && *profile->base_url != '\0')
		where = g_strdup_printf("%s at %s", who, profile->base_url);
	else
		where = g_strdup(who);

	if (!encrypted)
	{
		/* unencrypted room, remote model: one ordinary warning */
		self->n_steps = 1;
		self->heading[0] = g_strdup_printf("Send messages to %s?", who);
		self->body[0] = g_strdup_printf(
			"AI features in unencrypted rooms will send the messages they work on to %s, "
			"which is not on this computer. The provider can read them, and may log or keep "
			"them under its own terms.\n\n"
			"Nothing is sent until you use an AI action, and only the messages that action needs.",
			where);
		self->accept[0] = g_strdup_printf("Send to %s", who);
		return self;
	}

	if (!remote)
	{
		/* encrypted room, local model: one warning about plaintext leaving lattice */
		self->n_steps = 1;
		self->heading[0] = g_strdup("Use AI in encrypted rooms?");
		self->body[0] = g_strdup_printf(
			"AI features in encrypted rooms will decrypt the messages they work on and give "
			"the text to %s. It stays on this computer, but outside lattice's encrypted "
			"store: the server may keep it in its own logs or history.",
			where);
		self->accept[0] = g_strdup("Allow");
		return self;
	}

	/* encrypted room, remote model: an ordinary warning, then the loud one */
	self->n_steps = 2;
	self->heading[0] = g_strdup_printf("Send encrypted messages to %s?", who);
	self->body[0] = g_strdup_printf(
		"Messages in encrypted rooms are end-to-end encrypted: only the people in the room can "
		"read them. AI features there will decrypt the messages they work on and send the text "
		"to %s, which is not on this computer. The provider can read, log and keep it, and the "
		"people who wrote those messages never agreed to that.",
		where);
	self->accept[0] = g_strdup("Continue");
	self->heading[1] = g_strdup("ARE YOU REALLY SURE!?");
	self->body[1] = g_strdup_printf(
		"ARE YOU REALLY SURE!? This undoes end-to-end encryption for every message an AI feature "
		"touches in your encrypted rooms: %s receives their plain text. Other people's private "
		"messages will leave this computer. Only continue if everyone in those rooms would agree.",
		where);
	self->accept[1] = g_strdup_printf("Send encrypted messages to %s", who);
	return self;
}

/*
 * view_pending:
 *
 * The confirmation @feature still needs in a room of kind @encrypted
 * under @view, or NULL: none when the feature is not allowed, none when
 * nothing needs asking, none when it was agreed to already.
 */
static LatticeAiConfirmation *
view_pending(
	const View       *view,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	g_autoptr(LatticeAiProfile) profile = NULL;
	LatticeAiConfirmation *confirmation;

	if (!view_allowed(view, feature, encrypted))
		return NULL;
	profile = view_profile(view, feature, encrypted);
	confirmation = confirmation_build(encrypted, profile);
	if (confirmation != NULL && lattice_ai_config_has_record(view->config, confirmation->record))
	{
		lattice_ai_confirmation_unref(confirmation);
		return NULL;
	}
	return confirmation;
}

/**
 * lattice_ai_policy_confirmation: (skip)
 *
 * What still has to be agreed to before @feature runs in a room of kind
 * @encrypted, or %NULL.  Asked whether or not the feature is allowed, so
 * a frontend can explain a refusal and a confirmation the same way.
 */
LatticeAiConfirmation *
lattice_ai_policy_confirmation(
	LatticeConfig    *config,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	g_autoptr(LatticeAiProfile) profile = NULL;
	LatticeAiConfirmation *confirmation;

	profile = lattice_ai_profile_resolve(config, feature, encrypted);
	confirmation = confirmation_build(encrypted, profile);
	if (confirmation != NULL && lattice_ai_config_has_record(config, confirmation->record))
	{
		lattice_ai_confirmation_unref(confirmation);
		return NULL;
	}
	return confirmation;
}

/**
 * lattice_ai_confirmation_for_change:
 * @config: the config about to change
 * @key: the option being set
 * @new_value: its new value, as YAML scalar text ("true", "claude")
 *
 * What a settings view asks before writing @key: the confirmation the
 * change brings on, or %NULL when it brings none (it is then written at
 * once).  Turning on an encrypted feature while the encrypted model is
 * remote, choosing a remote provider, pointing Ollama at another host,
 * turning AI on: each of those can bring one on.  When several destinations
 * are newly needed, the one with the most steps is asked about; the rest
 * are asked about when a feature first uses them.
 *
 * Declining leaves the old value; accepting is
 * lattice_ai_confirmation_accept(), then the write.
 *
 * |[<!-- language="C" -->
 * g_autoptr(LatticeAiConfirmation) c =
 *     lattice_ai_confirmation_for_change(config, "ai.features.summarize.encrypted", "true");
 *
 * if (c == NULL)
 *     lattice_config_set_boolean(config, "ai.features.summarize.encrypted", TRUE, NULL);
 * else
 *     show_steps(c);  // then lattice_ai_confirmation_accept() and the write
 * ]|
 *
 * Returns: (transfer full) (nullable): what to ask, or %NULL
 */
LatticeAiConfirmation *
lattice_ai_confirmation_for_change(
	LatticeConfig *config,
	const gchar   *key,
	const gchar   *new_value
){
	View before = { config, NULL, NULL };
	View after = { config, key, new_value };
	LatticeAiConfirmation *best = NULL;
	guint i;
	gint kind;

	g_return_val_if_fail(LATTICE_IS_CONFIG(config), NULL);
	g_return_val_if_fail(key != NULL, NULL);

	if (!g_str_has_prefix(key, "ai."))
		return NULL;

	for (kind = 0; kind < 2; kind++)
	{
		for (i = 0; i < LATTICE_AI_N_FEATURES; i++)
		{
			g_autoptr(LatticeAiConfirmation) was = view_pending(&before, (LatticeAiFeature)i, kind == 1);
			LatticeAiConfirmation *now = view_pending(&after, (LatticeAiFeature)i, kind == 1);

			/* only what this change brings on: already pending is asked at use */
			if (now == NULL || (was != NULL && g_strcmp0(was->record, now->record) == 0))
			{
				if (now != NULL)
					lattice_ai_confirmation_unref(now);
				continue;
			}
			if (best == NULL || now->n_steps > best->n_steps)
			{
				if (best != NULL)
					lattice_ai_confirmation_unref(best);
				best = now;
			}
			else
				lattice_ai_confirmation_unref(now);
		}
	}
	return best;
}

/**
 * lattice_ai_confirmation_accept:
 * @self: a #LatticeAiConfirmation the user agreed to, every step
 * @config: the config to record it in
 *
 * Adds the confirmation's record to ai.confirmed, so it is not asked
 * again for this room kind and destination.  The caller saves the config
 * as it does after any setting.
 */
void
lattice_ai_confirmation_accept(
	LatticeAiConfirmation *self,
	LatticeConfig         *config
){
	g_auto(GStrv) records = NULL;
	g_autoptr(GPtrArray) next = NULL;
	guint i;

	g_return_if_fail(self != NULL);
	g_return_if_fail(LATTICE_IS_CONFIG(config));

	if (lattice_ai_config_has_record(config, self->record))
		return;
	records = lattice_config_get_string_list(config, "ai.confirmed");
	next = g_ptr_array_new();
	for (i = 0; records != NULL && records[i] != NULL; i++)
	{
		if (*records[i] != '\0')
			g_ptr_array_add(next, records[i]);
	}
	g_ptr_array_add(next, self->record);
	g_ptr_array_add(next, NULL);
	if (!lattice_config_set_string_list(config, "ai.confirmed", (const gchar * const *)next->pdata, NULL))
		g_warning("ai: could not record the confirmation %s", self->record);
}
