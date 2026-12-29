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
 *   - /room-groups/sections-follow-signals: a row's section changes only
 *     inside the range of an items-changed (or with ::groups-changed),
 *     over thousands of random updates, moves, spaces, folds, searches,
 *     removals and new orders; a room whose update changes its group and
 *     swaps with its neighbour (GtkListView crashed on that, v0.46.24)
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

	/* unread, but nothing that notifies, as in a muted room: folded away
	 * it still shows on the group */
	changed = 0;
	add(model, "!w1", 30, LATTICE_ROOM_FLAGS_UNREAD, work);
	g_assert_cmpuint(changed, ==, 1);
	lattice_room_list_model_get_group_summary(model, "u.Work", &rooms_n, &unread, &highlights);
	g_assert_cmpuint(unread, ==, 1);
	g_assert_cmpuint(highlights, ==, 0);
	add(model, "!w1", 30, LATTICE_ROOM_FLAGS_NONE, work);
	lattice_room_list_model_get_group_summary(model, "u.Work", &rooms_n, &unread, &highlights);
	g_assert_cmpuint(unread, ==, 0);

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

/* ── sections follow the signals ─────────────────────────────────────── */

/*
 * What a GtkListView knows: the section id of every row as of the last
 * signal.  On every items-changed the rows outside the range must read
 * the same section as before (GtkListView keeps their headers and finds
 * out about nothing else); ::groups-changed redraws every header.
 */
typedef struct
{
	LatticeRoomListModel *model;
	GPtrArray            *ids;
	guint                 violations;
	guint                 signals;
} SectionSpy;

static void
section_spy_take(
	SectionSpy *spy
){
	guint i;

	g_ptr_array_set_size(spy->ids, 0);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(spy->model)); i++)
		g_ptr_array_add(spy->ids, g_strdup(lattice_room_list_model_get_section(spy->model, i, NULL, NULL)));
}

static void
on_spy_items_changed(
	GListModel *list,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	SectionSpy *spy = user_data;
	guint n = g_list_model_get_n_items(list);
	guint j;

	spy->signals++;
	g_assert_cmpuint(n, ==, spy->ids->len - removed + added);
	for (j = 0; j < n; j++)
	{
		guint before;
		guint start;
		guint end;

		if (j >= position && j < position + added)
			continue;
		before = j < position ? j : j - added + removed;
		if (g_strcmp0(lattice_room_list_model_get_section(spy->model, j, &start, &end),
		              g_ptr_array_index(spy->ids, before)) != 0)
			spy->violations++;
		/* sections are runs: every row of the run reads its id */
		g_assert_cmpuint(start, <=, j);
		g_assert_cmpuint(end, >, j);
		g_assert_cmpuint(end, <=, n);
	}
	section_spy_take(spy);
}

static void
on_spy_groups_changed(
	LatticeRoomListModel *model,
	gpointer              user_data
){
	section_spy_take(user_data);
}

static void
section_spy_init(
	SectionSpy           *spy,
	LatticeRoomListModel *model
){
	spy->model = model;
	spy->ids = g_ptr_array_new_with_free_func(g_free);
	spy->violations = 0;
	spy->signals = 0;
	section_spy_take(spy);
	g_signal_connect(model, "items-changed", G_CALLBACK(on_spy_items_changed), spy);
	g_signal_connect(model, "groups-changed", G_CALLBACK(on_spy_groups_changed), spy);
}

static void
section_spy_clear(
	SectionSpy *spy
){
	g_signal_handlers_disconnect_by_data(spy->model, spy);
	g_ptr_array_unref(spy->ids);
}

/* One random room update: activity, DM, invite, a space, zero to two tags. */
static void
random_update(
	LatticeRoomListModel *model,
	GRand                *rand,
	gint64               *now
){
	static const gchar *pool[] = { "u.work", "u.play", "m.favourite", "m.lowpriority", "u.zeta" };
	g_autofree gchar *id = g_strdup_printf("!r%d:x", g_rand_int_range(rand, 0, 60));
	g_autofree gchar *space = g_strdup_printf("!s%d:x", g_rand_int_range(rand, 0, 3));
	g_autoptr(LatticeRoomData) data = lattice_room_data_new(id, id);
	const gchar *tags[3] = { NULL, NULL, NULL };
	const gchar *spaces[2] = { NULL, NULL };
	LatticeRoomFlags flags = LATTICE_ROOM_FLAGS_NONE;
	gint pick = g_rand_int_range(rand, 0, 8);

	*now += g_rand_int_range(rand, 1, 1000);
	lattice_room_data_set_activity(data, *now, NULL);
	if (g_rand_int_range(rand, 0, 5) == 0)
		flags |= LATTICE_ROOM_FLAGS_DM;
	if (g_rand_int_range(rand, 0, 20) == 0)
		flags |= LATTICE_ROOM_FLAGS_INVITE;
	lattice_room_data_set_flags(data, flags);
	if (pick < (gint)G_N_ELEMENTS(pool))
	{
		tags[0] = pool[pick];
		pick = g_rand_int_range(rand, 0, G_N_ELEMENTS(pool));
		if (g_rand_int_range(rand, 0, 3) == 0 && strcmp(pool[pick], tags[0]) != 0)
			tags[1] = pool[pick];
		lattice_room_data_set_tags(data, tags);
	}
	if (g_rand_boolean(rand))
	{
		spaces[0] = space;
		lattice_room_data_set_spaces(data, spaces);
	}
	lattice_room_list_model_update_room(model, data);
}

static void
test_sections_follow_signals(void)
{
	g_autoptr(LatticeRoomListModel) model = lattice_room_list_model_new();
	g_autoptr(GRand) rand = g_rand_new_with_seed(1);
	SectionSpy spy;
	gint64 now = 1000;
	guint op;
	gint i;

	for (i = 0; i < 3; i++)
	{
		g_autofree gchar *id = g_strdup_printf("!s%d:x", i);

		add(model, id, 1, LATTICE_ROOM_FLAGS_SPACE, NULL);
	}
	section_spy_init(&spy, model);

	/* the swap: x and y side by side in Rooms; y turns into a direct
	 * chat and moves to People, which the diff may report as x moving
	 * the other way, y's new group heard only afterwards */
	add(model, "!x:x", 200, LATTICE_ROOM_FLAGS_NONE, NULL);
	add(model, "!y:x", 100, LATTICE_ROOM_FLAGS_NONE, NULL);
	add(model, "!y:x", 300, LATTICE_ROOM_FLAGS_DM, NULL);
	add(model, "!x:x", 50, LATTICE_ROOM_FLAGS_DM, NULL);
	g_assert_cmpuint(spy.violations, ==, 0);

	for (op = 0; op < 4000; op++)
	{
		gint k = g_rand_int_range(rand, 0, 100);

		if (k < 60)
			random_update(model, rand, &now);
		else if (k < 70)
		{
			g_autofree gchar *space = g_strdup_printf("!s%d:x", g_rand_int_range(rand, 0, 3));

			lattice_room_list_model_set_space(model, g_rand_int_range(rand, 0, 3) == 0 ? NULL : space);
		}
		else if (k < 78)
		{
			static const gchar *none[] = { NULL };
			static const gchar *rooms[] = { "rooms", NULL };
			static const gchar *some[] = { "u.work", "people", "favourites", NULL };
			const gchar * const *choice[] = { none, rooms, some };

			lattice_room_list_model_set_collapsed_groups(model, choice[g_rand_int_range(rand, 0, 3)]);
		}
		else if (k < 85)
		{
			static const gchar *texts[] = { NULL, "r1", "r", "2" };

			lattice_room_list_model_set_filter_text(model, texts[g_rand_int_range(rand, 0, 4)]);
		}
		else if (k < 93)
		{
			g_autofree gchar *id = g_strdup_printf("!r%d:x", g_rand_int_range(rand, 0, 60));

			lattice_room_list_model_remove_room(model, id);
		}
		else
		{
			g_auto(GStrv) order = g_strdupv((gchar **)lattice_room_list_model_get_group_order(model));
			guint n = g_strv_length(order);
			guint a = g_rand_int_range(rand, 0, n);
			guint b = g_rand_int_range(rand, 0, n);
			gchar *swap = order[a];

			order[a] = order[b];
			order[b] = swap;
			lattice_room_list_model_set_group_order(model, (const gchar * const *)order);
		}
		g_assert_cmpuint(spy.violations, ==, 0);
	}
	g_assert_cmpuint(spy.signals, >, 1000);
	section_spy_clear(&spy);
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
	g_test_add_func("/room-groups/sections-follow-signals", test_sections_follow_signals);
	return g_test_run();
}
