/* test-moderation.c - previews, knocking, reports, ACLs, restricted joins, upgrades, ignoring
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Alice signs in to the in-process mock homeserver
 * (lattice-test-homeserver.h) and receives tests/fixtures/spaces-sync.json.
 * Every moderation call is checked for its request (method, path, body)
 * and for the refusals that must send nothing: malformed input, missing
 * power, the ACL that would lock out alice's own server (matrix-glib's
 * check, reported as a LatticeError), a room version without restricted
 * joins.  Tombstone links must follow matrix-glib's two-sided
 * validation, and ignoring a user must remove their rows from lattice's
 * timeline model once the new list arrives by sync.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	gchar          *dir;
} Fixture;

static void
fixture_init(
	Fixture       *f,
	gconstpointer  unused
){
	LatticeAccountManager *manager;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;

	(void)unused;
	f->th = th_server_new(FALSE);
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	path = g_build_filename(LATTICE_TEST_FIXTURES, "spaces-sync.json", NULL);
	g_assert_true(g_file_get_contents(path, &body, NULL, NULL));
	th_push_sync(f->th, TH_ALICE_TOKEN, body);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN) &&
	              lattice_room_list_model_lookup(lattice_account_get_rooms(f->account), "!v1:mock.test") != NULL);
	th_spin(20);
}

static void
fixture_clear(
	Fixture       *f,
	gconstpointer  unused
){
	(void)unused;
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

/* A canned route in front of the generic ones (the mock matches in order). */
static void
add_front_route(
	ThServer    *th,
	const gchar *method,
	const gchar *path,
	guint        status,
	const gchar *body
){
	MockRoute *route;
	CannedResponse *canned;

	route = g_new0(MockRoute, 1);
	route->method = g_strdup(method);
	route->path = g_strdup(path);
	g_queue_init(&route->responses);
	canned = g_new0(CannedResponse, 1);
	canned->status = status;
	canned->body = g_strdup(body);
	g_queue_push_tail(&route->responses, canned);
	g_ptr_array_insert(th->mock->routes, 0, route);
}

static gboolean
finish_room(
	LatticeRoom   *room,
	GAsyncResult **slot,
	GError       **error
){
	gboolean ok;

	mock_await(slot);
	ok = lattice_room_action_finish(room, *slot, error);
	g_clear_object(slot);
	return ok;
}

static gboolean
finish_account(
	LatticeAccount  *account,
	GAsyncResult   **slot,
	GError         **error
){
	gboolean ok;

	mock_await(slot);
	ok = lattice_account_moderation_finish(account, *slot, error);
	g_clear_object(slot);
	return ok;
}

/* ── previews and knocking ───────────────────────────────────────────── */

static void
test_preview(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeRoomPreview) preview = NULL;
	g_autoptr(LatticeRoomPreview) fallback = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	GAsyncResult *result;
	guint before;

	(void)data;
	mock_homeserver_add_response(f->th->mock, "GET", "/_matrix/client/v1/room_summary/#knock:mock.test", 200,
	                             "{\"room_id\":\"!knock:mock.test\",\"name\":\"Knock\\u0007 Knock\\nWho\","
	                             "\"topic\":\"A room you ask to join\",\"avatar_url\":\"https://evil.example/x.png\","
	                             "\"canonical_alias\":\"#knock:mock.test\",\"num_joined_members\":17,"
	                             "\"join_rule\":\"knock\",\"room_type\":\"m.space\",\"room_version\":\"11\","
	                             "\"encryption\":\"m.megolm.v1.aes-sha2\",\"world_readable\":false,"
	                             "\"guest_can_join\":true,\"membership\":\"leave\"}", NULL, NULL);
	result = NULL;
	lattice_account_preview_room_async(f->account, "#knock:mock.test", NULL, NULL, mock_store_result, &result);
	mock_await(&result);
	preview = lattice_account_preview_room_finish(f->account, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpstr(lattice_room_preview_get_room_id(preview), ==, "!knock:mock.test");
	g_assert_null(strchr(lattice_room_preview_get_name(preview), '\n'));
	g_assert_null(strchr(lattice_room_preview_get_name(preview), '\a'));
	g_assert_null(lattice_room_preview_get_avatar_mxc(preview));
	g_assert_cmpstr(lattice_room_preview_get_canonical_alias(preview), ==, "#knock:mock.test");
	g_assert_cmpuint(lattice_room_preview_get_member_count(preview), ==, 17);
	g_assert_cmpint(lattice_room_preview_get_join_rule(preview), ==, LATTICE_JOIN_RULE_KNOCK);
	g_assert_true(lattice_room_preview_get_is_space(preview));
	g_assert_true(lattice_room_preview_get_encrypted(preview));
	g_assert_true(lattice_room_preview_get_guest_can_join(preview));
	g_assert_false(lattice_room_preview_get_world_readable(preview));
	g_assert_cmpstr(lattice_room_preview_get_room_version(preview), ==, "11");
	g_assert_cmpint(lattice_room_preview_get_membership(preview), ==, LATTICE_MEMBERSHIP_LEAVE);
	g_assert_true(lattice_room_preview_get_can_knock(preview));
	g_assert_false(lattice_room_preview_get_can_join(preview));
	line = lattice_room_preview_describe(preview);
	g_assert_nonnull(strstr(line, "ask to join"));
	g_assert_nonnull(strstr(line, "17 members"));

	/* a server without the stable path: matrix-glib falls back */
	mock_homeserver_add_response(f->th->mock, "GET", "/_matrix/client/v1/room_summary/!old:remote.test", 404,
	                             "{\"errcode\":\"M_UNRECOGNIZED\",\"error\":\"Unrecognized request\"}", NULL, NULL);
	mock_homeserver_add_response(f->th->mock, "GET",
	                             "/_matrix/client/unstable/im.nheko.summary/summary/!old:remote.test", 200,
	                             "{\"room_id\":\"!old:remote.test\",\"name\":\"Old Server\",\"join_rule\":\"public\","
	                             "\"num_joined_members\":3,\"im.nheko.summary.room_version\":\"9\"}", NULL, NULL);
	result = NULL;
	lattice_account_preview_room_async(f->account, "!old:remote.test", NULL, NULL, mock_store_result, &result);
	mock_await(&result);
	fallback = lattice_account_preview_room_finish(f->account, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpstr(lattice_room_preview_get_name(fallback), ==, "Old Server");
	g_assert_cmpstr(lattice_room_preview_get_room_version(fallback), ==, "9");
	g_assert_true(lattice_room_preview_get_can_join(fallback));
	g_assert_false(lattice_room_preview_get_can_knock(fallback));

	/* not a room id or alias: nothing sent */
	before = f->th->mock->requests->len;
	result = NULL;
	lattice_account_preview_room_async(f->account, "https://evil.example/", NULL, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_null(lattice_account_preview_room_finish(f->account, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_cmpuint(f->th->mock->requests->len, ==, before);
}

static void
test_knock(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *room_id = NULL;
	g_autofree gchar *too_long = NULL;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	GAsyncResult *result;
	const gchar *via[] = { "mock.test", NULL };
	guint before;

	(void)data;
	mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/client/v3/knock/*", 200,
	                             "{\"room_id\":\"!knock:mock.test\"}", NULL, NULL);
	result = NULL;
	lattice_account_knock_room_async(f->account, "#knock:mock.test", "I work on lattice", via, NULL,
	                                 mock_store_result, &result);
	mock_await(&result);
	room_id = lattice_account_room_finish(f->account, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpstr(room_id, ==, "!knock:mock.test");
	request = th_last_prefix(f->th, "POST", "/_matrix/client/v3/knock/");
	g_assert_cmpstr(request->path, ==, "/_matrix/client/v3/knock/#knock:mock.test");
	g_assert_nonnull(strstr(request->body, "\"reason\":\"I work on lattice\""));
	g_assert_nonnull(strstr(request->query, "mock.test"));

	/* refusals: nothing sent */
	before = th_count_prefix(f->th, "POST", "/_matrix/client/v3/knock/");
	too_long = g_strnfill(LATTICE_KNOCK_REASON_MAX + 1, 'x');
	result = NULL;
	lattice_account_knock_room_async(f->account, "#knock:mock.test", too_long, NULL, NULL, mock_store_result,
	                                 &result);
	mock_await(&result);
	g_assert_null(lattice_account_room_finish(f->account, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_clear_object(&result);
	result = NULL;
	lattice_account_knock_room_async(f->account, "room", NULL, NULL, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_null(lattice_account_room_finish(f->account, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_cmpuint(th_count_prefix(f->th, "POST", "/_matrix/client/v3/knock/"), ==, before);
}

/* ── reports ─────────────────────────────────────────────────────────── */

static void
test_report(
	Fixture       *f,
	gconstpointer  data
){
	LatticeRoom *room;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	GAsyncResult *result;
	guint before;

	(void)data;
	mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/client/v3/users/*", 200, "{}", NULL, NULL);
	room = lattice_account_get_room(f->account, "!deep:mock.test");

	result = NULL;
	lattice_room_report_event_async(room, "$d2", "Spam", NULL, mock_store_result, &result);
	g_assert_true(finish_room(room, &result, &error));
	g_assert_no_error(error);
	request = th_last_prefix(f->th, "POST", "/_matrix/client/v3/rooms/!deep:mock.test/report/");
	g_assert_cmpstr(request->path, ==, "/_matrix/client/v3/rooms/!deep:mock.test/report/$d2");
	g_assert_nonnull(strstr(request->body, "\"reason\":\"Spam\""));

	result = NULL;
	lattice_room_report_async(room, "The whole room is spam", NULL, mock_store_result, &result);
	g_assert_true(finish_room(room, &result, &error));
	g_assert_no_error(error);
	request = th_last_prefix(f->th, "POST", "/_matrix/client/v3/rooms/!deep:mock.test/report");
	g_assert_cmpstr(request->path, ==, "/_matrix/client/v3/rooms/!deep:mock.test/report");
	g_assert_nonnull(strstr(request->body, "The whole room is spam"));

	result = NULL;
	lattice_account_report_user_async(f->account, "@troll:mock.test", "Harassment", NULL, mock_store_result,
	                                  &result);
	g_assert_true(finish_account(f->account, &result, &error));
	g_assert_no_error(error);
	request = th_last_prefix(f->th, "POST", "/_matrix/client/v3/users/");
	g_assert_cmpstr(request->path, ==, "/_matrix/client/v3/users/@troll:mock.test/report");
	g_assert_nonnull(strstr(request->body, "Harassment"));

	/* malformed targets: nothing sent */
	before = f->th->mock->requests->len;
	result = NULL;
	lattice_room_report_event_async(room, "no-dollar", "x", NULL, mock_store_result, &result);
	g_assert_false(finish_room(room, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	result = NULL;
	lattice_account_report_user_async(f->account, "troll", NULL, NULL, mock_store_result, &result);
	g_assert_false(finish_account(f->account, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(f->th->mock->requests->len, ==, before);
}

/* ── server ACLs ─────────────────────────────────────────────────────── */

static void
test_acl_validation(void)
{
	g_auto(GStrv) parsed = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *huge = NULL;
	const gchar *good[] = { "*", "matrix.org", "*.example.com", "[::1]", "10.0.0.1:8448", "a-b_c.test", NULL };
	const gchar *bad[] = { "", "has space", "tab\there", "new\nline", "evil/path", "émoji.test", "a\x01" "b",
	                       "quote\"", NULL };
	guint i;

	for (i = 0; good[i] != NULL; i++)
		g_assert_true(lattice_server_acl_check_entry(good[i], NULL));
	for (i = 0; bad[i] != NULL; i++)
	{
		g_assert_false(lattice_server_acl_check_entry(bad[i], &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	huge = g_strnfill(256, 'a');
	g_assert_false(lattice_server_acl_check_entry(huge, NULL));
	g_assert_false(lattice_server_acl_check_entry(NULL, NULL));

	parsed = lattice_server_acl_parse_list("  matrix.org,\n*.evil.test  other.test\n\n", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(parsed), ==, 3);
	g_assert_cmpstr(parsed[1], ==, "*.evil.test");
	g_clear_pointer(&parsed, g_strfreev);
	parsed = lattice_server_acl_parse_list("good.test evil/one", &error);
	g_assert_null(parsed);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_assert_nonnull(strstr(error->message, "evil/one"));
	g_clear_error(&error);
	parsed = lattice_server_acl_parse_list("", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(parsed), ==, 0);
}

static void
test_acl(
	Fixture       *f,
	gconstpointer  data
){
	LatticeRoom *room;
	g_auto(GStrv) allow = NULL;
	g_auto(GStrv) deny = NULL;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	GAsyncResult *result;
	gboolean ip;
	const gchar *everyone[] = { "*", NULL };
	const gchar *deny_evil[] = { "evil.example", "*.spam.test", NULL };
	const gchar *deny_self[] = { "mock.test", NULL };
	const gchar *deny_bad[] = { "evil example", NULL };
	guint before;

	(void)data;
	room = lattice_account_get_room(f->account, "!child:mock.test");
	g_assert_true(lattice_room_get_server_acl(room, &allow, &deny, &ip));
	g_assert_cmpstr(allow[0], ==, "*");
	g_assert_cmpstr(deny[0], ==, "evil.example");
	g_assert_false(ip);
	g_clear_pointer(&allow, g_strfreev);
	g_clear_pointer(&deny, g_strfreev);
	/* no ACL: everyone */
	g_assert_false(lattice_room_get_server_acl(lattice_account_get_room(f->account, "!old:mock.test"), &allow, &deny,
	                                           &ip));
	g_assert_cmpstr(allow[0], ==, "*");
	g_assert_null(deny[0]);
	g_assert_true(ip);
	g_assert_true(lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_SERVER_ACL));

	result = NULL;
	lattice_room_set_server_acl_async(room, everyone, deny_evil, FALSE, NULL, mock_store_result, &result);
	g_assert_true(finish_room(room, &result, &error));
	g_assert_no_error(error);
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/!child:mock.test/state/m.room.server_acl");
	g_assert_nonnull(request);
	g_assert_nonnull(strstr(request->body, "*.spam.test"));
	g_assert_nonnull(strstr(request->body, "\"allow_ip_literals\":false"));

	/* refusals: nothing sent */
	before = th_count_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/");
	result = NULL;
	lattice_room_set_server_acl_async(room, everyone, deny_self, TRUE, NULL, mock_store_result, &result);
	g_assert_false(finish_room(room, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_assert_nonnull(strstr(error->message, "own server"));
	g_clear_error(&error);
	result = NULL;
	lattice_room_set_server_acl_async(room, everyone, deny_bad, TRUE, NULL, mock_store_result, &result);
	g_assert_false(finish_room(room, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	result = NULL;
	lattice_room_set_server_acl_async(lattice_account_get_room(f->account, "!deep:mock.test"), everyone, NULL, TRUE,
	                                  NULL, mock_store_result, &result);
	g_assert_false(finish_room(lattice_account_get_room(f->account, "!deep:mock.test"), &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/"), ==, before);
}

/* ── restricted joins ────────────────────────────────────────────────── */

static void
test_restricted(
	Fixture       *f,
	gconstpointer  data
){
	LatticeRoom *room;
	LatticeRoom *ancient;
	g_auto(GStrv) allowed = NULL;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	GAsyncResult *result;
	const gchar *spaces[] = { "!space:mock.test", "!sub:mock.test", NULL };
	const gchar *bad[] = { "#alias:mock.test", NULL };
	const gchar *none[] = { NULL };
	guint before;

	(void)data;
	room = lattice_account_get_room(f->account, "!child:mock.test");
	allowed = lattice_room_get_allowed_rooms(room);
	g_assert_cmpuint(g_strv_length(allowed), ==, 1);
	g_assert_cmpstr(allowed[0], ==, "!space:mock.test");

	result = NULL;
	lattice_room_set_restricted_join_async(room, spaces, FALSE, NULL, mock_store_result, &result);
	g_assert_true(finish_room(room, &result, &error));
	g_assert_no_error(error);
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/!child:mock.test/state/m.room.join_rules");
	g_assert_nonnull(strstr(request->body, "\"join_rule\":\"restricted\""));
	g_assert_nonnull(strstr(request->body, "m.room_membership"));
	g_assert_nonnull(strstr(request->body, "!sub:mock.test"));

	result = NULL;
	lattice_room_set_restricted_join_async(room, spaces, TRUE, NULL, mock_store_result, &result);
	g_assert_true(finish_room(room, &result, &error));
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/!child:mock.test/state/m.room.join_rules");
	g_assert_nonnull(strstr(request->body, "\"join_rule\":\"knock_restricted\""));

	/* refusals: nothing sent */
	before = th_count_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/");
	ancient = lattice_account_get_room(f->account, "!v1:mock.test");
	result = NULL;
	lattice_room_set_restricted_join_async(ancient, spaces, FALSE, NULL, mock_store_result, &result);
	g_assert_false(finish_room(ancient, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	result = NULL;
	lattice_room_set_restricted_join_async(room, none, FALSE, NULL, mock_store_result, &result);
	g_assert_false(finish_room(room, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	result = NULL;
	lattice_room_set_restricted_join_async(room, bad, FALSE, NULL, mock_store_result, &result);
	g_assert_false(finish_room(room, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	result = NULL;
	lattice_room_set_restricted_join_async(lattice_account_get_room(f->account, "!deep:mock.test"), spaces, FALSE,
	                                       NULL, mock_store_result, &result);
	g_assert_false(finish_room(lattice_account_get_room(f->account, "!deep:mock.test"), &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/"), ==, before);
}

/* ── upgrades and tombstones ─────────────────────────────────────────── */

static void
test_upgrade(
	Fixture       *f,
	gconstpointer  data
){
	LatticeRoom *room;
	LatticeRoom *deep;
	g_autofree gchar *new_id = NULL;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	GAsyncResult *result;
	guint before;

	(void)data;
	/* tombstone links, both ways, only when both sides agree */
	room = lattice_account_get_room(f->account, "!old:mock.test");
	g_assert_true(lattice_room_get_tombstoned(room));
	g_assert_cmpstr(lattice_room_get_tombstone_message(room), ==, "This room moved");
	g_assert_cmpstr(lattice_room_get_successor_id(room), ==, "!new:mock.test");
	g_assert_cmpstr(lattice_room_get_predecessor_id(lattice_account_get_room(f->account, "!new:mock.test")), ==,
	                "!old:mock.test");
	g_assert_null(lattice_room_get_predecessor_id(room));
	room = lattice_account_get_room(f->account, "!forged:mock.test");
	g_assert_true(lattice_room_get_tombstoned(room));
	g_assert_null(lattice_room_get_successor_id(room));
	g_assert_null(lattice_room_get_predecessor_id(lattice_account_get_room(f->account, "!child:mock.test")));
	g_assert_false(lattice_room_get_tombstoned(lattice_account_get_room(f->account, "!child:mock.test")));

	/* the upgrade request */
	add_front_route(f->th, "POST", "/_matrix/client/v3/rooms/!child:mock.test/upgrade", 200,
	                "{\"replacement_room\":\"!upgraded:mock.test\"}");
	room = lattice_account_get_room(f->account, "!child:mock.test");
	g_assert_cmpstr(lattice_room_get_room_version(room), ==, "10");
	g_assert_true(lattice_room_can(room, LATTICE_ROOM_PERMISSION_UPGRADE));
	result = NULL;
	lattice_room_upgrade_async(room, "11", NULL, mock_store_result, &result);
	mock_await(&result);
	new_id = lattice_room_upgrade_finish(room, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpstr(new_id, ==, "!upgraded:mock.test");
	request = th_last_prefix(f->th, "POST", "/_matrix/client/v3/rooms/!child:mock.test/upgrade");
	g_assert_nonnull(strstr(request->body, "\"new_version\":\"11\""));

	/* refusals: nothing sent */
	before = th_count_prefix(f->th, "POST", "/_matrix/client/v3/rooms/");
	deep = lattice_account_get_room(f->account, "!deep:mock.test");
	result = NULL;
	lattice_room_upgrade_async(deep, "11", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_null(lattice_room_upgrade_finish(deep, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_clear_object(&result);
	result = NULL;
	lattice_room_upgrade_async(room, "11; drop", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_null(lattice_room_upgrade_finish(room, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_cmpuint(th_count_prefix(f->th, "POST", "/_matrix/client/v3/rooms/"), ==, before);
}

/* ── ignoring users ──────────────────────────────────────────────────── */

static gboolean
has_sender(
	LatticeTimelineModel *timeline,
	const gchar          *sender
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		if (!lattice_timeline_item_is_virtual(item) &&
		    g_strcmp0(lattice_timeline_item_get_sender_id(item), sender) == 0)
			return TRUE;
	}
	return FALSE;
}

static void
test_ignore(
	Fixture       *f,
	gconstpointer  data
){
	LatticeTimelineModel *timeline;
	g_auto(GStrv) ignored = NULL;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	GAsyncResult *result;
	guint before;

	(void)data;
	timeline = lattice_account_get_timeline(f->account, "!deep:mock.test");
	TH_WAIT_UNTIL(lattice_timeline_model_lookup(timeline, "$d2", NULL) != NULL);
	g_assert_true(has_sender(timeline, "@troll:mock.test"));
	g_assert_false(lattice_account_is_user_ignored(f->account, "@troll:mock.test"));

	result = NULL;
	lattice_account_ignore_user_async(f->account, "@troll:mock.test", TRUE, NULL, mock_store_result, &result);
	g_assert_true(finish_account(f->account, &result, &error));
	g_assert_no_error(error);
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/user/@alice:mock.test/account_data/");
	g_assert_cmpstr(request->path, ==, "/_matrix/client/v3/user/@alice:mock.test/account_data/m.ignored_user_list");
	g_assert_nonnull(strstr(request->body, "\"@troll:mock.test\""));

	/* the server echoes the list through sync: the rows go */
	th_push_sync(f->th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"sp2\",\"account_data\":{\"events\":[{\"type\":\"m.ignored_user_list\","
	             "\"content\":{\"ignored_users\":{\"@troll:mock.test\":{}}}}]}}");
	TH_WAIT_UNTIL(lattice_account_is_user_ignored(f->account, "@troll:mock.test"));
	TH_WAIT_UNTIL(!has_sender(timeline, "@troll:mock.test"));
	g_assert_true(has_sender(timeline, "@bob:mock.test"));
	ignored = lattice_account_get_ignored_users(f->account);
	g_assert_cmpuint(g_strv_length(ignored), ==, 1);
	g_assert_cmpstr(ignored[0], ==, "@troll:mock.test");

	/* unignore */
	result = NULL;
	lattice_account_ignore_user_async(f->account, "@troll:mock.test", FALSE, NULL, mock_store_result, &result);
	g_assert_true(finish_account(f->account, &result, &error));
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/user/@alice:mock.test/account_data/");
	g_assert_null(strstr(request->body, "@troll:mock.test"));

	/* refusals: nothing sent */
	before = f->th->mock->requests->len;
	result = NULL;
	lattice_account_ignore_user_async(f->account, TH_ALICE, TRUE, NULL, mock_store_result, &result);
	g_assert_false(finish_account(f->account, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	result = NULL;
	lattice_account_ignore_user_async(f->account, "troll", TRUE, NULL, mock_store_result, &result);
	g_assert_false(finish_account(f->account, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(f->th->mock->requests->len, ==, before);
}

/* ── slash commands ──────────────────────────────────────────────────── */

static void
send_command(
	Fixture     *f,
	const gchar *text
){
	LatticeChatController *controller;
	g_autofree gchar *feedback = NULL;
	g_autoptr(GError) error = NULL;

	controller = lattice_app_get_chat_controller(f->app, "!deep:mock.test");
	g_assert_nonnull(controller);
	g_assert_true(lattice_chat_controller_send_text(controller, text, &feedback, &error));
	g_assert_no_error(error);
}

static void
test_commands(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/client/v3/users/*", 200, "{}", NULL, NULL);
	mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/client/v3/knock/*", 200,
	                             "{\"room_id\":\"!knock:mock.test\"}", NULL, NULL);

	send_command(f, "/report @troll:mock.test keeps spamming");
	TH_WAIT_UNTIL(th_last_prefix(f->th, "POST", "/_matrix/client/v3/users/@troll:mock.test/report") != NULL);
	g_assert_nonnull(strstr(th_last_prefix(f->th, "POST", "/_matrix/client/v3/users/")->body, "keeps spamming"));

	send_command(f, "/report $d2 spam");
	TH_WAIT_UNTIL(th_last_prefix(f->th, "POST", "/_matrix/client/v3/rooms/!deep:mock.test/report/$d2") != NULL);

	send_command(f, "/report this room is all spam");
	TH_WAIT_UNTIL(th_count_prefix(f->th, "POST", "/_matrix/client/v3/rooms/!deep:mock.test/report") == 2);
	g_assert_nonnull(strstr(th_last_prefix(f->th, "POST", "/_matrix/client/v3/rooms/!deep:mock.test/report")->body,
	                        "this room is all spam"));

	send_command(f, "/knock #knock:mock.test please");
	TH_WAIT_UNTIL(th_last_prefix(f->th, "POST", "/_matrix/client/v3/knock/#knock:mock.test") != NULL);

	send_command(f, "/ignore @troll:mock.test");
	TH_WAIT_UNTIL(th_last_prefix(f->th, "PUT", "/_matrix/client/v3/user/@alice:mock.test/account_data/"
	                                           "m.ignored_user_list") != NULL);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/moderation/acl-validation", test_acl_validation);
	g_test_add("/moderation/preview", Fixture, NULL, fixture_init, test_preview, fixture_clear);
	g_test_add("/moderation/knock", Fixture, NULL, fixture_init, test_knock, fixture_clear);
	g_test_add("/moderation/report", Fixture, NULL, fixture_init, test_report, fixture_clear);
	g_test_add("/moderation/acl", Fixture, NULL, fixture_init, test_acl, fixture_clear);
	g_test_add("/moderation/restricted", Fixture, NULL, fixture_init, test_restricted, fixture_clear);
	g_test_add("/moderation/upgrade", Fixture, NULL, fixture_init, test_upgrade, fixture_clear);
	g_test_add("/moderation/ignore", Fixture, NULL, fixture_init, test_ignore, fixture_clear);
	g_test_add("/moderation/commands", Fixture, NULL, fixture_init, test_commands, fixture_clear);
	return g_test_run();
}
