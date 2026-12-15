/* test-plugin-secrets.c - where a secret setting's value goes: a header, a query parameter, a path
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A secret setting (a provider's API key) is put into the plugin's
 * requests by lattice, never handed to the plugin.  Besides a header
 * (the forge plugins, test-forge-plugins.c) it may go, as its manifest
 * says (`as`), into a query parameter (`query:NAME`, GIPHY's api_key) or
 * in place of the URL's `{key}` path segment (`path`, Klipy).  Three
 * mock sites on 127.0.0.1 log every request's path and query:
 *
 *   - the value goes, percent-encoded, to its own site only; another
 *     site in the plugin's scope gets a request without it;
 *   - a `{key}` URL goes out only to the site whose saved secret fills
 *     it; to another site, or before the secret is saved, the request is
 *     refused (LATTICE_ERROR_DENIED) and nothing is sent;
 *   - the value never reaches the plugin (its answers, notifications)
 *     nor lattice's log;
 *   - the manifest's `as` is checked: header, query:NAME (a short name of
 *     letters, digits, - and _), path; header and scheme only with header.
 */

#include "plugin-test-util.h"

#include <libsoup/soup.h>

#define WAIT_US (8 * G_USEC_PER_SEC)

/* a value with characters a URL must escape */
#define SECRET "s3cr/t&x=1 ?"
#define SECRET_ESCAPED "s3cr%2Ft%26x%3D1%20%3F"

typedef struct
{
	SoupServer *server;
	gchar      *base;
	GPtrArray  *log;     /* "path?query" per request */
} Site;

static void
on_site(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Site *s = user_data;
	GUri *uri = soup_server_message_get_uri(msg);
	static const gchar body[] = "{\"ok\":true}";

	(void)server;
	(void)path;
	(void)query;
	/* the path as sent (encoded), so an escaped value shows as escaped */
	g_ptr_array_add(s->log, g_strdup_printf("%s?%s", g_uri_get_path(uri),
	                                        g_uri_get_query(uri) != NULL ? g_uri_get_query(uri) : ""));
	soup_server_message_set_status(msg, 200, NULL);
	soup_server_message_set_response(msg, "application/json", SOUP_MEMORY_STATIC, body, sizeof body - 1);
}

static Site *
site_new(void)
{
	Site *s = g_new0(Site, 1);
	g_autoptr(GError) error = NULL;
	GSList *uris;

	s->log = g_ptr_array_new_with_free_func(g_free);
	s->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(s->server, NULL, on_site, s, NULL);
	g_assert_true(soup_server_listen_local(s->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	uris = soup_server_get_uris(s->server);
	s->base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	return s;
}

static void
site_free(
	Site *s
){
	soup_server_disconnect(s->server);
	g_object_unref(s->server);
	g_ptr_array_unref(s->log);
	g_free(s->base);
	g_free(s);
}

typedef struct
{
	Site                 *q;      /* the query-parameter site */
	Site                 *p;      /* the path site */
	Site                 *other;  /* in scope, no secret */
	LatticeConfig        *config;
	LatticeApp           *app;
	LatticePluginManager *plugins;
	GPtrArray            *notes;
	GPtrArray            *logs;   /* every log message while the test ran */
	gchar                *root;
} Fixture;

static const gchar PLUGIN_SOURCE[] =
	"lattice.register_command('q', '')\n"
	"lattice.register_command('p', '')\n"
	"lattice.register_command('other', '')\n"
	"lattice.register_command('otherkey', '')\n"
	"function on_command(ev)\n"
	"  if ev.command == 'q' then return lattice.http_get(lattice.setting('qsite') .. '/search?q=cats') end\n"
	"  if ev.command == 'p' then return lattice.http_get(lattice.setting('psite') .. '/v1/{key}/search?q=cats') end\n"
	"  if ev.command == 'other' then return lattice.http_get('OTHER/search?q=cats') end\n"
	"  if ev.command == 'otherkey' then return lattice.http_get('OTHER/v1/{key}/search') end\n"
	"end\n"
	"function on_http_response(ev) lattice.notify('answer', ev.args .. ' ' .. ev.body) end\n";

/* the log messages of the running test (the writer is set once per process) */
static GPtrArray *captured;

static GLogWriterOutput
on_log(
	GLogLevelFlags   level,
	const GLogField *fields,
	gsize            n_fields,
	gpointer         user_data
){
	gsize i;

	(void)user_data;
	for (i = 0; captured != NULL && i < n_fields; i++)
		if (g_strcmp0(fields[i].key, "MESSAGE") == 0 && fields[i].length < 0)
			g_ptr_array_add(captured, g_strdup(fields[i].value));
	return g_log_writer_default(level, fields, n_fields, NULL);
}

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
	(void)plugin_id;
	g_ptr_array_add(f->notes, g_strdup_printf("%s: %s", title, body));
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

static void
spin_until(
	gboolean *flag
){
	gint64 until = g_get_monotonic_time() + WAIT_US;

	while (!*flag && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(*flag);
}

static void
fixture_setup(
	Fixture *f
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *extra = NULL;
	g_autofree gchar *source = NULL;
	g_autofree gchar *dir = NULL;
	const gchar *path[2];
	const gchar *enable[] = { "secret-places", NULL };
	LatticePlugin *plugin;
	GString *s;

	f->q = site_new();
	f->p = site_new();
	f->other = site_new();
	f->notes = g_ptr_array_new_with_free_func(g_free);
	f->logs = g_ptr_array_new_with_free_func(g_free);
	captured = f->logs;
	f->root = test_plugin_root("secret-places");
	extra = g_strdup_printf(
		"network: [\"%s\"]\n"
		"settings:\n"
		"  - {key: qsite, type: text, label: Q, origin: true, default: \"%s\"}\n"
		"  - {key: qkey, type: secret, label: QK, for: qsite, as: \"query:api_key\"}\n"
		"  - {key: psite, type: text, label: P, origin: true, default: \"%s\"}\n"
		"  - {key: pkey, type: secret, label: PK, for: psite, as: path}\n",
		f->other->base, f->q->base, f->p->base);
	s = g_string_new(PLUGIN_SOURCE);
	g_string_replace(s, "OTHER", f->other->base, 0);
	source = g_string_free(s, FALSE);
	dir = write_plugin_extra(f->root, "secret-places", "lua", "[\"commands\", \"network\", \"notify\"]",
	                         "[\"command\", \"http_response\"]", extra, source);

	f->config = lattice_config_new();
	g_assert_true(lattice_config_set_string_list(f->config, "plugins.enable", enable, &error));
	f->app = lattice_app_new(f->config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(f->app));
	f->plugins = lattice_app_get_plugins(f->app);
	g_signal_connect(f->plugins, "notification", G_CALLBACK(on_notification), f);
	path[0] = f->root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(f->plugins, path);
	lattice_plugin_manager_load_all(f->plugins);
	plugin = lattice_plugin_manager_lookup(f->plugins, "secret-places");
	g_assert_nonnull(plugin);
	g_assert_true(lattice_plugin_manager_approve(f->plugins, plugin, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "secret-places", LATTICE_PLUGIN_STATE_LOADED);
}

static void
fixture_teardown(
	Fixture *f
){
	captured = NULL;
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	site_free(f->q);
	site_free(f->p);
	site_free(f->other);
	g_ptr_array_unref(f->notes);
	g_ptr_array_unref(f->logs);
	g_free(f->root);
}

static void
save_secrets(
	Fixture *f
){
	gboolean a = FALSE;
	gboolean b = FALSE;

	lattice_plugin_manager_set_secret_async(f->plugins, "secret-places", "qkey", SECRET, NULL, on_secret_set, &a);
	spin_until(&a);
	lattice_plugin_manager_set_secret_async(f->plugins, "secret-places", "pkey", SECRET, NULL, on_secret_set, &b);
	spin_until(&b);
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "secret-places", LATTICE_PLUGIN_STATE_LOADED);
}

/* /@line, then the answer's notification; the site @site logged one request more */
static const gchar *
request(
	Fixture     *f,
	const gchar *line,
	Site        *site
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	guint notes = f->notes->len;
	guint hits = site->log->len;
	gint64 until;

	if (!lattice_plugin_manager_run_command(f->plugins, "!room:test", line, &said, &error))
		g_error("%s: %s", line, error->message);
	until = g_get_monotonic_time() + WAIT_US;
	while (f->notes->len == notes && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(f->notes->len, >, notes);
	g_assert_cmpuint(site->log->len, ==, hits + 1);
	return g_ptr_array_index(site->log, site->log->len - 1);
}

/* /@line refused before anything is sent */
static void
refused(
	Fixture     *f,
	const gchar *line
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	guint hits = f->q->log->len + f->p->log->len + f->other->log->len;

	g_assert_false(lattice_plugin_manager_run_command(f->plugins, "!room:test", line, &said, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_cmpuint(f->q->log->len + f->p->log->len + f->other->log->len, ==, hits);
	expect_state(f->plugins, "secret-places", LATTICE_PLUGIN_STATE_LOADED);
}

/* nothing the plugin heard, and nothing logged, holds the value */
static void
assert_unseen(
	Fixture *f
){
	guint i;

	for (i = 0; i < f->notes->len; i++)
		g_assert_null(strstr(g_ptr_array_index(f->notes, i), "s3cr"));
	for (i = 0; i < f->logs->len; i++)
		g_assert_null(strstr(g_ptr_array_index(f->logs, i), "s3cr"));
}

/* before a secret is saved: the query site gets no key; {key} is refused */
static void
test_unsaved(void)
{
	Fixture f = { 0 };

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	fixture_setup(&f);
	g_assert_cmpstr(request(&f, "/q", f.q), ==, "/search?q=cats");
	refused(&f, "/p");
	assert_unseen(&f);
	fixture_teardown(&f);
}

/* saved: the value goes, escaped, to its own site only */
static void
test_query_and_path(void)
{
	Fixture f = { 0 };
	g_autofree gchar *want_q = g_strdup_printf("/search?q=cats&api_key=%s", SECRET_ESCAPED);
	/* the mock site decodes the path it logs: the query staying "q=cats"
	 * shows the value's "?" and "&" were escaped on the wire */
	g_autofree gchar *want_p = g_strdup_printf("/v1/%s/search?q=cats", SECRET);

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	fixture_setup(&f);
	save_secrets(&f);
	g_assert_cmpstr(request(&f, "/q", f.q), ==, want_q);
	g_assert_cmpstr(request(&f, "/p", f.p), ==, want_p);
	/* another site in scope: no key in the query, and {key} refused */
	g_assert_cmpstr(request(&f, "/other", f.other), ==, "/search?q=cats");
	refused(&f, "/otherkey");
	assert_unseen(&f);
	fixture_teardown(&f);
}

/* a site changed: its secret is forgotten, never sent to the new one */
static void
test_site_changed(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	fixture_setup(&f);
	save_secrets(&f);
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "secret-places", "psite", f.other->base, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f.plugins);
	refused(&f, "/p");
	assert_unseen(&f);
	fixture_teardown(&f);
}

/* the manifest's `as` */
static void
test_manifest(void)
{
	static const struct
	{
		const gchar *secret;
		gboolean     ok;
	} cases[] = {
		{ "as: header", TRUE },
		{ "as: \"query:api_key\"", TRUE },
		{ "as: \"query:x-Key_2\"", TRUE },
		{ "as: path", TRUE },
		{ "header: X-Key, scheme: Token", TRUE },
		{ "as: \"query:\"", FALSE },
		{ "as: \"query:a&b\"", FALSE },
		{ "as: \"query:a b\"", FALSE },
		{ "as: \"query:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"", FALSE },
		{ "as: cookie", FALSE },
		{ "as: \"\"", FALSE },
		{ "as: path, header: X-Key", FALSE },
		{ "as: \"query:k\", scheme: Bearer", FALSE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *name = g_strdup_printf("secret-manifest-%u", i);
		g_autofree gchar *root = test_plugin_root(name);
		g_autofree gchar *extra = g_strdup_printf(
			"settings:\n"
			"  - {key: site, type: text, label: S, origin: true, default: \"https://api.example\"}\n"
			"  - {key: k, type: secret, label: K, for: site, %s}\n", cases[i].secret);
		g_autofree gchar *dir = write_plugin_extra(root, "m", "lua", "[\"commands\", \"network\"]", "[\"command\"]",
		                                           extra, "function on_command(ev) end\n");
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticePlugin) plugin = lattice_plugin_new_from_dir(dir, &error);

		if (cases[i].ok && plugin == NULL)
			g_error("case %u (%s) refused: %s", i, cases[i].secret, error->message);
		if (!cases[i].ok && plugin != NULL)
			g_error("case %u (%s) accepted", i, cases[i].secret);
	}

	/* `as` on a setting that is not a secret */
	{
		g_autofree gchar *root = test_plugin_root("secret-manifest-text");
		g_autofree gchar *dir = write_plugin_extra(root, "m", "lua", "[\"commands\"]", "[\"command\"]",
		                                           "settings:\n  - {key: t, type: text, label: T, as: path}\n",
		                                           "function on_command(ev) end\n");
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticePlugin) plugin = lattice_plugin_new_from_dir(dir, &error);

		g_assert_null(plugin);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_log_set_writer_func(on_log, NULL, NULL);
	g_test_add_func("/plugin/secrets/unsaved", test_unsaved);
	g_test_add_func("/plugin/secrets/query-and-path", test_query_and_path);
	g_test_add_func("/plugin/secrets/site-changed", test_site_changed);
	g_test_add_func("/plugin/secrets/manifest", test_manifest);
	return g_test_run();
}
