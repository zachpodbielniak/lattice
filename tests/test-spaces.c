/* test-spaces.c - spaces: room list filtering, the hierarchy, children
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The room list's space filter (nested spaces, unread totals, the spaces
 * a sidebar offers), the hierarchy parser against hostile input, the
 * account's hierarchy request and joining with `via`, and adding and
 * removing a space's rooms (request shapes, the power refusal), against
 * the in-process mock homeserver (lattice-test-homeserver.h) with
 * tests/fixtures/spaces-sync.json.  The demo's spaces are checked too.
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
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

/* ── the room list's space filter (no server) ────────────────────────── */

static void
add_room(
	LatticeRoomListModel *model,
	const gchar          *id,
	LatticeRoomFlags      flags,
	const gchar          *space,
	guint                 unread
){
	g_autoptr(LatticeRoomData) data = lattice_room_data_new(id, id);
	const gchar *spaces[] = { space, NULL };

	lattice_room_data_set_flags(data, flags);
	if (space != NULL)
		lattice_room_data_set_spaces(data, spaces);
	lattice_room_data_set_counts(data, unread, 0);
	lattice_room_list_model_update_room(model, data);
}

static void
count_signal(
	guint *count
){
	(*count)++;
}

/*
 * The list hides spaces, so a new one, a renamed one and one that was left
 * are told of by ::spaces-changed, as is a room put into a space.
 */
static void
test_spaces_changed(void)
{
	g_autoptr(LatticeRoomListModel) model = lattice_room_list_model_new();
	guint changed = 0;
	guint items = 0;

	add_room(model, "!a", LATTICE_ROOM_FLAGS_NONE, NULL, 0);
	g_signal_connect_swapped(model, "spaces-changed", G_CALLBACK(count_signal), &changed);
	g_signal_connect_swapped(model, "items-changed", G_CALLBACK(count_signal), &items);
	add_room(model, "!top", LATTICE_ROOM_FLAGS_SPACE, NULL, 0);
	g_assert_cmpuint(items, ==, 0);
	g_assert_cmpuint(changed, ==, 1);
	/* the same again, and a room without a space: nothing about spaces */
	add_room(model, "!top", LATTICE_ROOM_FLAGS_SPACE, NULL, 0);
	add_room(model, "!b", LATTICE_ROOM_FLAGS_NONE, NULL, 0);
	add_room(model, "!a", LATTICE_ROOM_FLAGS_NONE, NULL, 4);
	g_assert_cmpuint(changed, ==, 1);
	/* into the space, and out */
	add_room(model, "!a", LATTICE_ROOM_FLAGS_NONE, "!top", 4);
	g_assert_cmpuint(changed, ==, 2);
	add_room(model, "!a", LATTICE_ROOM_FLAGS_NONE, NULL, 4);
	g_assert_cmpuint(changed, ==, 3);
	/* left */
	g_assert_true(lattice_room_list_model_remove_room(model, "!b"));
	g_assert_cmpuint(changed, ==, 3);
	g_assert_true(lattice_room_list_model_remove_room(model, "!top"));
	g_assert_cmpuint(changed, ==, 4);
}

static void
test_filter_nested(void)
{
	g_autoptr(LatticeRoomListModel) model = lattice_room_list_model_new();
	g_autoptr(GListModel) spaces = NULL;
	g_autoptr(GListModel) direct = NULL;
	g_autoptr(GListModel) all = NULL;

	add_room(model, "!top", LATTICE_ROOM_FLAGS_SPACE, NULL, 0);
	add_room(model, "!sub", LATTICE_ROOM_FLAGS_SPACE, "!top", 0);
	add_room(model, "!a", LATTICE_ROOM_FLAGS_NONE, "!top", 2);
	add_room(model, "!b", LATTICE_ROOM_FLAGS_NONE, "!sub", 3);
	add_room(model, "!c", LATTICE_ROOM_FLAGS_NONE, NULL, 7);
	/* a cycle must not hang the filter */
	add_room(model, "!loop1", LATTICE_ROOM_FLAGS_SPACE, "!loop2", 0);
	add_room(model, "!loop2", LATTICE_ROOM_FLAGS_SPACE, "!loop1", 0);
	/* an unknown "space" pulls nothing in */
	add_room(model, "!d", LATTICE_ROOM_FLAGS_NONE, "!stranger", 1);

	lattice_room_list_model_set_space(model, "!top");
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 2); /* !a, !b (spaces hidden) */
	g_assert_true(lattice_room_list_model_room_in_space(model, "!b", "!top"));
	g_assert_false(lattice_room_list_model_room_in_space(model, "!c", "!top"));
	g_assert_false(lattice_room_list_model_room_in_space(model, "!d", "!top"));
	g_assert_false(lattice_room_list_model_room_in_space(model, "!loop1", "!top"));
	lattice_room_list_model_set_space(model, "!sub");
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 1);
	lattice_room_list_model_set_space(model, NULL);

	g_assert_cmpuint(lattice_room_list_model_get_space_unread(model, "!top"), ==, 5);
	g_assert_cmpuint(lattice_room_list_model_get_space_unread(model, "!sub"), ==, 3);
	g_assert_cmpuint(lattice_room_list_model_get_space_unread(model, NULL), ==, 13);

	spaces = lattice_room_list_model_list_spaces(model);
	g_assert_cmpuint(g_list_model_get_n_items(spaces), ==, 4);
	direct = lattice_room_list_model_list_in_space(model, "!top", TRUE);
	g_assert_cmpuint(g_list_model_get_n_items(direct), ==, 2); /* !a, !sub */
	all = lattice_room_list_model_list_in_space(model, "!top", FALSE);
	g_assert_cmpuint(g_list_model_get_n_items(all), ==, 3); /* !a, !sub, !b */
}

/* A room or space with several parents. */
static void
add_room_in(
	LatticeRoomListModel *model,
	const gchar          *id,
	LatticeRoomFlags      flags,
	gchar               **spaces
){
	g_autoptr(LatticeRoomData) data = lattice_room_data_new(id, id);

	lattice_room_data_set_flags(data, flags);
	lattice_room_data_set_spaces(data, (const gchar * const *)spaces);
	lattice_room_data_set_counts(data, 1, 0);
	lattice_room_list_model_update_room(model, data);
}

/*
 * Forty spaces that all name each other as parents (a stranger's
 * invitations can say so): a walk without a record of where it has been
 * takes 39^8 steps for one question and never ends here.  Invited
 * spaces take no part at all; joined ones are walked once each.
 */
static void
test_filter_mesh(void)
{
	const LatticeRoomFlags kinds[] = {
		LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_INVITE,
		LATTICE_ROOM_FLAGS_SPACE
	};
	guint k;

	for (k = 0; k < G_N_ELEMENTS(kinds); k++)
	{
		g_autoptr(LatticeRoomListModel) model = lattice_room_list_model_new();
		g_autoptr(GListModel) list = NULL;
		g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
		guint i;

		for (i = 0; i < 40; i++)
			g_ptr_array_add(ids, g_strdup_printf("!mesh%u", i));
		g_ptr_array_add(ids, NULL);
		add_room(model, "!joined", LATTICE_ROOM_FLAGS_SPACE, NULL, 0);
		add_room(model, "!home", LATTICE_ROOM_FLAGS_NONE, "!joined", 2);
		for (i = 0; i < 40; i++)
			add_room_in(model, ids->pdata[i], kinds[k], (gchar **)ids->pdata);
		add_room_in(model, "!room", LATTICE_ROOM_FLAGS_NONE, (gchar **)ids->pdata);

		lattice_room_list_model_set_space(model, "!joined");
		g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 1);
		g_assert_cmpuint(lattice_room_list_model_get_space_unread(model, "!joined"), ==, 2);
		list = lattice_room_list_model_list_in_space(model, "!joined", FALSE);
		g_assert_cmpuint(g_list_model_get_n_items(list), ==, 1);
		g_assert_false(lattice_room_list_model_room_in_space(model, "!room", "!joined"));
		g_assert_true(lattice_room_list_model_room_in_space(model, "!room", "!mesh39"));
	}
}

/*
 * An invited space that says it belongs to a joined one shows there
 * itself, but carries nothing in; once joined it does.  Eight levels of
 * sub-spaces are followed, the ninth is not.
 */
static void
test_filter_invited(void)
{
	g_autoptr(LatticeRoomListModel) model = lattice_room_list_model_new();
	guint i;

	add_room(model, "!top", LATTICE_ROOM_FLAGS_SPACE, NULL, 0);
	add_room(model, "!inv", LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_INVITE, "!top", 0);
	add_room(model, "!r", LATTICE_ROOM_FLAGS_NONE, "!inv", 4);
	g_assert_true(lattice_room_list_model_room_in_space(model, "!inv", "!top"));
	g_assert_false(lattice_room_list_model_room_in_space(model, "!r", "!top"));
	g_assert_cmpuint(lattice_room_list_model_get_space_unread(model, "!top"), ==, 0);
	/* what was worked out before does not outlive the change */
	add_room(model, "!inv", LATTICE_ROOM_FLAGS_SPACE, "!top", 0);
	g_assert_true(lattice_room_list_model_room_in_space(model, "!r", "!top"));
	g_assert_cmpuint(lattice_room_list_model_get_space_unread(model, "!top"), ==, 4);
	g_assert_true(lattice_room_list_model_remove_room(model, "!inv"));
	g_assert_false(lattice_room_list_model_room_in_space(model, "!r", "!top"));

	add_room(model, "!l0", LATTICE_ROOM_FLAGS_SPACE, NULL, 0);
	for (i = 1; i <= 9; i++)
	{
		g_autofree gchar *id = g_strdup_printf("!l%u", i);
		g_autofree gchar *up = g_strdup_printf("!l%u", i - 1);
		g_autofree gchar *in = g_strdup_printf("!in%u", i);

		add_room(model, id, LATTICE_ROOM_FLAGS_SPACE, up, 0);
		add_room(model, in, LATTICE_ROOM_FLAGS_NONE, id, 0);
	}
	g_assert_true(lattice_room_list_model_room_in_space(model, "!in8", "!l0"));
	g_assert_false(lattice_room_list_model_room_in_space(model, "!in9", "!l0"));
}

static void
test_demo_spaces(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	LatticeRoomListModel *rooms;
	g_autoptr(GListModel) spaces = NULL;
	g_autoptr(GListModel) children = NULL;
	GAsyncResult *result;
	g_autoptr(GError) error = NULL;
	guint i;
	gboolean extra;

	lattice_app_activate_demo(app);
	rooms = lattice_app_get_rooms(app);
	spaces = lattice_room_list_model_list_spaces(rooms);
	g_assert_cmpuint(g_list_model_get_n_items(spaces), ==, 3);
	/* Matrix HQ is in the Upstream sub-space of the project */
	g_assert_true(lattice_room_list_model_room_in_space(rooms, "!hq:matrix.org", LATTICE_DEMO_SPACE_PROJECT));
	g_assert_false(lattice_room_list_model_room_in_space(rooms, "!hq:matrix.org", LATTICE_DEMO_SPACE_FRIENDS));

	result = NULL;
	lattice_app_get_space_hierarchy_async(app, LATTICE_DEMO_SPACE_PROJECT, NULL, 0, NULL, mock_store_result, &result);
	mock_await(&result);
	children = lattice_app_get_space_hierarchy_finish(app, result, NULL, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	extra = FALSE;
	for (i = 0; i < g_list_model_get_n_items(children); i++)
	{
		g_autoptr(LatticeSpaceChild) child = g_list_model_get_item(children, i);

		if (g_strcmp0(lattice_space_child_get_room_id(child), "!offtopic:lattice.demo") == 0)
		{
			extra = TRUE;
			g_assert_false(lattice_space_child_get_joined(child));
			g_assert_true(lattice_space_child_get_suggested(child));
		}
	}
	g_assert_true(extra);
	g_assert_cmpuint(g_list_model_get_n_items(children), ==, 4); /* dev, releases, upstream, off-topic */
}

/* ── the hierarchy parser (hostile input) ────────────────────────────── */

static const gchar hostile_hierarchy[] =
	"{\"rooms\":["
	" {\"room_id\":\"!space:mock.test\",\"name\":\"Space\",\"room_type\":\"m.space\",\"num_joined_members\":3,"
	"  \"children_state\":["
	"   {\"type\":\"m.space.child\",\"state_key\":\"!a:mock.test\",\"content\":{\"via\":[\"mock.test\",\"bad server!\","
	"     \"other.test:8448\"],\"suggested\":true}},"
	"   {\"type\":\"m.space.child\",\"state_key\":\"!removed:mock.test\",\"content\":{}},"
	"   {\"type\":\"m.space.child\",\"state_key\":\"not-a-room\",\"content\":{\"via\":[\"x.test\"]}},"
	"   {\"type\":\"m.room.name\",\"state_key\":\"!b:mock.test\",\"content\":{\"via\":[\"x.test\"]}},"
	"   42]},"
	" {\"room_id\":\"!a:mock.test\",\"name\":\"Evil\\u0007\\u202e name\\nsecond line\",\"topic\":5,"
	"  \"avatar_url\":\"https://evil.example/pixel.png\",\"canonical_alias\":\"not an alias\","
	"  \"num_joined_members\":-4,\"join_rule\":\"knock\",\"world_readable\":\"yes\"},"
	" {\"room_id\":\"!a:mock.test\",\"name\":\"duplicate\"},"
	" {\"room_id\":\"garbage\"},"
	" \"string\","
	" {\"room_id\":\"!sub:other.test\",\"room_type\":\"m.space\",\"avatar_url\":\"mxc://other.test/abc\","
	"  \"canonical_alias\":\"#sub:other.test\",\"num_joined_members\":12,\"join_rule\":\"public\"}"
	"],\"next_batch\":\"next\\u0001token\"}";

/*
 * "Mark all as read": a space clears its own rooms (its sub-spaces'
 * included) and no other; with no space, every room.  Spaces and
 * invitations are not counted.
 */
static void
test_mark_all_read(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	LatticeRoomListModel *rooms;
	LatticeRoomListItem *hq;
	LatticeRoomListItem *weekend;
	guint marked;

	lattice_app_activate_demo(app);
	rooms = lattice_app_get_rooms(app);
	hq = lattice_room_list_model_lookup(rooms, "!hq:matrix.org");
	weekend = lattice_room_list_model_lookup(rooms, "!weekend:lattice.demo");
	g_assert_nonnull(hq);
	g_assert_nonnull(weekend);
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(hq) + lattice_room_list_item_get_highlight_count(hq),
	                 >, 0);
	g_assert_cmpuint(lattice_room_list_model_get_space_unread(rooms, LATTICE_DEMO_SPACE_PROJECT), >, 0);

	/* the project space: Matrix HQ (in its Upstream sub-space) is read,
	 * the friends' rooms are not */
	g_assert_false(lattice_room_list_model_room_in_space(rooms, "!weekend:lattice.demo", LATTICE_DEMO_SPACE_PROJECT));
	marked = lattice_app_mark_all_read(app, LATTICE_DEMO_SPACE_PROJECT);
	g_assert_cmpuint(marked, >, 0);
	hq = lattice_room_list_model_lookup(rooms, "!hq:matrix.org");
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(hq), ==, 0);
	g_assert_cmpuint(lattice_room_list_item_get_highlight_count(hq), ==, 0);
	g_assert_cmpuint(lattice_room_list_model_get_space_unread(rooms, LATTICE_DEMO_SPACE_PROJECT), ==, 0);

	/* again: nothing left there */
	g_assert_cmpuint(lattice_app_mark_all_read(app, LATTICE_DEMO_SPACE_PROJECT), ==, 0);

	/* every room */
	g_assert_cmpuint(lattice_room_list_model_get_total_unread(rooms), >, 0);
	g_assert_cmpuint(lattice_app_mark_all_read(app, NULL), >, 0);
	g_assert_cmpuint(lattice_room_list_model_get_total_unread(rooms), ==, 0);

	/* a space nobody has: nothing */
	g_assert_cmpuint(lattice_app_mark_all_read(app, "!nowhere:example.org"), ==, 0);
}

static void
test_hierarchy_parse(void)
{
	g_autoptr(GListModel) children = NULL;
	g_autoptr(LatticeSpaceChild) a = NULL;
	g_autoptr(LatticeSpaceChild) sub = NULL;
	g_autofree gchar *next = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) error = NULL;
	const gchar * const *via;

	children = lattice_space_hierarchy_parse(hostile_hierarchy, "!space:mock.test", &next, &error);
	g_assert_no_error(error);
	g_assert_null(next); /* a control character: dropped */
	g_assert_cmpuint(g_list_model_get_n_items(children), ==, 2);
	a = g_list_model_get_item(children, 0);
	g_assert_cmpstr(lattice_space_child_get_room_id(a), ==, "!a:mock.test");
	g_assert_null(strchr(lattice_space_child_get_name(a), '\n'));
	g_assert_null(strchr(lattice_space_child_get_name(a), '\a'));
	g_assert_null(strstr(lattice_space_child_get_name(a), "\xe2\x80\xae"));
	g_assert_null(lattice_space_child_get_topic(a));
	g_assert_null(lattice_space_child_get_avatar_mxc(a));
	g_assert_null(lattice_space_child_get_canonical_alias(a));
	g_assert_cmpuint(lattice_space_child_get_member_count(a), ==, 0);
	g_assert_cmpint(lattice_space_child_get_join_rule(a), ==, LATTICE_JOIN_RULE_KNOCK);
	g_assert_false(lattice_space_child_get_world_readable(a));
	g_assert_true(lattice_space_child_get_suggested(a));
	g_assert_cmpstr(lattice_space_child_get_parent_id(a), ==, "!space:mock.test");
	via = lattice_space_child_get_via(a);
	g_assert_cmpuint(g_strv_length((gchar **)via), ==, 2);
	g_assert_cmpstr(via[0], ==, "mock.test");
	g_assert_cmpstr(via[1], ==, "other.test:8448");
	line = lattice_space_child_describe(a);
	g_assert_nonnull(strstr(line, "ask to join"));

	sub = g_list_model_get_item(children, 1);
	g_assert_true(lattice_space_child_get_is_space(sub));
	g_assert_cmpstr(lattice_space_child_get_avatar_mxc(sub), ==, "mxc://other.test/abc");
	g_assert_cmpuint(lattice_space_child_get_member_count(sub), ==, 12);
	/* not linked by anything on the page: its own server */
	g_assert_cmpstr(lattice_space_child_get_via(sub)[0], ==, "other.test");

	/* negative input */
	g_assert_null(lattice_space_hierarchy_parse("not json", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_space_hierarchy_parse("[1,2]", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_space_hierarchy_parse("{\"rooms\":{}}", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_space_hierarchy_parse(NULL, NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* ── against the mock ────────────────────────────────────────────────── */

static void
test_bridge_spaces(
	Fixture       *f,
	gconstpointer  data
){
	LatticeRoomListModel *rooms;
	LatticeRoom *space;
	g_auto(GStrv) children = NULL;

	(void)data;
	rooms = lattice_account_get_rooms(f->account);
	g_assert_true(lattice_room_list_model_room_in_space(rooms, "!child:mock.test", "!space:mock.test"));
	/* !deep is in !sub, which is in !space */
	g_assert_true(lattice_room_list_model_room_in_space(rooms, "!deep:mock.test", "!space:mock.test"));
	g_assert_false(lattice_room_list_model_room_in_space(rooms, "!old:mock.test", "!space:mock.test"));
	lattice_room_list_model_set_space(rooms, "!space:mock.test");
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(rooms)), ==, 2);
	lattice_room_list_model_set_space(rooms, NULL);

	space = th_room(f->account, "!space:mock.test");
	g_assert_true(lattice_room_get_is_space(space));
	children = lattice_room_get_space_children(space);
	g_assert_true(g_strv_contains((const gchar * const *)children, "!child:mock.test"));
	g_assert_true(g_strv_contains((const gchar * const *)children, "!sub:mock.test"));
	g_assert_true(lattice_room_can(space, LATTICE_ROOM_PERMISSION_MANAGE_SPACE));
	g_assert_false(lattice_room_can(th_room(f->account, "!sub:mock.test"),
	                                LATTICE_ROOM_PERMISSION_MANAGE_SPACE));
	g_assert_false(lattice_room_can(th_room(f->account, "!child:mock.test"),
	                                LATTICE_ROOM_PERMISSION_MANAGE_SPACE));
}

static void
test_hierarchy_account(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GListModel) children = NULL;
	g_autoptr(LatticeSpaceChild) joined = NULL;
	g_autoptr(LatticeSpaceChild) other = NULL;
	g_autofree gchar *next = NULL;
	g_autofree gchar *room_id = NULL;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	GAsyncResult *result;

	(void)data;
	mock_homeserver_add_response(f->th->mock, "GET", "/_matrix/client/v1/rooms/!space:mock.test/hierarchy", 200,
	                             "{\"rooms\":["
	                             "{\"room_id\":\"!space:mock.test\",\"room_type\":\"m.space\",\"children_state\":["
	                             "{\"type\":\"m.space.child\",\"state_key\":\"!child:mock.test\","
	                             "\"content\":{\"via\":[\"mock.test\"]}},"
	                             "{\"type\":\"m.space.child\",\"state_key\":\"!far:remote.test\","
	                             "\"content\":{\"via\":[\"remote.test\",\"mirror.test\"]}}]},"
	                             "{\"room_id\":\"!child:mock.test\",\"name\":\"Child Room\",\"num_joined_members\":2},"
	                             "{\"room_id\":\"!far:remote.test\",\"name\":\"Far Away\",\"num_joined_members\":90,"
	                             "\"join_rule\":\"public\"}],\"next_batch\":\"page2\"}", NULL, NULL);

	result = NULL;
	lattice_account_get_space_hierarchy_async(f->account, "!space:mock.test", "page1", 20, NULL, mock_store_result,
	                                          &result);
	mock_await(&result);
	children = lattice_account_get_space_hierarchy_finish(f->account, result, &next, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	request = th_last_prefix(f->th, "GET", "/_matrix/client/v1/rooms/!space:mock.test/hierarchy");
	g_assert_nonnull(request);
	g_assert_nonnull(strstr(request->query, "from=page1"));
	g_assert_nonnull(strstr(request->query, "limit=20"));
	g_assert_cmpstr(next, ==, "page2");
	g_assert_cmpuint(g_list_model_get_n_items(children), ==, 2);
	joined = g_list_model_get_item(children, 0);
	g_assert_true(lattice_space_child_get_joined(joined));
	other = g_list_model_get_item(children, 1);
	g_assert_false(lattice_space_child_get_joined(other));

	/* joining from the hierarchy passes the via servers */
	result = NULL;
	lattice_account_join_room_via_async(f->account, lattice_space_child_get_room_id(other),
	                                    lattice_space_child_get_via(other), NULL, mock_store_result, &result);
	mock_await(&result);
	room_id = lattice_account_room_finish(f->account, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpstr(room_id, ==, "!joined:mock.test");
	request = th_last_prefix(f->th, "POST", "/_matrix/client/v3/join/");
	g_assert_nonnull(request);
	g_assert_cmpstr(request->path, ==, "/_matrix/client/v3/join/!far:remote.test");
	g_assert_nonnull(strstr(request->query, "remote.test"));
	g_assert_nonnull(strstr(request->query, "mirror.test"));

	/* refused before any request */
	{
		const gchar *bad[] = { "not a server", NULL };
		guint before = th_count_prefix(f->th, "POST", "/_matrix/client/v3/join/");

		result = NULL;
		lattice_account_join_room_via_async(f->account, "!far:remote.test", bad, NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_null(lattice_account_room_finish(f->account, result, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
		g_clear_object(&result);
		g_assert_cmpuint(th_count_prefix(f->th, "POST", "/_matrix/client/v3/join/"), ==, before);

		result = NULL;
		lattice_account_get_space_hierarchy_async(f->account, "#alias:mock.test", NULL, 0, NULL, mock_store_result,
		                                          &result);
		mock_await(&result);
		g_assert_null(lattice_account_get_space_hierarchy_finish(f->account, result, NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
		g_clear_object(&result);
	}
}

static gboolean
run_action(
	LatticeRoom  *room,
	void        (*start)(LatticeRoom *, GAsyncReadyCallback, gpointer),
	GError      **error
){
	GAsyncResult *result;
	gboolean ok;

	result = NULL;
	start(room, mock_store_result, &result);
	mock_await(&result);
	ok = lattice_room_action_finish(room, result, error);
	g_object_unref(result);
	return ok;
}

static const gchar *add_child_id;
static const gchar * const *add_child_via;

static void
start_add(
	LatticeRoom        *room,
	GAsyncReadyCallback cb,
	gpointer            data
){
	lattice_room_add_space_child_async(room, add_child_id, add_child_via, TRUE, NULL, cb, data);
}

static void
start_remove(
	LatticeRoom        *room,
	GAsyncReadyCallback cb,
	gpointer            data
){
	lattice_room_remove_space_child_async(room, add_child_id, NULL, cb, data);
}

static void
test_children(
	Fixture       *f,
	gconstpointer  data
){
	LatticeRoom *space;
	LatticeRoom *sub;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	const gchar *via[] = { "mock.test", "backup.test", NULL };
	const gchar *bad_via[] = { "bad server", NULL };
	guint before;

	(void)data;
	space = th_room(f->account, "!space:mock.test");
	sub = th_room(f->account, "!sub:mock.test");

	add_child_id = "!deep:mock.test";
	add_child_via = via;
	g_assert_true(run_action(space, start_add, &error));
	g_assert_no_error(error);
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/!space:mock.test/state/m.space.child/");
	g_assert_nonnull(request);
	g_assert_cmpstr(request->path, ==, "/_matrix/client/v3/rooms/!space:mock.test/state/m.space.child/!deep:mock.test");
	g_assert_nonnull(strstr(request->body, "\"via\""));
	g_assert_nonnull(strstr(request->body, "backup.test"));
	g_assert_nonnull(strstr(request->body, "\"suggested\":true"));

	/* no via: the room's own server */
	add_child_via = NULL;
	g_assert_true(run_action(space, start_add, &error));
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/!space:mock.test/state/m.space.child/");
	g_assert_nonnull(strstr(request->body, "[\"mock.test\"]"));

	/* a room of version 12 has none in its id: the account's */
	add_child_id = "!Zm9vYmFy";
	g_assert_true(run_action(space, start_add, &error));
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/!space:mock.test/state/m.space.child/!Zm9vYmFy");
	g_assert_nonnull(request);
	g_assert_nonnull(strstr(request->body, "[\"mock.test\"]"));
	add_child_id = "!deep:mock.test";

	g_assert_true(run_action(space, start_remove, &error));
	g_assert_no_error(error);
	request = th_last_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/!space:mock.test/state/m.space.child/");
	g_assert_cmpstr(request->body, ==, "{}");

	/* refusals, nothing sent */
	before = th_count_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/");
	add_child_via = NULL;
	g_assert_false(run_action(sub, start_add, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_false(run_action(th_room(f->account, "!child:mock.test"), start_add, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	add_child_via = bad_via;
	g_assert_false(run_action(space, start_add, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	add_child_id = "#not-an-id:mock.test";
	add_child_via = NULL;
	g_assert_false(run_action(space, start_remove, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f->th, "PUT", "/_matrix/client/v3/rooms/"), ==, before);
}

/* creating a space: the request shape, children only from held rooms */
static gchar *
create_space(
	LatticeAccount      *account,
	const gchar         *name,
	const gchar * const *children,
	GError             **error
){
	GAsyncResult *result = NULL;
	gchar *room_id;

	lattice_account_create_space_async(account, name, "A topic", FALSE, children, NULL, mock_store_result, &result);
	mock_await(&result);
	room_id = lattice_account_room_finish(account, result, error);
	g_object_unref(result);
	return room_id;
}

static void
test_create_space(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;
	g_autoptr(JsonNode) body = NULL;
	const MockRequest *request;
	JsonObject *object;
	JsonArray *state;
	const gchar *held[] = { "!v1:mock.test", NULL };
	const gchar *foreign[] = { "!v1:mock.test", "!stranger:evil.example", NULL };
	const gchar *bad[] = { "#alias:mock.test", NULL };
	gboolean found = FALSE;
	guint before;
	guint i;

	(void)data;
	room_id = create_space(f->account, "  Project  ", held, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(room_id, ==, "!created:mock.test");
	request = th_last_prefix(f->th, "POST", "/_matrix/client/v3/createRoom");
	g_assert_nonnull(request);
	body = json_from_string(request->body, NULL);
	g_assert_nonnull(body);
	object = json_node_get_object(body);
	g_assert_cmpstr(json_object_get_string_member(object, "name"), ==, "Project");
	g_assert_cmpstr(json_object_get_string_member(object, "topic"), ==, "A topic");
	g_assert_cmpstr(json_object_get_string_member(object, "preset"), ==, "private_chat");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(object, "creation_content"),
	                                              "type"), ==, "m.space");
	state = json_object_get_array_member(object, "initial_state");
	for (i = 0; state != NULL && i < json_array_get_length(state); i++)
	{
		JsonObject *event = json_array_get_object_element(state, i);

		if (g_strcmp0(json_object_get_string_member(event, "type"), "m.space.child") == 0 &&
		    g_strcmp0(json_object_get_string_member(event, "state_key"), "!v1:mock.test") == 0)
		{
			JsonArray *via = json_object_get_array_member(json_object_get_object_member(event, "content"), "via");

			g_assert_cmpstr(json_array_get_string_element(via, 0), ==, "mock.test");
			found = TRUE;
		}
	}
	g_assert_true(found);

	/* refusals, nothing sent: no name, a room the account does not hold, not a room id */
	before = th_count_prefix(f->th, "POST", "/_matrix/client/v3/createRoom");
	g_assert_null(create_space(f->account, "   ", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(create_space(f->account, "Mine", foreign, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(create_space(f->account, "Mine", bad, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f->th, "POST", "/_matrix/client/v3/createRoom"), ==, before);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/spaces/changed", test_spaces_changed);
	g_test_add_func("/spaces/filter-nested", test_filter_nested);
	g_test_add_func("/spaces/filter-mesh", test_filter_mesh);
	g_test_add_func("/spaces/filter-invited", test_filter_invited);
	g_test_add_func("/spaces/demo", test_demo_spaces);
	g_test_add_func("/spaces/mark-all-read", test_mark_all_read);
	g_test_add_func("/spaces/hierarchy-parse", test_hierarchy_parse);
	g_test_add("/spaces/bridge", Fixture, NULL, fixture_init,
	           test_bridge_spaces, fixture_clear);
	g_test_add("/spaces/hierarchy-account", Fixture, NULL, fixture_init,
	           test_hierarchy_account, fixture_clear);
	g_test_add("/spaces/children", Fixture, NULL, fixture_init,
	           test_children, fixture_clear);
	g_test_add("/spaces/create", Fixture, NULL, fixture_init,
	           test_create_space, fixture_clear);
	return g_test_run();
}
