/* test-room-addresses.c - a room's addresses, and the line in the chat
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#define ROOM_ID       "!main:mock.test"
#define STATE_PATH    "/_matrix/client/v3/rooms/" ROOM_ID "/state/m.room.canonical_alias/"
#define ALIASES_PATH  "/_matrix/client/v3/rooms/" ROOM_ID "/aliases"
#define LIST_PATH     "/_matrix/client/v3/directory/list/room/" ROOM_ID
#define ALIAS_PATH(a) "/_matrix/client/v3/directory/room/" a

#define STATE(type, key, id, sender, content) \
	"{\"type\":\"" type "\",\"state_key\":\"" key "\",\"event_id\":\"" id "\",\"sender\":\"" sender "\"," \
	"\"origin_server_ts\":1,\"content\":" content "}"
#define LEVELS(alice) STATE("m.room.power_levels", "", "$pl" #alice, TH_ALICE, \
	"{\"users\":{\"" TH_ALICE "\":" #alice "},\"state_default\":50}")

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	LatticeRoom    *room;
	gchar          *dir;
} Fixture;

/* The room's aliases, once a test said what they are (the first route that
 * matches answers, and that is the server's own for every room). */
static const gchar *aliases_body;
static guint        aliases_status;

static void
on_rooms_get(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	if (aliases_body != NULL && g_strcmp0(request->path, ALIASES_PATH) == 0)
		th_respond(msg, aliases_status, aliases_body);
	else
		th_rooms_get_handler(mock, msg, request, user_data);
}

/* alice in ROOM_ID, whose state is @state */
static void
fixture_init(
	Fixture     *f,
	const gchar *state
){
	g_autofree gchar *sync = g_strdup_printf("{\"next_batch\":\"s1\",\"rooms\":{\"join\":{\"" ROOM_ID "\":{"
	                                         "\"state\":{\"events\":[%s]},\"timeline\":{\"events\":[]}}}}}", state);
	LatticeAccountManager *manager;

	f->th = th_server_new(FALSE);
	aliases_body = NULL;
	mock_homeserver_add_handler(f->th->mock, "GET", "/_matrix/client/v3/rooms/*", on_rooms_get, f->th);
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	f->dir = th_fresh_dir();
	manager = lattice_app_get_accounts(f->app);
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	th_push_sync(f->th, TH_ALICE_TOKEN, sync);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL((f->room = lattice_account_get_room(f->account, ROOM_ID)) != NULL && lattice_room_get_ready(f->room));
	g_object_ref(f->room);
}

static void
fixture_clear(
	Fixture *f
){
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->room);
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_catch_up();
	th_server_free(f->th);
}

static void
assert_done(
	Fixture       *f,
	GAsyncResult **result
){
	g_autoptr(GError) error = NULL;

	mock_await(result);
	g_assert_true(lattice_room_action_finish(f->room, *result, &error));
	g_assert_no_error(error);
	g_clear_object(result);
}

static void
assert_refused(
	Fixture       *f,
	GAsyncResult **result,
	gint           code
){
	g_autoptr(GError) error = NULL;

	mock_await(result);
	g_assert_false(lattice_room_action_finish(f->room, *result, &error));
	g_assert_error(error, LATTICE_ERROR, code);
	g_clear_object(result);
}

static const gchar *
last_body(
	Fixture     *f,
	const gchar *path
){
	const MockRequest *request = mock_homeserver_last(f->th->mock, path);

	return request != NULL ? request->body : NULL;
}

static void
check_address(
	Fixture     *f,
	const gchar *text,
	const gchar *want
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *got = lattice_room_normalize_address(f->room, text, &error);

	g_assert_cmpstr(got, ==, want);
	if (want == NULL)
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	else
		g_assert_no_error(error);
}

static void
test_normalize(void)
{
	Fixture f = { 0 };
	g_autofree gchar *server = NULL;

	fixture_init(&f, LEVELS(100));
	server = lattice_room_get_address_server(f.room);
	g_assert_cmpstr(server, ==, "mock.test");
	check_address(&f, "my-room", "#my-room:mock.test");
	check_address(&f, "  #my-room ", "#my-room:mock.test");
	check_address(&f, "#my-room:other.org", "#my-room:other.org");
	check_address(&f, "my-room:other.org", "#my-room:other.org");
	check_address(&f, "", NULL);
	check_address(&f, "#", NULL);
	check_address(&f, ":mock.test", NULL);
	check_address(&f, "my room", NULL);
	check_address(&f, "my-room:", NULL);
	check_address(&f, "a:b c", NULL);
	fixture_clear(&f);
}

static void
test_publish(void)
{
	static const gchar *const others[] = { "beef", "#tallow:other.org", "#grill:mock.test", "beef", NULL };
	Fixture f = { 0 };
	g_auto(GStrv) now = NULL;
	GAsyncResult *result = NULL;

	fixture_init(&f, LEVELS(100) "," STATE("m.room.canonical_alias", "", "$ca", TH_ALICE,
	             "{\"alias\":\"#grill:mock.test\",\"alt_aliases\":[\"#fat:mock.test\",7,\"junk\"]}"));
	g_assert_cmpstr(lattice_room_get_canonical_alias(f.room), ==, "#grill:mock.test");
	now = lattice_room_get_other_addresses(f.room);
	g_assert_cmpuint(g_strv_length(now), ==, 1);
	g_assert_cmpstr(now[0], ==, "#fat:mock.test");
	g_assert_true(lattice_room_can(f.room, LATTICE_ROOM_PERMISSION_SET_ADDRESSES));

	/* the main one and doubles are not among the others */
	lattice_room_publish_addresses_async(f.room, "grill", others, NULL, mock_store_result, &result);
	assert_done(&f, &result);
	g_assert_nonnull(strstr(last_body(&f, STATE_PATH), "\"alias\":\"#grill:mock.test\""));
	g_assert_nonnull(strstr(last_body(&f, STATE_PATH), "\"alt_aliases\":[\"#beef:mock.test\",\"#tallow:other.org\"]"));
	lattice_room_publish_addresses_async(f.room, NULL, NULL, NULL, mock_store_result, &result);
	assert_done(&f, &result);
	g_assert_cmpstr(last_body(&f, STATE_PATH), ==, "{}");

	/* one bad address: nothing is sent */
	{
		static const gchar *const bad[] = { "beef", "no good", NULL };
		guint sent = mock_homeserver_count(f.th->mock, STATE_PATH);

		lattice_room_publish_addresses_async(f.room, NULL, bad, NULL, mock_store_result, &result);
		assert_refused(&f, &result, LATTICE_ERROR_INVALID);
		g_assert_cmpuint(mock_homeserver_count(f.th->mock, STATE_PATH), ==, sent);
	}

	/* somebody else changes them: the room says so */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" ROOM_ID "\":{\"timeline\":{\"events\":["
	             STATE("m.room.canonical_alias", "", "$ca2", TH_ALICE, "{\"alt_aliases\":[\"#new:mock.test\"]}") "]}}}}}");
	TH_WAIT_UNTIL(lattice_room_get_canonical_alias(f.room) == NULL);
	g_strfreev(now);
	now = lattice_room_get_other_addresses(f.room);
	g_assert_cmpuint(g_strv_length(now), ==, 1);
	g_assert_cmpstr(now[0], ==, "#new:mock.test");
	fixture_clear(&f);
}

static void
test_denied(void)
{
	Fixture f = { 0 };
	GAsyncResult *result = NULL;

	fixture_init(&f, LEVELS(0));
	g_assert_false(lattice_room_can(f.room, LATTICE_ROOM_PERMISSION_SET_ADDRESSES));
	lattice_room_publish_addresses_async(f.room, "grill", NULL, NULL, mock_store_result, &result);
	assert_refused(&f, &result, LATTICE_ERROR_DENIED);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, STATE_PATH), ==, 0);
	fixture_clear(&f);
}

static void
test_local(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) addresses = NULL;
	GAsyncResult *result = NULL;
	gboolean listed = FALSE;

	fixture_init(&f, LEVELS(100));
	mock_homeserver_add_response(f.th->mock, "PUT", ALIAS_PATH("#beef:mock.test"), 200, "{}", NULL, NULL);
	lattice_room_add_local_address_async(f.room, "beef", NULL, mock_store_result, &result);
	assert_done(&f, &result);
	g_assert_nonnull(strstr(last_body(&f, ALIAS_PATH("#beef:mock.test")), "\"room_id\":\"" ROOM_ID "\""));
	/* another server's is not ours to add */
	lattice_room_add_local_address_async(f.room, "#beef:other.org", NULL, mock_store_result, &result);
	assert_refused(&f, &result, LATTICE_ERROR_INVALID);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, ALIAS_PATH("#beef:other.org")), ==, 0);

	/* taken: the server's words */
	mock_homeserver_add_response(f.th->mock, "PUT", ALIAS_PATH("#taken:mock.test"), 409,
	                             "{\"errcode\":\"M_UNKNOWN\",\"error\":\"Room alias #taken:mock.test already exists\"}", NULL, NULL);
	lattice_room_add_local_address_async(f.room, "taken", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_room_action_finish(f.room, result, &error));
	g_assert_nonnull(strstr(error->message, "already exists"));
	g_clear_error(&error);
	g_clear_object(&result);

	mock_homeserver_add_response(f.th->mock, "DELETE", ALIAS_PATH("#beef:mock.test"), 200, "{}", NULL, NULL);
	lattice_room_remove_local_address_async(f.room, "#beef:mock.test", NULL, mock_store_result, &result);
	assert_done(&f, &result);
	g_assert_cmpstr(mock_homeserver_last(f.th->mock, ALIAS_PATH("#beef:mock.test"))->method, ==, "DELETE");

	aliases_status = 200;
	aliases_body = "{\"aliases\":[\"#beef:mock.test\",\"junk\",\"#grill:mock.test\"]}";
	mock_homeserver_add_response(f.th->mock, "GET", LIST_PATH, 200, "{\"visibility\":\"public\"}", NULL, NULL);
	lattice_room_load_local_addresses_async(f.room, NULL, mock_store_result, &result);
	mock_await(&result);
	addresses = lattice_room_load_local_addresses_finish(f.room, result, &listed, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(addresses), ==, 2);
	g_assert_cmpstr(addresses[1], ==, "#grill:mock.test");
	g_assert_true(listed);
	g_clear_object(&result);

	mock_homeserver_add_response(f.th->mock, "PUT", LIST_PATH, 200, "{}", NULL, NULL);
	lattice_room_set_listed_async(f.room, TRUE, NULL, mock_store_result, &result);
	assert_done(&f, &result);
	g_assert_nonnull(strstr(last_body(&f, LIST_PATH), "\"visibility\":\"public\""));
	lattice_room_set_listed_async(f.room, FALSE, NULL, mock_store_result, &result);
	assert_done(&f, &result);
	g_assert_nonnull(strstr(last_body(&f, LIST_PATH), "\"visibility\":\"private\""));

	/* a server that does not say */
	aliases_status = 403;
	aliases_body = "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"not in the room\"}";
	lattice_room_load_local_addresses_async(f.room, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_null(lattice_room_load_local_addresses_finish(f.room, result, &listed, &error));
	g_assert_nonnull(error);
	g_assert_false(listed);
	g_clear_object(&result);
	fixture_clear(&f);
}

/* ── the line in the chat ────────────────────────────────────────────── */

#define CHANGE(id, content, prev) \
	"{\"type\":\"m.room.canonical_alias\",\"state_key\":\"\",\"event_id\":\"" id "\",\"sender\":\"" TH_ALICE "\"," \
	"\"origin_server_ts\":5,\"content\":" content ",\"unsigned\":{\"prev_content\":" prev "}}"

static gboolean
has_line(
	GListModel  *rows,
	const gchar *text
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(rows); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(rows, i);
		const gchar *body = lattice_timeline_item_get_body(item);

		if (body != NULL && strstr(body, text) != NULL)
			return TRUE;
	}
	return FALSE;
}

/* Address changes are told without ui.show_hidden_events. */
static void
test_line(void)
{
	Fixture f = { 0 };
	GListModel *rows;

	fixture_init(&f, LEVELS(100));
	g_assert_false(lattice_config_get_boolean(f.config, "ui.show_hidden_events"));
	rows = G_LIST_MODEL(lattice_account_get_timeline(f.account, ROOM_ID));
	g_assert_nonnull(rows);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" ROOM_ID "\":{\"timeline\":{\"events\":["
	             CHANGE("$1", "{\"alias\":\"#dev:mock.test\"}", "{}") ","
	             CHANGE("$2", "{\"alias\":\"#dev:mock.test\",\"alt_aliases\":[\"#b:mock.test\"]}", "{\"alias\":\"#dev:mock.test\"}") ","
	             CHANGE("$3", "{\"alias\":\"#dev:mock.test\",\"alt_aliases\":7}",
	                    "{\"alias\":\"#dev:mock.test\",\"alt_aliases\":[\"#b:mock.test\"]}") ","
	             CHANGE("$4", "{}", "{\"alias\":\"#dev:mock.test\"}") "]}}}}}");
	TH_WAIT_UNTIL(has_line(rows, "removed the main address"));
	g_assert_true(has_line(rows, "set the main address to #dev:mock.test"));
	g_assert_true(has_line(rows, "added the address #b:mock.test"));
	g_assert_true(has_line(rows, "removed the address #b:mock.test"));
	fixture_clear(&f);
}

/* M-x room-address, the way of a terminal: the same calls. */
static void
test_command(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeCommands) commands = NULL;

	fixture_init(&f, LEVELS(100) "," STATE("m.room.canonical_alias", "", "$ca", TH_ALICE,
	             "{\"alias\":\"#grill:mock.test\",\"alt_aliases\":[\"#fat:mock.test\"]}"));
	commands = lattice_commands_new_headless(f.app);
	lattice_commands_set_room_id(commands, ROOM_ID);

	mock_homeserver_add_response(f.th->mock, "PUT", ALIAS_PATH("#beef:mock.test"), 200, "{}", NULL, NULL);
	g_assert_true(lattice_commands_run(commands, "room-address add beef"));
	TH_WAIT_UNTIL(mock_homeserver_count(f.th->mock, ALIAS_PATH("#beef:mock.test")) == 1);
	g_assert_true(lattice_commands_run(commands, "room-address publish beef"));
	TH_WAIT_UNTIL(mock_homeserver_count(f.th->mock, STATE_PATH) == 1);
	g_assert_nonnull(strstr(last_body(&f, STATE_PATH), "\"alias\":\"#grill:mock.test\""));
	g_assert_nonnull(strstr(last_body(&f, STATE_PATH), "[\"#fat:mock.test\",\"#beef:mock.test\"]"));
	g_assert_true(lattice_commands_run(commands, "room-address unpublish #fat"));
	TH_WAIT_UNTIL(mock_homeserver_count(f.th->mock, STATE_PATH) == 2);
	g_assert_null(strstr(last_body(&f, STATE_PATH), "alt_aliases"));
	/* the main address is published too: unpublished like any other */
	g_assert_true(lattice_commands_run(commands, "room-address unpublish grill"));
	TH_WAIT_UNTIL(mock_homeserver_count(f.th->mock, STATE_PATH) == 3);
	g_assert_null(strstr(last_body(&f, STATE_PATH), "grill"));
	g_assert_true(lattice_commands_run(commands, "room-address main none"));
	TH_WAIT_UNTIL(mock_homeserver_count(f.th->mock, STATE_PATH) == 4);
	g_assert_null(strstr(last_body(&f, STATE_PATH), "\"alias\""));
	/* nonsense says so, and sends nothing */
	g_assert_true(lattice_commands_run(commands, "room-address paint beef"));
	g_assert_true(lattice_commands_run(commands, "room-address add no good"));
	g_assert_true(lattice_commands_run(commands, "room-address publish"));
	th_spin(50);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, STATE_PATH), ==, 4);
	g_clear_object(&commands);
	fixture_clear(&f);
}

/* ── media.hidden_rooms ──────────────────────────────────────────────── */

static void
test_media_hidden(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeEventData) data = lattice_event_data_new("$pic", TH_BOB, 1, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_autoptr(LatticeEventData) other = lattice_event_data_new("$two", TH_BOB, 2, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_autoptr(LatticeTimelineModel) model = lattice_timeline_model_new(TH_ALICE);
	g_autoptr(LatticeCommands) commands = lattice_commands_new_headless(app);
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *item;
	LatticeTimelineItem *second;

	lattice_timeline_model_append_event(model, data);
	lattice_timeline_model_append_event(model, other);
	item = lattice_timeline_model_lookup(model, "$pic", NULL);
	second = lattice_timeline_model_lookup(model, "$two", NULL);
	g_assert_true(lattice_app_get_media_shown(app, ROOM_ID, item));
	g_assert_true(lattice_app_set_room_media_hidden(app, ROOM_ID, TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_app_get_room_media_hidden(app, ROOM_ID));
	g_assert_false(lattice_app_get_media_shown(app, ROOM_ID, item));
	/* another room, and no room at all, are not touched */
	g_assert_true(lattice_app_get_media_shown(app, "!other:mock.test", item));
	g_assert_true(lattice_app_get_media_shown(app, NULL, item));

	/* a click shows one, until the room is hidden again */
	lattice_app_show_media(app, ROOM_ID, item);
	g_assert_true(lattice_app_get_media_shown(app, ROOM_ID, item));
	g_assert_false(lattice_app_get_media_shown(app, ROOM_ID, second));
	g_assert_true(lattice_app_set_room_media_hidden(app, ROOM_ID, FALSE, &error));
	g_assert_true(lattice_app_get_media_shown(app, ROOM_ID, second));
	g_assert_true(lattice_app_set_room_media_hidden(app, ROOM_ID, TRUE, &error));
	g_assert_false(lattice_app_get_media_shown(app, ROOM_ID, item));

	g_assert_false(lattice_app_set_room_media_hidden(app, "#not-an-id:mock.test", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);

	/* M-x toggle-room-media */
	lattice_commands_set_room_id(commands, ROOM_ID);
	g_assert_true(lattice_commands_run(commands, "toggle-room-media"));
	g_assert_false(lattice_app_get_room_media_hidden(app, ROOM_ID));
	lattice_io_flush();
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/room-addresses/normalize", test_normalize);
	g_test_add_func("/room-addresses/publish", test_publish);
	g_test_add_func("/room-addresses/denied", test_denied);
	g_test_add_func("/room-addresses/local", test_local);
	g_test_add_func("/room-addresses/line", test_line);
	g_test_add_func("/room-addresses/command", test_command);
	g_test_add_func("/room-addresses/media-hidden", test_media_hidden);
	return g_test_run();
}
