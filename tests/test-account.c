/* test-account.c - signing in, out and back: LatticeAccount and its manager
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every test runs a real MatrixClient against the in-process mock
 * homeserver (lattice-test-homeserver.h) with an in-memory secret store.
 * What matters most here: tokens and keys reach the secret store and
 * nothing else (accounts.yaml, the config, the data and cache
 * directories are searched for them byte by byte), and the loopback
 * listener of SSO and OIDC sign-in refuses forged redirects.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"
#include "account/lattice-route-private.h"

#include <glib/gstdio.h>
#include <sys/stat.h>

/* ── helpers ─────────────────────────────────────────────────────────── */

typedef struct
{
	ThServer              *th;
	LatticeConfig         *config;
	LatticeAccountManager *manager;
	gchar                 *dir;
} Fixture;

static void
fixture_init(
	Fixture  *f,
	gboolean  oidc
){
	f->th = th_server_new(oidc);
	f->config = th_config_new();
	f->manager = lattice_account_manager_new(f->config);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(f->manager, f->dir);
	lattice_account_manager_use_memory_secrets(f->manager);
}

/* Waits until no account of @manager is starting its encryption.  The start
 * holds the account until its keys are uploaded, and stopping the sync does
 * not end it: on a slow computer the upload would come after the server is
 * gone, and its warning in the middle of the next test. */
static void
wait_for_crypto(
	LatticeAccountManager *manager
){
	GListModel *accounts = lattice_account_manager_get_accounts(manager);
	gint64 end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		LatticeSecurityCenter *security = lattice_account_get_security(account);

		while (security != NULL && g_get_monotonic_time() < end &&
		       lattice_security_center_get_crypto_state(security) == LATTICE_CRYPTO_STATE_STARTING)
			if (!g_main_context_iteration(NULL, FALSE))
				g_usleep(1000);
	}
}

static void
fixture_clear(
	Fixture *f
){
	if (f->manager != NULL)
	{
		wait_for_crypto(f->manager);
		lattice_account_manager_stop_all(f->manager);
	}
	g_clear_object(&f->manager);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

/* Looks a secret up in the manager's (matrix-glib) secret store. */
static GBytes *
lookup_secret(
	LatticeAccountManager *manager,
	const gchar           *account,
	const gchar           *name
){
	MatrixSecretStore *store;
	GAsyncResult *result;
	GBytes *value;
	g_autoptr(GError) error = NULL;

	store = MATRIX_SECRET_STORE(lattice_account_manager_get_secret_store(manager));
	result = NULL;
	matrix_secret_store_lookup_async(store, account, name, NULL, mock_store_result, &result);
	mock_await(&result);
	value = matrix_secret_store_lookup_finish(store, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	return value;
}

/* Everything lattice may have written to disk. */
static GString *
all_written_files(void)
{
	GString *out;

	out = g_string_new(NULL);
	th_collect_files(g_get_user_data_dir(), out);
	th_collect_files(g_get_user_config_dir(), out);
	th_collect_files(g_get_user_cache_dir(), out);
	return out;
}

static gboolean
contains(
	GString     *haystack,
	const gchar *needle
){
	return memmem(haystack->str, haystack->len, needle, strlen(needle)) != NULL;
}

static gchar *
accounts_file(
	LatticeAccountManager *manager
){
	return g_build_filename(lattice_account_manager_get_data_dir(manager), LATTICE_ACCOUNTS_FILE, NULL);
}

/* A browser: GET @url and return the status (the loop keeps running). */
static guint
browser_get(
	const gchar *url
){
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(SoupMessage) message = soup_message_new("GET", url);
	g_autoptr(GBytes) body = NULL;
	GAsyncResult *result;

	g_assert_nonnull(message);
	result = NULL;
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, mock_store_result, &result);
	mock_await(&result);
	body = soup_session_send_and_read_finish(session, result, NULL);
	g_object_unref(result);
	return soup_message_get_status(message);
}

static void
on_open_uri(
	LatticeAccount *account,
	const gchar    *uri,
	gpointer        user_data
){
	gchar **slot;

	(void)account;
	slot = user_data;
	g_free(*slot);
	*slot = g_strdup(uri);
}

static gchar *
query_value(
	const gchar *url,
	const gchar *name
){
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GHashTable) params = NULL;

	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED_QUERY, NULL);
	g_assert_nonnull(uri);
	g_assert_nonnull(g_uri_get_query(uri));
	params = g_uri_parse_params(g_uri_get_query(uri), -1, "&", G_URI_PARAMS_NONE, NULL);
	return g_strdup(g_hash_table_lookup(params, name));
}

/* ── probing ─────────────────────────────────────────────────────────── */

static LatticeHomeserver *
probe(
	LatticeAccountManager  *manager,
	const gchar            *server,
	GError                **error
){
	GAsyncResult *result;
	LatticeHomeserver *hs;

	result = NULL;
	lattice_account_manager_probe_async(manager, server, NULL, mock_store_result, &result);
	mock_await(&result);
	hs = lattice_account_manager_probe_finish(manager, result, error);
	g_object_unref(result);
	return hs;
}

static void
test_probe(void)
{
	Fixture f = { 0 };
	Fixture o = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeHomeserver) hs = NULL;
	g_autoptr(LatticeHomeserver) hso = NULL;
	g_autofree gchar *slash = NULL;

	fixture_init(&f, FALSE);
	slash = g_strconcat(th_url(f.th), "/", NULL);
	hs = probe(f.manager, slash, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_homeserver_get_base_url(hs), ==, th_url(f.th));
	g_assert_true(lattice_homeserver_supports_password(hs));
	g_assert_true(lattice_homeserver_supports_sso(hs));
	g_assert_false(lattice_homeserver_supports_oidc(hs));

	/* plain http to anything but loopback is refused before any request */
	g_assert_null(probe(f.manager, "http://example.org", &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_null(probe(f.manager, "   ", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	fixture_init(&o, TRUE);
	hso = probe(o.manager, th_url(o.th), &error);
	g_assert_no_error(error);
	g_assert_true(lattice_homeserver_supports_oidc(hso));
	fixture_clear(&o);

	/* without matrix.allow_insecure_loopback the mock is unreachable */
	g_assert_true(lattice_config_set_boolean(f.config, "matrix.allow_insecure_loopback", FALSE, &error));
	g_assert_null(probe(f.manager, th_url(f.th), &error));
	g_assert_nonnull(error);
	fixture_clear(&f);
}

/* A free loopback port with nothing listening (for an unreachable proxy). */
static guint
closed_port(void)
{
	g_autoptr(GSocket) socket = NULL;
	g_autoptr(GInetAddress) loopback = NULL;
	g_autoptr(GSocketAddress) any = NULL;
	g_autoptr(GSocketAddress) bound = NULL;
	guint port;

	socket = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL);
	g_assert_nonnull(socket);
	loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	any = g_inet_socket_address_new(loopback, 0);
	g_assert_true(g_socket_bind(socket, any, FALSE, NULL));
	bound = g_socket_get_local_address(socket, NULL);
	port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
	g_socket_close(socket, NULL);
	return port;
}

/*
 * matrix.proxy: everything goes through it; an unreachable proxy fails
 * without a single direct request, an unusable address refuses to
 * connect at all, and a working proxy (the mock itself, as an HTTP proxy)
 * carries the sign-in.
 */
static void
test_proxy_fail_closed(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(LatticeHomeserver) hs = NULL;
	g_autofree gchar *dead = NULL;
	GAsyncResult *result;
	guint before;

	fixture_init(&f, FALSE);

	/* unreachable: fails, and nothing reached the homeserver directly */
	dead = g_strdup_printf("http://127.0.0.1:%u", closed_port());
	g_assert_true(lattice_config_set_string(f.config, "matrix.proxy", dead, &error));
	before = f.th->mock->requests->len;
	g_assert_null(probe(f.manager, th_url(f.th), &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	account = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	g_assert_no_error(error);
	result = NULL;
	lattice_account_login_password_async(account, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(account, result, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_object_unref(result);
	g_clear_object(&account);
	g_assert_cmpuint(f.th->mock->requests->len, ==, before);

	/* not a proxy address: refused before anything connects */
	g_assert_true(lattice_config_set_string(f.config, "matrix.proxy", "ftp://127.0.0.1:21", &error));
	g_assert_null(probe(f.manager, th_url(f.th), &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_cmpuint(f.th->mock->requests->len, ==, before);

	/* a working HTTP proxy (the mock answers absolute-URI requests) */
	g_assert_true(lattice_config_set_string(f.config, "matrix.proxy", th_url(f.th), &error));
	hs = probe(f.manager, th_url(f.th), &error);
	g_assert_no_error(error);
	g_assert_nonnull(hs);
	g_assert_cmpuint(f.th->mock->requests->len, >, before);
	fixture_clear(&f);
}

/* ── password sign-in ────────────────────────────────────────────────── */

/*
 * A deliberate stop (lattice_account_stop_sync()) stays stopped: the
 * restart of loops that end by themselves leaves it alone; starting it
 * again works.  (A loop that ends by itself comes back: /account/oidc.)
 */
/* A request that comes after its test and its server ended does not end the
 * next test; every other warning still does. */
static void
test_late_request(void)
{
	static const gchar late[] = "E2EE: key upload failed: Request to the homeserver failed: "
	                            "Could not connect to 127.0.0.1: Connection refused";
	ThServer *th = th_server_new(FALSE);

	th_server_free(th);
	th = th_server_new(FALSE);
	g_log("Lattice", G_LOG_LEVEL_WARNING, "%s", late);
	g_assert_true(th_warning_is_fatal("Lattice", G_LOG_LEVEL_WARNING,
	                                  "Request to the homeserver failed: Homeserver returned HTTP 500", NULL));
	g_assert_true(th_warning_is_fatal("Lattice", G_LOG_LEVEL_WARNING, "Could not connect to 127.0.0.1", NULL));
	g_assert_true(th_warning_is_fatal("Lattice", G_LOG_LEVEL_CRITICAL, late, NULL));
	th_server_free(th);
}

static void
test_sync_stop_stays(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeAccount) account = NULL;
	gint64 until;

	fixture_init(&f, FALSE);
	account = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);

	/* stopped on purpose: it stays offline */
	lattice_account_stop_sync(account);
	g_assert_cmpint(lattice_account_get_sync_state(account), ==, LATTICE_SYNC_STATE_OFFLINE);
	until = g_get_monotonic_time() + 7 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < until)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	g_assert_cmpint(lattice_account_get_sync_state(account), ==, LATTICE_SYNC_STATE_OFFLINE);

	/* and starting it again works */
	lattice_account_start_sync(account);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	fixture_clear(&f);
}

/* A server that is down. */
static void
refuse_sync(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	(void)mock;
	(void)request;
	(*(guint *)user_data)++;
	th_respond(msg, 502, "{}");
}

/*
 * The user comes back while the sync waits for its next try: it asks at
 * once.  Back without a reason, nothing is asked again.
 */
static void
test_back_reconnects(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeAccount) account = NULL;
	gint64 back;
	guint before;
	guint refused = 0;

	fixture_init(&f, FALSE);
	account = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));

	/* online: a short look elsewhere asks nothing */
	before = th_count_prefix(f.th, "GET", TH_SYNC_PATH);
	lattice_account_set_user_active(account, FALSE);
	lattice_account_set_user_active(account, TRUE);
	th_spin(20);
	g_assert_cmpuint(th_count_prefix(f.th, "GET", TH_SYNC_PATH), ==, before);

	/* three failures: after 1 and 2 s, the next try is 4 s away */
	mock_homeserver_add_handler(f.th->mock, "GET", TH_SYNC_PATH, refuse_sync, &refused);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"back1\"}");
	TH_WAIT_UNTIL(refused == 3);
	mock_homeserver_add_handler(f.th->mock, "GET", TH_SYNC_PATH, th_sync_handler, f.th);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"back2\"}");
	/* refused, but the answer may still be on its way */
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_CONNECTING);
	lattice_account_set_user_active(account, FALSE);
	back = g_get_monotonic_time();
	lattice_account_set_user_active(account, TRUE);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	g_assert_cmpint(g_get_monotonic_time() - back, <, 3 * G_USEC_PER_SEC);
	fixture_clear(&f);
}

/*
 * The network comes back on a system that does not tell (Android): the
 * account looks for a way itself while it waits for its next try, and
 * asks at once when there is one.
 */
static void
test_route_reconnects(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeAccount) account = NULL;
	gint64 back;
	guint before;
	guint refused = 0;

	fixture_init(&f, FALSE);
	lattice_route_set_test_internal(TRUE, NULL);
	account = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));

	/* four failures: the next try is 8 s away */
	mock_homeserver_add_handler(f.th->mock, "GET", TH_SYNC_PATH, refuse_sync, &refused);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"route1\"}");
	TH_WAIT_UNTIL(refused == 4);
	mock_homeserver_add_handler(f.th->mock, "GET", TH_SYNC_PATH, th_sync_handler, f.th);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"route2\"}");
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_CONNECTING);
	back = g_get_monotonic_time();
	lattice_route_set_test_internal(TRUE, "10.0.0.2 -");
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	/* it looks every 2 s and lets the network settle for half a second */
	g_assert_cmpint(g_get_monotonic_time() - back, <, 6 * G_USEC_PER_SEC);

	/* online, and the network is another one: its long-poll waits on a
	 * connection that may lead nowhere, so it is made anew */
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	before = th_count_prefix(f.th, "GET", TH_SYNC_PATH);
	lattice_route_set_test_internal(TRUE, "10.0.0.3 -");
	/* one that is answered at once, and the long-poll after it */
	TH_WAIT_UNTIL(th_count_prefix(f.th, "GET", TH_SYNC_PATH) == before + 2);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	/* nobody looks: nor does it */
	lattice_account_set_user_active(account, FALSE);
	lattice_route_set_test_internal(TRUE, "10.0.0.4 -");
	back = g_get_monotonic_time();
	while (g_get_monotonic_time() - back < 5 * G_USEC_PER_SEC / 2)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	g_assert_cmpuint(th_count_prefix(f.th, "GET", TH_SYNC_PATH), ==, before + 2);
	/* unless the program goes on in the background: then it does, and
	 * finds the next network.  That is for the program that has the
	 * account; a daemon goes on by itself. */
	if (g_getenv("LATTICE_TEST_DAEMON") == NULL)
	{
		lattice_account_set_stays_connected(account, TRUE);
		th_spin(20);
		g_assert_cmpuint(th_count_prefix(f.th, "GET", TH_SYNC_PATH), ==, before + 2);
		lattice_route_set_test_internal(TRUE, "10.0.0.5 -");
		TH_WAIT_UNTIL(th_count_prefix(f.th, "GET", TH_SYNC_PATH) == before + 4);
		TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
		/* and the system woke it: asked at once, whatever it found */
		lattice_account_check_connection(account);
		TH_WAIT_UNTIL(th_count_prefix(f.th, "GET", TH_SYNC_PATH) == before + 6);
		TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	}
	lattice_route_set_test_internal(FALSE, NULL);
	fixture_clear(&f);
}

/* The real lookup answers, with or without a network, and sends nothing. */
static void
on_looked_up(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/* A server that takes its time: keeps the request. */
static void
hold_sync(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	SoupServerMessage **held = user_data;

	(void)mock;
	(void)request;
	if (*held != NULL)
		return;
	soup_server_message_pause(msg);
	*held = g_object_ref(msg);
}

/*
 * The user is back and the server does not answer: what is on the screen
 * may be old, so after a second the account is "syncing" and not "online",
 * until the answer is there, news or none.
 */
static void
test_catching_up(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeAccount) account = NULL;
	SoupServerMessage *held = NULL;
	const gchar *nothing = "{\"next_batch\":\"s0\"}";

	fixture_init(&f, FALSE);
	lattice_route_set_test_internal(TRUE, "10.0.0.2 -");
	account = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	/* the first look at the routes is only what there is */
	th_spin(100);
	mock_homeserver_add_handler(f.th->mock, "GET", TH_SYNC_PATH, hold_sync, &held);
	lattice_route_set_test_internal(TRUE, "10.0.0.3 -");
	TH_WAIT_UNTIL(held != NULL);
	g_assert_cmpint(lattice_account_get_sync_state(account), ==, LATTICE_SYNC_STATE_ONLINE);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_SYNCING);
	mock_homeserver_add_handler(f.th->mock, "GET", TH_SYNC_PATH, th_sync_handler, f.th);
	th_respond(held, 200, nothing);
	soup_server_message_unpause(held);
	g_clear_object(&held);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	lattice_route_set_test_internal(FALSE, NULL);
	fixture_clear(&f);
}

static void
test_route_lookup(void)
{
	g_autoptr(GObject) source = g_object_new(G_TYPE_OBJECT, NULL);
	g_autoptr(GAsyncResult) result = NULL;
	g_autofree gchar *route = NULL;

	lattice_route_lookup_async_internal(source, on_looked_up, &result);
	TH_WAIT_UNTIL(result != NULL);
	route = lattice_route_lookup_finish_internal(result);
	if (route == NULL)
		g_test_message("no network here");
	else
		g_assert_nonnull(strchr(route, ' '));
}

static void
test_password_login(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GBytes) session = NULL;
	g_autoptr(GBytes) key = NULL;
	g_autoptr(GString) files = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *store = NULL;
	ThSyncQueue *q;
	GStatBuf st;

	fixture_init(&f, FALSE);
	g_assert_true(lattice_config_set_int(f.config, "matrix.sync_timeout", 4321, &error));
	account = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);

	/* listed, active, syncing, with the profile */
	g_assert_true(lattice_account_get_signed_in(account));
	g_assert_cmpstr(lattice_account_get_user_id(account), ==, TH_ALICE);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(f.manager)), ==, 1);
	g_assert_true(lattice_account_manager_get_active(f.manager) == account);
	TH_WAIT_UNTIL(g_strcmp0(lattice_account_get_display_name(account), "Alice Liddell") == 0);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	g_assert_nonnull(lattice_account_get_rooms(account));

	/* matrix.sync_timeout reaches the long poll (the first sync never waits) */
	q = g_hash_table_lookup(f.th->sync, TH_ALICE_TOKEN);
	g_assert_nonnull(strstr(q->last_query, "timeout=4321"));

	/* the token is in the secret store and nowhere else */
	session = lookup_secret(f.manager, TH_ALICE, "session");
	g_assert_nonnull(session);
	g_assert_nonnull(memmem(g_bytes_get_data(session, NULL), g_bytes_get_size(session), TH_ALICE_TOKEN,
	                        strlen(TH_ALICE_TOKEN)));
	key = lookup_secret(f.manager, TH_ALICE, "lattice.store-key");
	g_assert_nonnull(key);
	g_assert_cmpuint(g_bytes_get_size(key), ==, 32);
	files = all_written_files();
	g_assert_false(contains(files, TH_ALICE_TOKEN));
	g_assert_false(contains(files, "correct horse"));

	/* the account list: 0600, user id and homeserver, no token */
	path = accounts_file(f.manager);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	lattice_io_flush();   /* the list is saved on the I/O thread */
	g_assert_true(g_file_get_contents(path, &list, NULL, NULL));
	g_assert_nonnull(strstr(list, TH_ALICE));
	g_assert_nonnull(strstr(list, th_url(f.th)));
	g_assert_null(strstr(list, "syt_"));
	g_assert_null(strstr(list, "token"));

	/* the store: a hashed, private directory */
	hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, TH_ALICE, -1);
	hash[32] = '\0';
	dir = g_build_filename(lattice_account_manager_get_data_dir(f.manager), "accounts", hash, NULL);
	g_assert_cmpint(g_stat(dir, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	store = g_build_filename(dir, "store.db", NULL);
	g_assert_true(g_file_test(store, G_FILE_TEST_IS_REGULAR));
	fixture_clear(&f);
}

static void
test_wrong_password(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	GAsyncResult *result;
	g_autofree gchar *path = NULL;

	fixture_init(&f, FALSE);
	account = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	result = NULL;
	lattice_account_login_password_async(account, "alice", "Tr0ub4dor&3", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(account, result, &error));
	g_assert_error(error, MATRIX_SERVER_ERROR, MATRIX_SERVER_ERROR_FORBIDDEN);
	g_assert_null(strstr(error->message, "Tr0ub4dor"));
	g_object_unref(result);
	g_clear_error(&error);
	g_assert_false(lattice_account_get_signed_in(account));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(f.manager)), ==, 0);
	path = accounts_file(f.manager);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

	/* empty credentials never reach the server */
	result = NULL;
	lattice_account_login_password_async(account, "alice", "", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(account, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_object_unref(result);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/_matrix/client/v3/login"), ==, 1);
	fixture_clear(&f);
}

/*
 * A first sign-in with nothing unlocked: the GTK sign-in dialog used to
 * start one without opening the secret store, and every attempt failed
 * with "the secret store is locked" before reaching the server.  The
 * keyring backend (the default) needs nothing from the user, so the
 * sign-in opens it itself: the request reaches the server (a wrong
 * password, so no keyring is ever written).  The passphrase backend
 * still refuses until the frontend asked for the passphrase, before any
 * request.
 */
static void
test_first_login_unlocks(void)
{
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeAccountManager) manager = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	ThServer *th;
	GAsyncResult *result;

#if defined(__APPLE__) || defined(G_OS_WIN32)
	g_test_skip("macOS and Windows have no keyring backend: every store asks for the passphrase");
	return;
#endif
	/* the keyring backend: no unlock call, the server answers */
	th = th_server_new(FALSE);
	config = th_config_new();
	manager = lattice_account_manager_new(config);
	dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, dir);
	g_assert_null(lattice_account_manager_get_secret_store(manager));
	account = lattice_account_manager_new_account(manager, th_url(th), &error);
	g_assert_no_error(error);
	result = NULL;
	lattice_account_login_password_async(account, "alice", "not-the-password", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(account, result, &error));
	g_assert_error(error, MATRIX_SERVER_ERROR, MATRIX_SERVER_ERROR_FORBIDDEN);
	g_object_unref(result);
	g_clear_error(&error);
	g_assert_cmpuint(mock_homeserver_count(th->mock, "/_matrix/client/v3/login"), ==, 1);
	g_assert_nonnull(lattice_account_manager_get_secret_store(manager));
	g_clear_object(&account);
	g_clear_object(&manager);
	g_clear_object(&config);

	/* the passphrase backend: refused before any request */
	config = th_config_new();
	g_assert_true(lattice_config_set_string(config, "security.secret_backend", "passphrase", &error));
	g_assert_no_error(error);
	manager = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(manager, dir);
	account = lattice_account_manager_new_account(manager, th_url(th), &error);
	g_assert_no_error(error);
	result = NULL;
	lattice_account_login_password_async(account, "alice", "not-the-password", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(account, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_object_unref(result);
	g_assert_cmpuint(mock_homeserver_count(th->mock, "/_matrix/client/v3/login"), ==, 1);
	g_assert_null(lattice_account_manager_get_secret_store(manager));
	th_server_free(th);
}

/* ── restoring and signing out ───────────────────────────────────────── */

static void
test_restore(void)
{
	ThServer *th;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(MatrixSecretStoreMemory) secrets = NULL;
	LatticeAccountManager *first;
	LatticeAccountManager *second;
	LatticeAccount *account;
	g_autoptr(LatticeAccount) a = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;
	ThSyncQueue *q;
	guint requests;
	g_autofree gchar *dir = NULL;

	th = th_server_new(FALSE);
	config = th_config_new();
	secrets = matrix_secret_store_memory_new();
	dir = th_fresh_dir();

	first = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(first, dir);
	g_assert_true(lattice_account_manager_set_secret_store(first, G_OBJECT(secrets), &error));
	a = th_login(th, first, "alice", "correct horse", TH_ALICE_TOKEN);
	g_clear_object(&a);
	wait_for_crypto(first);
	lattice_account_manager_stop_all(first);
	g_object_unref(first);
	q = g_hash_table_lookup(th->sync, TH_ALICE_TOKEN);
	requests = q->requests;

	/* a fresh process: the list, the secret store, the encrypted store */
	second = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(second, dir);
	g_assert_false(lattice_account_manager_set_secret_store(second, G_OBJECT(config), &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_true(lattice_account_manager_set_secret_store(second, G_OBJECT(secrets), &error));
	result = NULL;
	lattice_account_manager_load_async(second, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(second, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	account = lattice_account_manager_get_active(second);
	g_assert_nonnull(account);
	g_assert_cmpstr(lattice_account_get_user_id(account), ==, TH_ALICE);
	g_assert_true(lattice_account_get_signed_in(account));
	TH_WAIT_UNTIL(q->requests > requests);
	g_assert_cmpstr(lattice_account_get_homeserver(account), ==, th_url(th));
	wait_for_crypto(second);
	lattice_account_manager_stop_all(second);
	g_object_unref(second);

	/* without the session the account stays listed, signed out */
	result = NULL;
	matrix_secret_store_clear_async(MATRIX_SECRET_STORE(secrets), TH_ALICE, "session", NULL, mock_store_result,
	                                &result);
	mock_await(&result);
	g_assert_true(matrix_secret_store_clear_finish(MATRIX_SECRET_STORE(secrets), result, NULL));
	g_object_unref(result);
	second = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(second, dir);
	lattice_account_manager_set_secret_store(second, G_OBJECT(secrets), NULL);
	result = NULL;
	lattice_account_manager_load_async(second, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(second, result, &error));
	g_object_unref(result);
	account = lattice_account_manager_lookup(second, TH_ALICE);
	g_assert_nonnull(account);
	g_assert_false(lattice_account_get_signed_in(account));
	g_assert_nonnull(lattice_account_get_error(account));
	g_assert_cmpint(lattice_account_get_sync_state(account), ==, LATTICE_SYNC_STATE_SIGNED_OUT);

	/* signing in again replaces the expired entry instead of refusing */
	a = th_login(th, second, "alice", "correct horse", TH_ALICE_TOKEN);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(second)), ==, 1);
	g_assert_true(lattice_account_manager_get_active(second) == a);
	g_clear_object(&a);
	wait_for_crypto(second);
	lattice_account_manager_stop_all(second);
	g_object_unref(second);
	th_server_free(th);
}

static void
test_logout(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GBytes) session = NULL;
	g_autoptr(GBytes) key = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *dir = NULL;
	GAsyncResult *result;

	fixture_init(&f, FALSE);
	account = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);
	hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, TH_ALICE, -1);
	hash[32] = '\0';
	dir = g_build_filename(lattice_account_manager_get_data_dir(f.manager), "accounts", hash, NULL);
	g_assert_true(g_file_test(dir, G_FILE_TEST_IS_DIR));

	result = NULL;
	lattice_account_logout_async(account, TRUE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_logout_finish(account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);

	/* the server was told, the secrets and the local data are gone */
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/_matrix/client/v3/logout"), ==, 1);
	g_assert_cmpstr(mock_homeserver_last(f.th->mock, "/_matrix/client/v3/logout")->authorization, ==,
	                "Bearer " TH_ALICE_TOKEN);
	session = lookup_secret(f.manager, TH_ALICE, "session");
	g_assert_null(session);
	key = lookup_secret(f.manager, TH_ALICE, "lattice.store-key");
	g_assert_null(key);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
	g_assert_false(lattice_account_get_signed_in(account));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(f.manager)), ==, 0);
	g_assert_null(lattice_account_manager_get_active(f.manager));
	path = accounts_file(f.manager);
	lattice_io_flush();   /* the list is saved on the I/O thread */
	g_assert_true(g_file_get_contents(path, &list, NULL, NULL));
	g_assert_null(strstr(list, TH_ALICE));
	fixture_clear(&f);
}

/* The drafts file as it is on the disk now, or NULL. */
static gchar *
drafts_text(void)
{
	g_autofree gchar *path = lattice_draft_store_get_default_path();
	gchar *text = NULL;

	lattice_io_flush();
	(void)g_file_get_contents(path, &text, NULL, NULL);
	return text;
}

/* Signs @account out and deletes what is here of it. */
static void
sign_out_and_delete(
	LatticeAccount *account
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	lattice_account_logout_async(account, TRUE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_logout_finish(account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
}

/* A sign-out that deletes the account's messages takes its drafts too: not
 * those of a room another account is in, unless there is no other. */
static void
test_logout_drafts(void)
{
	/* with an account, and from before drafts had one */
	static const gchar * const texts[][3] = {
		{ NULL, "!alice:mock.test", "draft-of-alice" },
		{ NULL, "!both:mock.test", "draft-of-both" },
		{ NULL, "!bob:mock.test", "draft-of-bob" },
		{ NULL, "!left:mock.test", "draft-of-nobody" },
		{ TH_ALICE, "!shared:mock.test", "draft-by-alice" },
		{ TH_ALICE, "!gone:mock.test", "draft-by-alice-elsewhere" },
		{ TH_BOB, "!shared:mock.test", "draft-by-bob" }
	};
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) alice = NULL;
	g_autoptr(LatticeAccount) bob = NULL;
	g_autoptr(LatticeDraftStore) drafts = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	guint i;

	fixture_init(&f, FALSE);
	alice = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);
	bob = th_login(f.th, f.manager, TH_BOB, "battery staple", TH_BOB_TOKEN);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"a2\",\"rooms\":{\"join\":{\"!alice:mock.test\":{},"
	             "\"!both:mock.test\":{}}}}");
	th_push_sync(f.th, TH_BOB_TOKEN, "{\"next_batch\":\"b2\",\"rooms\":{\"join\":{\"!bob:mock.test\":{},"
	             "\"!both:mock.test\":{}}}}");
	TH_WAIT_UNTIL(lattice_room_list_model_get_n_rooms(lattice_account_get_rooms(alice)) == 2 &&
	              lattice_room_list_model_get_n_rooms(lattice_account_get_rooms(bob)) == 2);

	drafts = lattice_draft_store_new(NULL);
	for (i = 0; i < G_N_ELEMENTS(texts); i++)
		g_assert_true(lattice_draft_store_set(drafts, texts[i][0], texts[i][1], texts[i][2], &error));
	g_assert_true(lattice_draft_store_save(drafts, &error));
	g_assert_no_error(error);

	sign_out_and_delete(alice);
	first = drafts_text();
	g_assert_nonnull(first);
	g_assert_null(strstr(first, "draft-of-alice"));
	g_assert_null(strstr(first, "draft-by-alice"));
	g_assert_nonnull(strstr(first, "draft-by-bob"));
	g_assert_nonnull(strstr(first, "draft-of-both"));
	g_assert_nonnull(strstr(first, "draft-of-bob"));
	g_assert_nonnull(strstr(first, "draft-of-nobody"));

	sign_out_and_delete(bob);
	second = drafts_text();
	g_assert_nonnull(second);
	g_assert_null(strstr(second, "draft-of"));
	g_assert_null(strstr(second, "draft-by"));
	fixture_clear(&f);
}

/* An open composer of the app has the draft in memory: it is not written
 * back, and typing goes on being saved once somebody signs in again. */
static void
test_logout_drafts_open(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(LatticeAccount) again = NULL;
	g_autoptr(LatticeApp) app = NULL;
	LatticeDraftStore *drafts;
	g_autofree gchar *text = NULL;
	g_autofree gchar *later = NULL;

	fixture_init(&f, FALSE);
	app = lattice_app_new(f.config);
	/* the app's own manager */
	lattice_account_manager_set_data_dir(lattice_app_get_accounts(app), f.dir);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(app));
	drafts = lattice_app_get_drafts(app);
	TH_WAIT_UNTIL(lattice_draft_store_get_loaded(drafts));
	account = th_login(f.th, lattice_app_get_accounts(app), "alice", "correct horse", TH_ALICE_TOKEN);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"a2\",\"rooms\":{\"join\":{\"!alice:mock.test\":{}}}}");
	TH_WAIT_UNTIL(lattice_room_list_model_get_n_rooms(lattice_account_get_rooms(account)) == 1);
	g_assert_true(lattice_draft_store_set(drafts, TH_ALICE, "!alice:mock.test", "draft-in-memory", &error));

	sign_out_and_delete(account);
	g_assert_null(lattice_draft_store_get(drafts, TH_ALICE, "!alice:mock.test"));
	/* what the composer does when its room goes */
	g_assert_true(lattice_draft_store_set(drafts, TH_ALICE, "!alice:mock.test", "draft-in-memory", &error));
	lattice_draft_store_save_in_background(drafts);
	text = drafts_text();
	g_assert_true(text == NULL || strstr(text, "draft-in-memory") == NULL);

	again = lattice_account_manager_new_account(lattice_app_get_accounts(app), th_url(f.th), &error);
	g_assert_no_error(error);
	g_assert_true(lattice_draft_store_set(drafts, TH_ALICE, "!alice:mock.test", "typed later", &error));
	g_assert_true(lattice_draft_store_save(drafts, &error));
	later = drafts_text();
	g_assert_nonnull(strstr(later, "typed later"));
	lattice_account_manager_stop_all(lattice_app_get_accounts(app));
	fixture_clear(&f);
}

/* ── several accounts ────────────────────────────────────────────────── */

static void
test_multi_account(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) alice = NULL;
	g_autoptr(LatticeAccount) bob = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *path = NULL;
	LatticeAccountManager *again;
	GAsyncResult *result;
	GObject *secrets;

	fixture_init(&f, FALSE);
	alice = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);
	bob = th_login(f.th, f.manager, TH_BOB, "battery staple", TH_BOB_TOKEN);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(f.manager)), ==, 2);
	g_assert_true(lattice_account_manager_get_active(f.manager) == bob);

	/* signing in twice as the same user is refused */
	{
		g_autoptr(LatticeAccount) twice = lattice_account_manager_new_account(f.manager, th_url(f.th), NULL);

		result = NULL;
		lattice_account_login_password_async(twice, "alice", "correct horse", NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_false(lattice_account_login_finish(twice, result, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
		g_clear_error(&error);
		g_object_unref(result);
		g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(f.manager)), ==, 2);
	}

	g_assert_true(lattice_account_manager_set_active(f.manager, TH_ALICE, &error));
	g_assert_false(lattice_account_manager_set_active(f.manager, "@nobody:mock.test", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	path = accounts_file(f.manager);
	lattice_io_flush();   /* the list is saved on the I/O thread */
	g_assert_true(g_file_get_contents(path, &list, NULL, NULL));
	g_assert_nonnull(strstr(list, "active: \"" TH_ALICE "\""));
	g_assert_nonnull(strstr(list, TH_BOB));

	/* both come back, alice active */
	secrets = lattice_account_manager_get_secret_store(f.manager);
	g_object_ref(secrets);
	lattice_account_manager_stop_all(f.manager);
	g_clear_object(&alice);
	g_clear_object(&bob);
	g_clear_object(&f.manager);
	again = lattice_account_manager_new(f.config);
	lattice_account_manager_set_data_dir(again, f.dir);
	lattice_account_manager_set_secret_store(again, secrets, NULL);
	g_object_unref(secrets);
	result = NULL;
	lattice_account_manager_load_async(again, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(again, result, &error));
	g_object_unref(result);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(again)), ==, 2);
	g_assert_cmpstr(lattice_account_get_user_id(lattice_account_manager_get_active(again)), ==, TH_ALICE);
	g_assert_true(lattice_account_get_signed_in(lattice_account_manager_lookup(again, TH_BOB)));
	lattice_account_manager_stop_all(again);
	g_object_unref(again);
	fixture_clear(&f);
}

/*
 * A signed-out account listed with one homeserver is not taken over by a
 * sign-in through another, even when that server answers with the same
 * user id: the id comes from the server, and the listed entry's store
 * and secrets are not its to inherit.
 */
static void
test_takeover_refused(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) other = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *after = NULL;
	LatticeAccount *listed;
	GAsyncResult *result;
	static const gchar listed_yaml[] =
		"accounts:\n"
		"  - user_id: \"" TH_ALICE "\"\n    homeserver: \"https://elsewhere.example\"\n";

	fixture_init(&f, FALSE);
	path = accounts_file(f.manager);
	g_assert_cmpint(g_mkdir_with_parents(lattice_account_manager_get_data_dir(f.manager), 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, listed_yaml, -1, NULL));
	result = NULL;
	lattice_account_manager_load_async(f.manager, NULL, mock_store_result, &result);
	mock_await(&result);
	(void)lattice_account_manager_load_finish(f.manager, result, NULL);
	g_object_unref(result);
	listed = lattice_account_manager_lookup(f.manager, TH_ALICE);
	g_assert_nonnull(listed);
	g_assert_false(lattice_account_get_signed_in(listed));

	/* the mock homeserver answers "@alice:mock.test" too */
	other = lattice_account_manager_new_account(f.manager, th_url(f.th), NULL);
	result = NULL;
	lattice_account_login_password_async(other, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(other, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_assert_nonnull(strstr(error->message, "another homeserver"));
	g_clear_error(&error);
	g_object_unref(result);
	/* the session the server made for it is not left behind there */
	TH_WAIT_UNTIL(mock_homeserver_count(f.th->mock, "/_matrix/client/v3/logout") == 1);

	/* the listed entry is untouched: same homeserver, still signed out */
	g_assert_true(lattice_account_manager_lookup(f.manager, TH_ALICE) == listed);
	g_assert_cmpstr(lattice_account_get_homeserver(listed), ==, "https://elsewhere.example");
	g_assert_false(lattice_account_get_signed_in(listed));
	fixture_clear(&f);
}

/*
 * The same for data that is kept after a sign-out, when nothing is listed
 * any more: another server that names the user does not get it opened, and
 * the server it is from does.
 */
static void
test_kept_data_server(void)
{
	Fixture f = { 0 };
	ThServer *evil = th_server_new(FALSE);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) first = NULL;
	g_autoptr(LatticeAccount) other = NULL;
	g_autoptr(LatticeAccount) again = NULL;
	g_autoptr(GBytes) key = NULL;
	g_autoptr(GBytes) after = NULL;
	GAsyncResult *result = NULL;

	fixture_init(&f, FALSE);
	/* without a daemon: its answer would only add a round trip */
	first = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	lattice_account_login_password_async(first, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(first, result, &error));
	g_clear_object(&result);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	lattice_account_logout_async(first, FALSE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_logout_finish(first, result, &error));
	g_clear_object(&result);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(f.manager)), ==, 0);
	key = lookup_secret(f.manager, TH_ALICE, "lattice.store-key");
	g_assert_nonnull(key);

	other = lattice_account_manager_new_account(f.manager, th_url(evil), &error);
	lattice_account_login_password_async(other, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(other, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_assert_nonnull(strstr(error->message, "another homeserver"));
	g_clear_error(&error);
	g_clear_object(&result);
	TH_WAIT_UNTIL(mock_homeserver_count(evil->mock, "/_matrix/client/v3/logout") == 1);
	after = lookup_secret(f.manager, TH_ALICE, "lattice.store-key");
	g_assert_true(g_bytes_equal(key, after));

	again = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	lattice_account_login_password_async(again, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(again, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	fixture_clear(&f);
	th_server_free(evil);
}

/* The device id the last sign-in asked for, or NULL. */
static gchar *
login_device(
	ThServer *th
){
	const MockRequest *request = th_last_prefix(th, "POST", "/_matrix/client/v3/login");
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_nonnull(request);
	g_assert_true(json_parser_load_from_data(parser, request->body, -1, NULL));
	return g_strdup(json_object_get_string_member_with_default(json_node_get_object(json_parser_get_root(parser)),
	                                                           "device_id", NULL));
}

static LatticeAccount *
login_here(
	Fixture     *f,
	const gchar *user,
	const gchar *password
){
	g_autoptr(GError) error = NULL;
	LatticeAccount *account = lattice_account_manager_new_account(f->manager, th_url(f->th), &error);
	GAsyncResult *result = NULL;

	g_assert_no_error(error);
	lattice_account_login_password_async(account, user, password, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	/* signed out while it starts, matrix-glib warns about its keys */
	TH_WAIT_UNTIL(lattice_security_center_get_crypto_state(lattice_account_get_security(account)) ==
	              LATTICE_CRYPTO_STATE_READY);
	return account;
}

/* A session that expired (a soft logout) goes on with its device; another
 * user's sign-in and one after a sign-out get a new one. */
static void
test_soft_logout_device(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) first = NULL;
	g_autoptr(LatticeAccount) bob = NULL;
	g_autoptr(LatticeAccount) again = NULL;
	g_autoptr(LatticeAccount) later = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *of_bob = NULL;
	g_autofree gchar *same = NULL;
	g_autofree gchar *fresh = NULL;
	GAsyncResult *result = NULL;

	fixture_init(&f, FALSE);
	first = login_here(&f, "alice", "correct horse");
	none = login_device(f.th);
	g_assert_null(none);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));

	f.th->expired_token = g_strdup(TH_ALICE_TOKEN);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"s1\"}");
	TH_WAIT_UNTIL(lattice_account_get_sync_state(first) == LATTICE_SYNC_STATE_SIGNED_OUT);
	g_clear_pointer(&f.th->expired_token, g_free);

	bob = login_here(&f, "bob", "battery staple");
	of_bob = login_device(f.th);
	g_assert_null(of_bob);

	again = login_here(&f, "alice", "correct horse");
	same = login_device(f.th);
	g_assert_cmpstr(same, ==, "ALICEDEV");
	g_assert_true(lattice_account_manager_lookup(f.manager, TH_ALICE) == again);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(f.manager)), ==, 2);
	/* no device was signed out on the way */
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/_matrix/client/v3/logout"), ==, 0);

	lattice_account_logout_async(again, FALSE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_logout_finish(again, result, &error));
	g_clear_object(&result);
	later = login_here(&f, "alice", "correct horse");
	fresh = login_device(f.th);
	g_assert_null(fresh);
	fixture_clear(&f);
}

/* A damaged account list is reported and left alone. */
static void
test_damaged_list(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *after = NULL;
	GAsyncResult *result;
	static const gchar damaged[] = "accounts: [ {user_id: \"@x:y\", homeserver: ";
	static const gchar hostile[] =
		"accounts:\n"
		"  - user_id: \"not a user\"\n    homeserver: \"https://a.example\"\n"
		"  - user_id: \"@x:mock.test\"\n    homeserver: \"ftp://evil.example\"\n"
		"  - user_id: \"@y:mock.test\"\n";

	fixture_init(&f, FALSE);
	path = accounts_file(f.manager);
	g_assert_cmpint(g_mkdir_with_parents(lattice_account_manager_get_data_dir(f.manager), 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, damaged, -1, NULL));
	result = NULL;
	lattice_account_manager_load_async(f.manager, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_manager_load_finish(f.manager, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_object_unref(result);
	lattice_io_flush();
	g_assert_true(g_file_get_contents(path, &after, NULL, NULL));
	g_assert_cmpstr(after, ==, damaged);

	/* invalid entries are skipped, nothing is restored */
	g_assert_true(g_file_set_contents(path, hostile, -1, NULL));
	result = NULL;
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*skipping an invalid entry*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*skipping an invalid entry*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*skipping an invalid entry*");
	lattice_account_manager_load_async(f.manager, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(f.manager, result, &error));
	g_test_assert_expected_messages();
	g_object_unref(result);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(f.manager)), ==, 0);
	fixture_clear(&f);
}

/* A sign-in after a list that could not be read keeps that file aside: it
 * names accounts whose data is still here. */
static void
test_damaged_list_kept(void)
{
	static const gchar damaged[] = "accounts:\n  - user_id: \"@old:mock.test\"\n   homeserver: [\n";
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GDir) dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *kept = NULL;
	const gchar *name;
	GAsyncResult *result = NULL;
	guint n_kept = 0;

	fixture_init(&f, FALSE);
	path = accounts_file(f.manager);
	g_assert_cmpint(g_mkdir_with_parents(lattice_account_manager_get_data_dir(f.manager), 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, damaged, -1, NULL));
	lattice_account_manager_load_async(f.manager, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_manager_load_finish(f.manager, result, &error));
	g_clear_error(&error);
	g_clear_object(&result);

	account = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	lattice_account_login_password_async(account, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(account, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	/* another save: the good list is not put aside */
	g_assert_true(lattice_account_manager_save(f.manager, &error));
	lattice_io_flush();

	g_assert_true(g_file_get_contents(path, &list, NULL, NULL));
	g_assert_nonnull(strstr(list, TH_ALICE));
	dir = g_dir_open(lattice_account_manager_get_data_dir(f.manager), 0, NULL);
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *file = NULL;

		if (!g_str_has_prefix(name, LATTICE_ACCOUNTS_FILE ".damaged-"))
			continue;
		n_kept++;
		g_free(kept);
		file = g_build_filename(lattice_account_manager_get_data_dir(f.manager), name, NULL);
		g_assert_true(g_file_get_contents(file, &kept, NULL, NULL));
	}
	g_assert_cmpuint(n_kept, ==, 1);
	g_assert_cmpstr(kept, ==, damaged);
	fixture_clear(&f);
}

/* ── SSO through the loopback listener ───────────────────────────────── */

static void
test_sso(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(LatticeAccount) retry = NULL;
	g_autofree gchar *uri = NULL;
	g_autofree gchar *redirect = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *wrong = NULL;
	g_autofree gchar *forged = NULL;
	g_autofree gchar *no_token = NULL;
	g_autofree gchar *good = NULL;
	g_autoptr(GString) files = NULL;
	GAsyncResult *result;

	fixture_init(&f, FALSE);
	account = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	g_signal_connect(account, "open-uri", G_CALLBACK(on_open_uri), &uri);
	result = NULL;
	lattice_account_login_sso_async(account, NULL, NULL, mock_store_result, &result);
	TH_WAIT_UNTIL(uri != NULL);

	/* the homeserver's SSO page, coming back to our loopback listener */
	g_assert_true(g_str_has_prefix(uri, th_url(f.th)));
	g_assert_nonnull(strstr(uri, "/_matrix/client/v3/login/sso/redirect?redirectUrl="));
	g_assert_cmpstr(lattice_account_get_pending_uri(account), ==, uri);
	redirect = query_value(uri, "redirectUrl");
	{
		g_autofree gchar *decoded = g_uri_unescape_string(redirect, NULL);

		g_free(redirect);
		redirect = g_steal_pointer(&decoded);
	}
	g_assert_true(g_str_has_prefix(redirect, "http://127.0.0.1:"));
	state = query_value(redirect, "state");
	g_assert_cmpuint(strlen(state), ==, 32);

	/* forged redirects: wrong state, missing token, wrong method/path */
	wrong = g_strdup_printf("%.*sstate=%s&loginToken=%s", (int)(strstr(redirect, "state=") - redirect), redirect,
	                        "00000000000000000000000000000000", TH_SSO_TOKEN);
	g_assert_cmpuint(browser_get(wrong), ==, 400);
	no_token = g_strdup(redirect);
	g_assert_cmpuint(browser_get(no_token), ==, 400);
	{
		g_autofree gchar *base = g_strndup(redirect, strstr(redirect, "/sso/") - redirect);
		g_autofree gchar *elsewhere = g_strconcat(base, "/sso/guess?state=", state, "&loginToken=x", NULL);

		g_assert_cmpuint(browser_get(elsewhere), ==, 404);
	}
	g_assert_null(result);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/_matrix/client/v3/login"), ==, 0);

	/* the right state with a token the server rejects: the sign-in fails */
	forged = g_strdup_printf("%s&loginToken=forged-token", redirect);
	g_assert_cmpuint(browser_get(forged), ==, 200);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(account, result, &error));
	g_assert_error(error, MATRIX_SERVER_ERROR, MATRIX_SERVER_ERROR_FORBIDDEN);
	g_clear_error(&error);
	g_object_unref(result);
	g_assert_null(lattice_account_get_pending_uri(account));
	/* the listener is closed afterwards */
	g_assert_cmpuint(browser_get(forged), !=, 200);

	/* a fresh attempt with a good token signs in */
	retry = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	g_clear_pointer(&uri, g_free);
	g_signal_connect(retry, "open-uri", G_CALLBACK(on_open_uri), &uri);
	result = NULL;
	lattice_account_login_sso_async(retry, NULL, NULL, mock_store_result, &result);
	TH_WAIT_UNTIL(uri != NULL);
	g_free(redirect);
	redirect = query_value(uri, "redirectUrl");
	{
		g_autofree gchar *decoded = g_uri_unescape_string(redirect, NULL);

		g_free(redirect);
		redirect = g_steal_pointer(&decoded);
	}
	good = g_strdup_printf("%s&loginToken=%s", redirect, TH_SSO_TOKEN);
	g_assert_cmpuint(browser_get(good), ==, 200);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(retry, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	g_assert_cmpstr(lattice_account_get_user_id(retry), ==, TH_ALICE);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	files = all_written_files();
	g_assert_false(contains(files, TH_SSO_TOKEN));
	g_assert_false(contains(files, TH_ALICE_TOKEN));
	fixture_clear(&f);
}

/* An SSO sign-in can be cancelled while it waits for the browser. */
static void
test_sso_cancel(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autofree gchar *uri = NULL;
	GAsyncResult *result;

	fixture_init(&f, FALSE);
	account = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	g_signal_connect(account, "open-uri", G_CALLBACK(on_open_uri), &uri);
	result = NULL;
	lattice_account_login_sso_async(account, NULL, cancellable, mock_store_result, &result);
	TH_WAIT_UNTIL(uri != NULL);
	g_cancellable_cancel(cancellable);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(account, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_object_unref(result);
	fixture_clear(&f);
}

/* ── OIDC ────────────────────────────────────────────────────────────── */

static void
test_oidc(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GBytes) session = NULL;
	g_autoptr(GString) files = NULL;
	g_autofree gchar *uri = NULL;
	g_autofree gchar *redirect = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *scope = NULL;
	g_autofree gchar *wrong = NULL;
	g_autofree gchar *good = NULL;
	g_autofree gchar *method = NULL;
	GAsyncResult *result;

	fixture_init(&f, TRUE);
	account = lattice_account_manager_new_account(f.manager, th_url(f.th), &error);
	g_signal_connect(account, "open-uri", G_CALLBACK(on_open_uri), &uri);
	result = NULL;
	lattice_account_login_oidc_async(account, NULL, mock_store_result, &result);
	TH_WAIT_UNTIL(uri != NULL);

	/* the authorization request: PKCE S256 and a loopback redirect */
	g_assert_nonnull(strstr(uri, "/authorize?"));
	redirect = query_value(uri, "redirect_uri");
	{
		g_autofree gchar *decoded = g_uri_unescape_string(redirect, NULL);

		g_free(redirect);
		redirect = g_steal_pointer(&decoded);
	}
	g_assert_true(g_str_has_prefix(redirect, "http://127.0.0.1:"));
	g_assert_nonnull(strstr(redirect, "/oidc/"));
	state = query_value(uri, "state");
	method = query_value(uri, "code_challenge_method");
	g_assert_cmpstr(method, ==, "S256");
	scope = query_value(uri, "scope");
	{
		g_autofree gchar *decoded = g_uri_unescape_string(scope, NULL);
		const gchar *device;

		device = strstr(decoded, "urn:matrix:client:device:");
		g_assert_nonnull(device);
		f.th->oidc_device = g_strdup(device + strlen("urn:matrix:client:device:"));
	}
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/register"), ==, 1);

	/* a forged state is turned away and the sign-in keeps waiting */
	wrong = g_strdup_printf("%s?code=the-code&state=%s", redirect, "forgedforgedforgedforged");
	g_assert_cmpuint(browser_get(wrong), ==, 400);
	th_spin(50);
	g_assert_null(result);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/token"), ==, 0);

	good = g_strdup_printf("%s?code=the-code&state=%s", redirect, state);
	g_assert_cmpuint(browser_get(good), ==, 200);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	g_assert_cmpstr(lattice_account_get_user_id(account), ==, TH_ALICE);

	/* tokens only in the secret store */
	session = lookup_secret(f.manager, TH_ALICE, "session");
	g_assert_nonnull(memmem(g_bytes_get_data(session, NULL), g_bytes_get_size(session), "oidc_access_TOKEN",
	                        strlen("oidc_access_TOKEN")));
	TH_WAIT_UNTIL(th_sync_idle(f.th, "oidc_access_TOKEN"));
	files = all_written_files();
	g_assert_false(contains(files, "oidc_access_TOKEN"));
	g_assert_false(contains(files, "oidc_refresh_TOKEN"));

	/* the registration (issuer and client id only) is kept for next time */
	{
		g_autofree gchar *path = g_build_filename(f.dir, "oidc-clients.yaml", NULL);
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "lattice-client"));
		g_assert_nonnull(strstr(text, th_url(f.th)));
		g_assert_null(strstr(text, "TOKEN"));
	}

	/* the access token expires mid-sync (soft logout): the session is
	 * refreshed at the issuer's token endpoint, never /refresh, and the
	 * account is online again with the new token without anyone asking */
	f.th->expired_token = g_strdup("oidc_access_TOKEN");
	th_push_sync(f.th, "oidc_access_TOKEN", "{\"next_batch\":\"s1\"}");
	TH_WAIT_UNTIL(th_sync_idle(f.th, "oidc_access_TOKEN2"));
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);
	g_assert_true(lattice_account_get_signed_in(account));
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/_matrix/client/v3/refresh"), ==, 0);
	{
		g_autoptr(GBytes) refreshed = lookup_secret(f.manager, TH_ALICE, "session");

		g_assert_nonnull(memmem(g_bytes_get_data(refreshed, NULL), g_bytes_get_size(refreshed), "oidc_access_TOKEN2",
		                        strlen("oidc_access_TOKEN2")));
	}

	/* a fresh process signing in again reuses it: no second /register */
	{
		g_autoptr(LatticeAccountManager) again = lattice_account_manager_new(f.config);
		g_autoptr(LatticeAccount) second = NULL;
		g_autoptr(GCancellable) cancel = g_cancellable_new();
		g_autofree gchar *uri2 = NULL;

		lattice_account_manager_set_data_dir(again, f.dir);
		lattice_account_manager_use_memory_secrets(again);
		second = lattice_account_manager_new_account(again, th_url(f.th), &error);
		g_assert_no_error(error);
		g_signal_connect(second, "open-uri", G_CALLBACK(on_open_uri), &uri2);
		result = NULL;
		lattice_account_login_oidc_async(second, cancel, mock_store_result, &result);
		TH_WAIT_UNTIL(uri2 != NULL);
		g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/register"), ==, 1);
		{
			g_autofree gchar *client = query_value(uri2, "client_id");

			g_assert_cmpstr(client, ==, "lattice-client");
		}
		g_cancellable_cancel(cancel);
		mock_await(&result);
		g_assert_false(lattice_account_login_finish(second, result, NULL));
		g_object_unref(result);
	}
	fixture_clear(&f);
}

/* ── the directory and profile ───────────────────────────────────────── */

static void
test_directory_and_profile(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GListModel) rooms = NULL;
	g_autoptr(LatticePublicRoom) room = NULL;
	g_autofree gchar *next = NULL;
	g_autofree gchar *joined = NULL;
	GAsyncResult *result;

	fixture_init(&f, FALSE);
	account = th_login(f.th, f.manager, "alice", "correct horse", TH_ALICE_TOKEN);

	result = NULL;
	lattice_account_query_directory_async(account, NULL, "square", 10, NULL, NULL, mock_store_result, &result);
	mock_await(&result);
	rooms = lattice_account_query_directory_finish(account, result, &next, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	/* the malformed entry is dropped, untrusted fields cleaned */
	g_assert_cmpuint(g_list_model_get_n_items(rooms), ==, 1);
	room = g_list_model_get_item(rooms, 0);
	g_assert_cmpstr(lattice_public_room_get_room_id(room), ==, "!pub:mock.test");
	g_assert_cmpstr(lattice_public_room_get_name(room), ==, "Public Square");
	g_assert_cmpuint(lattice_public_room_get_member_count(room), ==, 42);
	g_assert_null(lattice_public_room_get_avatar_mxc(room));
	g_assert_true(lattice_public_room_get_world_readable(room));
	g_assert_cmpstr(next, ==, "p2");
	g_assert_nonnull(strstr(mock_homeserver_last(f.th->mock, "/_matrix/client/v3/publicRooms")->body, "square"));

	result = NULL;
	lattice_account_join_room_async(account, "#square:mock.test", NULL, mock_store_result, &result);
	mock_await(&result);
	joined = lattice_account_room_finish(account, result, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(joined, ==, "!joined:mock.test");
	g_object_unref(result);

	result = NULL;
	lattice_account_set_display_name_async(account, "Alice L.", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_profile_finish(account, result, &error));
	g_object_unref(result);
	{
		const MockRequest *put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/profile/");

		g_assert_true(put != NULL && strstr(put->body, "Alice L.") != NULL);
	}
	fixture_clear(&f);
}

/* ── the first sync's progress ───────────────────────────────────────── */

typedef struct
{
	LatticeApp *app;
	GPtrArray  *statuses;     /* every LatticeApp:sync-status, "-" for NULL */
	gboolean    online_while_loading;
	gboolean    fraction_out_of_range;
	gboolean    offline_seen;  /* the account said OFFLINE after signing in */
} ProgressWatch;

static void
on_account_sync_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	if (lattice_account_get_sync_state(LATTICE_ACCOUNT(object)) == LATTICE_SYNC_STATE_OFFLINE)
		((ProgressWatch *)user_data)->offline_seen = TRUE;
}

static void
on_active_account(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeAccount *account;

	(void)pspec;
	account = lattice_app_get_active_account(LATTICE_APP(object));
	if (account != NULL)
		g_signal_connect(account, "notify::sync-state", G_CALLBACK(on_account_sync_state), user_data);
}

static void
on_app_sync_status(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	ProgressWatch *w;
	LatticeAccount *account;
	const gchar *status;
	gdouble fraction;

	(void)object;
	(void)pspec;
	w = user_data;
	status = lattice_app_get_sync_status(w->app);
	g_ptr_array_add(w->statuses, g_strdup(status != NULL ? status : "-"));
	account = lattice_app_get_active_account(w->app);
	if (account != NULL && lattice_account_get_sync_loading(account) &&
	    lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE)
		w->online_while_loading = TRUE;
	fraction = lattice_app_get_sync_fraction(w->app);
	if (fraction != -1.0 && (fraction < 0.0 || fraction > 1.0))
		w->fraction_out_of_range = TRUE;
}

/* Whether @w recorded @status. */
static gboolean
watch_saw(
	ProgressWatch *w,
	const gchar   *status
){
	guint i;

	for (i = 0; i < w->statuses->len; i++)
	{
		if (g_strcmp0(g_ptr_array_index(w->statuses, i), status) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * /account/sync-progress: a first sync of 30 rooms is reported room by
 * room through LatticeAccount and mirrored by LatticeApp: "Waiting for the
 * server", then "Syncing k of 30 rooms" for every k, then nothing.  The
 * account says "syncing" (never "online") until the load is done.
 */
static void
test_sync_progress(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GString) body = NULL;
	ProgressWatch w = { 0 };
	LatticeAccountManager *manager;
	guint i;

	fixture_init(&f, FALSE);
	app = lattice_app_new(f.config);
	manager = lattice_app_get_accounts(app);
	lattice_account_manager_set_data_dir(manager, f.dir);
	lattice_account_manager_use_memory_secrets(manager);
	g_assert_null(lattice_app_get_sync_status(app));
	g_assert_cmpfloat(lattice_app_get_sync_fraction(app), ==, -1.0);

	/* the first /sync: 30 joined rooms */
	body = g_string_new("{\"next_batch\":\"s1\",\"rooms\":{\"join\":{");
	for (i = 0; i < 30; i++)
		g_string_append_printf(body,
			"%s\"!p%u:mock.test\":{\"state\":{\"events\":[{\"type\":\"m.room.name\",\"state_key\":\"\","
			"\"event_id\":\"$n%u\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":1,"
			"\"content\":{\"name\":\"Room %u\"}}]},\"timeline\":{\"events\":[{\"type\":\"m.room.message\","
			"\"event_id\":\"$m%u\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":2,"
			"\"content\":{\"msgtype\":\"m.text\",\"body\":\"hello %u\"}}]}}",
			i == 0 ? "" : ",", i, i, i, i, i);
	g_string_append(body, "}}}");
	th_push_sync(f.th, TH_ALICE_TOKEN, body->str);

	w.app = app;
	w.statuses = g_ptr_array_new_with_free_func(g_free);
	g_signal_connect(app, "notify::sync-status", G_CALLBACK(on_app_sync_status), &w);
	g_signal_connect(app, "notify::active-account", G_CALLBACK(on_active_account), &w);
	account = th_login(f.th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE);

	/* the library's lines, in order of a load */
	g_assert_true(watch_saw(&w, "Waiting for the server"));
	g_assert_true(watch_saw(&w, "Syncing 1 of 30 rooms"));
	g_assert_true(watch_saw(&w, "Syncing 15 of 30 rooms"));
	g_assert_true(watch_saw(&w, "Syncing 30 of 30 rooms"));
	g_assert_cmpstr(g_ptr_array_index(w.statuses, w.statuses->len - 1), ==, "-");
	g_assert_false(w.online_while_loading);
	g_assert_false(w.fraction_out_of_range);
	g_assert_false(w.offline_seen);   /* connecting, syncing, online: never a flicker of offline */

	/* done: the counts stay, the line and the bar go */
	g_assert_false(lattice_account_get_sync_loading(account));
	g_assert_cmpuint(lattice_account_get_sync_rooms_loaded(account), ==, 30);
	g_assert_cmpuint(lattice_account_get_sync_rooms_total(account), ==, 30);
	g_assert_cmpfloat(lattice_account_get_sync_fraction(account), ==, -1.0);
	g_assert_null(lattice_account_get_sync_status(account));
	g_assert_null(lattice_app_get_sync_status(app));
	g_assert_cmpfloat(lattice_app_get_sync_fraction(app), ==, -1.0);
	g_assert_cmpuint(lattice_room_list_model_get_n_rooms(lattice_account_get_rooms(account)), ==, 30);

	g_signal_handlers_disconnect_by_data(app, &w);
	g_signal_handlers_disconnect_by_data(account, &w);
	g_ptr_array_unref(w.statuses);
	lattice_account_manager_stop_all(manager);
	g_clear_object(&account);
	g_clear_object(&app);
	fixture_clear(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/account/probe", test_probe);
	g_test_add_func("/account/proxy-fail-closed", test_proxy_fail_closed);
	g_test_add_func("/account/password-login", test_password_login);
	g_test_add_func("/account/sync-progress", test_sync_progress);
	g_test_add_func("/account/late-request", test_late_request);
	g_test_add_func("/account/sync-stop-stays", test_sync_stop_stays);
	g_test_add_func("/account/back-reconnects", test_back_reconnects);
	g_test_add_func("/account/route-reconnects", test_route_reconnects);
	g_test_add_func("/account/catching-up", test_catching_up);
	g_test_add_func("/account/route-lookup", test_route_lookup);
	g_test_add_func("/account/wrong-password", test_wrong_password);
	g_test_add_func("/account/first-login-unlocks", test_first_login_unlocks);
	g_test_add_func("/account/restore", test_restore);
	g_test_add_func("/account/logout", test_logout);
	g_test_add_func("/account/logout-drafts", test_logout_drafts);
	g_test_add_func("/account/logout-drafts-open", test_logout_drafts_open);
	g_test_add_func("/account/multi-account", test_multi_account);
	g_test_add_func("/account/takeover-refused", test_takeover_refused);
	g_test_add_func("/account/kept-data-server", test_kept_data_server);
	g_test_add_func("/account/soft-logout-device", test_soft_logout_device);
	g_test_add_func("/account/damaged-list", test_damaged_list);
	g_test_add_func("/account/damaged-list-kept", test_damaged_list_kept);
	g_test_add_func("/account/sso", test_sso);
	g_test_add_func("/account/sso-cancel", test_sso_cancel);
	g_test_add_func("/account/oidc", test_oidc);
	g_test_add_func("/account/directory-and-profile", test_directory_and_profile);
	return g_test_run();
}
