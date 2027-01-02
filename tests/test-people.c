/* test-people.c - the people the user knows, and the field that names one
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

/* The ids of @people, with spaces between. */
static gchar *
ids_of(
	GListModel *people
){
	GString *out = g_string_new(NULL);
	guint i;

	g_assert_nonnull(people);
	for (i = 0; i < g_list_model_get_n_items(people); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(people, i);

		g_string_append_printf(out, "%s%s", i > 0 ? " " : "", lattice_member_get_user_id(member));
	}
	return g_string_free(out, FALSE);
}

static void
add_person(
	GListStore        *store,
	const gchar       *user_id,
	const gchar       *name,
	LatticeMembership  membership
){
	g_autoptr(LatticeMember) member = lattice_member_new(user_id, name, NULL);

	lattice_member_set_room_state(member, membership, 0);
	g_list_store_append(store, member);
}

static GListStore *
some_people(void)
{
	GListStore *store = g_list_store_new(LATTICE_TYPE_MEMBER);

	add_person(store, "@dora:x.org", "Dora Lee", LATTICE_MEMBERSHIP_NONE);
	add_person(store, "@bob:x.org", "Bob Moreno", LATTICE_MEMBERSHIP_NONE);
	add_person(store, "@bobby:y.org", NULL, LATTICE_MEMBERSHIP_NONE);
	add_person(store, "@mary:x.org", "Mary Smith", LATTICE_MEMBERSHIP_NONE);
	add_person(store, "@jacob:x.org", "J\xc3\xa9r\xc3\xb4me", LATTICE_MEMBERSHIP_NONE);
	return store;
}

static void
check_match(
	const gchar *text,
	gint         cursor,
	GListModel  *present,
	guint        max,
	const gchar *want
){
	g_autoptr(GListStore) people = some_people();
	g_autoptr(GListModel) found = lattice_people_match(G_LIST_MODEL(people), text, cursor, present, max);
	g_autofree gchar *got = ids_of(found);

	g_assert_cmpstr(got, ==, want);
}

static void
test_match(void)
{
	g_autoptr(GListStore) present = g_list_store_new(LATTICE_TYPE_MEMBER);
	g_autoptr(GListModel) none = NULL;

	/* an empty field: the likeliest, in their order */
	check_match("", -1, NULL, 2, "@dora:x.org @bob:x.org");
	/* a word of the name, the id, then anywhere in either */
	check_match("bo", -1, NULL, 0, "@bob:x.org @bobby:y.org");
	check_match("ob", -1, NULL, 0, "@bob:x.org @bobby:y.org @jacob:x.org");
	check_match("MOR", -1, NULL, 0, "@bob:x.org");
	check_match("@bo", -1, NULL, 0, "@bob:x.org @bobby:y.org");
	check_match("j\xc3\xa9", -1, NULL, 0, "@jacob:x.org");
	/* a name with a space in it */
	check_match("mary sm", -1, NULL, 0, "@mary:x.org");
	/* the next one of several: after a comma, or after a whole id */
	check_match("@dora:x.org, bo", -1, NULL, 0, "@bob:x.org @bobby:y.org");
	check_match("@dora:x.org bo", -1, NULL, 0, "@bob:x.org @bobby:y.org");
	/* nothing typed yet after the comma: the list stays closed */
	check_match("@dora:x.org, ", -1, NULL, 0, "");
	/* who is named already is not offered twice */
	check_match("@bob:x.org, bo", -1, NULL, 0, "@bobby:y.org");
	check_match("@bob:x.org", -1, NULL, 0, "");
	/* the cursor in the middle */
	check_match("do, @bob:x.org", 2, NULL, 0, "@dora:x.org");
	check_match("nobody", -1, NULL, 0, "");
	/* a cursor past the end is the end */
	check_match("mary", 400, NULL, 0, "@mary:x.org");

	/* in the room, or invited: not offered; who left can be asked again */
	add_person(present, "@bob:x.org", "Bob", LATTICE_MEMBERSHIP_JOIN);
	add_person(present, "@dora:x.org", "Dora", LATTICE_MEMBERSHIP_INVITE);
	add_person(present, "@mary:x.org", "Mary", LATTICE_MEMBERSHIP_LEAVE);
	check_match("", -1, G_LIST_MODEL(present), 0, "@bobby:y.org @mary:x.org @jacob:x.org");

	none = lattice_people_match(NULL, "bo", -1, NULL, 0);
	g_assert_cmpuint(g_list_model_get_n_items(none), ==, 0);
}

static void
check_apply(
	const gchar *text,
	gint         cursor,
	gboolean     many,
	const gchar *want,
	gint         want_cursor
){
	gint at = -1;
	g_autofree gchar *got = lattice_people_apply(text, cursor, "@bob:x.org", many, &at);

	g_assert_cmpstr(got, ==, want);
	g_assert_cmpint(at, ==, want_cursor);
}

static void
test_apply(void)
{
	check_apply("bo", -1, FALSE, "@bob:x.org", 10);
	check_apply("bo", -1, TRUE, "@bob:x.org, ", 12);
	check_apply("", -1, TRUE, "@bob:x.org, ", 12);
	check_apply("@dora:x.org, bob mo", -1, TRUE, "@dora:x.org, @bob:x.org, ", 25);
	check_apply("@dora:x.org bo", -1, TRUE, "@dora:x.org @bob:x.org, ", 24);
	/* in the middle: what follows stays, the rest of the word does not */
	check_apply("bob, @dora:x.org", 2, TRUE, "@bob:x.org, @dora:x.org", 12);
	/* cursors are characters */
	check_apply("j\xc3\xa9r\xc3\xb4", 4, TRUE, "@bob:x.org, ", 12);
}

static void
test_split_and_complete(void)
{
	g_auto(GStrv) ids = lattice_people_split(" @a:x.org,@b:x.org , \t@c:x.org\n,,");
	g_auto(GStrv) none = lattice_people_split(NULL);
	g_autofree gchar *joined = g_strjoinv("|", ids);

	g_assert_cmpstr(joined, ==, "@a:x.org|@b:x.org|@c:x.org");
	g_assert_cmpuint(g_strv_length(none), ==, 0);
	/* Return is the dialog's for these */
	g_assert_true(lattice_people_is_complete("", -1));
	g_assert_true(lattice_people_is_complete("@bob:x", -1));
	g_assert_true(lattice_people_is_complete("@a:x.org, ", -1));
	g_assert_false(lattice_people_is_complete("bo", -1));
	g_assert_false(lattice_people_is_complete("@bob", -1));
	g_assert_false(lattice_people_is_complete("@bob:", -1));
	g_assert_false(lattice_people_is_complete("@a:x.org, bo", -1));
}

/* ── from an account ─────────────────────────────────────────────────── */

#define MEMBER(id, name, membership) \
	"{\"type\":\"m.room.member\",\"state_key\":\"" id "\",\"event_id\":\"$" id membership "\",\"sender\":\"" id "\"," \
	"\"origin_server_ts\":1,\"content\":{\"membership\":\"" membership "\",\"displayname\":\"" name "\"}}"
#define ROOM(id, members) "\"" id "\":{\"state\":{\"events\":[" members "]},\"timeline\":{\"events\":[]}}"

/* alice: a direct chat with dora, two rooms with bob, one of them with
 * carol, mallory (ignored), and gus, who left; and a stranger's invitation */
static const gchar sync_body[] =
	"{\"next_batch\":\"s1\",\"account_data\":{\"events\":["
	"{\"type\":\"m.direct\",\"content\":{\"@dora:mock.test\":[\"!dm:mock.test\"],\"@old:mock.test\":[\"!left:mock.test\"],"
	"\"not an id\":[\"!dm:mock.test\"]}},"
	"{\"type\":\"m.ignored_user_list\",\"content\":{\"ignored_users\":{\"@mallory:mock.test\":{}}}}]},"
	"\"rooms\":{\"join\":{"
	ROOM("!dm:mock.test", MEMBER("@alice:mock.test", "Alice", "join") "," MEMBER("@dora:mock.test", "Dora", "join")) ","
	ROOM("!big:mock.test", MEMBER("@alice:mock.test", "Alice", "join") "," MEMBER("@bob:mock.test", "Boss", "join") ","
	     MEMBER("@carol:mock.test", "Carol\\u202e\\nX", "join") "," MEMBER("@mallory:mock.test", "Mallory", "join") ","
	     MEMBER("@gus:mock.test", "Gus", "leave")) ","
	ROOM("!small:mock.test", MEMBER("@alice:mock.test", "Alice", "join") "," MEMBER("@bob:mock.test", "Bob", "join"))
	"},\"invite\":{\"!spam:mock.test\":{\"invite_state\":{\"events\":["
	"{\"type\":\"m.room.member\",\"state_key\":\"@spammer:mock.test\",\"sender\":\"@spammer:mock.test\","
	"\"content\":{\"membership\":\"join\",\"displayname\":\"Spammer\"}},"
	"{\"type\":\"m.room.member\",\"state_key\":\"@alice:mock.test\",\"sender\":\"@spammer:mock.test\","
	"\"content\":{\"membership\":\"invite\"}}]}}}}}";

static void
test_account(void)
{
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(LatticeAccount) other = NULL;
	g_autoptr(GListModel) people = NULL;
	g_autoptr(LatticeMember) carol = NULL;
	g_autoptr(LatticeMember) bob = NULL;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = th_fresh_dir();
	g_autofree gchar *ids = NULL;
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	ThServer *th = th_server_new(FALSE);
	GAsyncResult *result = NULL;
	GListModel *live;
	guint posts;

	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	/* nobody signed in: an empty list, not an error */
	live = lattice_app_get_people(app);
	g_assert_cmpuint(g_list_model_get_n_items(live), ==, 0);

	th_push_sync(th, TH_ALICE_TOKEN, sync_body);
	account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(g_list_model_get_n_items(G_LIST_MODEL(lattice_account_get_rooms(account))) >= 4);

	posts = mock_homeserver_count(th->mock, "/user_directory");
	lattice_account_list_people_async(account, NULL, mock_store_result, &result);
	mock_await(&result);
	people = lattice_account_list_people_finish(account, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	/* the direct chat, then who shares two rooms, then one; not alice, not
	 * the ignored, not who left, not who only invited */
	ids = ids_of(people);
	g_assert_cmpstr(ids, ==, "@dora:mock.test @bob:mock.test @carol:mock.test");
	g_assert_cmpuint(mock_homeserver_count(th->mock, "/user_directory"), ==, posts);
	/* the smaller room's name; a stranger's without its line break and direction override */
	bob = g_list_model_get_item(people, 1);
	g_assert_cmpstr(lattice_member_get_display_name(bob), ==, "Bob");
	carol = g_list_model_get_item(people, 2);
	g_assert_cmpstr(lattice_member_get_display_name(carol), ==, "CarolX");

	/* a listing given up */
	lattice_account_list_people_async(account, cancel, mock_store_result, &result);
	g_cancellable_cancel(cancel);
	mock_await(&result);
	g_assert_null(lattice_account_list_people_finish(account, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_clear_object(&result);

	/* the app's list is the same object, and fills by itself */
	g_assert_true(lattice_app_get_people(app) == live);
	TH_WAIT_UNTIL(g_list_model_get_n_items(live) == 3);

	/* another account active: these are not its people */
	other = th_login(th, manager, TH_BOB, "battery staple", TH_BOB_TOKEN);
	g_assert_true(lattice_account_manager_set_active(manager, TH_BOB, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(live), ==, 0);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&account);
	g_clear_object(&other);
	g_clear_object(&app);
	th_catch_up();
	th_server_free(th);
}

/* ── what another app shares ─────────────────────────────────────────── */

#define SENT(sender, type, id, ts) \
	"{\"type\":\"" type "\",\"event_id\":\"" id "\",\"sender\":\"" sender "\",\"origin_server_ts\":" ts "," \
	"\"content\":{\"msgtype\":\"m.text\",\"body\":\"x\"}}"
#define TALK(id, events) \
	"\"" id "\":{\"state\":{\"events\":[" MEMBER("@alice:mock.test", "Alice", "join") "]}," \
	"\"timeline\":{\"events\":[" events "]}}"

static gchar *
room_ids_of(
	GListModel *rooms
){
	GString *out = g_string_new(NULL);
	guint i;

	g_assert_nonnull(rooms);
	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(rooms, i);

		g_string_append_printf(out, "%s%s", i > 0 ? " " : "", lattice_room_list_item_get_room_id(room));
	}
	return g_string_free(out, FALSE);
}

static gchar *
share_rooms(
	LatticeApp *app,
	guint       max
){
	g_autoptr(GListModel) rooms = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	lattice_app_list_share_rooms_async(app, max, NULL, mock_store_result, &result);
	mock_await(&result);
	rooms = lattice_app_list_share_rooms_finish(app, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	return room_ids_of(rooms);
}

static void
test_share_rooms(void)
{
	static const gchar body[] =
		"{\"next_batch\":\"s1\",\"rooms\":{\"join\":{"
		TALK("!quiet:mock.test", SENT("@bob:mock.test", "m.room.message", "$q", "1000")) ","
		TALK("!loud:mock.test", SENT("@bob:mock.test", "m.room.message", "$l", "9000")) ","
		TALK("!first:mock.test", SENT("@alice:mock.test", "m.room.message", "$f", "2000") ","
		     SENT("@bob:mock.test", "m.room.message", "$g", "8000")) ","
		TALK("!second:mock.test", SENT("@alice:mock.test", "m.sticker", "$s", "3000")) ","
		TALK("!voted:mock.test", SENT("@alice:mock.test", "m.reaction", "$v", "4000"))
		"},\"invite\":{\"!spam:mock.test\":{\"invite_state\":{\"events\":["
		"{\"type\":\"m.room.member\",\"state_key\":\"@alice:mock.test\",\"sender\":\"@spammer:mock.test\","
		"\"content\":{\"membership\":\"invite\"}}]}}}}}";
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = th_fresh_dir();
	g_autofree gchar *none = NULL;
	g_autofree gchar *all = NULL;
	g_autofree gchar *two = NULL;
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	ThServer *th = th_server_new(FALSE);
	GAsyncResult *result = NULL;

	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	none = share_rooms(app, 0);
	g_assert_cmpstr(none, ==, "");

	th_push_sync(th, TH_ALICE_TOKEN, body);
	account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(g_list_model_get_n_items(G_LIST_MODEL(lattice_account_get_rooms(account))) >= 6);
	/* the index is filled on its own thread */
	TH_WAIT_UNTIL((g_free(two), two = share_rooms(app, 2),
	               g_strcmp0(two, "!second:mock.test !first:mock.test") == 0));
	/* then the latest activity; a reaction is no message, the invitation no room */
	all = share_rooms(app, 0);
	g_assert_true(g_str_has_prefix(all, "!second:mock.test !first:mock.test !loud:mock.test "));
	g_assert_nonnull(strstr(all, "!quiet:mock.test"));
	g_assert_nonnull(strstr(all, "!voted:mock.test"));
	g_assert_null(strstr(all, "!spam:mock.test"));

	lattice_app_list_share_rooms_async(app, 0, cancel, mock_store_result, &result);
	g_cancellable_cancel(cancel);
	mock_await(&result);
	g_assert_null(lattice_app_list_share_rooms_finish(app, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_object(&result);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&account);
	g_clear_object(&app);
	th_catch_up();
	th_server_free(th);
}

static void
check_shared(
	const gchar *draft,
	const gchar *subject,
	const gchar *text,
	const gchar *want
){
	g_autofree gchar *got = lattice_app_merge_shared_text(draft, subject, text);

	g_assert_cmpstr(got, ==, want);
}

static void
test_shared_text(void)
{
	check_shared(NULL, NULL, "https://example.org", "https://example.org");
	check_shared("", "A page", "https://example.org\n", "https://example.org");
	check_shared(NULL, "A page", NULL, "A page");
	check_shared(NULL, NULL, NULL, "");
	/* what was being written stays */
	check_shared("look:", NULL, "https://example.org", "look:\nhttps://example.org");
	check_shared("look:\n", NULL, "x", "look:\nx");
	check_shared("look:", NULL, " \n", "look:");
	/* never a command, also not one after spaces */
	check_shared(NULL, NULL, "/leave", "//leave");
	check_shared(NULL, NULL, " \n/leave", "//leave");
	/* nor after a draft of nothing but spaces, which goes */
	check_shared(" \n", NULL, "/leave", "//leave");
	check_shared("  ", NULL, "x", "x");
	check_shared("a", NULL, "/leave", "a\n/leave");
	check_shared(NULL, NULL, "a\xff", "a\xef\xbf\xbd");
}

/* ── the composer ────────────────────────────────────────────────────── */

/* Whether typing @text in @controller's composer offers @user_id. */
static gboolean
offers(
	LatticeChatController     *controller,
	LatticeComposerCompletion *completion,
	const gchar               *text,
	const gchar               *user_id
){
	g_autoptr(GListModel) items = lattice_chat_controller_complete(controller, completion, text, -1, 0);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(items); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(items, i);

		if (g_strcmp0(lattice_completion_item_get_replacement(item), user_id) == 0)
			return TRUE;
	}
	return FALSE;
}

static void
test_commands(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeComposerCompletion) completion = lattice_composer_completion_new();
	LatticeChatController *controller;
	GListModel *people;
	guint i;

	lattice_app_activate_demo(app);
	people = lattice_app_get_people(app);
	g_assert_cmpuint(g_list_model_get_n_items(people), >, 2);
	for (i = 0; i < g_list_model_get_n_items(people); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(people, i);

		g_assert_cmpstr(lattice_member_get_user_id(member), !=, LATTICE_DEMO_OWN_USER_ID);
	}

	/* a direct chat with Alice: Carol is not in it */
	controller = lattice_app_get_chat_controller(app, "!dm-alice:lattice.demo");
	g_assert_nonnull(controller);
	lattice_chat_controller_update_completion(controller, completion);
	lattice_composer_completion_set_members(completion, lattice_app_get_members(app, "!dm-alice:lattice.demo"));
	g_assert_true(offers(controller, completion, "/invite @car", "@carol:lattice.demo"));
	g_assert_true(offers(controller, completion, "/dm @car", "@carol:lattice.demo"));
	g_assert_true(offers(controller, completion, "/dm @ali", "@alice:lattice.demo"));
	/* she is here already */
	g_assert_false(offers(controller, completion, "/invite @ali", "@alice:lattice.demo"));
	/* a mention is of somebody in the room */
	g_assert_false(offers(controller, completion, "hello @car", "@carol:lattice.demo"));
	g_assert_true(offers(controller, completion, "hello @ali", "@alice:lattice.demo"));
	g_assert_false(offers(controller, completion, "/me @car", "@carol:lattice.demo"));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/people/match", test_match);
	g_test_add_func("/people/apply", test_apply);
	g_test_add_func("/people/split-and-complete", test_split_and_complete);
	g_test_add_func("/people/account", test_account);
	g_test_add_func("/people/commands", test_commands);
	g_test_add_func("/share/rooms", test_share_rooms);
	g_test_add_func("/share/text", test_shared_text);
	return g_test_run();
}
