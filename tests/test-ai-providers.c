/* test-ai-providers.c - AI providers: locality, keys, choices
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Loopback and locality, the keys (the secret store; the environment is
 * ignored), the choices (models, efforts, providers, a refresh replaced
 * by another) and the feature keys.
 *
 * The fake backend, the fixture and the shared helpers are in
 * lattice-test-ai.h.
 */

#include "lattice-test-ai.h"

/* ── features and the loopback rule ──────────────────────────────────── */

static void
test_feature_keys(void)
{
	guint i;

	for (i = 0; i < LATTICE_AI_N_FEATURES; i++)
	{
		LatticeAiFeature back;
		g_autofree gchar *key = NULL;
		g_autoptr(LatticeConfig) config = lattice_config_new();

		g_assert_true(lattice_ai_feature_from_key(lattice_ai_feature_get_key((LatticeAiFeature)i), &back));
		g_assert_cmpint(back, ==, i);
		g_assert_nonnull(lattice_ai_feature_get_label((LatticeAiFeature)i));
		/* every feature has both switches in the schema */
		key = g_strdup_printf("ai.features.%s.encrypted", lattice_ai_feature_get_key((LatticeAiFeature)i));
		g_assert_false(lattice_config_get_boolean(config, key));
	}
	g_assert_false(lattice_ai_feature_from_key("nope", NULL));
	g_assert_null(lattice_ai_feature_get_key((LatticeAiFeature)LATTICE_AI_N_FEATURES));
}

static void
test_loopback(void)
{
	g_assert_true(lattice_ai_url_is_loopback("http://localhost:11434"));
	g_assert_true(lattice_ai_url_is_loopback("http://ollama.localhost"));
	g_assert_true(lattice_ai_url_is_loopback("http://127.0.0.1:11434"));
	g_assert_true(lattice_ai_url_is_loopback("http://127.9.9.9"));
	g_assert_true(lattice_ai_url_is_loopback("http://[::1]:11434"));
	g_assert_false(lattice_ai_url_is_loopback("http://192.168.1.20:11434"));
	g_assert_false(lattice_ai_url_is_loopback("https://ollama.example"));
	g_assert_false(lattice_ai_url_is_loopback("http://localhost.example.com"));
	g_assert_false(lattice_ai_url_is_loopback("http://127.0.0.1.nip.io"));
	g_assert_false(lattice_ai_url_is_loopback("localhost:11434"));
	g_assert_false(lattice_ai_url_is_loopback(""));
	g_assert_false(lattice_ai_url_is_loopback(NULL));
}

/* ── choices ─────────────────────────────────────────────────────────── */

static void
test_choices(
	Fixture       *f,
	gconstpointer  data
){
	g_auto(GStrv) models = NULL;
	g_auto(GStrv) efforts = NULL;
	g_auto(GStrv) none = NULL;
	g_auto(GStrv) unreachable = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *joined = NULL;

	models = choices(f, "ai.unencrypted.model", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(models), ==, 3);
	g_assert_true(g_strv_contains((const gchar * const *)models, "gpt-oss:20b"));

	/* efforts follow the model, "default" first */
	set_string(f, "ai.unencrypted.model", "gpt-oss:20b");
	efforts = choices(f, "ai.unencrypted.effort", &error);
	g_assert_no_error(error);
	joined = g_strjoinv(",", efforts);
	g_assert_cmpstr(joined, ==, "default,low,medium,high");
	set_string(f, "ai.unencrypted.model", "llama3.2:3b");
	none = choices(f, "ai.unencrypted.effort", &error);
	g_assert_cmpuint(g_strv_length(none), ==, 1);

	/* a server that does not answer is an error, and the caller keeps its value */
	set_string(f, "ai.ollama_host", "http://localhost:9");
	unreachable = choices(f, "ai.encrypted.model", &error);
	g_assert_null(unreachable);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED);
	g_clear_error(&error);

	/* providers: every name the schema has, less what the backend will not run */
	{
		g_auto(GStrv) providers = choices(f, "ai.unencrypted.provider", &error);
		g_auto(GStrv) media = NULL;
		static const gchar * const cli[] = { "claude-code", "opencode", "claude-tmux", "cursor", "grok-build",
		                                     "antigravity", "acp", NULL };
		guint i;

		g_assert_no_error(error);
		g_assert_cmpstr(providers[0], ==, "ollama");
		for (i = 0; cli[i] != NULL; i++)
			g_assert_true(g_strv_contains((const gchar * const *)providers, cli[i]));
		g_assert_false(g_strv_contains((const gchar * const *)providers, "codex"));
		g_assert_false(g_strv_contains((const gchar * const *)providers, "same"));
		media = choices(f, "ai.media.provider", &error);
		g_assert_no_error(error);
		g_assert_cmpstr(media[0], ==, "same");
	}

	/* not a dynamic key */
	g_assert_null(choices(f, "ai.enabled", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
}

static void
test_keys(void)
{
	LatticeKeymapProfile profiles[] = { LATTICE_KEYMAP_PROFILE_DOOM, LATTICE_KEYMAP_PROFILE_EMACS,
	                                    LATTICE_KEYMAP_PROFILE_VIM };
	const gchar *commands[] = { "ai-summarize", "ai-summarize-range", "ai-catch-up", "ai-rephrase", "ai-ask",
	                            "ai-action-items", "ai-media-summary", "ai-describe-image", "ai-call-notes" };
	guint p;
	guint i;

	/* every AI command has a key in every profile */
	for (p = 0; p < G_N_ELEMENTS(profiles); p++)
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(profiles[p]);

		for (i = 0; i < G_N_ELEMENTS(commands); i++)
		{
			g_autofree gchar *where = lattice_keymap_where_is(map, commands[i]);

			if (where == NULL)
				g_error("%s has no key in profile %u", commands[i], p);
		}
	}
	{
		g_autoptr(LatticeKeymap) emacs = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_EMACS);
		g_autofree gchar *where = lattice_keymap_where_is(emacs, "ai-catch-up");

		g_assert_cmpstr(where, ==, "C-c a m");
	}
}

/* ── choices: a refresh replaced by another ──────────────────────────── */

/*
 * test_choices_refresh_cancelled:
 *
 * A settings view refreshes a model list, then refreshes again and
 * cancels the first while both are in flight.  The first ends cancelled,
 * the second with the list; each callback runs exactly once, and the
 * cancelled one leaves nothing behind (a later call is served from what
 * the second cached).
 */
static void
test_choices_refresh_cancelled(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GCancellable) first_cancel = g_cancellable_new();
	ChoiceWait first = { FALSE, NULL, NULL, 0 };
	ChoiceWait second = { FALSE, NULL, NULL, 0 };
	g_auto(GStrv) cached = NULL;
	g_autoptr(GError) error = NULL;
	gint64 deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;
	gint64 settle;

	f->fake->list_delay_ms = 30;
	lattice_ai_list_choices_async(f->ai, "ai.unencrypted.model", first_cancel, on_choices, &first);
	lattice_ai_list_choices_async(f->ai, "ai.unencrypted.model", NULL, on_choices, &second);
	g_assert_false(first.done);
	g_assert_false(second.done);
	g_cancellable_cancel(first_cancel);
	while ((!first.done || !second.done) && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	/* a little longer: no callback comes twice */
	settle = g_get_monotonic_time() + 100 * G_TIME_SPAN_MILLISECOND;
	while (g_get_monotonic_time() < settle)
		g_main_context_iteration(NULL, FALSE);

	g_assert_cmpuint(first.n, ==, 1);
	g_assert_cmpuint(second.n, ==, 1);
	g_assert_null(first.choices);
	g_assert_error(first.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&first.error);
	g_assert_no_error(second.error);
	g_assert_cmpuint(g_strv_length(second.choices), ==, 3);
	g_assert_true(g_strv_contains((const gchar * const *)second.choices, "gpt-oss:20b"));
	g_strfreev(second.choices);

	/* served from the cache now: at once, even with the server slow */
	f->fake->list_delay_ms = 60000;
	cached = choices(f, "ai.unencrypted.model", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(cached), ==, 3);
}

/*
 * test_offers:
 *
 * Every provider list (each room kind's, media's and vision's) leaves out
 * what the backend will not run with every tool off (the fake: codex),
 * and a request to such a provider -- named by hand in config.yaml -- is
 * refused before anything is sent.
 */
static void
test_offers(
	Fixture       *f,
	gconstpointer  data
){
	static const gchar * const keys[] = {
		"ai.unencrypted.provider", "ai.encrypted.provider", "ai.media.provider", "ai.vision.provider", NULL
	};
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; keys[i] != NULL; i++)
	{
		g_auto(GStrv) providers = choices(f, keys[i], &error);

		g_assert_no_error(error);
		g_assert_true(g_strv_contains((const gchar * const *)providers, "claude-code"));
		g_assert_true(g_strv_contains((const gchar * const *)providers, "opencode"));
		g_assert_false(g_strv_contains((const gchar * const *)providers, "codex"));
	}
	g_assert_true(lattice_ai_backend_offers(LATTICE_AI_BACKEND(f->fake), "claude"));
	g_assert_false(lattice_ai_backend_offers(LATTICE_AI_BACKEND(f->fake), "codex"));

	/* named by hand: refused, nothing sent */
	set_string(f, "ai.unencrypted.provider", "codex");
	agree(f, LATTICE_AI_FEATURE_REPHRASE, FALSE);
	lattice_ai_request_set_text(request, "make this nicer");
	g_assert_null(run(f, request, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_cmpuint(f->fake->calls->len, ==, 0);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	/* nothing in the user's config or secret store is read */
	g_setenv("LATTICE_CONFIG", "/nonexistent/lattice-test-config.yaml", TRUE);

	g_test_add_func("/ai/feature-keys", test_feature_keys);
	g_test_add_func("/ai/loopback", test_loopback);
	g_test_add_func("/ai/keys", test_keys);
#define ADD(path, fn) g_test_add(path, Fixture, NULL, fixture_init, fn, fixture_clear)
	ADD("/ai/choices", test_choices);
	ADD("/ai/choices/refresh-cancelled", test_choices_refresh_cancelled);
	ADD("/ai/providers/offers", test_offers);
#undef ADD
	return g_test_run();
}
