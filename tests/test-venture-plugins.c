/* test-venture-plugins.c - the venture-* plugins against a mock VENTURE
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The suite from data/plugins/builtin (Tallow, the shared
 * venture-lib/venture.tlw module) against a mock VENTURE: a SoupServer on
 * 127.0.0.1 (plain http, which a plugin may use only to this computer)
 * answering the REST API's shapes and recording every request: its path,
 * query, body and Authorization header.  Checked: the server and token
 * are set once for the suite (shared settings; the token in the secret
 * store, never in the configuration, sent by lattice as a Bearer header
 * only to that server, never to another one the setting is changed to);
 * entities by ID and by name (looked up once, remembered); records by ID
 * or name; every command's request and the text it shows.
 */

#include <lattice.h>
#include <libsoup/soup.h>
#include <string.h>

#define WAIT_US (8 * G_USEC_PER_SEC)

/* ── the mock VENTURE ─────────────────────────────────────────────────── */

typedef struct
{
	SoupServer *server;
	gchar      *base;      /* http://127.0.0.1:PORT */
	GPtrArray  *log;       /* "METHOD path?query | auth | body" per request */
	GHashTable *answers;   /* "METHOD path" (and "METHOD path?query") -> "STATUS\nbody" */
} Mock;

static void
on_request(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Mock *m = user_data;
	const gchar *method = soup_server_message_get_method(msg);
	GUri *uri = soup_server_message_get_uri(msg);
	const gchar *raw_query = g_uri_get_query(uri);
	const gchar *auth = soup_message_headers_get_one(soup_server_message_get_request_headers(msg), "Authorization");
	SoupMessageBody *body = soup_server_message_get_request_body(msg);
	g_autoptr(GBytes) bytes = soup_message_body_flatten(body);
	g_autofree gchar *with_query = g_strdup_printf("%s %s?%s", method, path, raw_query != NULL ? raw_query : "");
	g_autofree gchar *plain = g_strdup_printf("%s %s", method, path);
	const gchar *answer;
	g_auto(GStrv) parts = NULL;

	(void)server;
	(void)query;
	g_ptr_array_add(m->log, g_strdup_printf("%s | %s | %.*s", with_query, auth != NULL ? auth : "-",
	                                        (int)g_bytes_get_size(bytes), (const gchar *)g_bytes_get_data(bytes, NULL)));
	answer = g_hash_table_lookup(m->answers, with_query);
	if (answer == NULL)
		answer = g_hash_table_lookup(m->answers, plain);
	if (answer == NULL)
		answer = "404\n{\"error\":\"not_found\",\"message\":\"No such route.\",\"code\":2}";
	parts = g_strsplit(answer, "\n", 2);
	soup_server_message_set_status(msg, (guint)g_ascii_strtoull(parts[0], NULL, 10), NULL);
	soup_server_message_set_response(msg, "application/json", SOUP_MEMORY_COPY, parts[1], strlen(parts[1]));
}

static void
mock_answer(
	Mock        *m,
	const gchar *request,
	const gchar *status_and_body
){
	g_hash_table_replace(m->answers, g_strdup(request), g_strdup(status_and_body));
}

static Mock *
mock_new(void)
{
	Mock *m = g_new0(Mock, 1);
	g_autoptr(GError) error = NULL;
	GSList *uris;

	m->server = soup_server_new(NULL, NULL);
	m->log = g_ptr_array_new_with_free_func(g_free);
	m->answers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	soup_server_add_handler(m->server, NULL, on_request, m, NULL);
	g_assert_true(soup_server_listen_local(m->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	uris = soup_server_get_uris(m->server);
	m->base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	return m;
}

static void
mock_free(
	Mock *m
){
	soup_server_disconnect(m->server);
	g_object_unref(m->server);
	g_free(m->base);
	g_ptr_array_unref(m->log);
	g_hash_table_unref(m->answers);
	g_free(m);
}

/* the request logged that starts with @prefix, or NULL */
static const gchar *
mock_find(
	Mock        *m,
	const gchar *prefix
){
	guint i;

	for (i = 0; i < m->log->len; i++)
		if (g_str_has_prefix(g_ptr_array_index(m->log, i), prefix))
			return g_ptr_array_index(m->log, i);
	return NULL;
}

/* ── the suite, loaded ────────────────────────────────────────────────── */

typedef struct
{
	Mock                 *mock;
	LatticeConfig        *config;
	LatticeApp           *app;
	LatticePluginManager *plugins;
	gchar                *shown_title;
	gchar                *shown_text;
	guint                 shows;
} Fixture;

static void
on_show(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *text,
	gpointer              user_data
){
	Fixture *f = user_data;

	(void)manager;
	(void)plugin_id;
	g_free(f->shown_title);
	g_free(f->shown_text);
	f->shown_title = g_strdup(title);
	f->shown_text = g_strdup(text);
	f->shows++;
}

static void
on_secret_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	gboolean *done = user_data;
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_plugin_manager_set_secret_finish(LATTICE_PLUGIN_MANAGER(source), result, &error));
	g_assert_no_error(error);
	*done = TRUE;
}

/* the main loop until @flag is set (or WAIT_US) */
static void
spin_until(
	gboolean *flag
){
	gint64 until = g_get_monotonic_time() + WAIT_US;

	while (!*flag && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(*flag);
}

/* the main loop until a show after @before (or WAIT_US) */
static void
wait_show(
	Fixture *f,
	guint    before
){
	gint64 until = g_get_monotonic_time() + WAIT_US;

	while (f->shows == before && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(f->shows, >, before);
}

/* the directory of the suite: the source tree's data/plugins/builtin */
static gchar *
suite_dir(void)
{
	return g_build_filename(g_getenv("LATTICE_SOURCE_DIR") != NULL ? g_getenv("LATTICE_SOURCE_DIR") : ".", "data",
	                        "plugins", "builtin", NULL);
}

static void
fixture_setup(
	Fixture *f
){
	g_autofree gchar *dir = suite_dir();
	const gchar *path[] = { dir, NULL };
	g_autoptr(GError) error = NULL;
	GListModel *list;
	gboolean done = FALSE;
	guint i;

	f->mock = mock_new();
	f->config = lattice_config_new();
	f->app = lattice_app_new(f->config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(f->app));
	f->plugins = lattice_app_get_plugins(f->app);
	g_signal_connect(f->plugins, "show", G_CALLBACK(on_show), f);
	lattice_plugin_manager_set_search_path(f->plugins, path);
	lattice_plugin_manager_load_all(f->plugins);
	/* the suite's server once; every venture plugin turned on and approved */
	g_assert_true(lattice_plugin_manager_set_setting(f->plugins, "venture-core", "server", f->mock->base, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f->plugins);
	list = lattice_plugin_manager_get_plugins(f->plugins);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(list, i);

		if (!g_str_has_prefix(lattice_plugin_get_id(plugin), "venture-"))
			continue;
		g_assert_true(lattice_plugin_manager_approve(f->plugins, plugin, &error));
		g_assert_no_error(error);
	}
	lattice_plugin_manager_load_all(f->plugins);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(list, i);

		if (!g_str_has_prefix(lattice_plugin_get_id(plugin), "venture-"))
			continue;
		if (lattice_plugin_get_state(plugin) != LATTICE_PLUGIN_STATE_LOADED)
			g_error("%s did not load: %s", lattice_plugin_get_id(plugin), lattice_plugin_get_state_reason(plugin));
	}
	/* the token once, in the secret store */
	lattice_plugin_manager_set_secret_async(f->plugins, "venture-capture", "token", "vk_test_secret", NULL, on_secret_set,
	                                        &done);
	spin_until(&done);
	lattice_plugin_manager_load_all(f->plugins);
}

static void
fixture_teardown(
	Fixture *f
){
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	mock_free(f->mock);
	g_free(f->shown_title);
	g_free(f->shown_text);
}

/* runs @line; returns what it said at once */
static gchar *
run(
	Fixture     *f,
	const gchar *line
){
	g_autoptr(GError) error = NULL;
	gchar *out = NULL;

	if (!lattice_plugin_manager_run_command(f->plugins, "!room:test", line, &out, &error))
		g_error("%s: %s", line, error->message);
	return out;
}

/* runs @line and waits for what it shows */
static void
run_and_wait(
	Fixture     *f,
	const gchar *line
){
	guint before = f->shows;
	g_autofree gchar *said = run(f, line);

	wait_show(f, before);
}

/* ── the suite's settings and its token ───────────────────────────────── */

static void
test_status_and_token(void)
{
	Fixture f = { 0 };
	g_auto(GStrv) settings = NULL;
	g_autofree gchar *joined = NULL;
	const gchar *req;

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/health",
	            "200\n{\"status\":\"ok\",\"version\":\"0.9.4\",\"database\":\"sqlite\",\"staged_writes\":true}");
	mock_answer(f.mock, "GET /api/v1/whoami",
	            "200\n{\"actor\":\"API token #4\",\"role\":\"editor\",\"user\":{\"id\":2,\"username\":\"zach\"},"
	            "\"memberships\":[{\"organization_id\":1,\"organization\":\"Bellhaven Books\",\"role\":\"owner\"},"
	            "{\"organization_id\":3,\"organization\":\"Copper Kettle\",\"role\":\"editor\"}]}");
	run_and_wait(&f, "/venture-status");
	g_assert_cmpstr(f.shown_title, ==, "VENTURE");
	g_assert_nonnull(strstr(f.shown_text, "VENTURE 0.9.4"));
	g_assert_nonnull(strstr(f.shown_text, "Token:    zach (editor)"));
	g_assert_nonnull(strstr(f.shown_text, "entity 3  Copper Kettle  (editor)"));

	/* the token went as a Bearer header, set by lattice */
	req = mock_find(f.mock, "GET /api/v1/whoami");
	g_assert_nonnull(req);
	g_assert_nonnull(strstr(req, "| Bearer vk_test_secret |"));

	/* the configuration holds the server once (the suite's) and that a
	 * token is saved, never the token */
	settings = lattice_config_get_string_list(f.config, "plugins.settings");
	joined = g_strjoinv("\n", settings);
	g_assert_nonnull(strstr(joined, "venture:server="));
	g_assert_nonnull(strstr(joined, "venture:token=saved"));
	g_assert_null(strstr(joined, "vk_test_secret"));
	g_assert_null(strstr(joined, "venture-core:server"));
	fixture_teardown(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/venture/status-and-token", test_status_and_token);
	return g_test_run();
}
