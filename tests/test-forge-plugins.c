/* test-forge-plugins.c - the GitLab, GitHub and Forgejo plugins' tokens
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The built-in forge plugins (glab-issue, gh-issue, fj-issue; Lua) against
 * a mock forge: a SoupServer on 127.0.0.1 (plain http, which a plugin may
 * use only to this computer) answering the issue and list routes and
 * recording every request with its Authorization header.  Checked: with no
 * token a request carries none (public projects); with one in the secret
 * store lattice adds it as each forge expects (Bearer for GitLab and
 * GitHub, "token" for Forgejo), to the host only, for commands and widgets
 * alike; the configuration says "saved", never the token; changing the
 * host forgets the token, so it never reaches the new site; a 401 and a
 * 404 are explained in words that point at the token.
 */

#include <lattice.h>
#include <libsoup/soup.h>
#include <string.h>

#define WAIT_US (8 * G_USEC_PER_SEC)

/* ── the mock forge ───────────────────────────────────────────────────── */

typedef struct
{
	SoupServer *server;
	gchar      *base;      /* http://127.0.0.1:PORT */
	GPtrArray  *log;       /* "METHOD path | auth" per request */
	gchar      *query;     /* the last request's, NULL for none */
	GHashTable *answers;   /* "METHOD path" -> "STATUS\nbody" */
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
	const gchar *auth = soup_message_headers_get_one(soup_server_message_get_request_headers(msg), "Authorization");
	/* the path, decoded: GitLab's %2F project ids arrive as slashes */
	g_autofree gchar *key = g_strdup_printf("%s %s", method, g_uri_get_path(soup_server_message_get_uri(msg)));
	const gchar *answer;
	g_auto(GStrv) parts = NULL;

	(void)server;
	(void)path;
	(void)query;
	g_ptr_array_add(m->log, g_strdup_printf("%s | %s", key, auth != NULL ? auth : "-"));
	g_free(m->query);
	m->query = g_strdup(g_uri_get_query(soup_server_message_get_uri(msg)));
	answer = g_hash_table_lookup(m->answers, key);
	if (answer == NULL)
		answer = "404\n{\"message\":\"404 Not Found\"}";
	parts = g_strsplit(answer, "\n", 2);
	soup_server_message_set_status(msg, (guint)g_ascii_strtoull(parts[0], NULL, 10), NULL);
	soup_server_message_set_response(msg, "application/json", SOUP_MEMORY_COPY, parts[1], strlen(parts[1]));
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
	g_free(m->query);
	g_ptr_array_unref(m->log);
	g_hash_table_unref(m->answers);
	g_free(m);
}

static void
mock_answer(
	Mock        *m,
	const gchar *request,
	const gchar *status_and_body
){
	g_hash_table_replace(m->answers, g_strdup(request), g_strdup(status_and_body));
}

/* the last request logged that starts with @prefix, or NULL */
static const gchar *
mock_find(
	Mock        *m,
	const gchar *prefix
){
	guint i;

	for (i = m->log->len; i > 0; i--)
		if (g_str_has_prefix(g_ptr_array_index(m->log, i - 1), prefix))
			return g_ptr_array_index(m->log, i - 1);
	return NULL;
}

/* ── the three plugins, loaded ────────────────────────────────────────── */

/* each forge: its plugin, its command, the issue route, the header
 * lattice must add for the token "tk_secret" */
typedef struct
{
	const gchar *plugin;
	const gchar *command;
	const gchar *route;
	const gchar *auth;
} Forge;

static const Forge FORGES[] = {
	{ "glab-issue", "/glab group/app#7", "GET /api/v4/projects/group/app/issues/7", "Bearer tk_secret" },
	{ "gh-issue",   "/gh owner/app#7",   "GET /api/v3/repos/owner/app/issues/7",      "Bearer tk_secret" },
	{ "fj-issue",   "/fj owner/app#7",   "GET /api/v1/repos/owner/app/issues/7",      "token tk_secret" },
};

#define ISSUE "200\n{\"title\":\"Private bug\",\"state\":\"opened\",\"web_url\":\"x\",\"html_url\":\"x\"}"

typedef struct
{
	Mock                 *mock;
	LatticeConfig        *config;
	LatticeApp           *app;
	LatticePluginManager *plugins;
	GPtrArray            *notes;   /* "plugin: title: body" */
} Fixture;

static void
on_notification(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *body,
	gpointer              user_data
){
	Fixture *f = user_data;

	(void)manager;
	g_ptr_array_add(f->notes, g_strdup_printf("%s: %s: %s", plugin_id, title, body));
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

/* points every forge plugin at @base, turns it on and approves it */
static void
point_at(
	Fixture     *f,
	const gchar *base
){
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		g_assert_true(lattice_plugin_manager_set_setting(f->plugins, FORGES[i].plugin, "host", base, &error));
		g_assert_no_error(error);
	}
	lattice_plugin_manager_load_all(f->plugins);
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		LatticePlugin *plugin = lattice_plugin_manager_lookup(f->plugins, FORGES[i].plugin);

		g_assert_nonnull(plugin);
		g_assert_true(lattice_plugin_manager_approve(f->plugins, plugin, &error));
		g_assert_no_error(error);
	}
	lattice_plugin_manager_load_all(f->plugins);
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		LatticePlugin *plugin = lattice_plugin_manager_lookup(f->plugins, FORGES[i].plugin);

		if (lattice_plugin_get_state(plugin) != LATTICE_PLUGIN_STATE_LOADED)
			g_error("%s did not load: %s", FORGES[i].plugin, lattice_plugin_get_state_reason(plugin));
	}
}

static gboolean
fixture_setup(
	Fixture *f
){
	g_autofree gchar *dir = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", NULL);
	const gchar *path[] = { dir, NULL };

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return FALSE;
	}
	f->mock = mock_new();
	f->notes = g_ptr_array_new_with_free_func(g_free);
	f->config = lattice_config_new();
	f->app = lattice_app_new(f->config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(f->app));
	f->plugins = lattice_app_get_plugins(f->app);
	g_signal_connect(f->plugins, "notification", G_CALLBACK(on_notification), f);
	lattice_plugin_manager_set_search_path(f->plugins, path);
	lattice_plugin_manager_load_all(f->plugins);
	point_at(f, f->mock->base);
	return TRUE;
}

static void
fixture_teardown(
	Fixture *f
){
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	if (f->mock != NULL)
		mock_free(f->mock);
	if (f->notes != NULL)
		g_ptr_array_unref(f->notes);
}

/* the token, for each forge plugin */
static void
set_tokens(
	Fixture *f
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		gboolean done = FALSE;

		lattice_plugin_manager_set_secret_async(f->plugins, FORGES[i].plugin, "token", "tk_secret", NULL,
		                                        on_secret_set, &done);
		spin_until(&done);
	}
	lattice_plugin_manager_load_all(f->plugins);
}

/* runs @line and waits for the notification it ends in; returns its text */
static const gchar *
run_and_wait(
	Fixture     *f,
	const gchar *line
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	guint before = f->notes->len;
	gint64 until;

	if (!lattice_plugin_manager_run_command(f->plugins, "!room:test", line, &said, &error))
		g_error("%s: %s", line, error->message);
	until = g_get_monotonic_time() + WAIT_US;
	while (f->notes->len == before && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(f->notes->len, >, before);
	return g_ptr_array_index(f->notes, f->notes->len - 1);
}

/* fails with the whole note when it lacks @needle */
static void
assert_says(
	const gchar *note,
	const gchar *needle
){
	if (strstr(note, needle) == NULL)
		g_error("expected \"%s\" in: %s", needle, note);
}

/* ── tests ────────────────────────────────────────────────────────────── */

/* no token: no header (public projects), as before */
static void
test_without_token(void)
{
	Fixture f = { 0 };
	guint i;

	if (!fixture_setup(&f))
		return;
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		g_autofree gchar *want = g_strdup_printf("%s | -", FORGES[i].route);

		mock_answer(f.mock, FORGES[i].route, ISSUE);
		assert_says(run_and_wait(&f, FORGES[i].command), "Private bug");
		g_assert_cmpstr(mock_find(f.mock, FORGES[i].route), ==, want);
	}
	fixture_teardown(&f);
}

/* a token: added by lattice in each forge's form; the configuration only
 * says it is saved */
static void
test_token_header(void)
{
	Fixture f = { 0 };
	g_auto(GStrv) settings = NULL;
	g_autofree gchar *joined = NULL;
	guint i;

	if (!fixture_setup(&f))
		return;
	set_tokens(&f);
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		g_autofree gchar *want = g_strdup_printf("%s | %s", FORGES[i].route, FORGES[i].auth);
		LatticePlugin *plugin = lattice_plugin_manager_lookup(f.plugins, FORGES[i].plugin);

		mock_answer(f.mock, FORGES[i].route, ISSUE);
		assert_says(run_and_wait(&f, FORGES[i].command), "Private bug");
		g_assert_cmpstr(mock_find(f.mock, FORGES[i].route), ==, want);
		/* the plugin itself never sees the token */
		g_assert_cmpstr(lattice_plugin_get_setting(plugin, "token"), ==, "saved");
	}
	settings = lattice_config_get_string_list(f.config, "plugins.settings");
	joined = g_strjoinv("\n", settings);
	g_assert_nonnull(strstr(joined, "glab-issue:token=saved"));
	g_assert_null(strstr(joined, "tk_secret"));
	fixture_teardown(&f);
}

/*
 * test_token_store_locked:
 *
 * The tokens are saved (the configuration says so) but the secret store
 * is the passphrase one, not unlocked yet: each command fails, saying
 * the store is locked, and no request leaves without the token the
 * plugin was promised.
 */
static void
test_token_store_locked(void)
{
	Fixture f = { 0 };
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", NULL);
	const gchar *path[] = { dir, NULL };
	guint i;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	f.mock = mock_new();
	f.notes = g_ptr_array_new_with_free_func(g_free);
	f.config = lattice_config_new();
	g_assert_true(lattice_config_set_string(f.config, "security.secret_backend", "passphrase", &error));
	g_assert_no_error(error);
	entries = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		g_ptr_array_add(entries, g_strdup_printf("%s:host=%s", FORGES[i].plugin, f.mock->base));
		g_ptr_array_add(entries, g_strdup_printf("%s:token=saved", FORGES[i].plugin));
	}
	g_ptr_array_add(entries, NULL);
	g_assert_true(lattice_config_set_string_list(f.config, "plugins.settings",
	                                             (const gchar *const *)entries->pdata, &error));
	g_assert_no_error(error);
	f.app = lattice_app_new(f.config);
	f.plugins = lattice_app_get_plugins(f.app);
	g_signal_connect(f.plugins, "notification", G_CALLBACK(on_notification), &f);
	lattice_plugin_manager_set_search_path(f.plugins, path);
	lattice_plugin_manager_load_all(f.plugins);
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		g_assert_true(lattice_plugin_manager_approve(f.plugins, lattice_plugin_manager_lookup(f.plugins,
		                                                                                   FORGES[i].plugin), &error));
		g_assert_no_error(error);
	}
	lattice_plugin_manager_load_all(f.plugins);
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		LatticePlugin *plugin = lattice_plugin_manager_lookup(f.plugins, FORGES[i].plugin);

		g_assert_cmpint(lattice_plugin_get_state(plugin), ==, LATTICE_PLUGIN_STATE_LOADED);
		g_assert_cmpstr(lattice_plugin_get_setting(plugin, "token"), ==, "saved");
		mock_answer(f.mock, FORGES[i].route, ISSUE);
		assert_says(run_and_wait(&f, FORGES[i].command), "locked");
		g_assert_null(mock_find(f.mock, FORGES[i].route));
	}
	fixture_teardown(&f);
}

/*
 * The answer is decoded, not matched: a label and a milestone, which have
 * a title and a state too, come before the issue's own (as Forgejo sends
 * them), and the title's escapes are read.
 */
static void
test_decoded(void)
{
	static const gchar issue[] =
	        "200\n{\"id\":1,\"labels\":[{\"name\":\"a \\\"b\\\"\",\"state\":\"labelled\"}],"
	        "\"milestone\":{\"title\":\"Milestone\",\"state\":\"open\",\"html_url\":\"m\",\"web_url\":\"m\"},"
	        "\"title\":\"Fix \\\"foo\\\" \\u0026 bar\",\"state\":\"closed\",\"html_url\":\"i\",\"web_url\":\"i\"}";
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	guint i;

	if (!fixture_setup(&f))
		return;
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		g_assert_true(lattice_plugin_manager_set_setting(f.plugins, FORGES[i].plugin, "labels", "true", &error));
		g_assert_no_error(error);
		g_assert_true(lattice_plugin_manager_set_setting(f.plugins, FORGES[i].plugin, "detail",
		                                                 "title, state and link", &error));
		g_assert_no_error(error);
	}
	lattice_plugin_manager_load_all(f.plugins);
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		mock_answer(f.mock, FORGES[i].route, issue);
		assert_says(run_and_wait(&f, FORGES[i].command), ": Fix \"foo\" & bar [closed] i (a \"b\")");
		/* an answer that is no JSON is said to be so */
		mock_answer(f.mock, FORGES[i].route, "200\n{\"title\":\"cut");
		assert_says(run_and_wait(&f, FORGES[i].command), "too long to read");
	}
	fixture_teardown(&f);
}

/* the GitHub issues widget asks for issues only: a list would hold pull
 * requests, which left out make it short or empty */
static void
test_github_issues_only(void)
{
	Fixture f = { 0 };
	g_autoptr(GHashTable) config = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeWidgetInstance) w = NULL;
	LatticeWidgetData *data = NULL;
	gint64 until;

	if (!fixture_setup(&f))
		return;
	mock_answer(f.mock, "GET /api/v3/search/issues",
	            "200\n{\"total_count\":1,\"items\":[{\"number\":7,\"title\":\"An issue\",\"state\":\"open\"}]}");
	g_hash_table_insert(config, (gpointer)"repository", (gpointer)"owner/app");
	g_hash_table_insert(config, (gpointer)"limit", (gpointer)"5");
	w = lattice_widget_registry_create_instance(lattice_app_get_widget_registry(f.app), "plugin.gh-issue.issues",
	                                            NULL, config, &error);
	g_assert_no_error(error);
	lattice_widget_instance_refresh(w);
	until = g_get_monotonic_time() + WAIT_US;
	do
	{
		g_main_context_iteration(NULL, FALSE);
		data = lattice_widget_instance_get_data(w);
	} while ((data == NULL || lattice_widget_data_get_n_items(data) == 0) && g_get_monotonic_time() < until);
	g_assert_nonnull(data);
	g_assert_cmpuint(lattice_widget_data_get_n_items(data), ==, 1);
	g_assert_nonnull(mock_find(f.mock, "GET /api/v3/search/issues"));
	g_assert_nonnull(strstr(f.mock->query, "repo:owner/app%20is:issue%20state:open"));
	g_assert_nonnull(strstr(f.mock->query, "per_page=5"));
	fixture_teardown(&f);
}

/* a widget's requests carry the token too */
static void
test_widget_token(void)
{
	Fixture f = { 0 };
	g_autoptr(GHashTable) config = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeWidgetInstance) w = NULL;
	const gchar *req;
	gint64 until;

	if (!fixture_setup(&f))
		return;
	set_tokens(&f);
	mock_answer(f.mock, "GET /api/v4/projects/group/app/issues", "200\n[]");
	g_hash_table_insert(config, (gpointer)"project", (gpointer)"group/app");
	w = lattice_widget_registry_create_instance(lattice_app_get_widget_registry(f.app), "plugin.glab-issue.issues",
	                                            NULL, config, &error);
	g_assert_no_error(error);
	lattice_widget_instance_refresh(w);
	until = g_get_monotonic_time() + WAIT_US;
	while (mock_find(f.mock, "GET /api/v4/projects/group/app/issues") == NULL && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	req = mock_find(f.mock, "GET /api/v4/projects/group/app/issues");
	g_assert_nonnull(req);
	g_assert_true(g_str_has_suffix(req, "| Bearer tk_secret"));
	fixture_teardown(&f);
}

/* another host: the token is forgotten and never sent there */
static void
test_token_bound_to_host(void)
{
	Fixture f = { 0 };
	Mock *other;
	guint i;

	if (!fixture_setup(&f))
		return;
	set_tokens(&f);
	other = mock_new();
	point_at(&f, other->base);
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		g_autofree gchar *want = g_strdup_printf("%s | -", FORGES[i].route);
		LatticePlugin *plugin = lattice_plugin_manager_lookup(f.plugins, FORGES[i].plugin);

		g_assert_null(lattice_plugin_get_setting(plugin, "token"));
		mock_answer(other, FORGES[i].route, ISSUE);
		run_and_wait(&f, FORGES[i].command);
		g_assert_cmpstr(mock_find(other, FORGES[i].route), ==, want);
	}
	fixture_teardown(&f);
	mock_free(other);
}

/* 401 and 404 are explained, pointing at the token */
static void
test_errors_explained(void)
{
	Fixture f = { 0 };
	guint i;

	if (!fixture_setup(&f))
		return;
	for (i = 0; i < G_N_ELEMENTS(FORGES); i++)
	{
		const gchar *note;

		note = run_and_wait(&f, FORGES[i].command);
		assert_says(note, "needs an access token in the plugin's settings");
		mock_answer(f.mock, FORGES[i].route, "401\n{\"message\":\"401 Unauthorized\"}");
		note = run_and_wait(&f, FORGES[i].command);
		assert_says(note, "refused the access token");
	}
	fixture_teardown(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/forge/without-token", test_without_token);
	g_test_add_func("/forge/token-header", test_token_header);
	g_test_add_func("/forge/decoded", test_decoded);
	g_test_add_func("/forge/github-issues-only", test_github_issues_only);
	g_test_add_func("/forge/widget-token", test_widget_token);
	g_test_add_func("/forge/token-bound-to-host", test_token_bound_to_host);
	g_test_add_func("/forge/token-store-locked", test_token_store_locked);
	g_test_add_func("/forge/errors-explained", test_errors_explained);
	return g_test_run();
}
