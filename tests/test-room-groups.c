/* test-room-groups.c - the room list's groups
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   - /room-groups/rules: which ids are groups, names, a typed name to an
 *     id (built-ins by name, limits, control characters), and an order
 *     from the network made whole (junk, duplicates, invites, missing
 *     built-ins)
 *   - /room-groups/model: rooms sort by group (tags, flags without tags,
 *     DMs to People), the earliest group wins for a room with two, a
 *     u.* tag missing from the order still gets a section before Rooms,
 *     sections are exact, a new order re-sorts and signals
 *   - /room-groups/app: on the demo, moving rooms (a new group made on
 *     the way, the old tag off), "no group", invitations refused, the
 *     order (up, down, ends), rename and delete
 *   - /room-groups/commands: /group, /ungroup, /groups through the chat
 *     controller, with their feedback and errors
 *   - /room-groups/collapse: a collapsed group's rooms leave the list and
 *     are summed up (rooms, unread, mentions), a search unfolds them, a
 *     change in a folded room signals, junk ids are dropped; on the demo
 *     through the app and /groups collapse|expand; People and Rooms
 *     refuse the wrong kind of room
 */

#include <lattice.h>

#include <string.h>

/* The group ids of the list, one per row, as "id:room" for comparing. */
static gchar *
describe_rows(
	LatticeRoomListModel *model
){
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(G_LIST_MODEL(model), i);

		g_string_append_printf(out, "%s%s:%s", i > 0 ? " " : "",
		                       lattice_room_list_model_get_section(model, i, NULL, NULL),
		                       lattice_room_list_item_get_room_id(item));
	}
	return g_string_free(out, FALSE);
}

static void
add(
	LatticeRoomListModel *model,
	const gchar          *id,
	gint64                ts,
	LatticeRoomFlags      flags,
	const gchar * const  *tags
){
	g_autoptr(LatticeRoomData) data = lattice_room_data_new(id, id);

	lattice_room_data_set_activity(data, ts, NULL);
	lattice_room_data_set_flags(data, flags);
	if (tags != NULL)
		lattice_room_data_set_tags(data, tags);
	lattice_room_list_model_update_room(model, data);
}

/* Whether @room_id is a row of the list (not folded away, not filtered). */
static gboolean
shown(
	LatticeRoomListModel *model,
	const gchar          *room_id
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(G_LIST_MODEL(model), i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(item), room_id) == 0)
			return TRUE;
	}
	return FALSE;
}

static void
test_rules(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	g_auto(GStrv) order = NULL;
	g_autofree gchar *long_name = g_strnfill(LATTICE_ROOM_GROUP_MAX_NAME_CHARS + 1, 'x');
	const gchar *messy[] = { "u.Work", "junk", "rooms", "u.Work", "invites", "u.\001bad", "m.lowpriority",
	                         "u.", "u. lead", NULL };
	g_autofree gchar *name = NULL;

	g_assert_true(lattice_room_group_id_is_valid("m.favourite"));
	g_assert_true(lattice_room_group_id_is_valid("people"));
	g_assert_true(lattice_room_group_id_is_valid("u.Day job"));
	g_assert_false(lattice_room_group_id_is_valid("u."));
	g_assert_false(lattice_room_group_id_is_valid("u. leading"));
	g_assert_false(lattice_room_group_id_is_valid("u.tab\there"));
	g_assert_false(lattice_room_group_id_is_valid("m.server_notice"));
	g_assert_false(lattice_room_group_id_is_valid(NULL));
	g_assert_cmpint(lattice_room_group_kind_for_id("u.Work"), ==, LATTICE_ROOM_GROUP_KIND_CUSTOM);
	g_assert_cmpint(lattice_room_group_kind_for_id("m.lowpriority"), ==, LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY);
	name = lattice_room_group_name_for_id("u.Day job");
	g_assert_cmpstr(name, ==, "Day job");

	/* a typed name: trimmed, built-ins by name, limits */
	id = lattice_room_group_id_for_name("  Work  ", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(id, ==, "u.Work");
	g_clear_pointer(&id, g_free);
	id = lattice_room_group_id_for_name("favourites", &error);
	g_assert_cmpstr(id, ==, "m.favourite");
	g_clear_pointer(&id, g_free);
	id = lattice_room_group_id_for_name("LOW PRIORITY", &error);
	g_assert_cmpstr(id, ==, "m.lowpriority");
	g_clear_pointer(&id, g_free);
	g_assert_null(lattice_room_group_id_for_name("   ", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_room_group_id_for_name("bad\nname", &error));
	g_clear_error(&error);
	g_assert_null(lattice_room_group_id_for_name(long_name, &error));
	g_clear_error(&error);

	/* an order from the network: only groups, once, built-ins put back */
	order = lattice_room_group_normalize_order(messy);
	g_assert_cmpstr(order[0], ==, "m.favourite");
	g_assert_cmpstr(order[1], ==, "people");
	g_assert_cmpstr(order[2], ==, "u.Work");
	g_assert_cmpstr(order[3], ==, "rooms");
	g_assert_cmpstr(order[4], ==, "m.lowpriority");
	g_assert_null(order[5]);
	g_clear_pointer(&order, g_strfreev);
	order = lattice_room_group_normalize_order(NULL);
	g_assert_cmpuint(g_strv_length(order), ==, 4);
}

static void
on_groups_changed(
	LatticeRoomListModel *model,
	gpointer              user_data
){
	(void)model;
	(*(guint *)user_data)++;
}

static void
test_model(void)
{
	g_autoptr(LatticeRoomListModel) model = lattice_room_list_model_new();
	const gchar *fav[] = { "m.favourite", NULL };
	const gchar *work[] = { "u.Work", NULL };
	const gchar *both[] = { "u.Work", "m.favourite", NULL };
	const gchar *none[] = { NULL };
	const gchar *custom_first[] = { "u.Work", "m.favourite", "people", "rooms", "m.lowpriority", NULL };
	g_autofree gchar *rows = NULL;
	g_autoptr(GListModel) groups = NULL;
	guint start = 0;
	guint end = 0;
	guint changed = 0;

	g_signal_connect(model, "groups-changed", G_CALLBACK(on_groups_changed), &changed);
	add(model, "!plain", 50, LATTICE_ROOM_FLAGS_NONE, none);
	add(model, "!dm", 40, LATTICE_ROOM_FLAGS_DM, none);
	add(model, "!fav", 10, LATTICE_ROOM_FLAGS_NONE, fav);
	add(model, "!flagfav", 20, LATTICE_ROOM_FLAGS_FAVOURITE, NULL);  /* no tags: its flag */
	add(model, "!work", 30, LATTICE_ROOM_FLAGS_DM, work);             /* a DM in a group of the user's */
	add(model, "!invite", 1, LATTICE_ROOM_FLAGS_INVITE, fav);
	add(model, "!low", 60, LATTICE_ROOM_FLAGS_LOW_PRIORITY, NULL);
	rows = describe_rows(model);
	/* u.Work is not in the order: it still gets its place, before Rooms */
	g_assert_cmpstr(rows, ==, "invites:!invite m.favourite:!flagfav m.favourite:!fav people:!dm u.Work:!work "
	                          "rooms:!plain m.lowpriority:!low");
	g_assert_cmpuint(changed, >=, 1);
	g_assert_cmpstr(lattice_room_list_model_get_section(model, 2, &start, &end), ==, "m.favourite");
	g_assert_cmpuint(start, ==, 1);
	g_assert_cmpuint(end, ==, 3);
	g_assert_null(lattice_room_list_model_get_section(model, 99, &start, &end));
	g_assert_cmpuint(start, ==, 7);
	g_assert_cmpstr(lattice_room_list_model_get_group_id(model, "!dm"), ==, "people");
	groups = lattice_room_list_model_list_groups(model);
	g_assert_cmpuint(g_list_model_get_n_items(groups), ==, 5);  /* no invites */

	/* two group tags: the earlier group in the order wins */
	add(model, "!work", 30, LATTICE_ROOM_FLAGS_DM, both);
	g_assert_cmpstr(lattice_room_list_model_get_group_id(model, "!work"), ==, "m.favourite");

	/* the user's order: Work first */
	changed = 0;
	lattice_room_list_model_set_group_order(model, custom_first);
	g_assert_cmpuint(changed, ==, 1);
	g_assert_cmpstr(lattice_room_list_model_get_group_id(model, "!work"), ==, "u.Work");
	g_clear_pointer(&rows, g_free);
	rows = describe_rows(model);
	g_assert_true(g_str_has_prefix(rows, "invites:!invite u.Work:!work m.favourite:"));
	/* the same order again: nothing happens */
	changed = 0;
	lattice_room_list_model_set_group_order(model, custom_first);
	g_assert_cmpuint(changed, ==, 0);
}

static void
test_app(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *renamed = NULL;
	LatticeRoomListModel *rooms;
	const gchar * const *order;

	lattice_app_activate_demo(app);
	rooms = lattice_app_get_rooms(app);
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!weekend:lattice.demo"), ==, "m.favourite");
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!dm-alice:lattice.demo"), ==, "people");
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!gtk:lattice.demo"), ==, "invites");

	/* a favourite into a new group of the user's: the favourite goes */
	g_assert_true(lattice_app_set_room_group(app, "!weekend:lattice.demo", "u.Family", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!weekend:lattice.demo"), ==, "u.Family");
	g_assert_false(lattice_room_list_item_get_flags(lattice_room_list_model_lookup(rooms, "!weekend:lattice.demo")) &
	               LATTICE_ROOM_FLAGS_FAVOURITE);
	order = lattice_room_list_model_get_group_order(rooms);
	g_assert_cmpstr(order[2], ==, "u.Family");  /* before Rooms */
	g_assert_cmpstr(order[3], ==, "rooms");

	/* a DM into Favourites, then out of every group: back to People */
	g_assert_true(lattice_app_set_room_group(app, "!dm-alice:lattice.demo", "m.favourite", &error));
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!dm-alice:lattice.demo"), ==, "m.favourite");
	g_assert_true(lattice_app_set_room_group(app, "!dm-alice:lattice.demo", NULL, &error));
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!dm-alice:lattice.demo"), ==, "people");

	/* refusals */
	g_assert_false(lattice_app_set_room_group(app, "!gtk:lattice.demo", "m.favourite", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_app_set_room_group(app, "!nowhere:lattice.demo", "m.favourite", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_false(lattice_app_set_room_group(app, "!hq:matrix.org", "junk", &error));
	g_clear_error(&error);

	/* the order: Family up past People, and the ends hold */
	g_assert_true(lattice_app_move_room_group(app, "u.Family", -1, &error));
	order = lattice_room_list_model_get_group_order(rooms);
	g_assert_cmpstr(order[1], ==, "u.Family");
	g_assert_true(lattice_app_move_room_group(app, "m.favourite", -1, &error));
	g_assert_cmpstr(lattice_room_list_model_get_group_order(rooms)[0], ==, "m.favourite");
	g_assert_false(lattice_app_move_room_group(app, "u.Nothing", 1, &error));
	g_clear_error(&error);

	/* a group made ahead, then rename and delete */
	id = lattice_app_add_room_group(app, "Work", &error);
	g_assert_cmpstr(id, ==, "u.Work");
	renamed = lattice_app_rename_room_group(app, "u.Family", "Home", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(renamed, ==, "u.Home");
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!weekend:lattice.demo"), ==, "u.Home");
	g_assert_cmpstr(lattice_room_list_model_get_group_order(rooms)[1], ==, "u.Home");
	g_assert_null(lattice_app_rename_room_group(app, "u.Home", "Work", &error));  /* taken */
	g_clear_error(&error);
	g_assert_null(lattice_app_rename_room_group(app, "m.favourite", "Stars", &error));  /* a built-in */
	g_clear_error(&error);
	g_assert_true(lattice_app_remove_room_group(app, "u.Home", &error));
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!weekend:lattice.demo"), ==, "rooms");
	g_assert_false(g_strv_contains(lattice_room_list_model_get_group_order(rooms), "u.Home"));
}

static void
test_commands(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	LatticeChatController *controller;
	LatticeRoomListModel *rooms;

	lattice_app_activate_demo(app);
	rooms = lattice_app_get_rooms(app);
	controller = lattice_app_get_chat_controller(app, "!hq:matrix.org");

	g_assert_true(lattice_chat_controller_send_text(controller, "/group", &feedback, &error));
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(feedback, "This room is in Rooms. Groups: Favourites, People, Rooms"));
	g_clear_pointer(&feedback, g_free);

	g_assert_true(lattice_chat_controller_send_text(controller, "/group  Open source ", &feedback, &error));
	g_assert_cmpstr(feedback, ==, "Moved to Open source");
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!hq:matrix.org"), ==, "u.Open source");
	g_clear_pointer(&feedback, g_free);

	/* a group by its name in any case */
	g_assert_true(lattice_chat_controller_send_text(controller, "/group low priority", &feedback, &error));
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!hq:matrix.org"), ==, "m.lowpriority");
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(controller, "/ungroup", &feedback, &error));
	g_assert_cmpstr(feedback, ==, "This room is back in Rooms");
	g_clear_pointer(&feedback, g_free);

	g_assert_true(lattice_chat_controller_send_text(controller, "/groups up Rooms", &feedback, &error));
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(feedback, "Groups: Favourites, People, Rooms, Open source"));
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(controller, "/groups rename open SOURCE = FOSS", &feedback,
	                                                &error));
	g_assert_no_error(error);
	g_assert_nonnull(strstr(feedback, "FOSS"));
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(controller, "/groups delete FOSS", &feedback, &error));
	g_assert_null(strstr(feedback, "FOSS"));
	g_clear_pointer(&feedback, g_free);

	/* errors stay errors */
	g_assert_false(lattice_chat_controller_send_text(controller, "/groups rename nothing", &feedback, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/groups delete People", &feedback, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/groups sideways x", &feedback, &error));
	g_clear_error(&error);
}

static void
test_collapse(void)
{
	g_autoptr(LatticeRoomListModel) model = lattice_room_list_model_new();
	g_autoptr(GListModel) present = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *rows = NULL;
	const gchar *work[] = { "u.Work", NULL };
	const gchar *none[] = { NULL };
	const gchar *fold[] = { "u.Work", "junk", "u.Work", NULL };
	guint rooms_n = 0;
	guint unread = 0;
	guint highlights = 0;
	guint changed = 0;
	LatticeChatController *controller;
	LatticeRoomListModel *demo_rooms;

	add(model, "!w1", 30, LATTICE_ROOM_FLAGS_NONE, work);
	add(model, "!w2", 20, LATTICE_ROOM_FLAGS_NONE, work);
	add(model, "!plain", 10, LATTICE_ROOM_FLAGS_NONE, none);
	g_signal_connect(model, "groups-changed", G_CALLBACK(on_groups_changed), &changed);
	lattice_room_list_model_set_collapsed_groups(model, fold);
	g_assert_cmpuint(g_strv_length((gchar **)lattice_room_list_model_get_collapsed_groups(model)), ==, 1);
	g_assert_true(lattice_room_list_model_get_group_collapsed(model, "u.Work"));
	g_assert_true(lattice_room_list_model_get_group_folded(model, "u.Work"));
	rows = describe_rows(model);
	g_assert_cmpstr(rows, ==, "rooms:!plain");
	g_assert_cmpuint(changed, >=, 1);
	g_assert_true(lattice_room_list_model_get_group_summary(model, "u.Work", &rooms_n, &unread, &highlights));
	g_assert_cmpuint(rooms_n, ==, 2);
	g_assert_cmpuint(unread, ==, 0);
	present = lattice_room_list_model_list_present_groups(model);
	g_assert_cmpuint(g_list_model_get_n_items(present), ==, 2);  /* Work (folded) and Rooms */
	g_assert_false(lattice_room_list_model_get_group_summary(model, "people", NULL, NULL, NULL));

	/* a mention in a folded room: the sums change, and the header hears */
	changed = 0;
	{
		g_autoptr(LatticeRoomData) data = lattice_room_data_new("!w2", "!w2");

		lattice_room_data_set_activity(data, 20, NULL);
		lattice_room_data_set_tags(data, work);
		lattice_room_data_set_counts(data, 3, 1);
		lattice_room_list_model_update_room(model, data);
	}
	g_assert_cmpuint(changed, ==, 1);
	lattice_room_list_model_get_group_summary(model, "u.Work", &rooms_n, &unread, &highlights);
	g_assert_cmpuint(unread, ==, 1);
	g_assert_cmpuint(highlights, ==, 1);

	/* a search unfolds, clearing it folds again */
	lattice_room_list_model_set_filter_text(model, "!w");
	g_assert_false(lattice_room_list_model_get_group_folded(model, "u.Work"));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 2);
	lattice_room_list_model_set_filter_text(model, NULL);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 1);

	/* the app on the demo, and the commands */
	lattice_app_activate_demo(app);
	demo_rooms = lattice_app_get_rooms(app);
	g_assert_true(lattice_app_set_room_group_collapsed(app, "m.lowpriority", TRUE, &error));
	g_assert_no_error(error);
	g_assert_false(shown(demo_rooms, "!releases:lattice.demo"));
	g_assert_nonnull(lattice_room_list_model_lookup(demo_rooms, "!releases:lattice.demo"));
	g_assert_true(lattice_app_set_room_group_collapsed(app, "m.lowpriority", FALSE, &error));
	g_assert_true(shown(demo_rooms, "!releases:lattice.demo"));
	g_assert_false(lattice_app_set_room_group_collapsed(app, "nonsense", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	controller = lattice_app_get_chat_controller(app, "!hq:matrix.org");
	g_assert_true(lattice_chat_controller_send_text(controller, "/groups collapse people", &feedback, &error));
	g_assert_no_error(error);
	g_assert_nonnull(strstr(feedback, "People (collapsed)"));
	g_assert_false(shown(demo_rooms, "!dm-alice:lattice.demo"));
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(controller, "/groups expand People", &feedback, &error));
	g_assert_true(shown(demo_rooms, "!dm-alice:lattice.demo"));

	/* People and Rooms take only their kind (a drop on the wrong one) */
	g_assert_false(lattice_app_set_room_group(app, "!hq:matrix.org", "people", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_app_set_room_group(app, "!dm-alice:lattice.demo", "rooms", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* the right kind: out of its group, back where it belongs */
	g_assert_true(lattice_app_set_room_group(app, "!weekend:lattice.demo", "rooms", &error));
	g_assert_cmpstr(lattice_room_list_model_get_group_id(demo_rooms, "!weekend:lattice.demo"), ==, "rooms");
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/room-groups/rules", test_rules);
	g_test_add_func("/room-groups/model", test_model);
	g_test_add_func("/room-groups/app", test_app);
	g_test_add_func("/room-groups/commands", test_commands);
	g_test_add_func("/room-groups/collapse", test_collapse);
	return g_test_run();
}
