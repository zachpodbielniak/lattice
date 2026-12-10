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
	g_assert_nonnull(strstr(f.shown_text, "2026-12-10 10:30  Supplier call (event)"));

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
	fixture_teardown(&f);
}

/* ── the token stays with its server ──────────────────────────────────── */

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

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/venture/status-and-token", test_status_and_token);
	g_test_add_func("/venture/entities", test_entities);
	g_test_add_func("/venture/entity-by-id-or-name", test_entity_by_id_or_name);
	g_test_add_func("/venture/capture", test_capture);
	g_test_add_func("/venture/approvals", test_approvals);
	g_test_add_func("/venture/invoices", test_invoices);
	g_test_add_func("/venture/crm-and-tickets", test_crm_and_tickets);
	g_test_add_func("/venture/reports-and-more", test_reports_and_more);
	g_test_add_func("/venture/digest", test_digest);
	g_test_add_func("/venture/token-bound-to-server", test_token_bound_to_server);
	g_test_add_func("/venture/polls", test_polls);
	return g_test_run();
}
