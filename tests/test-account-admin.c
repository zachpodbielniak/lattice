/* test-account-admin.c - account administration through matrix-glib's account API
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Alice signs in to the scripted mock homeserver (lattice-test-homeserver.h)
 * and the tests check the request each administration call makes (method,
 * path, body), that user-interactive auth asks the account's secret
 * prompt once and resends with m.login.password, that a cancelled prompt
 * cancels, that deactivation sends nothing without the typed user id and
 * signs the account out afterwards, that invalid input is refused before
 * any request, and that no password ever lands in a file lattice wrote.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#define NEW_PASSWORD "a brand new passphrase 42"

/* ── a secret prompt that answers with a fixed password ──────────────── */

#define TEST_TYPE_PROMPT (test_prompt_get_type())
G_DECLARE_FINAL_TYPE(TestPrompt, test_prompt, TEST, PROMPT, GObject)

struct _TestPrompt
{
	GObject  parent_instance;
	gchar   *answer;   /* NULL: the user cancels */
	guint    asked;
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

	self->asked++;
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

/* ── the account routes ──────────────────────────────────────────────── */

/*
 * uia_ok:
 *
 * The UIA rule of these routes: without auth (or with a wrong password)
 * answer 401 with a password flow; with alice's password let it through.
 */
static gboolean
uia_ok(
	SoupServerMessage *msg,
	const MockRequest *request
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *body;
	JsonObject *auth;

	if (request->body != NULL && *request->body != '\0' &&
	    json_parser_load_from_data(parser, request->body, -1, NULL) &&
	    JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
	{
		body = json_node_get_object(json_parser_get_root(parser));
		auth = json_object_has_member(body, "auth") ? json_object_get_object_member(body, "auth") : NULL;
		if (auth != NULL && g_strcmp0(json_object_get_string_member_with_default(auth, "type", ""),
		                              "m.login.password") == 0 &&
		    g_strcmp0(json_object_get_string_member_with_default(auth, "password", ""), "correct horse") == 0 &&
		    g_strcmp0(json_object_get_string_member_with_default(auth, "session", ""), "uia-1") == 0)
			return TRUE;
	}
	th_respond(msg, 401, "{\"session\":\"uia-1\",\"flows\":[{\"stages\":[\"m.login.password\"]}],\"params\":{}}");
	return FALSE;
}

static void
h_password(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	if (uia_ok(msg, request))
		th_respond(msg, 200, "{}");
}

static void
h_3pid_add(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	if (uia_ok(msg, request))
		th_respond(msg, 200, "{}");
}

static void
h_deactivate(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	if (uia_ok(msg, request))
		th_respond(msg, 200, "{\"id_server_unbind_result\":\"success\"}");
}

typedef struct
{
	ThServer              *th;
	LatticeConfig         *config;
	LatticeAccountManager *manager;
	LatticeAccount        *account;
	TestPrompt            *prompt;
	gchar                 *dir;
} Fixture;

static void
fixture_init(
	Fixture *f
){
	f->th = th_server_new(FALSE);
	mock_homeserver_add_response(f->th->mock, "GET", "/_matrix/client/v3/account/3pid", 200,
	                             "{\"threepids\":[{\"medium\":\"email\",\"address\":\"alice@mock.test\","
	                             "\"added_at\":1700000000000,\"validated_at\":1700000001000},"
	                             "{\"medium\":\"email\",\"address\":\"ev\\u0007il@mock.test\",\"added_at\":1,"
	                             "\"validated_at\":2},{\"medium\":42}]}", NULL, NULL);
	mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/client/v3/account/3pid/email/requestToken", 200,
	                             "{\"sid\":\"session-abc\"}", NULL, NULL);
	mock_homeserver_add_handler(f->th->mock, "POST", "/_matrix/client/v3/account/3pid/add", h_3pid_add, NULL);
	mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/client/v3/account/3pid/delete", 200,
	                             "{\"id_server_unbind_result\":\"no-support\"}", NULL, NULL);
	mock_homeserver_add_handler(f->th->mock, "POST", "/_matrix/client/v3/account/password", h_password, NULL);
	mock_homeserver_add_handler(f->th->mock, "POST", "/_matrix/client/v3/account/deactivate", h_deactivate, NULL);
	f->config = th_config_new();
	f->manager = lattice_account_manager_new(f->config);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(f->manager, f->dir);
	lattice_account_manager_use_memory_secrets(f->manager);
	f->prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	f->prompt->answer = g_strdup("correct horse");
	lattice_account_manager_set_secret_prompt(f->manager, LATTICE_SECRET_PROMPT(f->prompt));
	f->account = th_login(f->th, f->manager, "alice", "correct horse", TH_ALICE_TOKEN);
}

static void
fixture_clear(
	Fixture *f
){
	lattice_account_manager_stop_all(f->manager);
	g_clear_object(&f->account);
	g_clear_object(&f->manager);
	g_clear_object(&f->prompt);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

/* Parses the body of @request. */
static JsonObject *
body_of(
	const MockRequest *request
){
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_nonnull(request);
	g_assert_true(json_parser_load_from_data(parser, request->body, -1, NULL));
	g_assert_true(JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)));
	return json_object_ref(json_node_get_object(json_parser_get_root(parser)));
}

static gboolean
admin_await(
	Fixture       *f,
	GAsyncResult **result,
	GError       **error
){
	gboolean ok;

	mock_await(result);
	ok = lattice_account_admin_finish(f->account, *result, error);
	g_clear_object(result);
	return ok;
}

/* ── tests ───────────────────────────────────────────────────────────── */

/* GET /account/3pid: entries cleaned, malformed ones skipped. */
static void
test_list_3pids(void)
{
	Fixture f;
	GAsyncResult *result = NULL;
	g_autoptr(GListModel) list = NULL;
	g_autoptr(LatticeThirdPartyId) first = NULL;
	g_autoptr(LatticeThirdPartyId) second = NULL;
	g_autoptr(GError) error = NULL;

	fixture_init(&f);
	lattice_account_list_3pids_async(f.account, NULL, mock_store_result, &result);
	mock_await(&result);
	list = lattice_account_list_3pids_finish(f.account, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, 2);
	first = g_list_model_get_item(list, 0);
	g_assert_cmpstr(lattice_third_party_id_get_medium(first), ==, "email");
	g_assert_cmpstr(lattice_third_party_id_get_address(first), ==, "alice@mock.test");
	g_assert_cmpint(lattice_third_party_id_get_added_at(first), ==, 1700000000000);
	g_assert_cmpint(lattice_third_party_id_get_validated_at(first), ==, 1700000001000);
	second = g_list_model_get_item(list, 1);
	g_assert_null(strchr(lattice_third_party_id_get_address(second), '\a'));
	fixture_clear(&f);
}

/* requestToken (client secret, attempt), then add with UIA, then delete. */
static void
test_email_flow(void)
{
	Fixture f;
	GAsyncResult *result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) req1 = NULL;
	g_autoptr(JsonObject) req2 = NULL;
	g_autoptr(JsonObject) add = NULL;
	g_autoptr(JsonObject) del = NULL;
	g_autofree gchar *secret = NULL;

	fixture_init(&f);
	g_assert_false(lattice_account_get_email_pending(f.account));

	/* invalid addresses never reach the server */
	lattice_account_request_email_async(f.account, "not an address", NULL, mock_store_result, &result);
	g_assert_false(admin_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/account/3pid/email"), ==, 0);

	lattice_account_request_email_async(f.account, "new@mock.test", NULL, mock_store_result, &result);
	g_assert_true(admin_await(&f, &result, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_account_get_email_pending(f.account));
	req1 = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/account/3pid/email/requestToken"));
	g_assert_cmpstr(json_object_get_string_member(req1, "email"), ==, "new@mock.test");
	g_assert_cmpint(json_object_get_int_member(req1, "send_attempt"), ==, 1);
	secret = g_strdup(json_object_get_string_member(req1, "client_secret"));
	g_assert_cmpuint(strlen(secret), >=, 32);

	/* asking again resends: same secret, next attempt */
	lattice_account_request_email_async(f.account, "new@mock.test", NULL, mock_store_result, &result);
	g_assert_true(admin_await(&f, &result, &error));
	req2 = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/account/3pid/email/requestToken"));
	g_assert_cmpstr(json_object_get_string_member(req2, "client_secret"), ==, secret);
	g_assert_cmpint(json_object_get_int_member(req2, "send_attempt"), ==, 2);

	/* a resend the server refuses: the first mail's link still counts */
	mock_homeserver_add_response(f.th->mock, "POST", "/_matrix/client/v3/account/3pid/email/requestToken", 400,
	                             "{\"errcode\":\"M_UNKNOWN\",\"error\":\"no\"}", NULL, NULL);
	lattice_account_request_email_async(f.account, "new@mock.test", NULL, mock_store_result, &result);
	g_assert_false(admin_await(&f, &result, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_true(lattice_account_get_email_pending(f.account));

	/* confirming: 401, the prompt once, then again (401, then the auth) */
	lattice_account_confirm_email_async(f.account, NULL, mock_store_result, &result);
	g_assert_true(admin_await(&f, &result, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(f.prompt->asked, ==, 1);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/account/3pid/add"), ==, 3);
	add = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/account/3pid/add"));
	g_assert_cmpstr(json_object_get_string_member(add, "client_secret"), ==, secret);
	g_assert_cmpstr(json_object_get_string_member(add, "sid"), ==, "session-abc");
	g_assert_false(lattice_account_get_email_pending(f.account));

	/* nothing pending: confirming fails without a request */
	lattice_account_confirm_email_async(f.account, NULL, mock_store_result, &result);
	g_assert_false(admin_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	lattice_account_remove_3pid_async(f.account, "email", "new@mock.test", NULL, mock_store_result, &result);
	g_assert_true(admin_await(&f, &result, &error));
	del = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/account/3pid/delete"));
	g_assert_cmpstr(json_object_get_string_member(del, "medium"), ==, "email");
	g_assert_cmpstr(json_object_get_string_member(del, "address"), ==, "new@mock.test");

	lattice_account_remove_3pid_async(f.account, "carrier-pigeon", "x", NULL, mock_store_result, &result);
	g_assert_false(admin_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	fixture_clear(&f);
}

/* POST /account/password with UIA; the passwords never reach a file. */
static void
test_change_password(void)
{
	Fixture f;
	GAsyncResult *result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(GString) files = g_string_new(NULL);

	fixture_init(&f);
	lattice_account_change_password_async(f.account, "", TRUE, NULL, mock_store_result, &result);
	g_assert_false(admin_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/account/password"), ==, 0);

	lattice_account_change_password_async(f.account, NEW_PASSWORD, TRUE, NULL, mock_store_result, &result);
	g_assert_true(admin_await(&f, &result, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(f.prompt->asked, ==, 1);
	body = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/account/password"));
	g_assert_cmpstr(json_object_get_string_member(body, "new_password"), ==, NEW_PASSWORD);
	g_assert_true(json_object_get_boolean_member(body, "logout_devices"));
	g_assert_true(lattice_account_get_signed_in(f.account));

	/* a cancelled prompt cancels */
	g_clear_pointer(&f.prompt->answer, g_free);
	lattice_account_change_password_async(f.account, NEW_PASSWORD, FALSE, NULL, mock_store_result, &result);
	g_assert_false(admin_await(&f, &result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

	th_collect_files(g_get_user_data_dir(), files);
	th_collect_files(g_get_user_config_dir(), files);
	th_collect_files(g_get_user_cache_dir(), files);
	g_assert_null(strstr(files->str, NEW_PASSWORD));
	g_assert_null(strstr(files->str, "correct horse"));
	fixture_clear(&f);
}

/* Nothing is sent without the typed user id; afterwards signed out. */
static void
test_deactivate(void)
{
	Fixture f;
	GAsyncResult *result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;

	fixture_init(&f);
	g_assert_false(lattice_account_deactivation_confirmed(f.account, NULL));
	g_assert_false(lattice_account_deactivation_confirmed(f.account, "alice"));
	g_assert_false(lattice_account_deactivation_confirmed(f.account, "@ALICE:mock.test"));
	g_assert_true(lattice_account_deactivation_confirmed(f.account, "  " TH_ALICE "\n"));

	lattice_account_deactivate_async(f.account, "alice", TRUE, NULL, mock_store_result, &result);
	g_assert_false(admin_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/account/deactivate"), ==, 0);
	g_assert_true(lattice_account_get_signed_in(f.account));

	lattice_account_deactivate_async(f.account, TH_ALICE, TRUE, NULL, mock_store_result, &result);
	g_assert_true(admin_await(&f, &result, &error));
	g_assert_no_error(error);
	body = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/account/deactivate"));
	g_assert_true(json_object_get_boolean_member(body, "erase"));
	g_assert_false(lattice_account_get_signed_in(f.account));
	g_assert_null(lattice_account_manager_lookup(f.manager, TH_ALICE));
	fixture_clear(&f);
}

/* Sessions come from matrix-glib's GET /devices, rename and delete. */
static void
test_devices_via_matrix_glib(void)
{
	Fixture f;
	LatticeSecurityCenter *security;
	GAsyncResult *result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) rename = NULL;
	g_autoptr(JsonObject) del = NULL;

	fixture_init(&f);
	mock_homeserver_add_response(f.th->mock, "PUT", "/_matrix/client/v3/devices/*", 200, "{}", NULL, NULL);
	mock_homeserver_add_handler(f.th->mock, "POST", "/_matrix/client/v3/delete_devices", h_password, NULL);
	security = lattice_account_get_security(f.account);
	TH_WAIT_UNTIL(lattice_security_center_get_crypto_state(security) == LATTICE_CRYPTO_STATE_READY);

	lattice_security_center_rename_device_async(security, "OTHER", "Phone\x01 name", NULL, mock_store_result,
	                                            &result);
	mock_await(&result);
	g_assert_true(lattice_security_center_finish(security, result, &error));
	g_clear_object(&result);
	g_assert_no_error(error);
	g_assert_nonnull(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/devices/OTHER"));
	rename = body_of(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/devices/OTHER"));
	g_assert_cmpstr(json_object_get_string_member(rename, "display_name"), ==, "Phone name");

	lattice_security_center_delete_device_async(security, "OTHER", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_security_center_finish(security, result, &error));
	g_clear_object(&result);
	g_assert_no_error(error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/delete_devices"), ==, 3);
	del = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/delete_devices"));
	g_assert_cmpstr(json_array_get_string_element(json_object_get_array_member(del, "devices"), 0), ==, "OTHER");
	fixture_clear(&f);
}

/*
 * Pushers: the list cleaned (bad entries skipped), adding sends what
 * matrix-glib builds (append), removing sends kind null; gateways
 * matrix-glib refuses are refused before anything is sent.
 */
static gboolean
pusher_await(
	Fixture       *f,
	GAsyncResult **result,
	GError       **error
){
	gboolean ok;

	mock_await(result);
	ok = lattice_account_pusher_finish(f->account, *result, error);
	g_clear_object(result);
	return ok;
}

static void
test_pushers(void)
{
	Fixture f;
	GAsyncResult *result = NULL;
	g_autoptr(GListModel) list = NULL;
	g_autoptr(LatticePusher) first = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *line = NULL;
	guint before;

	fixture_init(&f);
	mock_homeserver_add_response(f.th->mock, "GET", "/_matrix/client/v3/pushers", 200,
	                             "{\"pushers\":[{\"pushkey\":\"https://ntfy.example/upABCDEFGHIJKLMNOPQRSTUVWXYZ\","
	                             "\"kind\":\"http\",\"app_id\":\"org.lattice.client\",\"app_display_name\":\"lattice\","
	                             "\"device_display_name\":\"Lap\\u0007top\",\"lang\":\"en\","
	                             "\"data\":{\"url\":\"https://ntfy.example/_matrix/push/v1/notify\"}},"
	                             "{\"kind\":42}]}", NULL, NULL);
	mock_homeserver_add_response(f.th->mock, "POST", "/_matrix/client/v3/pushers/set", 200, "{}", NULL, NULL);

	lattice_account_get_pushers_async(f.account, NULL, mock_store_result, &result);
	mock_await(&result);
	list = lattice_account_get_pushers_finish(f.account, result, &error);
	g_clear_object(&result);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, 1);
	first = g_list_model_get_item(list, 0);
	g_assert_cmpstr(lattice_pusher_get_app_id(first), ==, "org.lattice.client");
	g_assert_cmpstr(lattice_pusher_get_kind(first), ==, "http");
	g_assert_cmpstr(lattice_pusher_get_url(first), ==, "https://ntfy.example/_matrix/push/v1/notify");
	g_assert_null(strchr(lattice_pusher_get_device_display_name(first), '\a'));
	line = lattice_pusher_describe(first);
	g_assert_nonnull(strstr(line, "ntfy.example"));
	g_assert_nonnull(strstr(line, "\xe2\x80\xa6"));

	/* add: what matrix-glib builds, appended */
	lattice_account_add_pusher_async(f.account, "https://ntfy.example/_matrix/push/v1/notify",
	                                 "https://ntfy.example/upXYZ", NULL, "Desk", NULL, mock_store_result, &result);
	g_assert_true(pusher_await(&f, &result, &error));
	g_assert_no_error(error);
	body = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set"));
	g_assert_cmpstr(json_object_get_string_member(body, "kind"), ==, "http");
	g_assert_cmpstr(json_object_get_string_member(body, "app_id"), ==, LATTICE_PUSHER_DEFAULT_APP_ID);
	g_assert_cmpstr(json_object_get_string_member(body, "pushkey"), ==, "https://ntfy.example/upXYZ");
	g_assert_cmpstr(json_object_get_string_member(body, "device_display_name"), ==, "Desk");
	g_assert_true(json_object_get_boolean_member(body, "append"));
	g_clear_pointer(&body, json_object_unref);

	/* remove */
	lattice_account_remove_pusher_async(f.account, "org.lattice.client", "https://ntfy.example/upXYZ", NULL,
	                                    mock_store_result, &result);
	g_assert_true(pusher_await(&f, &result, &error));
	body = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set"));
	g_assert_true(json_object_has_member(body, "kind"));
	g_assert_true(json_node_is_null(json_object_get_member(body, "kind")));

	/* refusals: nothing sent */
	before = th_count_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set");
	g_assert_false(lattice_pusher_check("http://gateway.example/_matrix/push/v1/notify", "k", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_pusher_check("https://gateway.example/other/path", "k", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_true(lattice_pusher_check("https://gateway.example/_matrix/push/v1/notify", "k", NULL, &error));
	lattice_account_add_pusher_async(f.account, "https://user:pw@gateway.example/_matrix/push/v1/notify", "k",
	                                 NULL, NULL, NULL, mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	lattice_account_add_pusher_async(f.account, "https://gateway.example/_matrix/push/v1/notify", "", NULL, NULL,
	                                 NULL, mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	lattice_account_remove_pusher_async(f.account, "", "k", NULL, mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set"), ==, before);
	fixture_clear(&f);
}

/*
 * A pusher for Apple: the gateway is looked for first, without the access
 * token, and what the homeserver is told holds no more than ids and the
 * same words for every message.
 */
static void
test_apple_pusher(void)
{
	Fixture f;
	GAsyncResult *result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *gateway = NULL;
	JsonObject *data;
	JsonObject *aps;
	const gchar *path = "/_matrix/push/v1/notify";
	static const gchar *const muted[] = { "!one:mock.test", "!two:mock.test", NULL };
	static const gchar *const bridges = "[{\"prefix\":\"@chat_\",\"server\":\"mock.test\",\"except\":[]}]";
	guint before;

	fixture_init(&f);
	gateway = g_strconcat(lattice_account_get_homeserver(f.account), path, NULL);
	mock_homeserver_add_response(f.th->mock, "POST", "/_matrix/client/v3/pushers/set", 200, "{}", NULL, NULL);

	/* no gateway there: the homeserver is not asked */
	mock_homeserver_add_response(f.th->mock, "GET", path, 404, "{\"errcode\":\"M_UNRECOGNIZED\"}", NULL, NULL);
	lattice_account_add_apple_pusher_async(f.account, gateway, "00ff", "org.example.app.dev", "iPhone", TRUE, NULL, NULL, NULL, NULL,
	                                       mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set"), ==, 0);

	/* nor for an address or a token that cannot be */
	lattice_account_add_apple_pusher_async(f.account, "http://gateway.example/_matrix/push/v1/notify", "00ff",
	                                       "org.example.app", NULL, TRUE, NULL, NULL, NULL, NULL, mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	lattice_account_add_apple_pusher_async(f.account, gateway, "", "org.example.app", NULL, TRUE, NULL, NULL, NULL, NULL,
	                                       mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	fixture_clear(&f);

	/* one that takes only a POST */
	fixture_init(&f);
	g_free(gateway);
	gateway = g_strconcat(lattice_account_get_homeserver(f.account), path, NULL);
	mock_homeserver_add_response(f.th->mock, "POST", "/_matrix/client/v3/pushers/set", 200, "{}", NULL, NULL);
	mock_homeserver_add_response(f.th->mock, "GET", path, 405, "", NULL, NULL);
	lattice_account_add_apple_pusher_async(f.account, gateway, "00ff", "org.example.app.dev", "iPhone", TRUE, NULL, NULL, NULL, NULL,
	                                       mock_store_result, &result);
	g_assert_true(pusher_await(&f, &result, &error));
	g_assert_no_error(error);
	body = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set"));
	g_assert_cmpstr(json_object_get_string_member(body, "kind"), ==, "http");
	g_assert_cmpstr(json_object_get_string_member(body, "app_id"), ==, "org.example.app.dev");
	g_assert_cmpstr(json_object_get_string_member(body, "pushkey"), ==, "00ff");
	g_assert_true(json_object_get_boolean_member(body, "append"));
	data = json_object_get_object_member(body, "data");
	g_assert_cmpstr(json_object_get_string_member(data, "format"), ==, "event_id_only");
	g_assert_cmpstr(json_object_get_string_member(data, "url"), ==, gateway);
	aps = json_object_get_object_member(json_object_get_object_member(data, "default_payload"), "aps");
	g_assert_cmpstr(json_object_get_string_member(aps, "sound"), ==, "default");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(aps, "alert"), "body"), ==,
	                "New message");
	g_assert_false(json_object_has_member(data, "org.lattice.muted_rooms"));
	g_assert_false(json_object_has_member(data, "org.lattice.preview_key"));
	g_clear_pointer(&body, json_object_unref);

	/* whole events never go to a gateway that would pass them on as they are */
	before = th_count_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set");
	lattice_account_add_apple_pusher_async(f.account, gateway, "00ff", "org.example.app", NULL, FALSE, NULL, NULL, "a key", NULL,
	                                       mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set"), ==, before);

	/* silent, and two rooms muted on this device */
	lattice_account_add_apple_pusher_async(f.account, gateway, "00ff", "org.example.app.preview", NULL, FALSE, muted, bridges, "a key",
	                                       NULL, mock_store_result, &result);
	g_assert_true(pusher_await(&f, &result, &error));
	body = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set"));
	data = json_object_get_object_member(body, "data");
	aps = json_object_get_object_member(json_object_get_object_member(data, "default_payload"), "aps");
	g_assert_false(json_object_has_member(aps, "sound"));
	/* whole events only with a key to encrypt them to */
	g_assert_false(json_object_has_member(data, "format"));
	g_assert_cmpstr(json_object_get_string_member(data, "org.lattice.preview_key"), ==, "a key");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(data, "org.lattice.muted_rooms")), ==, 2);
	g_assert_cmpstr(json_array_get_string_element(json_object_get_array_member(data, "org.lattice.muted_rooms"), 1), ==,
	                "!two:mock.test");
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(
	                json_object_get_array_member(data, "org.lattice.muted_bridges"), 0), "prefix"), ==, "@chat_");
	g_clear_pointer(&body, json_object_unref);

	/* a gateway that is not told the senders is not told of bridges either */
	lattice_account_add_apple_pusher_async(f.account, gateway, "00ff", "org.example.app", NULL, FALSE, muted, bridges, NULL,
	                                       NULL, mock_store_result, &result);
	g_assert_true(pusher_await(&f, &result, &error));
	body = body_of(th_last_prefix(f.th, "POST", "/_matrix/client/v3/pushers/set"));
	g_assert_false(json_object_has_member(json_object_get_object_member(body, "data"), "org.lattice.muted_bridges"));
	fixture_clear(&f);
}

#define ROOM(id, creator, type, more) \
	"\"" id "\":{\"state\":{\"events\":[{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" creator "\"," \
	"\"event_id\":\"$c" id "\",\"origin_server_ts\":500,\"content\":{\"room_version\":\"11\"" type "}}," \
	"{\"type\":\"m.room.member\",\"state_key\":\"@alice:mock.test\",\"sender\":\"@alice:mock.test\"," \
	"\"event_id\":\"$m" id "\",\"origin_server_ts\":501,\"content\":{\"membership\":\"join\"}}" more "]}," \
	"\"timeline\":{\"events\":[]}}"
#define SPACE ",\"type\":\"m.space\""
#define CHILD(space, id, sender) \
	",{\"type\":\"m.space.child\",\"state_key\":\"" id "\",\"sender\":\"" sender "\",\"event_id\":\"$h" space id "\"," \
	"\"origin_server_ts\":502,\"content\":{\"via\":[\"mock.test\"]}}"
#define MEMBER(id, user) \
	",{\"type\":\"m.room.member\",\"state_key\":\"" user "\",\"sender\":\"" user "\",\"event_id\":\"$u" id user "\"," \
	"\"origin_server_ts\":503,\"content\":{\"membership\":\"join\"}}"

/*
 * The bridges whose space is muted: only where a bot of the own server made
 * the space and somebody of the bridge is in it, by itself or inside another
 * muted space, and with the bridge's rooms that are not muted named.
 */
static void
test_muted_bridges(void)
{
	Fixture f;
	g_autofree gchar *found = NULL;
	static const gchar *const rooms[] = { "!dm:mock.test", "!group:mock.test", NULL };
	static const gchar *const chat[] = { "!chat:mock.test", NULL };
	static const gchar *const outer[] = { "!outer:mock.test", NULL };
	static const gchar *const others[] = { "!mine:mock.test", "!far:mock.test", "!empty:mock.test", "!gone:mock.test", NULL };
	static const gchar *const none[] = { NULL };

	fixture_init(&f);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"b1\",\"rooms\":{\"join\":{"
	             ROOM("!outer:mock.test", "@alice:mock.test", SPACE, CHILD("o", "!chat:mock.test", "@alice:mock.test")) ","
	             ROOM("!chat:mock.test", "@chatbot:mock.test", SPACE, CHILD("c", "!dm:mock.test", "@chatbot:mock.test")
	                  CHILD("c", "!group:mock.test", "@chatbot:mock.test")) ","
	             ROOM("!dm:mock.test", "@chat_1:mock.test", "", "") ","
	             ROOM("!group:mock.test", "@chatbot:mock.test", "", MEMBER("g", "@chat_2:mock.test")) ","
	             ROOM("!heard:mock.test", "@chat_3:mock.test", "", "") ","
	             ROOM("!mine:mock.test", "@alice:mock.test", SPACE, CHILD("m", "!dm:mock.test", "@alice:mock.test")) ","
	             ROOM("!far:mock.test", "@chatbot:other.test", SPACE, CHILD("f", "!dm:mock.test", "@chatbot:other.test")) ","
	             ROOM("!empty:mock.test", "@talbot:mock.test", SPACE, CHILD("e", "!dm:mock.test", "@talbot:mock.test"))
	             "}}}");
	while (lattice_room_list_model_lookup(lattice_account_get_rooms(f.account), "!empty:mock.test") == NULL)
		g_main_context_iteration(NULL, TRUE);

	found = lattice_account_dup_muted_bridges(f.account, chat, rooms);
	g_assert_cmpstr(found, ==, "[{\"prefix\":\"@chat_\",\"server\":\"mock.test\",\"except\":[\"!heard:mock.test\"]}]");
	g_clear_pointer(&found, g_free);
	found = lattice_account_dup_muted_bridges(f.account, outer, rooms);
	g_assert_cmpstr(found, ==, "[{\"prefix\":\"@chat_\",\"server\":\"mock.test\",\"except\":[\"!heard:mock.test\"]}]");
	g_assert_null(lattice_account_dup_muted_bridges(f.account, others, rooms));
	g_assert_null(lattice_account_dup_muted_bridges(f.account, none, rooms));
	g_assert_null(lattice_account_dup_muted_bridges(f.account, NULL, NULL));
	fixture_clear(&f);
}

/*
 * UnifiedPush: the server of the endpoint is asked first, without the access
 * token; the pusher has ids alone; an older endpoint of this device goes,
 * another device's stays; the end takes ours away.
 */
static void
test_unified_push(void)
{
	Fixture f;
	GAsyncResult *result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *endpoint = NULL;
	g_autofree gchar *gateway = NULL;
	g_autofree gchar *app_id = NULL;
	g_autofree gchar *pushers = NULL;
	const gchar *path = "/_matrix/push/v1/notify";
	const gchar *set = "/_matrix/client/v3/pushers/set";

	fixture_init(&f);
	endpoint = g_strconcat(lattice_account_get_homeserver(f.account), "/upNEW?up=1", NULL);
	mock_homeserver_add_response(f.th->mock, "POST", set, 200, "{}", NULL, NULL);
	mock_homeserver_add_response(f.th->mock, "GET", "/_matrix/client/v3/pushers", 200, "{\"pushers\":[]}", NULL, NULL);

	/* a server that is no gateway, and addresses that are none */
	mock_homeserver_add_response(f.th->mock, "GET", path, 200, "{\"hello\":1}", NULL, NULL);
	lattice_account_set_unified_push_async(f.account, endpoint, NULL, "Phone", NULL, mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	lattice_account_set_unified_push_async(f.account, "nonsense", NULL, "Phone", NULL, mock_store_result, &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	lattice_account_set_unified_push_async(f.account, "http://push.example/upX", NULL, "Phone", NULL, mock_store_result,
	                                       &result);
	g_assert_false(pusher_await(&f, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", set), ==, 0);
	fixture_clear(&f);

	/* one that is */
	fixture_init(&f);
	g_free(endpoint);
	endpoint = g_strconcat(lattice_account_get_homeserver(f.account), "/upNEW?up=1", NULL);
	gateway = g_strconcat(lattice_account_get_homeserver(f.account), path, NULL);
	mock_homeserver_add_response(f.th->mock, "POST", set, 200, "{}", NULL, NULL);
	mock_homeserver_add_response(f.th->mock, "GET", "/_matrix/client/v3/pushers", 200, "{\"pushers\":[]}", NULL, NULL);
	mock_homeserver_add_response(f.th->mock, "GET", path, 200, "{\"unifiedpush\":{\"gateway\":\"matrix\"}}", NULL, NULL);
	lattice_account_set_unified_push_async(f.account, endpoint, "", "Phone", NULL, mock_store_result, &result);
	g_assert_true(pusher_await(&f, &result, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", set), ==, 1);
	body = body_of(th_last_prefix(f.th, "POST", set));
	app_id = g_strdup(json_object_get_string_member(body, "app_id"));
	g_assert_true(g_str_has_prefix(app_id, "org.lattice.android."));
	g_assert_cmpstr(json_object_get_string_member(body, "pushkey"), ==, endpoint);
	g_assert_cmpstr(json_object_get_string_member(body, "device_display_name"), ==, "Phone");
	g_assert_true(json_object_get_boolean_member(body, "append"));
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(body, "data"), "url"), ==, gateway);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(body, "data"), "format"), ==,
	                "event_id_only");
	g_clear_pointer(&body, json_object_unref);
	fixture_clear(&f);

	/* it is there already, with an older one of ours and one of another device */
	fixture_init(&f);
	g_free(endpoint);
	endpoint = g_strconcat(lattice_account_get_homeserver(f.account), "/upNEW?up=1", NULL);
	pushers = g_strdup_printf("{\"pushers\":["
	                          "{\"pushkey\":\"%s\",\"kind\":\"http\",\"app_id\":\"%s\",\"app_display_name\":\"l\","
	                          "\"device_display_name\":\"p\",\"lang\":\"en\",\"data\":{\"format\":\"event_id_only\","
	                          "\"url\":\"https://gateway.example/_matrix/push/v1/notify\"}},"
	                          "{\"pushkey\":\"https://push.example/upOLD\",\"kind\":\"http\",\"app_id\":\"%s\","
	                          "\"app_display_name\":\"l\",\"device_display_name\":\"p\",\"lang\":\"en\",\"data\":{"
	                          "\"url\":\"https://push.example/_matrix/push/v1/notify\"}},"
	                          "{\"pushkey\":\"https://push.example/upTHEIRS\",\"kind\":\"http\","
	                          "\"app_id\":\"org.lattice.android.ANOTHER\",\"app_display_name\":\"l\","
	                          "\"device_display_name\":\"p\",\"lang\":\"en\",\"data\":{"
	                          "\"url\":\"https://push.example/_matrix/push/v1/notify\"}}]}", endpoint, app_id, app_id);
	mock_homeserver_add_response(f.th->mock, "POST", set, 200, "{}", NULL, NULL);
	mock_homeserver_add_response(f.th->mock, "GET", "/_matrix/client/v3/pushers", 200, pushers, NULL, NULL);
	lattice_account_set_unified_push_async(f.account, endpoint, "https://gateway.example/_matrix/push/v1/notify", NULL,
	                                       NULL, mock_store_result, &result);
	g_assert_true(pusher_await(&f, &result, &error));
	g_assert_no_error(error);
	/* a gateway of the option is not asked */
	g_assert_cmpuint(th_count_prefix(f.th, "GET", path), ==, 0);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", set), ==, 1);
	body = body_of(th_last_prefix(f.th, "POST", set));
	g_assert_true(json_node_is_null(json_object_get_member(body, "kind")));
	g_assert_cmpstr(json_object_get_string_member(body, "pushkey"), ==, "https://push.example/upOLD");

	/* the end: both of ours, and nothing else */
	lattice_account_set_unified_push_async(f.account, NULL, NULL, NULL, NULL, mock_store_result, &result);
	g_assert_true(pusher_await(&f, &result, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", set), ==, 3);
	fixture_clear(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/account-admin/list-3pids", test_list_3pids);
	g_test_add_func("/account-admin/email-flow", test_email_flow);
	g_test_add_func("/account-admin/change-password", test_change_password);
	g_test_add_func("/account-admin/deactivate", test_deactivate);
	g_test_add_func("/account-admin/devices", test_devices_via_matrix_glib);
	g_test_add_func("/account-admin/pushers", test_pushers);
	g_test_add_func("/account-admin/apple-pusher", test_apple_pusher);
	g_test_add_func("/account-admin/unified-push", test_unified_push);
	g_test_add_func("/account-admin/muted-bridges", test_muted_bridges);
	return g_test_run();
}
