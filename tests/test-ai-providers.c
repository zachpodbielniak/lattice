/* test-ai-providers.c - AI providers: locality, keys, choices
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Loopback and locality, the keys (the secret store; the environment is
 * ignored), the choices (models, efforts, providers, a refresh replaced
 * by another), the feature keys and matrix.proxy.  With AI=1 also ai-glib
 * behind the default backend: a local server as the proxy, a fake claude.
 *
 * The fake backend, the fixture and the shared helpers are in
 * lattice-test-ai.h.
 */

#include "lattice-test-ai.h"
#include <libsoup/soup.h>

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

/* ── matrix.proxy ────────────────────────────────────────────────────── */

/*
 * test_proxy_policy:
 *
 * With matrix.proxy set a hosted API is given the proxy, a program that
 * connects by itself and an Ollama cloud model are refused before anything
 * (the confirmation included), a proxy that is none stops everything
 * remote, and a model on this computer is left alone.
 */
static void
test_proxy_policy(
	Fixture       *f,
	gconstpointer  data
){
	static const gchar *const around[] = { "claude-code", "claude-tmux", "opencode", "grok-build" };
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
	g_autoptr(LatticeAiResult) local = NULL;
	g_autoptr(LatticeAiResult) hosted = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	lattice_ai_request_set_text(request, "make this nicer");
	set_string(f, "matrix.proxy", "socks5://127.0.0.1:9050");

	local = run_ok(f, request);
	g_assert_null(lattice_ai_call_get_proxy(last_call(f->fake)));

	for (i = 0; i < G_N_ELEMENTS(around); i++)
	{
		set_string(f, "ai.unencrypted.provider", around[i]);
		g_assert_null(run(f, request, NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
		g_assert_nonnull(strstr(error->message, "matrix.proxy"));
		g_clear_error(&error);
		g_assert_null(choices(f, "ai.unencrypted.model", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
		g_clear_error(&error);
	}
	set_string(f, "ai.unencrypted.provider", "ollama");
	set_string(f, "ai.unencrypted.model", "kimi-k3:cloud");
	g_assert_null(run(f, request, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_cmpuint(f->fake->calls->len, ==, 1);

	set_string(f, "ai.unencrypted.provider", "claude");
	set_string(f, "ai.unencrypted.model", "");
	agree(f, LATTICE_AI_FEATURE_REPHRASE, FALSE);
	hosted = run_ok(f, request);
	g_assert_cmpstr(lattice_ai_call_get_proxy(last_call(f->fake)), ==, "socks5://127.0.0.1:9050");
	g_assert_cmpuint(f->fake->calls->len, ==, 2);

	set_string(f, "matrix.proxy", "nonsense");
	g_assert_null(run(f, request, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_assert_cmpuint(f->fake->calls->len, ==, 2);
}

/* ── the default backend (AI=1) ──────────────────────────────────────── */

typedef struct
{
	SoupServer  *server;
	gchar       *url;      /* http://127.0.0.1:port */
	gchar       *host;     /* the host the last request was for */
	gchar       *body;     /* what it sent */
	const gchar *type;     /* the answer's */
	const gchar *answer;
} Api;

static void
on_api(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           data
){
	Api *api = data;
	SoupMessageBody *body = soup_server_message_get_request_body(msg);
	g_autoptr(GBytes) bytes = soup_message_body_flatten(body);

	(void)server;
	(void)path;
	(void)query;
	g_free(api->host);
	g_free(api->body);
	api->host = g_strdup(g_uri_get_host(soup_server_message_get_uri(msg)));
	api->body = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
	soup_server_message_set_status(msg, 200, NULL);
	soup_server_message_set_response(msg, api->type, SOUP_MEMORY_COPY, api->answer, strlen(api->answer));
}

static void
api_start(
	Api         *api,
	const gchar *type,
	const gchar *answer
){
	g_autoptr(GError) error = NULL;
	GSList *uris;

	memset(api, 0, sizeof *api);
	api->type = type;
	api->answer = answer;
	api->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(api->server, NULL, on_api, api, NULL);
	g_assert_true(soup_server_listen_local(api->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(api->server);
	api->url = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
}

static void
api_stop(
	Api *api
){
	g_clear_object(&api->server);
	g_free(api->url);
	g_free(api->host);
	g_free(api->body);
}

typedef struct
{
	gboolean  done;
	gchar    *text;
	GError   *error;
} ChatWait;

static void
on_chat(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ChatWait *w = data;

	w->text = lattice_ai_backend_chat_stream_finish(LATTICE_AI_BACKEND(source), result, &w->error);
	w->done = TRUE;
}

static void
on_chat_piece(
	const gchar *delta,
	gpointer     data
){
	(void)delta;
	(void)data;
}

static gchar *
chat(
	LatticeAiBackend  *backend,
	LatticeAiCall     *call,
	GError           **error
){
	ChatWait w = { FALSE, NULL, NULL };

	lattice_ai_call_set_prompt(call, "hello");
	lattice_ai_backend_chat_stream_async(backend, call, on_chat_piece, NULL, NULL, on_chat, &w);
	while (!w.done)
		g_main_context_iteration(NULL, TRUE);
	if (w.error != NULL)
		g_propagate_error(error, w.error);
	return w.text;
}

#define SSE_HALF \
	"data: {\"id\":\"c\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\"," \
	"\"content\":\"Half an\"},\"finish_reason\":null}]}\n\n" \
	"data: {\"id\":\"c\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"length\"}]}\n\n" \
	"data: [DONE]\n\n"

/* A request for a host that does not exist is answered by the proxy, and
 * an answer that hit the token limit says so. */
static void
test_backend_proxy(void)
{
	g_autoptr(LatticeAiBackend) backend = lattice_ai_backend_new_default();
	g_autoptr(LatticeAiCall) call = NULL;
	g_autoptr(LatticeAiCall) program = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	Api api;

	if (backend == NULL)
	{
		g_test_skip("built without AI=1");
		return;
	}
	api_start(&api, "text/event-stream", SSE_HALF);
	call = lattice_ai_call_new("openai-compatible", "m", "default", "http://ai.invalid/v1");
	lattice_ai_call_set_max_tokens(call, 7);
	lattice_ai_call_set_proxy(call, api.url);
	text = chat(backend, call, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(text, ==, "Half an");
	g_assert_cmpstr(api.host, ==, "ai.invalid");
	g_assert_nonnull(lattice_ai_call_get_cut_off(call));
	g_assert_nonnull(strstr(lattice_ai_call_get_cut_off(call), "7 tokens"));

	/* the backend refuses by itself, too */
	program = lattice_ai_call_new("claude-code", "", "default", NULL);
	lattice_ai_call_set_proxy(program, api.url);
	g_assert_null(chat(backend, program, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	api_stop(&api);
}

/* A Claude 5 model takes an effort as output_config, and refuses the
 * thinking budget older ones took (ai-glib v0.25.6). */
static void
test_backend_claude_effort(void)
{
	g_autoptr(LatticeAiBackend) backend = lattice_ai_backend_new_default();
	g_autoptr(LatticeAiCall) call = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	Api api;

	if (backend == NULL)
	{
		g_test_skip("built without AI=1");
		return;
	}
	/* no end of the message: only what was asked matters here */
	api_start(&api, "text/event-stream", "");
	call = lattice_ai_call_new("claude", "claude-sonnet-5", "high", "http://ai.invalid");
	lattice_ai_call_set_api_key(call, "not-a-key");
	lattice_ai_call_set_proxy(call, api.url);
	text = chat(backend, call, &error);
	g_assert_null(text);
	g_assert_nonnull(error);
	g_assert_nonnull(api.body);
	g_assert_nonnull(strstr(api.body, "\"output_config\""));
	g_assert_nonnull(strstr(api.body, "\"high\""));
	g_assert_null(strstr(api.body, "budget_tokens"));
	api_stop(&api);
}

/* A claude that is killed after half an answer is a failure, not the
 * answer (ai-glib v0.26.0). */
static void
test_backend_killed(void)
{
	g_autoptr(LatticeAiBackend) backend = lattice_ai_backend_new_default();
	g_autoptr(LatticeAiCall) call = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *log = NULL;
	g_autofree gchar *program = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *old = g_strdup(g_getenv("PATH"));

	if (backend == NULL)
	{
		g_test_skip("built without AI=1");
		return;
	}
	dir = g_dir_make_tmp("lattice-test-ai-XXXXXX", &error);
	g_assert_no_error(error);
	log = g_build_filename(dir, "log", NULL);
	program = fake_program(dir, "claude", log,
		"IFS= read -r p || true\n"
		"echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Half an\"}]}}'\n"
		"kill -KILL $$");
	path = g_strdup_printf("%s:%s", dir, old);
	g_setenv("PATH", path, TRUE);

	call = lattice_ai_call_new("claude-code", "", "default", NULL);
	text = chat(backend, call, &error);
	g_assert_null(text);
	g_assert_nonnull(error);
	/* it was the fake that ran */
	g_assert_true(g_file_test(log, G_FILE_TEST_EXISTS));

	g_setenv("PATH", old, TRUE);
	g_assert_cmpint(g_unlink(program), ==, 0);
	g_assert_cmpint(g_unlink(log), ==, 0);
	g_assert_cmpint(g_rmdir(dir), ==, 0);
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
	ADD("/ai/proxy/policy", test_proxy_policy);
#undef ADD
	g_test_add_func("/ai/backend/proxy", test_backend_proxy);
	g_test_add_func("/ai/backend/claude-effort", test_backend_claude_effort);
	g_test_add_func("/ai/backend/killed", test_backend_killed);
	return g_test_run();
}
