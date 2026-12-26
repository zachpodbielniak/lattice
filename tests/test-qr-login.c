/* test-qr-login.c - sign in with QR (MSC4108) between two lattice accounts
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The multi-device mock of lattice-test-e2ee.h gains an MSC4388 rendezvous
 * server and a minimal OAuth 2.0 server with the RFC 8628 device
 * authorization grant (ported from matrix-glib's tests/test-qr-login.c).
 * Alice's signed-in LatticeAccount (cross-signing and key backup set up)
 * links a second lattice account through LatticeQrLogin, with either side
 * showing the code; consent goes through LatticeAccount::open-uri.  The
 * new account ends up signed in, cross-signed and with the backup key.
 * Negative cases: a wrong check code ends both sides, a code of the
 * wrong kind or garbage is refused before any request, linking without
 * the cross-signing keys is refused, and the rendered code and the demo
 * stand-in never carry anything but modules.
 */

#include "lattice-test-e2ee.h"

#include <string.h>

#define RV_PATH "/_matrix/client/unstable/io.element.msc4388/rendezvous"

/* ── a secret prompt that answers with a fixed password ──────────────── */

#define TEST_TYPE_PROMPT (test_prompt_get_type())
G_DECLARE_FINAL_TYPE(TestPrompt, test_prompt, TEST, PROMPT, GObject)

struct _TestPrompt
{
	GObject  parent_instance;
	gchar   *answer;
};

static void test_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestPrompt, test_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, test_prompt_iface_init))

static void
test_prompt_finalize(
	GObject *object
){
	g_free(TEST_PROMPT(object)->answer);
	G_OBJECT_CLASS(test_prompt_parent_class)->finalize(object);
}

static void
test_prompt_class_init(
	TestPromptClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = test_prompt_finalize;
}

static void
test_prompt_init(
	TestPrompt *self
){
}

static void
test_prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	TestPrompt *self = TEST_PROMPT(prompt);
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	if (self->answer != NULL)
		g_task_return_pointer(task, g_strdup(self->answer), g_free);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
	g_object_unref(task);
}

static gchar *
test_prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = test_prompt_ask_async;
	iface->ask_passphrase_finish = test_prompt_ask_finish;
}

/* ── the rendezvous (MSC4388) and the OAuth 2.0 device grant ─────────── */

typedef struct
{
	gchar      *data;
	guint       token;
	gint64      expires_us;
	GHashTable *txns;   /* txn -> token string */
} RvSession;

typedef struct
{
	E2Server   *server;
	GHashTable *sessions;      /* id -> RvSession* */
	guint       next;
	gint        consent;       /* 0 pending, 1 approved, -1 denied */
	gchar      *device_id;     /* from the device authorization scope */
	guint       consent_asks;
	guint       requests;      /* rendezvous and OAuth requests */
} QrMock;

static void
rv_session_free(
	gpointer data
){
	RvSession *rv;

	rv = data;
	g_free(rv->data);
	g_hash_table_unref(rv->txns);
	g_free(rv);
}

static RvSession *
rv_lookup(
	QrMock      *qr,
	const gchar *id
){
	RvSession *rv;

	rv = g_hash_table_lookup(qr->sessions, id);
	if (rv != NULL && g_get_monotonic_time() >= rv->expires_us)
	{
		g_hash_table_remove(qr->sessions, id);
		rv = NULL;
	}
	return rv;
}

static void
rv_reply(
	SoupServerMessage *msg,
	RvSession         *rv,
	gboolean           with_data,
	const gchar       *id
){
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *token = NULL;

	body = json_object_new();
	token = g_strdup_printf("%u", rv->token);
	if (id != NULL)
		json_object_set_string_member(body, "id", id);
	if (with_data)
		json_object_set_string_member(body, "data", rv->data);
	json_object_set_string_member(body, "sequence_token", token);
	json_object_set_int_member(body, "expires_in_ms", MAX((rv->expires_us - g_get_monotonic_time()) / 1000, 0));
	e2_reply(msg, 200, body);
}

static void
h_rv_create(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	QrMock *qr;
	RvSession *rv;
	g_autoptr(JsonObject) body = NULL;
	gchar *id;

	qr = user_data;
	qr->requests++;
	body = e2_parse(request->body);
	if (!json_object_has_member(body, "data"))
	{
		th_respond(msg, 400, "{\"errcode\":\"M_BAD_JSON\",\"error\":\"data\"}");
		return;
	}
	rv = g_new0(RvSession, 1);
	rv->data = g_strdup(json_object_get_string_member(body, "data"));
	rv->token = 1;
	rv->expires_us = g_get_monotonic_time() + 120 * G_USEC_PER_SEC;
	rv->txns = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	id = g_strdup_printf("rv-%u", ++qr->next);
	g_hash_table_insert(qr->sessions, id, rv);
	rv_reply(msg, rv, FALSE, id);
}

static void
h_rv_session(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	QrMock *qr;
	RvSession *rv;
	g_auto(GStrv) parts = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *current = NULL;
	const gchar *seen;

	qr = user_data;
	qr->requests++;
	parts = g_strsplit(request->path + strlen(RV_PATH "/"), "/", 2);
	rv = rv_lookup(qr, parts[0]);
	if (rv == NULL)
	{
		th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no session\"}");
		return;
	}
	if (strcmp(request->method, "GET") == 0)
	{
		rv_reply(msg, rv, TRUE, NULL);
		return;
	}
	if (strcmp(request->method, "DELETE") == 0)
	{
		g_hash_table_remove(qr->sessions, parts[0]);
		th_respond(msg, 200, "{}");
		return;
	}
	/* PUT /{id}/{txn}: compare-and-swap */
	g_assert_nonnull(parts[1]);
	seen = g_hash_table_lookup(rv->txns, parts[1]);
	if (seen != NULL)
	{
		g_autofree gchar *reply = g_strdup_printf("{\"sequence_token\":\"%s\"}", seen);

		th_respond(msg, 200, reply);
		return;
	}
	body = e2_parse(request->body);
	current = g_strdup_printf("%u", rv->token);
	if (g_strcmp0(json_object_get_string_member_with_default(body, "sequence_token", ""), current) != 0)
	{
		th_respond(msg, 409, "{\"errcode\":\"M_CONCURRENT_WRITE\",\"error\":\"token\"}");
		return;
	}
	g_free(rv->data);
	rv->data = g_strdup(json_object_get_string_member_with_default(body, "data", ""));
	rv->token++;
	g_free(current);
	current = g_strdup_printf("%u", rv->token);
	g_hash_table_insert(rv->txns, g_strdup(parts[1]), g_strdup(current));
	{
		g_autofree gchar *reply = g_strdup_printf("{\"sequence_token\":\"%s\"}", current);

		th_respond(msg, 200, reply);
	}
}

static void
h_auth_metadata(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	const gchar *base;
	g_autofree gchar *text = NULL;

	base = mock_homeserver_get_url(mock);
	text = g_strdup_printf("{\"issuer\":\"%s/\",\"authorization_endpoint\":\"%s/oauth/authorize\","
	                       "\"token_endpoint\":\"%s/oauth/token\",\"registration_endpoint\":\"%s/oauth/register\","
	                       "\"device_authorization_endpoint\":\"%s/oauth/device\","
	                       "\"response_types_supported\":[\"code\"],\"code_challenge_methods_supported\":[\"S256\"],"
	                       "\"grant_types_supported\":[\"authorization_code\",\"refresh_token\","
	                       "\"urn:ietf:params:oauth:grant-type:device_code\"]}",
	                       base, base, base, base, base);
	th_respond(msg, 200, text);
}

static void
h_device_authorization(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	QrMock *qr;
	g_autoptr(GHashTable) form = NULL;
	const gchar *scope;
	const gchar *found;
	const gchar *base;
	g_autofree gchar *text = NULL;

	qr = user_data;
	qr->requests++;
	form = soup_form_decode(request->body);
	scope = g_hash_table_lookup(form, "scope");
	found = scope != NULL ? strstr(scope, "urn:matrix:client:device:") : NULL;
	g_assert_nonnull(found);
	g_free(qr->device_id);
	qr->device_id = g_strdup(found + strlen("urn:matrix:client:device:"));
	base = mock_homeserver_get_url(mock);
	text = g_strdup_printf("{\"device_code\":\"dc-secret\",\"user_code\":\"WXYZ-1234\","
	                       "\"verification_uri\":\"%s/oauth/verify\","
	                       "\"verification_uri_complete\":\"%s/oauth/verify?code=WXYZ-1234\","
	                       "\"expires_in\":600,\"interval\":1}", base, base);
	th_respond(msg, 200, text);
}

static void
h_token(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	QrMock *qr;
	g_autoptr(GHashTable) form = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *text = NULL;

	qr = user_data;
	qr->requests++;
	form = soup_form_decode(request->body);
	g_assert_cmpstr(g_hash_table_lookup(form, "grant_type"), ==, "urn:ietf:params:oauth:grant-type:device_code");
	if (qr->consent == 0)
	{
		th_respond(msg, 400, "{\"error\":\"authorization_pending\"}");
		return;
	}
	if (qr->consent < 0)
	{
		th_respond(msg, 400, "{\"error\":\"access_denied\"}");
		return;
	}
	token = g_strdup_printf("syt_qr_%s_SECRETTOKEN", qr->device_id);
	g_hash_table_replace(qr->server->tokens, g_strdup(token), e2_pair(TH_ALICE, qr->device_id));
	text = g_strdup_printf("{\"access_token\":\"%s\",\"token_type\":\"Bearer\",\"expires_in\":3000}", token);
	th_respond(msg, 200, text);
}

static void
h_whoami(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	QrMock *qr;
	const gchar *pair;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *text = NULL;

	qr = user_data;
	pair = e2_caller(qr->server, request);
	if (pair == NULL)
	{
		th_respond(msg, 401, "{\"errcode\":\"M_UNKNOWN_TOKEN\",\"error\":\"no\"}");
		return;
	}
	parts = g_strsplit(pair, "|", 2);
	text = g_strdup_printf("{\"user_id\":\"%s\",\"device_id\":\"%s\"}", parts[0], parts[1]);
	th_respond(msg, 200, text);
}

/* GET /devices/{id}: a device exists once a token was issued for it. */
static void
h_device(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	QrMock *qr;
	g_autofree gchar *user = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *wanted = NULL;
	GHashTableIter iter;
	gpointer value;

	qr = user_data;
	user = e2_caller_user(qr->server, request);
	id = g_uri_unescape_string(request->path + strlen("/_matrix/client/v3/devices/"), NULL);
	wanted = e2_pair(user, id);
	g_hash_table_iter_init(&iter, qr->server->tokens);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		if (g_strcmp0(value, wanted) == 0)
		{
			g_autofree gchar *text = g_strdup_printf("{\"device_id\":\"%s\"}", id);

			th_respond(msg, 200, text);
			return;
		}
	}
	th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no device\"}");
}

static QrMock *
qr_mock_new(void)
{
	QrMock *qr;
	MockHomeserver *mock;

	qr = g_new0(QrMock, 1);
	qr->server = e2_server_new();
	qr->sessions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, rv_session_free);
	mock = qr->server->th->mock;
	mock_homeserver_add_handler(mock, "POST", RV_PATH, h_rv_create, qr);
	mock_homeserver_add_handler(mock, "GET", RV_PATH "/*", h_rv_session, qr);
	mock_homeserver_add_handler(mock, "PUT", RV_PATH "/*", h_rv_session, qr);
	mock_homeserver_add_handler(mock, "DELETE", RV_PATH "/*", h_rv_session, qr);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v1/auth_metadata", h_auth_metadata, qr);
	mock_homeserver_add_response(mock, "POST", "/oauth/register", 201, "{\"client_id\":\"qr-client\"}", NULL, NULL);
	mock_homeserver_add_handler(mock, "POST", "/oauth/device", h_device_authorization, qr);
	mock_homeserver_add_handler(mock, "POST", "/oauth/token", h_token, qr);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v3/account/whoami", h_whoami, qr);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v3/devices/*", h_device, qr);
	return qr;
}

static void
qr_mock_free(
	QrMock *qr
){
	e2_server_free(qr->server);
	g_hash_table_unref(qr->sessions);
	g_free(qr->device_id);
	g_free(qr);
}

/* ── the two parties ─────────────────────────────────────────────────── */

typedef struct
{
	QrMock                *qr;
	LatticeConfig         *config;
	LatticeAccountManager *alice_manager;
	LatticeAccountManager *new_manager;
	LatticeAccount        *alice;
	TestPrompt            *prompt;
	gchar                 *dirs[2];
	gchar                 *opened;
} Pair;

static void
await_result(
	GAsyncResult **slot
){
	gint64 deadline;

	deadline = g_get_monotonic_time() + 90 * G_USEC_PER_SEC;
	while (*slot == NULL)
	{
		g_main_context_iteration(NULL, TRUE);
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
	}
}

/* Alice's browser: "opens" the consent page = the user approves. */
static void
on_open_uri(
	LatticeAccount *account,
	const gchar    *uri,
	gpointer        user_data
){
	Pair *p;

	p = user_data;
	g_free(p->opened);
	p->opened = g_strdup(uri);
	p->qr->consent_asks++;
	if (p->qr->consent == 0)
		p->qr->consent = 1;
}

static LatticeAccountManager *
manager_new(
	Pair  *p,
	guint  index
){
	LatticeAccountManager *manager;

	manager = lattice_account_manager_new(p->config);
	p->dirs[index] = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, p->dirs[index]);
	lattice_account_manager_use_memory_secrets(manager);
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(p->prompt));
	th_use_daemon(p->qr->server->th, manager);
	return manager;
}

/* Alice signed in, with cross-signing, secret storage and key backup. */
static void
pair_setup(
	Pair     *p,
	gboolean  recovery
){
	g_autoptr(GError) error = NULL;
	LatticeSecurityCenter *security;
	GAsyncResult *result;
	gchar *key;

	memset(p, 0, sizeof(*p));
	p->qr = qr_mock_new();
	p->config = th_config_new();
	p->prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	p->prompt->answer = g_strdup("correct horse");
	p->alice_manager = manager_new(p, 0);
	p->new_manager = manager_new(p, 1);
	p->alice = lattice_account_manager_new_account(p->alice_manager, th_url(p->qr->server->th), &error);
	g_assert_no_error(error);
	result = NULL;
	lattice_account_login_password_async(p->alice, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(p->alice, result, &error));
	g_object_unref(result);
	g_signal_connect(p->alice, "open-uri", G_CALLBACK(on_open_uri), p);
	security = lattice_account_get_security(p->alice);
	TH_WAIT_UNTIL(lattice_security_center_get_crypto_state(security) == LATTICE_CRYPTO_STATE_READY);
	if (!recovery)
		return;
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	result = NULL;
	lattice_security_center_setup_recovery_async(security, NULL, FALSE, NULL, mock_store_result, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(security, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	lattice_secret_free(key);
	TH_WAIT_UNTIL(lattice_security_center_get_key_backup(security) == LATTICE_KEY_BACKUP_ENABLED);
}

static void
pair_teardown(
	Pair *p
){
	lattice_account_manager_stop_all(p->alice_manager);
	lattice_account_manager_stop_all(p->new_manager);
	g_clear_object(&p->alice);
	g_clear_object(&p->alice_manager);
	g_clear_object(&p->new_manager);
	g_clear_object(&p->prompt);
	g_clear_object(&p->config);
	g_free(p->dirs[0]);
	g_free(p->dirs[1]);
	g_free(p->opened);
	th_spin(50);
	qr_mock_free(p->qr);
}

/* Spins until @login reaches @state (or fails the test on FAILED). */
static void
wait_state(
	LatticeQrLogin      *login,
	LatticeQrLoginState  state
){
	gint64 deadline;

	deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;
	while (lattice_qr_login_get_state(login) != state)
	{
		g_assert_cmpint(lattice_qr_login_get_state(login), !=, LATTICE_QR_LOGIN_STATE_FAILED);
		g_main_context_iteration(NULL, TRUE);
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
	}
}

/* The payload a scanner would read off @login's code: the test cannot
 * decode its own modules, so it asks the matrix-glib object via the
 * library's public path: lattice_qr_decode_gray() on a rendered image. */
static GBytes *
scan(
	LatticeQrLogin *login
){
	g_autoptr(GBytes) modules = NULL;
	g_autofree guint8 *pixels = NULL;
	g_autoptr(GError) error = NULL;
	const guint8 *m;
	guint width;
	guint side;
	guint scale;
	guint x;
	guint y;
	GBytes *payload;

	modules = lattice_qr_login_get_qr_modules(login, &width);
	g_assert_nonnull(modules);
	g_assert_cmpuint(width, >, 20);
	if (!lattice_qr_can_decode())
		return NULL;
	m = g_bytes_get_data(modules, NULL);
	scale = 4;
	side = (width + 8) * scale;
	pixels = g_malloc(side * side);
	memset(pixels, 255, side * side);
	for (y = 0; y < width; y++)
		for (x = 0; x < width; x++)
			if (m[y * width + x] & 1)
			{
				guint dy;

				for (dy = 0; dy < scale; dy++)
					memset(pixels + ((y + 4) * scale + dy) * side + (x + 4) * scale, 0, scale);
			}
	payload = lattice_qr_decode_gray(pixels, side * side, side, side, side, &error);
	g_assert_no_error(error);
	return payload;
}

/* ── tests ───────────────────────────────────────────────────────────── */

static void
happy_path(
	gboolean existing_shows
){
	Pair p;
	g_autoptr(LatticeQrLogin) link = NULL;
	g_autoptr(LatticeQrLogin) sign_in = NULL;
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *link_result = NULL;
	GAsyncResult *new_result = NULL;
	LatticeQrLogin *generator;
	LatticeQrLogin *scanner;
	LatticeAccount *fresh;
	LatticeSecurityCenter *security;

	if (!lattice_qr_is_supported() || !lattice_qr_can_decode())
	{
		g_test_skip("built without libqrencode or zbar");
		return;
	}
	pair_setup(&p, TRUE);
	link = lattice_qr_login_new_link(p.alice, &error);
	g_assert_no_error(error);
	g_assert_false(lattice_qr_login_get_is_new_device(link));
	sign_in = lattice_qr_login_new_sign_in(p.new_manager, existing_shows ? NULL : th_url(p.qr->server->th), &error);
	g_assert_no_error(error);
	g_assert_true(lattice_qr_login_get_is_new_device(sign_in));
	generator = existing_shows ? link : sign_in;
	scanner = existing_shows ? sign_in : link;

	/* the generator shows a code */
	lattice_qr_login_start_async(generator, NULL, NULL, mock_store_result,
	                             existing_shows ? &link_result : &new_result);
	wait_state(generator, LATTICE_QR_LOGIN_STATE_SHOWING);
	payload = scan(generator);
	g_assert_nonnull(payload);

	/* the other device scans; both derive the same two digits */
	lattice_qr_login_start_async(scanner, payload, NULL, mock_store_result,
	                             existing_shows ? &new_result : &link_result);
	wait_state(generator, LATTICE_QR_LOGIN_STATE_CONFIRM_CODE);
	TH_WAIT_UNTIL(lattice_qr_login_get_check_code(scanner) != 0);
	g_assert_cmpuint(lattice_qr_login_get_check_code(scanner), >=, 10);
	g_assert_cmpuint(lattice_qr_login_get_check_code(scanner), <=, 99);
	g_assert_cmpuint(lattice_qr_login_get_check_code(scanner), ==, lattice_qr_login_get_check_code(generator));
	/* the code is spent once connected */
	{
		guint width;
		g_autoptr(GBytes) gone = lattice_qr_login_get_qr_modules(generator, &width);

		g_assert_null(gone);
		g_assert_cmpuint(width, ==, 0);
	}
	g_assert_true(lattice_qr_login_confirm_check_code(generator, lattice_qr_login_get_check_code(scanner), &error));
	g_assert_no_error(error);

	/* consent through open-uri; the new account signs in and imports the secrets */
	await_result(&link_result);
	await_result(&new_result);
	g_assert_true(lattice_qr_login_finish(link, link_result, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_qr_login_finish(sign_in, new_result, &error));
	g_assert_no_error(error);
	g_object_unref(link_result);
	g_object_unref(new_result);
	g_assert_cmpuint(p.qr->consent_asks, ==, 1);
	g_assert_true(g_str_has_suffix(p.opened, "/oauth/verify?code=WXYZ-1234"));
	g_assert_cmpstr(lattice_qr_login_get_verification_uri(link), ==, p.opened);
	g_assert_cmpstr(lattice_qr_login_get_user_code(sign_in), ==, "WXYZ-1234");
	g_assert_cmpint(lattice_qr_login_get_state(link), ==, LATTICE_QR_LOGIN_STATE_DONE);
	g_assert_cmpint(lattice_qr_login_get_state(sign_in), ==, LATTICE_QR_LOGIN_STATE_DONE);

	fresh = lattice_qr_login_get_account(sign_in);
	g_assert_nonnull(fresh);
	g_assert_true(lattice_account_get_signed_in(fresh));
	g_assert_cmpstr(lattice_account_get_user_id(fresh), ==, TH_ALICE);
	g_assert_true(lattice_account_manager_lookup(p.new_manager, TH_ALICE) == fresh);
	security = lattice_account_get_security(fresh);
	g_assert_cmpstr(lattice_security_center_get_device_id(security), ==, p.qr->device_id);
	TH_WAIT_UNTIL(lattice_security_center_get_has_cross_signing_keys(security));
	TH_WAIT_UNTIL(lattice_security_center_get_key_backup(security) == LATTICE_KEY_BACKUP_ENABLED);

	/* nothing of it in a file: the rendezvous id, the token */
	{
		g_autoptr(GString) files = g_string_new(NULL);

		th_collect_files(p.dirs[1], files);
		th_collect_files(g_get_user_config_dir(), files);
		g_assert_null(strstr(files->str, "rv-1"));
		g_assert_null(strstr(files->str, "SECRETTOKEN"));
		g_assert_null(strstr(files->str, "dc-secret"));
	}
	pair_teardown(&p);
}

static void
test_existing_shows(void)
{
	happy_path(TRUE);
}

static void
test_new_device_shows(void)
{
	happy_path(FALSE);
}

static void
cancel_when_encrypted(
	GObject    *security,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	if (lattice_security_center_get_crypto_state(LATTICE_SECURITY_CENTER(security)) == LATTICE_CRYPTO_STATE_READY)
		lattice_qr_login_cancel(LATTICE_QR_LOGIN(user_data));
}

static void
cancel_when_signing_in(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeQrLogin *login = LATTICE_QR_LOGIN(object);
	const gchar *when = user_data;

	(void)pspec;
	if (lattice_qr_login_get_state(login) == LATTICE_QR_LOGIN_STATE_SIGNING_IN &&
	    g_strcmp0(lattice_qr_login_get_status_text(login), when) == 0)
	{
		/* the account is in: once its encryption runs, just before the
		 * keys are imported (sooner, matrix-glib warns that its start was
		 * cancelled) */
		if (g_str_has_prefix(when, "Importing"))
			g_signal_connect_object(lattice_account_get_security(lattice_qr_login_get_account(login)),
			                        "notify::crypto-state", G_CALLBACK(cancel_when_encrypted), login, 0);
		else
			lattice_qr_login_cancel(login);
	}
}

/* The user cancels while the new device says @when: it is signed out again,
 * and nothing is listed. */
static void
cancel_signing_in(
	const gchar *when
){
	Pair p;
	g_autoptr(LatticeQrLogin) link = NULL;
	g_autoptr(LatticeQrLogin) sign_in = NULL;
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *link_result = NULL;
	GAsyncResult *new_result = NULL;

	if (!lattice_qr_is_supported() || !lattice_qr_can_decode())
	{
		g_test_skip("built without libqrencode or zbar");
		return;
	}
	pair_setup(&p, TRUE);
	link = lattice_qr_login_new_link(p.alice, &error);
	sign_in = lattice_qr_login_new_sign_in(p.new_manager, NULL, &error);
	g_assert_no_error(error);
	g_signal_connect(sign_in, "notify::status-text", G_CALLBACK(cancel_when_signing_in), (gpointer)when);
	g_signal_connect(sign_in, "notify::state", G_CALLBACK(cancel_when_signing_in), (gpointer)when);
	lattice_qr_login_start_async(link, NULL, NULL, mock_store_result, &link_result);
	wait_state(link, LATTICE_QR_LOGIN_STATE_SHOWING);
	payload = scan(link);
	lattice_qr_login_start_async(sign_in, payload, NULL, mock_store_result, &new_result);
	wait_state(link, LATTICE_QR_LOGIN_STATE_CONFIRM_CODE);
	TH_WAIT_UNTIL(lattice_qr_login_get_check_code(sign_in) != 0);
	g_assert_true(lattice_qr_login_confirm_check_code(link, lattice_qr_login_get_check_code(sign_in), &error));

	await_result(&new_result);
	g_assert_false(lattice_qr_login_finish(sign_in, new_result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_object_unref(new_result);
	/* the device the server made is signed out there */
	TH_WAIT_UNTIL(mock_homeserver_count(p.qr->server->th->mock, "/_matrix/client/v3/logout") == 1);
	TH_WAIT_UNTIL(lattice_account_manager_lookup(p.new_manager, TH_ALICE) == NULL);
	th_spin(50);
	g_assert_null(lattice_account_manager_lookup(p.new_manager, TH_ALICE));
	g_assert_cmpint(lattice_qr_login_get_state(sign_in), ==, LATTICE_QR_LOGIN_STATE_FAILED);
	g_assert_cmpstr(lattice_qr_login_get_status_text(sign_in), ==, "Cancelled");
	/* the other side ends in its own way */
	await_result(&link_result);
	g_object_unref(link_result);
	pair_teardown(&p);
}

static void
test_cancel_signing_in(void)
{
	cancel_signing_in("Signing in");
}

static void
test_cancel_importing(void)
{
	cancel_signing_in("Importing your encryption keys");
}

/* A wrong code ends the attempt on both sides; nothing is shared. */
static void
test_wrong_check_code(void)
{
	Pair p;
	g_autoptr(LatticeQrLogin) link = NULL;
	g_autoptr(LatticeQrLogin) sign_in = NULL;
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *link_result = NULL;
	GAsyncResult *new_result = NULL;
	guint code;

	if (!lattice_qr_is_supported() || !lattice_qr_can_decode())
	{
		g_test_skip("built without libqrencode or zbar");
		return;
	}
	pair_setup(&p, TRUE);
	link = lattice_qr_login_new_link(p.alice, &error);
	sign_in = lattice_qr_login_new_sign_in(p.new_manager, NULL, &error);
	g_assert_no_error(error);
	lattice_qr_login_start_async(link, NULL, NULL, mock_store_result, &link_result);
	wait_state(link, LATTICE_QR_LOGIN_STATE_SHOWING);
	payload = scan(link);
	lattice_qr_login_start_async(sign_in, payload, NULL, mock_store_result, &new_result);
	wait_state(link, LATTICE_QR_LOGIN_STATE_CONFIRM_CODE);
	code = lattice_qr_login_get_check_code(link);
	g_assert_false(lattice_qr_login_confirm_check_code(link, code == 99 ? 98 : code + 1, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_cmpint(lattice_qr_login_get_state(link), ==, LATTICE_QR_LOGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_qr_login_get_status_text(link), "match"));
	/* it cannot be retried */
	g_assert_false(lattice_qr_login_confirm_check_code(link, code, &error));
	g_clear_error(&error);
	await_result(&link_result);
	g_assert_false(lattice_qr_login_finish(link, link_result, NULL));
	g_object_unref(link_result);
	await_result(&new_result);
	g_assert_false(lattice_qr_login_finish(sign_in, new_result, &error));
	g_assert_nonnull(error);
	g_object_unref(new_result);
	g_assert_null(lattice_account_manager_lookup(p.new_manager, TH_ALICE));
	g_assert_cmpuint(p.qr->consent_asks, ==, 0);
	pair_teardown(&p);
}

/* Bad codes are refused before any request; no cross-signing, no link. */
static void
test_refusals(void)
{
	Pair p;
	g_autoptr(LatticeQrLogin) link = NULL;
	g_autoptr(LatticeQrLogin) sign_in = NULL;
	g_autoptr(GBytes) garbage = g_bytes_new_static("not a code at all", 17);
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	guint before;

	pair_setup(&p, FALSE);
	/* no cross-signing keys yet: linking is refused */
	link = lattice_qr_login_new_link(p.alice, &error);
	g_assert_null(link);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	before = p.qr->requests;
	sign_in = lattice_qr_login_new_sign_in(p.new_manager, NULL, &error);
	g_assert_no_error(error);
	lattice_qr_login_start_async(sign_in, garbage, NULL, mock_store_result, &result);
	await_result(&result);
	g_assert_false(lattice_qr_login_finish(sign_in, result, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_object_unref(result);
	g_assert_cmpint(lattice_qr_login_get_state(sign_in), ==, LATTICE_QR_LOGIN_STATE_FAILED);
	g_assert_cmpuint(p.qr->requests, ==, before);

	/* an attempt runs once */
	result = NULL;
	lattice_qr_login_start_async(sign_in, NULL, NULL, mock_store_result, &result);
	await_result(&result);
	g_assert_false(lattice_qr_login_finish(sign_in, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	g_object_unref(result);
	pair_teardown(&p);
}

/* The probe offers QR sign-in only with a device authorization endpoint. */
static void
test_probe(void)
{
	QrMock *qr;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeAccountManager) manager = NULL;
	g_autoptr(LatticeHomeserver) homeserver = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	qr = qr_mock_new();
	config = th_config_new();
	manager = lattice_account_manager_new(config);
	lattice_account_manager_probe_async(manager, th_url(qr->server->th), NULL, mock_store_result, &result);
	mock_await(&result);
	homeserver = lattice_account_manager_probe_finish(manager, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	g_assert_true(lattice_homeserver_supports_oidc(homeserver));
	g_assert_true(lattice_homeserver_supports_qr_login(homeserver));
	qr_mock_free(qr);
}

/* Half blocks with a quiet zone; the demo shows a stand-in, check code 42. */
static void
test_render_and_demo(void)
{
	g_autoptr(LatticeQrLogin) demo = NULL;
	g_autoptr(GBytes) modules = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	gchar **lines;
	guint width;
	guint8 tiny[4] = { 1, 0, 0, 1 };
	g_autoptr(GBytes) two = g_bytes_new(tiny, sizeof tiny);

	lines = lattice_qr_login_render_text(two, 2);
	g_assert_nonnull(lines);
	/* 2 modules + 2 * 2 quiet: 6 columns, 3 lines */
	g_assert_cmpuint(g_strv_length(lines), ==, 3);
	g_assert_cmpuint(g_utf8_strlen(lines[0], -1), ==, 6);
	/* rows 2-3: quiet, quiet, dark over light, light over dark, quiet, quiet */
	g_assert_cmpstr(lines[1], ==, "\xe2\x96\x88\xe2\x96\x88\xe2\x96\x84\xe2\x96\x80\xe2\x96\x88\xe2\x96\x88");
	lattice_qr_login_free_text(lines);
	g_assert_null(lattice_qr_login_render_text(two, 3));
	g_assert_null(lattice_qr_login_render_text(NULL, 2));

	/* SVG: a 4-module quiet zone, one square per dark module, no style */
	{
		gchar *svg = lattice_qr_login_render_svg(two, 2);

		g_assert_nonnull(svg);
		g_assert_nonnull(strstr(svg, "viewBox=\"0 0 10 10\""));
		g_assert_nonnull(strstr(svg, "d=\"M4 4h1v1h-1zM5 5h1v1h-1z\""));
		g_assert_null(strstr(svg, "style"));
		g_assert_null(strstr(svg, "<script"));
		lattice_secret_free(svg);
		g_assert_null(lattice_qr_login_render_svg(two, 3));
		g_assert_null(lattice_qr_login_render_svg(NULL, 2));
		g_assert_null(lattice_qr_login_render_svg(two, 0));
	}

	demo = lattice_qr_login_new_demo(TRUE);
	g_assert_cmpint(lattice_qr_login_get_state(demo), ==, LATTICE_QR_LOGIN_STATE_SHOWING);
	g_assert_cmpuint(lattice_qr_login_get_check_code(demo), ==, 42);
	modules = lattice_qr_login_get_qr_modules(demo, &width);
	if (lattice_qr_is_supported())
		g_assert_nonnull(modules);
	lattice_qr_login_start_async(demo, NULL, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_qr_login_finish(demo, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_object_unref(result);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/qr-login/existing-device-shows", test_existing_shows);
	g_test_add_func("/qr-login/new-device-shows", test_new_device_shows);
	g_test_add_func("/qr-login/cancel-signing-in", test_cancel_signing_in);
	g_test_add_func("/qr-login/cancel-importing", test_cancel_importing);
	g_test_add_func("/qr-login/wrong-check-code", test_wrong_check_code);
	g_test_add_func("/qr-login/refusals", test_refusals);
	g_test_add_func("/qr-login/probe", test_probe);
	g_test_add_func("/qr-login/render-and-demo", test_render_and_demo);
	return g_test_run();
}
