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
#include <stdarg.h>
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
	return g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", NULL);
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

/* ── widgets ──────────────────────────────────────────────────────────── */

/*
 * draw:
 *
 * A venture widget of @type ("plugin.venture-report.card") placed in
 * @room_id (NULL: a dashboard) with the settings given as key, value
 * pairs (NULL-terminated), refreshed and waited for; the caller unrefs.
 */
static LatticeWidgetInstance *
draw(
	Fixture     *f,
	const gchar *type,
	const gchar *room_id,
	...
){
	g_autoptr(GHashTable) config = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_autoptr(GError) error = NULL;
	LatticeWidgetInstance *w;
	const gchar *key;
	gint64 until;
	va_list ap;

	va_start(ap, room_id);
	while ((key = va_arg(ap, const gchar *)) != NULL)
		g_hash_table_insert(config, g_strdup(key), g_strdup(va_arg(ap, const gchar *)));
	va_end(ap);
	w = lattice_widget_registry_create_instance(lattice_app_get_widget_registry(f->app), type, room_id, config, &error);
	g_assert_no_error(error);
	g_assert_nonnull(w);
	lattice_widget_instance_refresh(w);
	until = g_get_monotonic_time() + WAIT_US;
	while ((lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_LOADING ||
	        lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_IDLE) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	while (g_main_context_iteration(NULL, FALSE))
		;
	return w;
}

/* the widget's data drawn as text (80 columns, 30 lines) */
static gchar *
widget_text(
	LatticeWidgetInstance *w
){
	LatticeWidgetData *data = lattice_widget_instance_get_data(w);

	if (data == NULL)
		return g_strdup_printf("(no data: %s)", lattice_widget_instance_get_error(w) != NULL
		                                        ? lattice_widget_instance_get_error(w) : "none");
	return lattice_widget_data_render_text(data, 80, 30);
}

/* asserts the widget shows @kind and its text holds @needle */
static void
assert_shows(
	LatticeWidgetInstance *w,
	LatticeWidgetDataKind  kind,
	const gchar           *needle
){
	g_autofree gchar *text = widget_text(w);
	LatticeWidgetData *data = lattice_widget_instance_get_data(w);

	if (data == NULL || lattice_widget_data_get_kind(data) != kind || strstr(text, needle) == NULL)
		g_error("expected kind %s with \"%s\", got %s:\n%s", lattice_widget_data_kind_to_string(kind), needle,
		        data != NULL ? lattice_widget_data_kind_to_string(lattice_widget_data_get_kind(data)) : "none", text);
}

/* the uri of row @i's action, or NULL */
static const gchar *
row_uri(
	LatticeWidgetInstance *w,
	guint                  i
){
	LatticeWidgetData *data = lattice_widget_instance_get_data(w);
	LatticeWidgetAction *action;

	if (data == NULL || i >= lattice_widget_data_get_n_items(data))
		return NULL;
	action = lattice_widget_item_get_action(lattice_widget_data_get_item(data, i));
	return action != NULL ? lattice_widget_action_get_uri(action) : NULL;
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

/* ── entities ─────────────────────────────────────────────────────────── */

#define ORGS "200\n{\"total\":3,\"count\":3,\"records\":[" \
	"{\"type\":\"organization\",\"id\":1,\"name\":\"Bellhaven Books\",\"is_default\":true}," \
	"{\"type\":\"organization\",\"id\":3,\"name\":\"Copper Kettle\",\"is_default\":false}," \
	"{\"type\":\"organization\",\"id\":4,\"name\":\"Copper Kettle Cafe\",\"is_default\":false}]}"

#define PNL "200\n{\"title\":\"Profit and loss\",\"period\":{\"label\":\"December 2026\"}," \
	"\"metrics\":[{\"key\":\"revenue\",\"label\":\"Revenue\",\"formatted\":\"1200.00 USD\"}," \
	"{\"key\":\"expenses\",\"label\":\"Expenses\",\"formatted\":\"300.00 USD\"}," \
	"{\"key\":\"profit\",\"label\":\"Profit\",\"formatted\":\"900.00 USD\"}]," \
	"\"columns\":[{\"key\":\"line\",\"label\":\"Line\"},{\"key\":\"amount\",\"label\":\"Amount\"}]," \
	"\"rows\":[{\"line\":\"Revenue\",\"amount\":{\"amount\":120000},\"amount_formatted\":\"1200.00 USD\"}]}"

/* /venture-entities: IDs and names, the token's default marked */
static void
test_entities(void)
{
	Fixture f = { 0 };

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/organization", ORGS);
	run_and_wait(&f, "/venture-entities");
	g_assert_cmpstr(f.shown_title, ==, "VENTURE entities (3)");
	g_assert_nonnull(strstr(f.shown_text, "1      Bellhaven Books  (the token's default)"));
	g_assert_nonnull(strstr(f.shown_text, "3      Copper Kettle"));
	/* never scoped to one entity */
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/organization?limit=200&order=id |"));
	fixture_teardown(&f);
}

/* an entity by ID, by name (looked up once, then remembered), by a name
 * two entities share (the candidates, with their IDs), by a default */
static void
test_entity_by_id_or_name(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	guint lookups = 0;
	guint i;

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/organization", ORGS);
	mock_answer(f.mock, "GET /api/v1/reports/pnl", PNL);
	run_and_wait(&f, "/venture-pnl last_month @3");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/pnl?period=last_month&organization_id=3 |"));
	g_assert_nonnull(strstr(f.shown_text, "Profit: 900.00 USD"));

	/* by name: Bellhaven matches one entity exactly */
	run_and_wait(&f, "/venture-pnl @Bellhaven_Books");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/organization?search=Bellhaven%20Books&limit=50 |"));
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/pnl?period=this_month&organization_id=1 |"));
	/* again: remembered, no second lookup */
	run_and_wait(&f, "/venture-pnl @bellhaven_books");
	for (i = 0; i < f.mock->log->len; i++)
		if (g_str_has_prefix(g_ptr_array_index(f.mock->log, i), "GET /api/v1/organization?search="))
			lookups++;
	g_assert_cmpuint(lookups, ==, 1);

	/* "Copper Kettle" is one exactly; "Copper" two: the IDs to choose from */
	mock_answer(f.mock, "GET /api/v1/organization?search=Copper&limit=50",
	            "200\n{\"total\":2,\"count\":2,\"records\":[{\"id\":3,\"name\":\"Copper Kettle\"},"
	            "{\"id\":4,\"name\":\"Copper Kettle Cafe\"}]}");
	run_and_wait(&f, "/venture-pnl @Copper");
	g_assert_nonnull(strstr(f.shown_text, "could be more than one entity: 3 Copper Kettle, 4 Copper Kettle Cafe"));

	/* two of one name are two, whichever is listed first */
	mock_answer(f.mock, "GET /api/v1/organization?search=Twin&limit=50",
	            "200\n{\"total\":3,\"count\":3,\"records\":[{\"id\":5,\"name\":\"Twin\"},{\"id\":6,\"name\":\"twin\"},"
	            "{\"id\":7,\"name\":\"Twin Peaks\"}]}");
	run_and_wait(&f, "/venture-pnl @Twin");
	g_assert_nonnull(strstr(f.shown_text, "\"Twin\" could be more than one entity: 5 Twin, 6 twin. Use the ID"));

	/* the default entity setting, by ID */
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "venture-report", "entity", "4", &error));
	run_and_wait(&f, "/venture-mrr");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/mrr?period=this_month&organization_id=4 |"));
	fixture_teardown(&f);
}

/* ── writes ───────────────────────────────────────────────────────────── */

static void
test_capture(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	const gchar *req;

	fixture_setup(&f);
	mock_answer(f.mock, "POST /api/v1/expense",
	            "202\n{\"status\":\"awaiting_approval\",\"staged\":true,\"confirmation\":{\"id\":\"6eb8c494\"}}");
	run_and_wait(&f, "/venture-expense 12.50 USD Hosting for the shop vendor:Hosting_Co @3");
	req = mock_find(f.mock, "POST /api/v1/expense?stage=1 | Bearer vk_test_secret |");
	g_assert_nonnull(req);
	g_assert_nonnull(strstr(req, "\"description\": \"Hosting for the shop\""));
	g_assert_nonnull(strstr(req, "\"amount\": \"12.50 USD\""));
	g_assert_nonnull(strstr(req, "\"vendor\": \"Hosting Co\""));
	g_assert_nonnull(strstr(req, "\"organization_id\": 3"));
	g_assert_nonnull(strstr(f.shown_text, "waits for approval as 6eb8c494"));

	/* a sale: its venture by name, then the sale with that venture's id;
	 * approval switched off: recorded at once */
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "venture-core", "stage", "false", &error));
	mock_answer(f.mock, "GET /api/v1/venture",
	            "200\n{\"total\":1,\"count\":1,\"records\":[{\"id\":7,\"name\":\"Bellhaven Press\"}]}");
	mock_answer(f.mock, "POST /api/v1/sale",
	            "201\n{\"type\":\"sale\",\"id\":31,\"gross\":{\"amount\":2500,\"formatted\":\"25.00 USD\"}}");
	run_and_wait(&f, "/venture-sale 25 Signed copy venture:Bellhaven_Press buyer:Ana_Silva");
	req = mock_find(f.mock, "POST /api/v1/sale? |");
	g_assert_nonnull(req);
	g_assert_nonnull(strstr(req, "\"venture_id\": 7"));
	g_assert_nonnull(strstr(req, "\"buyer_name\": \"Ana Silva\""));
	g_assert_cmpstr(f.shown_text, ==, "Recorded sale #31: Signed copy, 25.00 USD");

	/* no amount: the usage, at once, nothing sent */
	{
		g_autofree gchar *said = run(&f, "/venture-expense");

		g_assert_true(g_str_has_prefix(said, "Usage: /venture-expense"));
	}
	fixture_teardown(&f);
}

static void
test_approvals(void)
{
	Fixture f = { 0 };

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/confirmations",
	            "200\n[{\"id\":\"6eb8c494\",\"summary\":\"Create expense: Hosting\",\"origin\":{\"name\":\"API token #4\"},"
	            "\"created_at\":\"2026-12-10T08:00:00Z\"}]");
	mock_answer(f.mock, "POST /api/v1/confirmations/6eb8c494/approve",
	            "200\n{\"id\":\"6eb8c494\",\"state\":\"approved\",\"record\":{\"type\":\"expense\",\"id\":12}}");
	run_and_wait(&f, "/venture-approvals");
	g_assert_cmpstr(f.shown_title, ==, "VENTURE approvals (1)");
	g_assert_nonnull(strstr(f.shown_text, "6eb8c494  Create expense: Hosting  (API token #4"));
	run_and_wait(&f, "/venture-approve 6eb8c494");
	g_assert_cmpstr(f.shown_text, ==, "6eb8c494 approved: wrote expense #12");
	/* approving is never itself staged */
	g_assert_nonnull(mock_find(f.mock, "POST /api/v1/confirmations/6eb8c494/approve? |"));
	fixture_teardown(&f);
}

/* ── records by ID or name ────────────────────────────────────────────── */

static void
test_invoices(void)
{
	Fixture f = { 0 };

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/invoice",
	            "200\n{\"total\":1,\"count\":1,\"records\":[{\"id\":5,\"number\":\"INV-5\",\"status\":\"sent\","
	            "\"issued_at\":\"2026-11-01\",\"due_at\":\"2026-12-01\",\"company_id\":8}]}");
	mock_answer(f.mock, "GET /api/v1/reports/open_invoices",
	            "200\n{\"title\":\"Open invoices\",\"rows\":[{\"id\":5,\"number\":\"INV-5\",\"customer_name\":\"Bellhaven Books\","
	            "\"open_balance_formatted\":\"40.00 USD\"}]}");
	run_and_wait(&f, "/venture-invoice INV-5");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/invoice?number=INV-5&limit=1 |"));
	g_assert_nonnull(strstr(f.shown_text, "Invoice INV-5 (#5): sent"));
	g_assert_nonnull(strstr(f.shown_text, "Open: 40.00 USD (Bellhaven Books)"));

	/* by ID; a reminder, staged */
	mock_answer(f.mock, "GET /api/v1/invoice/5",
	            "200\n{\"id\":5,\"number\":\"INV-5\",\"status\":\"sent\",\"company_id\":8}");
	mock_answer(f.mock, "POST /api/v1/invoice/5/actions/remind",
	            "202\n{\"staged\":true,\"confirmation\":{\"id\":\"aa11\"}}");
	run_and_wait(&f, "/venture-remind 5");
	g_assert_nonnull(mock_find(f.mock, "POST /api/v1/invoice/5/actions/remind?stage=1 |"));
	g_assert_nonnull(strstr(f.shown_text, "Reminder for INV-5: Proposed, not done yet"));

	/* what a customer owes: the company by name, then its statement */
	mock_answer(f.mock, "GET /api/v1/company",
	            "200\n{\"total\":1,\"count\":1,\"records\":[{\"id\":8,\"name\":\"Bellhaven Books\"}]}");
	mock_answer(f.mock, "GET /api/v1/reports/customer_statement",
	            "200\n{\"title\":\"Customer statement\",\"period\":{\"label\":\"All time\"},"
	            "\"metrics\":[{\"label\":\"Balance\",\"formatted\":\"40.00 USD\"}]}");
	run_and_wait(&f, "/venture-owes Bellhaven");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/customer_statement?customer_id=8&period=all |"));
	g_assert_nonnull(strstr(f.shown_text, "Balance: 40.00 USD"));
	fixture_teardown(&f);
}

static void
test_crm_and_tickets(void)
{
	Fixture f = { 0 };
	const gchar *req;

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/contact",
	            "200\n{\"total\":1,\"count\":1,\"records\":[{\"id\":21,\"name\":\"Ana Silva\",\"email\":\"ana@example.org\","
	            "\"company_id\":8,\"role\":\"Buyer\"}]}");
	run_and_wait(&f, "/venture-who ana silva");
	g_assert_nonnull(strstr(f.shown_text, "Ana Silva (contact #21)"));
	g_assert_nonnull(strstr(f.shown_text, "e-mail: ana@example.org"));

	mock_answer(f.mock, "POST /api/v1/contact/21/actions/log_call",
	            "202\n{\"staged\":true,\"confirmation\":{\"id\":\"cc22\"}}");
	run_and_wait(&f, "/venture-logcall Ana Silva | Talked about the reprint | 15");
	req = mock_find(f.mock, "POST /api/v1/contact/21/actions/log_call?stage=1 |");
	g_assert_nonnull(req);
	g_assert_nonnull(strstr(req, "\"call_duration\": 900"));
	g_assert_nonnull(strstr(req, "\"call_outcome\": \"reached\""));
	g_assert_nonnull(strstr(req, "\"subject\": \"Talked about the reprint\""));

	mock_answer(f.mock, "GET /api/v1/deal/3",
	            "200\n{\"id\":3,\"name\":\"Reprint\",\"stage\":\"proposal\",\"value\":{\"formatted\":\"4000.00 USD\"}}");
	run_and_wait(&f, "/venture-deal 3");
	g_assert_nonnull(strstr(f.shown_text, "stage: proposal"));
	g_assert_nonnull(strstr(f.shown_text, "value: 4000.00 USD"));

	mock_answer(f.mock, "GET /api/v1/ticket",
	            "200\n{\"total\":2,\"count\":2,\"records\":[{\"id\":42,\"status\":\"todo\",\"priority\":\"high\",\"title\":\"Printer jammed\"},"
	            "{\"id\":43,\"status\":\"triage\",\"priority\":\"normal\",\"title\":\"Refund\"}]}");
	run_and_wait(&f, "/venture-tickets");
	g_assert_cmpstr(f.shown_title, ==, "Open tickets (2)");
	g_assert_nonnull(strstr(f.shown_text, "42     todo         high    Printer jammed"));
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/ticket?status__not_in=done,cancelled&order=-updated_at&limit=50 |"));
	fixture_teardown(&f);
}

/* ── reads ────────────────────────────────────────────────────────────── */

static void
test_reports_and_more(void)
{
	Fixture f = { 0 };

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/reports/pnl", PNL);
	run_and_wait(&f, "/venture-report pnl ytd");
	g_assert_cmpstr(f.shown_title, ==, "VENTURE report pnl");
	g_assert_nonnull(strstr(f.shown_text, "Profit and loss (December 2026)"));
	g_assert_nonnull(strstr(f.shown_text, "Revenue            1200.00 USD"));

	mock_answer(f.mock, "GET /api/v1/calendar",
	            "200\n{\"count\":1,\"items\":[{\"kind\":\"event\",\"title\":\"Supplier call\",\"day\":\"2026-12-10\","
	            "\"start\":\"2026-12-10T10:30:00\",\"all_day\":false,\"overdue\":false}]}");
	run_and_wait(&f, "/venture-agenda");
	g_assert_nonnull(strstr(f.shown_text, "2026-12-10 10:30   Supplier call (event)"));
	mock_answer(f.mock, "GET /api/v1/calendar",
	            "200\n{\"count\":1,\"items\":[{\"kind\":\"event\",\"title\":\"Fair\",\"day\":\"2026-12-10\",\"all_day\":true}]}");
	run_and_wait(&f, "/venture-agenda");
	g_assert_nonnull(strstr(f.shown_text, "2026-12-10 all day Fair (event)"));
	/* one day is on=DATE: VENTURE refuses view=day */
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/calendar?on="));
	g_assert_null(mock_find(f.mock, "GET /api/v1/calendar?view=day"));

	mock_answer(f.mock, "GET /api/v1/inbox",
	            "200\n{\"unread\":1,\"notifications\":[{\"id\":9,\"title\":\"Ana mentioned you\",\"body\":\"see the reprint\","
	            "\"target_label\":\"Deal Reprint\",\"occurred_at\":\"2026-12-10T07:00:00Z\"}]}");
	run_and_wait(&f, "/venture-inbox");
	g_assert_cmpstr(f.shown_title, ==, "VENTURE inbox (1 unread)");
	g_assert_nonnull(strstr(f.shown_text, "Ana mentioned you (Deal Reprint)"));

	mock_answer(f.mock, "GET /api/v1/factory/actions",
	            "200\n[{\"priority\":\"urgent\",\"title\":\"Fix the failing build\",\"detail\":\"main is red\"}]");
	run_and_wait(&f, "/venture-factory");
	g_assert_nonnull(strstr(f.shown_text, "urgent  Fix the failing build"));

	mock_answer(f.mock, "GET /api/v1/market/alerts",
	            "200\n{\"rules\":[],\"hits\":[{\"observed_at\":\"2026-12-10T06:00:00Z\",\"message\":\"Linen below 10g\","
	            "\"rule_name\":\"Cheap linen\",\"observed\":{\"formatted\":\"9g 50s GOLD\"}}]}");
	run_and_wait(&f, "/venture-alerts");
	g_assert_nonnull(strstr(f.shown_text, "Linen below 10g 9g 50s GOLD [Cheap linen]"));
	fixture_teardown(&f);
}

/* a table's column is cut and padded by characters: text cut inside one
 * is not UTF-8, and lattice refused the whole report */
static void
test_wide_text(void)
{
	Fixture f = { 0 };

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/reports/pnl",
	            "200\n{\"title\":\"T\",\"period\":{\"label\":\"P\"},\"metrics\":[],\"columns\":["
	            "{\"key\":\"name\",\"label\":\"Name\"},{\"key\":\"v\",\"label\":\"Value\"}],\"rows\":["
	            "{\"name\":\"aaaaaaaaaaaaaaaa\303\251bbbb\",\"v\":\"1\"},{\"name\":\"Caf\303\251\",\"v\":\"2\"}]}");
	run_and_wait(&f, "/venture-report pnl ytd");
	g_assert_true(g_utf8_validate(f.shown_text, -1, NULL));
	g_assert_nonnull(strstr(f.shown_text, "aaaaaaaaaaaaaaaa\303\251~ 1"));
	/* 18 characters and a space, whatever their bytes */
	g_assert_nonnull(strstr(f.shown_text, "Caf\303\251               2"));
	fixture_teardown(&f);
}

static void
test_digest(void)
{
	Fixture f = { 0 };

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/reports/open_invoices",
	            "200\n{\"rows\":[{\"number\":\"INV-5\",\"customer_name\":\"Bellhaven Books\",\"open_balance_formatted\":\"40.00 USD\","
	            "\"due_at\":\"2020-01-01\"}]}");
	mock_answer(f.mock, "GET /api/v1/ticket", "200\n{\"total\":2,\"count\":1,\"records\":[{\"id\":42}]}");
	mock_answer(f.mock, "GET /api/v1/confirmations", "200\n[{\"id\":\"a\"},{\"id\":\"b\"},{\"id\":\"c\"}]");
	mock_answer(f.mock, "GET /api/v1/reports/account_balances",
	            "200\n{\"rows\":[{\"name\":\"Checking\",\"closing_formatted\":\"1500.00 USD\"}]}");
	mock_answer(f.mock, "GET /api/v1/calendar", "200\n{\"items\":[{\"title\":\"Supplier call\"}]}");
	run_and_wait(&f, "/venture-digest");
	g_assert_true(g_str_has_prefix(f.shown_title, "VENTURE digest, "));
	g_assert_nonnull(strstr(f.shown_text, "Overdue invoices: 1"));
	g_assert_nonnull(strstr(f.shown_text, "INV-5  Bellhaven Books  40.00 USD  (due 2020-01-01)"));
	g_assert_nonnull(strstr(f.shown_text, "Open tickets: 2"));
	g_assert_nonnull(strstr(f.shown_text, "Waiting for approval: 3"));
	g_assert_nonnull(strstr(f.shown_text, "1500.00 USD"));
	g_assert_nonnull(strstr(f.shown_text, "Today: 1 on the calendar"));
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/calendar?on="));
	fixture_teardown(&f);
}

/* ── the token stays with its server ──────────────────────────────────── */

/* Every venture plugin again: their site is another one. */
static void
approve_suite(
	Fixture *f
){
	GListModel *list = lattice_plugin_manager_get_plugins(f->plugins);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(list, i);

		if (!g_str_has_prefix(lattice_plugin_get_id(plugin), "venture-"))
			continue;
		g_assert_true(lattice_plugin_manager_approve(f->plugins, plugin, &error));
		g_assert_no_error(error);
	}
}

/* the server changed: the token saved for the old one is not sent to the
 * new one (nor kept as "saved" for it); without a server: said so */
static void
test_token_bound_to_server(void)
{
	Fixture f = { 0 };
	Mock *other = mock_new();
	g_autoptr(GError) error = NULL;
	const gchar *req;

	fixture_setup(&f);
	mock_answer(other, "GET /api/v1/health", "200\n{\"version\":\"1.0\"}");
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "venture-core", "server", other->base, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f.plugins);
	{
		LatticePlugin *core = lattice_plugin_manager_lookup(f.plugins, "venture-core");

		g_assert_null(lattice_plugin_get_setting(core, "token"));
		g_assert_true(lattice_plugin_manager_approve(f.plugins, core, &error));
	}
	lattice_plugin_manager_load_all(f.plugins);
	run_and_wait(&f, "/venture-status");
	req = mock_find(other, "GET /api/v1/health");
	g_assert_nonnull(req);
	g_assert_nonnull(strstr(req, "| - |"));
	g_assert_null(mock_find(f.mock, "GET /api/v1/health"));

	/* an entity's id is its server's: the name is looked up at each */
	mock_answer(f.mock, "GET /api/v1/organization", ORGS);
	mock_answer(f.mock, "GET /api/v1/reports/pnl", PNL);
	mock_answer(other, "GET /api/v1/organization",
	            "200\n{\"total\":1,\"count\":1,\"records\":[{\"id\":77,\"name\":\"Bellhaven Books\"}]}");
	mock_answer(other, "GET /api/v1/reports/pnl", PNL);
	approve_suite(&f);
	lattice_plugin_manager_load_all(f.plugins);
	run_and_wait(&f, "/venture-pnl @Bellhaven_Books");
	g_assert_nonnull(mock_find(other, "GET /api/v1/reports/pnl?period=this_month&organization_id=77 |"));
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "venture-core", "server", f.mock->base, &error));
	lattice_plugin_manager_load_all(f.plugins);
	approve_suite(&f);
	lattice_plugin_manager_load_all(f.plugins);
	run_and_wait(&f, "/venture-pnl @Bellhaven_Books");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/pnl?period=this_month&organization_id=1 |"));

	/* no server at all */
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "venture-core", "server", NULL, &error));
	lattice_plugin_manager_load_all(f.plugins);
	{
		g_autofree gchar *said = run(&f, "/venture-tickets");

		g_assert_true(g_str_has_prefix(said, "VENTURE's address is not set"));
	}
	fixture_teardown(&f);
	mock_free(other);
}

/* ── polling ──────────────────────────────────────────────────────────── */

static void
on_notification(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *body,
	gpointer              user_data
){
	GPtrArray *seen = user_data;

	(void)manager;
	g_ptr_array_add(seen, g_strdup_printf("%s: %s: %s", plugin_id, title, body));
}

/* fires every plugin's timer and lets the answers come back */
static void
tick(
	Fixture *f
){
	GVariantDict dict;
	gint64 until;

	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "name", "s", "poll");
	lattice_plugin_manager_dispatch(f->plugins, LATTICE_PLUGIN_HOOK_TIMER, g_variant_dict_end(&dict));
	until = g_get_monotonic_time() + G_USEC_PER_SEC;
	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

/* the digest's minute timer, then the main loop until @shows digests were
 * shown (or, with @wait FALSE, for a second) */
static void
tick_clock(
	Fixture  *f,
	guint     shows,
	gboolean  wait
){
	GVariantDict dict;
	gint64 until = g_get_monotonic_time() + (wait ? WAIT_US : G_USEC_PER_SEC);

	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "name", "s", "clock");
	lattice_plugin_manager_dispatch(f->plugins, LATTICE_PLUGIN_HOOK_TIMER, g_variant_dict_end(&dict));
	while ((!wait || f->shows < shows) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(f->shows, ==, shows);
}

/* the timer: past the time set is late, not never; once a day; a time
 * that is none is said */
static void
test_digest_timer(void)
{
	Fixture f = { 0 };
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	guint wrong = 0;
	guint i;

	fixture_setup(&f);
	g_signal_connect(f.plugins, "notification", G_CALLBACK(on_notification), seen);
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "venture-digest", "time", "25:00", &error));
	lattice_plugin_manager_load_all(f.plugins);
	tick_clock(&f, 0, FALSE);
	tick_clock(&f, 0, FALSE);
	for (i = 0; i < seen->len; i++)
		if (strstr(g_ptr_array_index(seen, i), "is not a time of day") != NULL)
			wrong++;
	g_assert_cmpuint(wrong, ==, 1);
	/* midnight, written with one digit: past at any time of the day */
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "venture-digest", "time", "0:00", &error));
	lattice_plugin_manager_load_all(f.plugins);
	tick_clock(&f, 1, TRUE);
	g_assert_true(g_str_has_prefix(f.shown_title, "VENTURE digest, "));
	tick_clock(&f, 1, FALSE);
	fixture_teardown(&f);
}

/* the first look notes what waits; a write that waits after it is told */
static void
test_polls(void)
{
	Fixture f = { 0 };
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	guint i;
	gboolean told = FALSE;

	fixture_setup(&f);
	g_signal_connect(f.plugins, "notification", G_CALLBACK(on_notification), seen);
	mock_answer(f.mock, "GET /api/v1/confirmations", "200\n[{\"id\":\"old1\",\"summary\":\"Old one\"}]");
	mock_answer(f.mock, "GET /api/v1/inbox", "200\n{\"unread\":0,\"notifications\":[]}");
	mock_answer(f.mock, "GET /api/v1/alert_hit", "200\n{\"total\":0,\"count\":0,\"records\":[]}");
	tick(&f);
	g_assert_cmpuint(seen->len, ==, 0);
	mock_answer(f.mock, "GET /api/v1/confirmations",
	            "200\n[{\"id\":\"old1\",\"summary\":\"Old one\"},{\"id\":\"new2\",\"summary\":\"Create sale: Signed copy\"}]");
	tick(&f);
	for (i = 0; i < seen->len; i++)
	{
		const gchar *n = g_ptr_array_index(seen, i);

		g_assert_null(strstr(n, "Old one"));
		told = told || (g_str_has_prefix(n, "venture-approvals: VENTURE: waiting for approval: new2  Create sale"));
	}
	g_assert_true(told);
	fixture_teardown(&f);
}

/* venture-report: a dashboard's card (each kind drawn its way) and any report */
static void
test_report_widgets(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeWidgetInstance) count = NULL;
	g_autoptr(LatticeWidgetInstance) list = NULL;
	g_autoptr(LatticeWidgetInstance) chart = NULL;
	g_autoptr(LatticeWidgetInstance) broken = NULL;
	g_autoptr(LatticeWidgetInstance) missing = NULL;
	g_autoptr(LatticeWidgetInstance) tiles = NULL;
	g_autoptr(LatticeWidgetInstance) table = NULL;
	g_autoptr(LatticeWidgetInstance) bars = NULL;
	g_autoptr(LatticeWidgetInstance) unset = NULL;
	g_autofree gchar *uri = NULL;

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/dashboards/today",
	            "200\n{\"slug\":\"today\",\"widgets\":["
	            "{\"id\":41,\"title\":null,\"kind\":\"count\",\"resolved_title\":\"Your tickets\",\"error\":null,"
	            "\"data\":{\"count\":7,\"entity_type\":\"ticket\"}},"
	            "{\"id\":42,\"title\":\"Newest deals\",\"kind\":\"list\",\"resolved_title\":\"Newest deals\",\"error\":null,"
	            "\"link\":\"/e/deal\",\"data\":{\"entity_type\":\"deal\",\"rows\":[{\"id\":3,\"label\":\"Reprint\","
	            "\"path\":\"/e/deal/3\",\"stage\":\"Proposal\",\"value\":\"$1,200.00\"}]}},"
	            "{\"id\":43,\"title\":null,\"kind\":\"breakdown\",\"resolved_title\":\"Deals by stage\",\"error\":null,"
	            "\"data\":{\"total\":5,\"groups\":[{\"value\":\"lead\",\"label\":\"Lead\",\"count\":3},"
	            "{\"value\":\"won\",\"label\":\"Won\",\"count\":2}]}},"
	            "{\"id\":44,\"title\":null,\"kind\":\"agenda\",\"resolved_title\":\"Coming up\","
	            "\"error\":\"This widget belongs to the planner module, which is off\",\"data\":null}]}");
	count = draw(&f, "plugin.venture-report.card", NULL, "dashboard", "today", "card", "your tickets", NULL);
	assert_shows(count, LATTICE_WIDGET_DATA_STAT, "7");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/dashboards/today? | Bearer vk_test_secret"));
	list = draw(&f, "plugin.venture-report.card", NULL, "dashboard", "today", "card", "42", NULL);
	assert_shows(list, LATTICE_WIDGET_DATA_LIST, "Proposal");
	uri = g_strdup_printf("%s/e/deal/3", f.mock->base);
	g_assert_cmpstr(row_uri(list, 0), ==, uri);
	chart = draw(&f, "plugin.venture-report.card", NULL, "dashboard", "today", "card", "Deals by stage", NULL);
	assert_shows(chart, LATTICE_WIDGET_DATA_CHART, "Lead");
	broken = draw(&f, "plugin.venture-report.card", NULL, "dashboard", "today", "card", "Coming up", NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(broken), ==, LATTICE_WIDGET_STATE_ERROR);
	assert_shows(broken, LATTICE_WIDGET_DATA_ERROR, "planner module");
	missing = draw(&f, "plugin.venture-report.card", NULL, "dashboard", "today", "card", "Nope", NULL);
	assert_shows(missing, LATTICE_WIDGET_DATA_ERROR, "no card");
	unset = draw(&f, "plugin.venture-report.card", NULL, NULL);
	assert_shows(unset, LATTICE_WIDGET_DATA_EMPTY, "Set the dashboard");

	/* every other kind, each drawn its way */
	mock_answer(f.mock, "GET /api/v1/dashboards/more",
	            "200\n{\"slug\":\"more\",\"widgets\":["
	            "{\"id\":1,\"kind\":\"metric\",\"resolved_title\":\"Overdue\",\"data\":{\"label\":\"Overdue\",\"formatted\":\"$1,200.00\","
	            "\"change_formatted\":\"+12.0%\",\"direction\":1}},"
	            "{\"id\":2,\"kind\":\"upcoming\",\"resolved_title\":\"Bills due\",\"data\":{\"entity_type\":\"vendor_bill\","
	            "\"rows\":[{\"id\":9,\"label\":\"Hosting\",\"when\":\"2026-12-12T00:00:00Z\",\"overdue\":true}]}},"
	            "{\"id\":3,\"kind\":\"sum\",\"resolved_title\":\"Sales\",\"data\":{\"records\":42,\"totals\":["
	            "{\"currency\":\"USD\",\"display\":\"$4,200.00\"},{\"currency\":\"GOLD\",\"display\":\"12g GOLD\"}]}},"
	            "{\"id\":4,\"kind\":\"progress\",\"resolved_title\":\"Savings\",\"data\":{\"lines\":[{\"percent\":61.5}]}},"
	            "{\"id\":5,\"kind\":\"milestone\",\"resolved_title\":\"M3\",\"data\":{\"name\":\"M3\",\"tickets\":20,\"done\":12,\"percent\":60}},"
	            "{\"id\":6,\"kind\":\"note\",\"resolved_title\":\"Read me\",\"data\":\"Check the float on Fridays\"},"
	            "{\"id\":7,\"kind\":\"actions\",\"resolved_title\":\"Do\",\"data\":[{\"label\":\"New invoice\",\"href\":\"/invoices/compose\"}]},"
	            "{\"id\":8,\"kind\":\"record\",\"resolved_title\":\"Acme\",\"data\":{\"entity_type\":\"company\",\"id\":4,\"label\":\"Acme\","
	            "\"fields\":{\"email\":\"ap@acme.test\",\"credit_limit\":\"$5,000.00\"}}},"
	            "{\"id\":9,\"kind\":\"report\",\"resolved_title\":\"Aging\",\"data\":{\"title\":\"Receivables aging\",\"metrics\":[],"
	            "\"columns\":[{\"key\":\"age\",\"label\":\"Age\",\"kind\":\"text\"},{\"key\":\"amount\",\"label\":\"Amount\",\"kind\":\"money\"}],"
	            "\"rows\":[{\"age\":\"Current\",\"age_formatted\":\"Current\",\"amount_formatted\":\"$1,200.00\"}]}},"
	            "{\"id\":10,\"kind\":\"confirmations\",\"resolved_title\":\"Waiting\",\"data\":{\"pending\":1,\"items\":["
	            "{\"summary\":\"Create sale\",\"action\":\"create\",\"origin\":{\"name\":\"zach\"}}]}},"
	            "{\"id\":11,\"kind\":\"market_alerts\",\"resolved_title\":\"Hits\",\"data\":[{\"id\":88,\"rule\":\"Cheap linen\","
	            "\"message\":\"Linen below 10g\"}]},"
	            "{\"id\":12,\"kind\":\"search\",\"resolved_title\":\"Find\",\"link\":\"/search\",\"data\":{\"action\":\"/search\"}}]}");
	{
		static const struct
		{
			const gchar           *card;
			LatticeWidgetDataKind  kind;
			const gchar           *shows;
		} cards[] = {
			{ "1", LATTICE_WIDGET_DATA_STAT, "+12.0%" },
			{ "2", LATTICE_WIDGET_DATA_LIST, "overdue" },
			{ "3", LATTICE_WIDGET_DATA_KEY_VALUE, "12g GOLD" },
			{ "4", LATTICE_WIDGET_DATA_PROGRESS, "Savings" },
			{ "5", LATTICE_WIDGET_DATA_PROGRESS, "12 of 20 done" },
			{ "6", LATTICE_WIDGET_DATA_TEXT, "Check the float" },
			{ "7", LATTICE_WIDGET_DATA_LINKS, "New invoice" },
			{ "8", LATTICE_WIDGET_DATA_KEY_VALUE, "ap@acme.test" },
			{ "9", LATTICE_WIDGET_DATA_TABLE, "$1,200.00" },
			{ "10", LATTICE_WIDGET_DATA_LIST, "1 waiting" },
			{ "11", LATTICE_WIDGET_DATA_LIST, "Cheap linen" },
			{ "12", LATTICE_WIDGET_DATA_LINKS, "Open in VENTURE" },
		};
		guint i;

		for (i = 0; i < G_N_ELEMENTS(cards); i++)
		{
			g_autoptr(LatticeWidgetInstance) w = draw(&f, "plugin.venture-report.card", NULL, "dashboard", "more",
			                                          "card", cards[i].card, NULL);

			assert_shows(w, cards[i].kind, cards[i].shows);
		}
	}

	/* a report: its figures, its table, a chart of a money column */
	mock_answer(f.mock, "GET /api/v1/reports/pipeline",
	            "200\n{\"title\":\"Deal pipeline\",\"period\":{\"label\":\"This month\"},"
	            "\"metrics\":[{\"key\":\"open\",\"label\":\"Open pipeline\",\"kind\":\"money\",\"formatted\":\"$3,000.00\"},"
	            "{\"key\":\"weighted\",\"label\":\"Weighted pipeline\",\"kind\":\"money\",\"formatted\":\"$900.00\"}],"
	            "\"columns\":[{\"key\":\"stage\",\"label\":\"Stage\",\"kind\":\"text\"},"
	            "{\"key\":\"value\",\"label\":\"Value\",\"kind\":\"money\"}],"
	            "\"rows\":[{\"stage\":\"lead\",\"stage_formatted\":\"lead\",\"value\":{\"amount\":120000,\"currency\":\"USD\","
	            "\"exponent\":2,\"formatted\":\"1200.00 USD\"},\"value_formatted\":\"$1,200.00\"},"
	            "{\"stage\":\"won\",\"stage_formatted\":\"won\",\"value\":{\"amount\":180000,\"currency\":\"USD\","
	            "\"exponent\":2,\"formatted\":\"1800.00 USD\"},\"value_formatted\":\"$1,800.00\"}]}");
	tiles = draw(&f, "plugin.venture-report.report", NULL, "report", "pipeline", "show", "tiles", NULL);
	assert_shows(tiles, LATTICE_WIDGET_DATA_KEY_VALUE, "Weighted pipeline");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/pipeline?period=this_month"));
	table = draw(&f, "plugin.venture-report.report", NULL, "report", "pipeline", "show", "table", "period", "ytd", NULL);
	assert_shows(table, LATTICE_WIDGET_DATA_TABLE, "$1,800.00");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/pipeline?period=ytd"));
	bars = draw(&f, "plugin.venture-report.report", NULL, "report", "pipeline", "show", "chart", NULL);
	assert_shows(bars, LATTICE_WIDGET_DATA_CHART, "won");

	/* a dashboard over the 64 KiB a plugin reads: cut short, said so */
	{
		g_autoptr(GString) big = g_string_new("200\n{\"slug\":\"huge\",\"widgets\":[{\"id\":1,\"kind\":\"note\",\"data\":\"");
		g_autoptr(LatticeWidgetInstance) huge = NULL;
		guint i;

		for (i = 0; i < 70 * 1024; i++)
			g_string_append_c(big, 'x');
		g_string_append(big, "\"}]}");
		mock_answer(f.mock, "GET /api/v1/dashboards/huge", big->str);
		huge = draw(&f, "plugin.venture-report.card", NULL, "dashboard", "huge", "card", "1", NULL);
		assert_shows(huge, LATTICE_WIDGET_DATA_ERROR, "smaller dashboard");
	}

	/* no server: the widget says where to set it, and asks nothing */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeWidgetInstance) unset_server = NULL;
		guint requests = f.mock->log->len;

		g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "venture-core", "server", "", &error));
		g_assert_no_error(error);
		unset_server = draw(&f, "plugin.venture-report.report", NULL, "report", "pnl", NULL);
		assert_shows(unset_server, LATTICE_WIDGET_DATA_ERROR, "address is not set");
		g_assert_cmpuint(f.mock->log->len, ==, requests);
	}
	fixture_teardown(&f);
}

/* the purpose-built widgets: each asks VENTURE the right thing and shows it */
static void
test_purpose_widgets(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeWidgetInstance) waiting = NULL;
	g_autoptr(LatticeWidgetInstance) today = NULL;
	g_autoptr(LatticeWidgetInstance) week = NULL;
	g_autoptr(LatticeWidgetInstance) owed = NULL;
	g_autoptr(LatticeWidgetInstance) gold = NULL;
	g_autoptr(LatticeWidgetInstance) open = NULL;
	g_autoptr(LatticeWidgetInstance) theirs = NULL;
	g_autoptr(LatticeWidgetInstance) deals = NULL;
	g_autoptr(LatticeWidgetInstance) value = NULL;
	g_autoptr(LatticeWidgetInstance) tickets = NULL;
	g_autoptr(LatticeWidgetInstance) actions = NULL;
	g_autoptr(LatticeWidgetInstance) envs = NULL;
	g_autoptr(LatticeWidgetInstance) hits = NULL;
	g_autoptr(LatticeWidgetInstance) inbox = NULL;
	g_autoptr(LatticeWidgetInstance) refused = NULL;
	g_autoptr(LatticeWidgetInstance) named = NULL;
	g_autofree gchar *ticket_uri = NULL;
	g_autofree gchar *text = NULL;
	LatticeWidgetData *data;

	fixture_setup(&f);

	/* approvals */
	mock_answer(f.mock, "GET /api/v1/confirmations",
	            "200\n[{\"id\":\"a1b2c3d4e5f6\",\"summary\":\"Update ticket #12\",\"action\":\"update\",\"type\":\"ticket\","
	            "\"record_id\":12,\"origin\":{\"name\":\"API token #3\"},\"created_at\":\"2026-12-10T09:00:00Z\"},"
	            "{\"id\":\"ffff0000\",\"summary\":\"Create sale\",\"action\":\"create\",\"type\":\"sale\","
	            "\"origin\":{\"name\":\"zach\"}}]");
	waiting = draw(&f, "plugin.venture-approvals.waiting", NULL, NULL);
	assert_shows(waiting, LATTICE_WIDGET_DATA_LIST, "Update ticket #12");
	assert_shows(waiting, LATTICE_WIDGET_DATA_LIST, "2 waiting");
	assert_shows(waiting, LATTICE_WIDGET_DATA_LIST, "/venture-approve a1b2c3d4");
	ticket_uri = g_strdup_printf("%s/e/ticket/12", f.mock->base);
	g_assert_cmpstr(row_uri(waiting, 0), ==, ticket_uri);
	g_assert_null(row_uri(waiting, 1));   /* a create has no record yet */

	/* the agenda: one day is on=DATE (VENTURE has no day view), a week view=week */
	mock_answer(f.mock, "GET /api/v1/calendar",
	            "200\n{\"count\":1,\"items\":[{\"kind\":\"event\",\"title\":\"Supplier call\",\"day\":\"2026-12-10\","
	            "\"start\":\"2026-12-10T10:30:00Z\",\"all_day\":false,\"overdue\":true,\"url\":\"/e/event/4\"}]}");
	today = draw(&f, "plugin.venture-agenda.agenda", NULL, NULL);
	assert_shows(today, LATTICE_WIDGET_DATA_LIST, "Supplier call");
	assert_shows(today, LATTICE_WIDGET_DATA_LIST, "overdue");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/calendar?on="));
	g_assert_null(mock_find(f.mock, "GET /api/v1/calendar?view=day"));
	week = draw(&f, "plugin.venture-agenda.agenda", NULL, "range", "week", NULL);
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/calendar?view=week&date="));

	/* receivables, as of now, in a currency */
	mock_answer(f.mock, "GET /api/v1/reports/receivables",
	            "200\n{\"title\":\"Receivables aging\",\"metrics\":[{\"key\":\"outstanding\",\"label\":\"Outstanding\","
	            "\"formatted\":\"$1,700.00\"},{\"key\":\"overdue\",\"label\":\"Overdue\",\"formatted\":\"$500.00\"},"
	            "{\"key\":\"invoices\",\"label\":\"Open invoices\",\"formatted\":\"3\"}],\"columns\":[],\"rows\":[],"
	            "\"note\":\"1 invoices in other currencies are excluded; select their currency to report them.\"}");
	owed = draw(&f, "plugin.venture-invoice.receivables", NULL, NULL);
	assert_shows(owed, LATTICE_WIDGET_DATA_KEY_VALUE, "Overdue");
	assert_shows(owed, LATTICE_WIDGET_DATA_KEY_VALUE, "$500.00");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/receivables?period=all |"));
	gold = draw(&f, "plugin.venture-invoice.receivables", NULL, "currency", "gold", NULL);
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/reports/receivables?period=all&currency=GOLD |"));

	/* open invoices: overdue first; one customer's */
	mock_answer(f.mock, "GET /api/v1/reports/open_invoices",
	            "200\n{\"title\":\"Open invoices\",\"rows\":["
	            "{\"id\":7,\"number\":\"INV-7\",\"customer_name\":\"Acme\",\"due_at\":\"2099-01-01\","
	            "\"open_balance_formatted\":\"$900.00\"},"
	            "{\"id\":5,\"number\":\"INV-5\",\"customer_name\":\"Bellhaven Books\",\"due_at\":\"2020-01-01\","
	            "\"open_balance_formatted\":\"$40.00\"}]}");
	open = draw(&f, "plugin.venture-invoice.open_invoices", NULL, NULL);
	data = lattice_widget_instance_get_data(open);
	g_assert_cmpuint(lattice_widget_data_get_n_items(data), ==, 2);
	g_assert_cmpstr(lattice_widget_item_get_title(lattice_widget_data_get_item(data, 0)), ==, "INV-5 · $40.00");
	g_assert_cmpstr(lattice_widget_item_get_badge(lattice_widget_data_get_item(data, 0)), ==, "overdue");
	theirs = draw(&f, "plugin.venture-invoice.open_invoices", "!room:test", "customer", "acme", NULL);
	data = lattice_widget_instance_get_data(theirs);
	g_assert_cmpuint(lattice_widget_data_get_n_items(data), ==, 1);
	g_assert_cmpstr(lattice_widget_item_get_title(lattice_widget_data_get_item(data, 0)), ==, "INV-7 · $900.00");

	/* the pipeline: open stages only, by number or value */
	mock_answer(f.mock, "GET /api/v1/reports/pipeline",
	            "200\n{\"title\":\"Deal pipeline\",\"metrics\":[{\"key\":\"open\",\"label\":\"Open pipeline\","
	            "\"formatted\":\"$3,000.00\"}],\"rows\":["
	            "{\"stage\":\"lead\",\"stage_formatted\":\"lead\",\"count\":3.0,\"value\":{\"amount\":120000,\"exponent\":2}},"
	            "{\"stage\":\"proposal\",\"stage_formatted\":\"proposal\",\"count\":1.0,\"value\":{\"amount\":180000,\"exponent\":2}},"
	            "{\"stage\":\"won\",\"stage_formatted\":\"won\",\"count\":9.0,\"value\":{\"amount\":1,\"exponent\":2}}]}");
	deals = draw(&f, "plugin.venture-crm.pipeline", NULL, NULL);
	assert_shows(deals, LATTICE_WIDGET_DATA_CHART, "proposal");
	data = lattice_widget_instance_get_data(deals);
	g_assert_cmpuint(lattice_widget_data_get_n_labels(data), ==, 2);   /* won and lost are not open */
	g_assert_cmpstr(lattice_widget_data_get_label(data, 1), ==, "proposal");
	value = draw(&f, "plugin.venture-crm.pipeline", NULL, "measure", "value", NULL);
	text = widget_text(value);
	g_assert_nonnull(strstr(text, "1800"));
	g_clear_pointer(&text, g_free);

	/* tickets of one customer, open ones */
	mock_answer(f.mock, "GET /api/v1/ticket",
	            "200\n{\"total\":14,\"count\":1,\"records\":[{\"type\":\"ticket\",\"id\":12,\"title\":\"Fix login\","
	            "\"status\":\"in_progress\",\"priority\":\"high\",\"assignee\":\"zach\",\"display_name\":\"Fix login\"}]}");
	tickets = draw(&f, "plugin.venture-ticket.tickets", "!room:test", "company", "4", "assignee", "zach", NULL);
	assert_shows(tickets, LATTICE_WIDGET_DATA_LIST, "Fix login");
	assert_shows(tickets, LATTICE_WIDGET_DATA_LIST, "#12 · in progress · zach");
	assert_shows(tickets, LATTICE_WIDGET_DATA_LIST, "14 in all");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/ticket?order=-updated_at&limit=8&status__not_in=done,cancelled"
	                                   "&assignee=zach&company_id=4 |"));
	g_assert_cmpstr(row_uri(tickets, 0), ==, ticket_uri);

	/* the factory */
	mock_answer(f.mock, "GET /api/v1/factory/actions",
	            "200\n[{\"key\":\"default_branch_red\",\"priority\":\"urgent\",\"title\":\"Fix the failing build\","
	            "\"detail\":\"main is red\",\"href\":\"/e/build/9\"}]");
	actions = draw(&f, "plugin.venture-factory.actions", NULL, NULL);
	assert_shows(actions, LATTICE_WIDGET_DATA_LIST, "Fix the failing build");
	assert_shows(actions, LATTICE_WIDGET_DATA_LIST, "urgent");
	mock_answer(f.mock, "GET /api/v1/factory",
	            "200\n{\"environments\":[{\"id\":1,\"label\":\"production\",\"kind\":\"production\",\"release\":\"v1.4.0\","
	            "\"deployed_at\":\"2026-12-01T10:00:00Z\"},{\"id\":2,\"label\":\"staging\",\"kind\":\"staging\",\"release\":null}],"
	            "\"milestones\":[]}");
	envs = draw(&f, "plugin.venture-factory.environments", NULL, NULL);
	assert_shows(envs, LATTICE_WIDGET_DATA_LIST, "v1.4.0 · 2026-12-01");
	assert_shows(envs, LATTICE_WIDGET_DATA_LIST, "nothing deployed");

	/* alert hits, newest first */
	mock_answer(f.mock, "GET /api/v1/alert_hit",
	            "200\n{\"total\":1,\"count\":1,\"records\":[{\"id\":88,\"message\":\"Linen below 10g\","
	            "\"observed_at\":\"2026-12-10T06:00:00Z\",\"observed\":{\"formatted\":\"9g 50s GOLD\"}}]}");
	hits = draw(&f, "plugin.venture-alerts.hits", NULL, NULL);
	assert_shows(hits, LATTICE_WIDGET_DATA_LIST, "Linen below 10g");
	assert_shows(hits, LATTICE_WIDGET_DATA_LIST, "9g 50s GOLD");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/alert_hit?order=-observed_at&limit=8 |"));

	/* the inbox */
	mock_answer(f.mock, "GET /api/v1/inbox",
	            "200\n{\"unread\":1,\"notifications\":[{\"id\":9,\"kind\":\"mention\",\"title\":\"Ana mentioned you\","
	            "\"actor\":\"Ana\",\"target_label\":\"Deal Reprint\",\"url\":\"/e/deal/3\",\"read\":false}]}");
	inbox = draw(&f, "plugin.venture-inbox.inbox", NULL, NULL);
	assert_shows(inbox, LATTICE_WIDGET_DATA_LIST, "Ana · Deal Reprint");
	assert_shows(inbox, LATTICE_WIDGET_DATA_LIST, "1 unread");

	/* a refusal shows as the widget's error, in VENTURE's words */
	mock_answer(f.mock, "GET /api/v1/confirmations", "401\n{\"error\":\"auth\",\"message\":\"bad token\",\"code\":5}");
	refused = draw(&f, "plugin.venture-approvals.waiting", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(refused), ==, LATTICE_WIDGET_STATE_ERROR);
	assert_shows(refused, LATTICE_WIDGET_DATA_ERROR, "refused the token");

	/* an entity by name: looked up first, then asked for */
	mock_answer(f.mock, "GET /api/v1/organization", ORGS);
	named = draw(&f, "plugin.venture-alerts.hits", NULL, "entity", "Bellhaven Books", NULL);
	assert_shows(named, LATTICE_WIDGET_DATA_LIST, "Linen below 10g");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/alert_hit?order=-observed_at&limit=8&organization_id=1 |"));
	fixture_teardown(&f);
}

/* the generic widgets for a room: any records, filtered safely; one record */
static void
test_room_widgets(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeWidgetInstance) rows = NULL;
	g_autoptr(LatticeWidgetInstance) sneaky = NULL;
	g_autoptr(LatticeWidgetInstance) garbled = NULL;
	g_autoptr(LatticeWidgetInstance) untyped = NULL;
	g_autoptr(LatticeWidgetInstance) by_id = NULL;
	g_autoptr(LatticeWidgetInstance) by_name = NULL;
	g_autofree gchar *uri = NULL;

	fixture_setup(&f);
	mock_answer(f.mock, "GET /api/v1/invoice",
	            "200\n{\"total\":2,\"count\":2,\"records\":["
	            "{\"type\":\"invoice\",\"id\":5,\"display_name\":\"INV-5\",\"status\":\"sent\",\"due_at\":\"2026-12-20T00:00:00Z\"},"
	            "{\"type\":\"invoice\",\"id\":6,\"display_name\":\"INV-6\",\"status\":\"partially_paid\","
	            "\"due_at\":\"2026-12-24T00:00:00Z\"}]}");
	rows = draw(&f, "plugin.venture-core.records", "!room:test", "type", "invoice",
	            "filter", "company_id=4 & status__in=sent,partially paid", "order", "-due_at",
	            "columns", "due_at, nonsense-field", "badge", "status", NULL);
	assert_shows(rows, LATTICE_WIDGET_DATA_LIST, "INV-6");
	assert_shows(rows, LATTICE_WIDGET_DATA_LIST, "2026-12-24");
	assert_shows(rows, LATTICE_WIDGET_DATA_LIST, "partially paid");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/invoice?limit=8&company_id=4&status__in=sent%2Cpartially%20paid"
	                                   "&order=-due_at |"));
	uri = g_strdup_printf("%s/e/invoice/5", f.mock->base);
	g_assert_cmpstr(row_uri(rows, 0), ==, uri);

	/* a filter may not pick the entity, the page or the size itself, nor be malformed */
	sneaky = draw(&f, "plugin.venture-core.records", NULL, "type", "invoice", "filter", "organization_id=2", NULL);
	assert_shows(sneaky, LATTICE_WIDGET_DATA_ERROR, "not a field this widget may set");
	garbled = draw(&f, "plugin.venture-core.records", NULL, "type", "invoice", "filter", "status", NULL);
	assert_shows(garbled, LATTICE_WIDGET_DATA_ERROR, "is not FIELD=VALUE");
	untyped = draw(&f, "plugin.venture-core.records", NULL, "type", "../health", NULL);
	assert_shows(untyped, LATTICE_WIDGET_DATA_EMPTY, "Set the record type");

	/* one record, by ID and by name */
	mock_answer(f.mock, "GET /api/v1/company/4",
	            "200\n{\"type\":\"company\",\"id\":4,\"display_name\":\"Acme\",\"email\":\"ap@acme.test\","
	            "\"credit_limit\":{\"amount\":500000,\"formatted\":\"5000.00 USD\"}}");
	by_id = draw(&f, "plugin.venture-core.record", "!room:test", "type", "company", "record", "4",
	             "fields", "email, credit_limit", NULL);
	assert_shows(by_id, LATTICE_WIDGET_DATA_KEY_VALUE, "ap@acme.test");
	assert_shows(by_id, LATTICE_WIDGET_DATA_KEY_VALUE, "5000.00 USD");
	mock_answer(f.mock, "GET /api/v1/company",
	            "200\n{\"total\":2,\"count\":2,\"records\":[{\"type\":\"company\",\"id\":4,\"display_name\":\"Acme\","
	            "\"email\":\"ap@acme.test\"},{\"type\":\"company\",\"id\":9,\"display_name\":\"Acme Labs\",\"email\":\"x@labs.test\"}]}");
	by_name = draw(&f, "plugin.venture-core.record", NULL, "type", "company", "record", "acme", "fields", "email", NULL);
	assert_shows(by_name, LATTICE_WIDGET_DATA_KEY_VALUE, "ap@acme.test");
	g_assert_nonnull(mock_find(f.mock, "GET /api/v1/company?search=acme&limit=20 |"));
	fixture_teardown(&f);
}

/* every plugin of the suite is written in Tallow */
static void
test_no_runtime(void)
{
	g_test_skip("no Tallow runtime (SUET=0)");
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	if (!lattice_plugin_runtime_is_supported("tallow"))
	{
		g_test_add_func("/venture/no-runtime", test_no_runtime);
		return g_test_run();
	}
	g_test_add_func("/venture/status-and-token", test_status_and_token);
	g_test_add_func("/venture/entities", test_entities);
	g_test_add_func("/venture/entity-by-id-or-name", test_entity_by_id_or_name);
	g_test_add_func("/venture/capture", test_capture);
	g_test_add_func("/venture/approvals", test_approvals);
	g_test_add_func("/venture/invoices", test_invoices);
	g_test_add_func("/venture/crm-and-tickets", test_crm_and_tickets);
	g_test_add_func("/venture/reports-and-more", test_reports_and_more);
	g_test_add_func("/venture/wide-text", test_wide_text);
	g_test_add_func("/venture/digest", test_digest);
	g_test_add_func("/venture/digest-timer", test_digest_timer);
	g_test_add_func("/venture/token-bound-to-server", test_token_bound_to_server);
	g_test_add_func("/venture/polls", test_polls);
	g_test_add_func("/venture/widgets/report", test_report_widgets);
	g_test_add_func("/venture/widgets/purpose", test_purpose_widgets);
	g_test_add_func("/venture/widgets/room", test_room_widgets);
	return g_test_run();
}
