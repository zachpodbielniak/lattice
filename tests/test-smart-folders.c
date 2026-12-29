/* test-smart-folders.c - smart folders: storage, the room list, counts and watches
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * In memory (the offline demo, so queries are checked by its engine):
 *
 *   - adding, renaming, updating, watching, removing; to_json() and
 *     load_json() round trip (ids, names, queries, icons, watches);
 *   - the limits: 32 folders, a 4 KiB query, a name of 64 characters, a
 *     blank name;
 *   - queries that cannot be a folder's are refused: another source, LQL
 *     that does not parse, an unknown command, not UTF-8;
 *   - stored folders from a stranger: not JSON, not an object, too big,
 *     too deep, a newer format (refused, folders unchanged); bad ids,
 *     duplicates, bad queries, bad icons, wrong types, more than 32
 *     (skipped);
 *   - the room list: the folders' rows above every group, in order, with
 *     their counts; sections, present groups, filters, search, collapse,
 *     total unread untouched, rows that are no folder skipped, and the
 *     group refused as a room's.
 *
 * With an account (the in-process mock homeserver): the folders are
 * stored as account data once after an edit; new matches are counted
 * after the folder was seen (old ones and the user's own are not); a
 * watched folder notifies once per new match, never for older ones, at
 * most three per run then "and N more", without the text unless
 * notifications.show_content; opening the folder clears its count; and
 * nothing runs or notifies while the app lock is closed.  A dashboard's
 * query widget drawn before the messages came draws again when they are in
 * the index, long before its refresh interval.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#include <string.h>

#define MAIN_ROOM "!main:mock.test"
#define DEPLOYS   "messages | filter contains(body, \"deploy\", TRUE)"

/* ── in memory ───────────────────────────────────────────────────────── */

static LatticeApp *
demo_app(void)
{
	LatticeApp *app = lattice_app_new(NULL);

	lattice_app_activate_demo(app);
	return app;
}

static void
test_round_trip(void)
{
	g_autoptr(LatticeApp) app = demo_app();
	g_autoptr(LatticeApp) other = demo_app();
	g_autoptr(GError) error = NULL;
	LatticeSmartFolders *folders = lattice_app_get_smart_folders(app);
	LatticeSmartFolders *copy = lattice_app_get_smart_folders(other);
	LatticeSmartFolder *photos;
	LatticeSmartFolder *deploys;
	LatticeSmartFolder *again;
	g_autofree gchar *json = NULL;
	g_autofree gchar *json2 = NULL;

	photos = lattice_smart_folders_add(folders, "  Photos\n", "attachments | filter kind == \"image\" | sort ts DESC",
	                                   &error);
	g_assert_no_error(error);
	g_assert_nonnull(photos);
	g_assert_cmpstr(lattice_smart_folder_get_id(photos), ==, "photos");
	g_assert_cmpstr(lattice_smart_folder_get_name(photos), ==, "Photos");
	g_assert_cmpuint(lattice_smart_folder_get_unread(photos), ==, 0);
	g_assert_cmpint(lattice_smart_folder_get_seen(photos), >, 0);
	deploys = lattice_smart_folders_add(folders, "Deploys!", DEPLOYS, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_smart_folder_get_id(deploys), ==, "deploys");
	/* a second folder of the same name gets an id of its own */
	again = lattice_smart_folders_add(folders, "Photos", "attachments", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_smart_folder_get_id(again), ==, "photos-2");
	g_assert_true(lattice_smart_folders_remove(folders, "photos-2"));
	g_assert_false(lattice_smart_folders_remove(folders, "photos-2"));

	g_assert_true(lattice_smart_folders_set_watch(folders, "deploys", TRUE, TRUE, &error));
	g_assert_true(lattice_smart_folders_set_icon(folders, "photos", "image-x-generic", &error));
	g_assert_false(lattice_smart_folders_set_icon(folders, "photos", "../evil", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_true(lattice_smart_folders_rename(folders, "photos", "Pictures", &error));
	g_assert_cmpstr(lattice_smart_folder_get_id(photos), ==, "photos");
	g_assert_true(lattice_smart_folders_find(folders, "pictures") == photos);
	g_assert_true(lattice_smart_folders_find(folders, "deploys") == deploys);
	g_assert_null(lattice_smart_folders_find(folders, "nope"));
	g_assert_false(lattice_smart_folders_rename(folders, "nope", "X", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* the format, and the same folders read back */
	json = lattice_smart_folders_to_json(folders);
	g_assert_nonnull(strstr(json, "\"version\":1"));
	g_assert_nonnull(strstr(json, "\"icon\":\"image-x-generic\""));
	g_assert_nonnull(strstr(json, "\"watch\":{\"enabled\":true,\"quiet\":true}"));
	g_assert_true(lattice_smart_folders_load_json(copy, json, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_smart_folders_get_folders(copy)), ==, 2);
	json2 = lattice_smart_folders_to_json(copy);
	g_assert_cmpstr(json, ==, json2);
	deploys = lattice_smart_folders_lookup(copy, "deploys");
	g_assert_nonnull(deploys);
	g_assert_true(lattice_smart_folder_get_watch(deploys));
	g_assert_true(lattice_smart_folder_get_quiet(deploys));
	g_assert_cmpstr(lattice_smart_folder_get_query(deploys), ==, DEPLOYS);
	g_assert_cmpstr(lattice_smart_folder_get_icon(lattice_smart_folders_lookup(copy, "photos")), ==,
	                "image-x-generic");
}

static void
test_limits(void)
{
	g_autoptr(LatticeApp) app = demo_app();
	g_autoptr(GError) error = NULL;
	LatticeSmartFolders *folders = lattice_app_get_smart_folders(app);
	g_autofree gchar *long_query = NULL;
	g_autofree gchar *long_name = NULL;
	g_autofree gchar *fill = g_strnfill(LATTICE_SMART_FOLDER_QUERY_MAX, 'a');
	LatticeSmartFolder *folder;
	guint i;

	/* a query of 4 KiB is the most */
	long_query = g_strdup_printf("messages | filter contains(body, \"%s\")", fill);
	g_assert_null(lattice_smart_folders_add(folders, "Long", long_query, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* a name: not blank, one line, 64 characters kept */
	g_assert_null(lattice_smart_folders_add(folders, " \t ", "messages", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_smart_folders_add(folders, NULL, "messages", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	long_name = g_strnfill(200, 'n');
	folder = lattice_smart_folders_add(folders, long_name, "messages", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_utf8_strlen(lattice_smart_folder_get_name(folder), -1), ==, LATTICE_SMART_FOLDER_NAME_MAX);
	g_assert_cmpuint(strlen(lattice_smart_folder_get_id(folder)), <=, 32);
	folder = lattice_smart_folders_add(folders, "Two\nlines\x01", "messages", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_smart_folder_get_name(folder), ==, "Two lines");
	g_assert_false(lattice_smart_folders_rename(folders, lattice_smart_folder_get_id(folder), "", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* an invalid update keeps the query */
	g_assert_false(lattice_smart_folders_update(folders, lattice_smart_folder_get_id(folder), "rooms", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpstr(lattice_smart_folder_get_query(folder), ==, "messages");
	g_assert_true(lattice_smart_folders_update(folders, lattice_smart_folder_get_id(folder), "attachments", &error));
	g_assert_cmpstr(lattice_smart_folder_get_query(folder), ==, "attachments");
	/* 32 folders at most */
	for (i = g_list_model_get_n_items(lattice_smart_folders_get_folders(folders)); i < LATTICE_SMART_FOLDERS_MAX; i++)
		g_assert_nonnull(lattice_smart_folders_add(folders, "More", "messages", NULL));
	g_assert_null(lattice_smart_folders_add(folders, "One too many", "messages", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

static void
test_invalid_query(void)
{
	g_autoptr(LatticeApp) app = demo_app();
	LatticeSmartFolders *folders = lattice_app_get_smart_folders(app);
	static const gchar *const bad[] = {
		"",
		"rooms | limit 3",
		"members",
		"messagesx",
		"   ",
		"messages | filter (",
		"messages | frobnicate",
		"data {a: 1}",
		"\xff\xfe",
		/* a pipeline of its own names any source, the server's too */
		"messages | append (server_messages | filter contains(body, \"marker\"))",
		"messages |append(messages)",
		"messages | LOOKUP (rooms) on room_id",
		"messages | diff (messages)",
	};
	static const gchar *const good[] = {
		"messages",
		"  attachments| filter kind == \"image\"",
		"messages | filter sender == \"@bob:lattice.demo\" | sort ts DESC | limit 50",
		/* the words inside a string are not commands */
		"messages | filter contains(body, \"| append (x)\")",
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_false(lattice_smart_folders_check_query(folders, bad[i], &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
		g_assert_null(lattice_smart_folders_add(folders, "Bad", bad[i], &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	}
	g_assert_false(lattice_smart_folders_check_query(folders, NULL, NULL));
	for (i = 0; i < G_N_ELEMENTS(good); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(lattice_smart_folders_check_query(folders, good[i], &error));
		g_assert_no_error(error);
	}
	g_assert_cmpuint(g_list_model_get_n_items(lattice_smart_folders_get_folders(folders)), ==, 0);
}

static void
store_run(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/* A saved query's run (dashboards, folders, watches) never asks the server. */
static void
test_no_server_search(void)
{
	g_autoptr(LatticeApp) app = demo_app();
	LatticeQueryEngine *engine = lattice_app_get_query_engine(app);
	const gchar *query = "server_messages | filter contains(body, \"marker\")";
	GAsyncResult *result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) rows = NULL;

	lattice_query_engine_run_in_room_async(engine, query, NULL, NULL, store_run, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	rows = lattice_query_engine_run_in_room_finish(engine, result, &error);
	g_object_unref(result);
	g_assert_null(rows);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "saved query"));
}

static void
test_untrusted(void)
{
	g_autoptr(LatticeApp) app = demo_app();
	LatticeSmartFolders *folders = lattice_app_get_smart_folders(app);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *big = NULL;
	g_autofree gchar *deep = NULL;
	g_autofree gchar *pad = g_strnfill(LATTICE_SMART_FOLDERS_JSON_MAX, 'x');
	g_autofree gchar *open = g_strnfill(64, '[');
	g_autofree gchar *close = g_strnfill(64, ']');
	GString *many;
	static const gchar *const refused[] = {
		"not json",
		"[1, 2]",
		"\"a string\"",
		"{\"folders\": [",
	};
	guint i;

	g_assert_nonnull(lattice_smart_folders_add(folders, "Keep", "messages", NULL));
	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_assert_false(lattice_smart_folders_load_json(folders, refused[i], &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	g_assert_false(lattice_smart_folders_load_json(folders, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_smart_folders_load_json(folders, "{\"folders\":[]}\xff", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* too big, too deep */
	big = g_strdup_printf("{\"pad\":\"%s\"}", pad);
	g_assert_false(lattice_smart_folders_load_json(folders, big, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	deep = g_strdup_printf("{\"folders\":%s1%s}", open, close);
	g_assert_false(lattice_smart_folders_load_json(folders, deep, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* a newer format */
	g_assert_false(lattice_smart_folders_load_json(folders, "{\"version\":2,\"folders\":[]}", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	/* none of it changed anything */
	g_assert_nonnull(lattice_smart_folders_lookup(folders, "keep"));

	/* entries that fail a check are skipped, the rest read */
	g_assert_true(lattice_smart_folders_load_json(folders,
		"{\"version\":1,\"folders\":["
		"{\"id\":\"ok\",\"name\":\"Fine\",\"query\":\"messages\",\"icon\":\"Bad Icon\",\"watch\":{\"enabled\":\"yes\"}},"
		"{\"id\":\"ok\",\"name\":\"Duplicate\",\"query\":\"messages\"},"
		"{\"id\":\"Bad Id\",\"name\":\"X\",\"query\":\"messages\"},"
		"{\"id\":\"../x\",\"name\":\"X\",\"query\":\"messages\"},"
		"{\"id\":\"noname\",\"query\":\"messages\"},"
		"{\"id\":\"blank\",\"name\":\"   \",\"query\":\"messages\"},"
		"{\"id\":\"rooms\",\"name\":\"Rooms\",\"query\":\"rooms\"},"
		"{\"id\":\"broken\",\"name\":\"Broken\",\"query\":\"messages | filter (\"},"
		"{\"id\":\"num\",\"name\":7,\"query\":\"messages\"},"
		"{\"id\":\"noquery\",\"name\":\"No query\",\"query\":42},"
		"\"a string\", 12, null,"
		"{\"id\":\"watched\",\"name\":\"Watched\",\"query\":\"attachments\",\"watch\":{\"enabled\":true}}"
		"]}", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_smart_folders_get_folders(folders)), ==, 2);
	g_assert_cmpstr(lattice_smart_folder_get_name(lattice_smart_folders_lookup(folders, "ok")), ==, "Fine");
	g_assert_null(lattice_smart_folder_get_icon(lattice_smart_folders_lookup(folders, "ok")));
	g_assert_false(lattice_smart_folder_get_watch(lattice_smart_folders_lookup(folders, "ok")));
	g_assert_true(lattice_smart_folder_get_watch(lattice_smart_folders_lookup(folders, "watched")));
	g_assert_null(lattice_smart_folders_lookup(folders, "keep"));

	/* more than 32: the first 32 */
	many = g_string_new("{\"folders\":[");
	for (i = 0; i < 40; i++)
		g_string_append_printf(many, "%s{\"id\":\"f%u\",\"name\":\"F%u\",\"query\":\"messages\"}", i > 0 ? "," : "", i,
		                       i);
	g_string_append(many, "]}");
	g_assert_true(lattice_smart_folders_load_json(folders, many->str, &error));
	g_string_free(many, TRUE);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_smart_folders_get_folders(folders)), ==,
	                 LATTICE_SMART_FOLDERS_MAX);
	g_assert_nonnull(lattice_smart_folders_lookup(folders, "f31"));
	g_assert_null(lattice_smart_folders_lookup(folders, "f32"));
}

/* ── the room list's section ─────────────────────────────────────────── */

static LatticeRoomData *
folder_row(
	const gchar *id,
	const gchar *name,
	guint        unread
){
	LatticeRoomData *row = lattice_room_data_new(id, name);

	lattice_room_data_set_counts(row, unread, 0);
	return row;
}

static void
test_room_list_section(void)
{
	g_autoptr(LatticeRoomListModel) rooms = lattice_room_list_model_new();
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_room_data_free);
	g_autoptr(LatticeRoomData) room = lattice_room_data_new("!a:example.org", "Alpha");
	g_autoptr(LatticeRoomData) dm = lattice_room_data_new("!b:example.org", "Bob");
	g_autoptr(GListModel) present = NULL;
	g_autoptr(GListModel) groups = NULL;
	g_autoptr(LatticeRoomListItem) first = NULL;
	g_autoptr(LatticeRoomListItem) second = NULL;
	g_autoptr(LatticeRoomGroup) group = NULL;
	g_autoptr(GError) error = NULL;
	guint start;
	guint end;
	guint i;
	const gchar *id;

	lattice_room_data_set_counts(room, 2, 0);
	lattice_room_data_set_activity(room, 500, NULL);
	lattice_room_data_set_flags(dm, LATTICE_ROOM_FLAGS_DM);
	lattice_room_list_model_update_room(rooms, room);
	lattice_room_list_model_update_room(rooms, dm);
	g_ptr_array_add(rows, folder_row("folder:photos", "Photos", 0));
	g_ptr_array_add(rows, folder_row("folder:deploys", "Deploys", 4));
	/* not folders: skipped */
	g_ptr_array_add(rows, folder_row("!c:example.org", "A room", 9));
	g_ptr_array_add(rows, folder_row("folder:", "Empty id", 1));
	g_ptr_array_add(rows, folder_row("folder:photos", "Twice", 1));
	lattice_room_list_model_set_smart_folders(rooms, rows);
	g_assert_cmpuint(lattice_room_list_model_get_n_smart_folders(rooms), ==, 2);
	g_assert_cmpuint(lattice_room_list_model_get_n_rooms(rooms), ==, 2);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(rooms)), ==, 4);

	/* first, in the user's order, their own section */
	first = g_list_model_get_item(G_LIST_MODEL(rooms), 0);
	second = g_list_model_get_item(G_LIST_MODEL(rooms), 1);
	g_assert_cmpstr(lattice_room_list_item_get_room_id(first), ==, "folder:photos");
	g_assert_cmpstr(lattice_room_list_item_get_smart_folder_id(first), ==, "photos");
	g_assert_cmpstr(lattice_room_list_item_get_smart_folder_id(second), ==, "deploys");
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(second), ==, 4);
	g_assert_cmpint(lattice_room_list_item_get_flags(second), ==, LATTICE_ROOM_FLAGS_SMART_FOLDER);
	id = lattice_room_list_model_get_section(rooms, 1, &start, &end);
	g_assert_cmpstr(id, ==, LATTICE_ROOM_GROUP_SMART_FOLDERS);
	g_assert_cmpuint(start, ==, 0);
	g_assert_cmpuint(end, ==, 2);
	g_assert_cmpstr(lattice_room_list_model_get_section(rooms, 2, NULL, NULL), !=, LATTICE_ROOM_GROUP_SMART_FOLDERS);
	g_assert_null(lattice_room_list_item_get_smart_folder_id(lattice_room_list_model_lookup(rooms, "!a:example.org")));
	present = lattice_room_list_model_list_present_groups(rooms);
	group = g_list_model_get_item(present, 0);
	g_assert_cmpstr(lattice_room_group_get_id(group), ==, LATTICE_ROOM_GROUP_SMART_FOLDERS);
	g_assert_cmpstr(lattice_room_group_get_name(group), ==, "Smart folders");
	g_assert_cmpint(lattice_room_group_get_kind(group), ==, LATTICE_ROOM_GROUP_KIND_SMART_FOLDERS);
	/* not a group rooms move to, nor one the order holds */
	groups = lattice_room_list_model_list_groups(rooms);
	for (i = 0; i < g_list_model_get_n_items(groups); i++)
	{
		g_autoptr(LatticeRoomGroup) g = g_list_model_get_item(groups, i);

		g_assert_cmpstr(lattice_room_group_get_id(g), !=, LATTICE_ROOM_GROUP_SMART_FOLDERS);
	}
	{
		const gchar *order[] = { LATTICE_ROOM_GROUP_SMART_FOLDERS, "u.work", NULL };
		g_auto(GStrv) normal = lattice_room_group_normalize_order(order);

		g_assert_false(g_strv_contains((const gchar * const *)normal, LATTICE_ROOM_GROUP_SMART_FOLDERS));
	}
	/* a room tagged with the folders' id is not put there */
	{
		g_autoptr(LatticeRoomData) tagged = lattice_room_data_new("!t:example.org", "Tagged");
		const gchar *tags[] = { LATTICE_ROOM_GROUP_SMART_FOLDERS, NULL };

		lattice_room_data_set_tags(tagged, tags);
		lattice_room_list_model_update_room(rooms, tagged);
		g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, "!t:example.org"), ==, LATTICE_ROOM_GROUP_ROOMS);
		lattice_room_list_model_remove_room(rooms, "!t:example.org");
	}
	/* the rooms' total is the rooms' */
	g_assert_cmpuint(lattice_room_list_model_get_total_unread(rooms), ==, 2);

	/* filters: a kind hides them, unread keeps those with new matches,
	 * search matches their names */
	lattice_room_list_model_set_filter(rooms, LATTICE_ROOM_FILTER_DMS);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(rooms)), ==, 1);
	lattice_room_list_model_set_filter(rooms, LATTICE_ROOM_FILTER_UNREAD);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(rooms)), ==, 2);
	lattice_room_list_model_set_filter(rooms, LATTICE_ROOM_FILTER_ALL);
	lattice_room_list_model_set_filter_text(rooms, "deplo");
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(rooms)), ==, 1);
	lattice_room_list_model_set_filter_text(rooms, NULL);

	/* collapsed like any group */
	{
		const gchar *collapsed[] = { LATTICE_ROOM_GROUP_SMART_FOLDERS, NULL };
		guint n;
		guint unread;

		lattice_room_list_model_set_collapsed_groups(rooms, collapsed);
		g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(rooms)), ==, 2);
		g_assert_true(lattice_room_list_model_get_group_summary(rooms, LATTICE_ROOM_GROUP_SMART_FOLDERS, &n, &unread,
		                                                        NULL));
		g_assert_cmpuint(n, ==, 2);
		g_assert_cmpuint(unread, ==, 1);
		lattice_room_list_model_set_collapsed_groups(rooms, NULL);
	}

	/* an update in place, a new order, then none */
	g_ptr_array_set_size(rows, 0);
	g_ptr_array_add(rows, folder_row("folder:deploys", "Deploys", 0));
	g_ptr_array_add(rows, folder_row("folder:photos", "Photos", 1));
	lattice_room_list_model_set_smart_folders(rooms, rows);
	g_clear_object(&first);
	first = g_list_model_get_item(G_LIST_MODEL(rooms), 0);
	g_assert_cmpstr(lattice_room_list_item_get_smart_folder_id(first), ==, "deploys");
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(first), ==, 0);
	lattice_room_list_model_set_smart_folders(rooms, NULL);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(rooms)), ==, 2);
	g_clear_object(&present);
	present = lattice_room_list_model_list_present_groups(rooms);
	g_clear_object(&group);
	group = g_list_model_get_item(present, 0);
	g_assert_cmpstr(lattice_room_group_get_id(group), !=, LATTICE_ROOM_GROUP_SMART_FOLDERS);
	(void)error;
}

/* The demo app keeps its folders' rows in its room list. */
static void
test_demo_rows(void)
{
	g_autoptr(LatticeApp) app = demo_app();
	LatticeSmartFolders *folders = lattice_app_get_smart_folders(app);
	LatticeRoomListModel *rooms = lattice_app_get_rooms(app);
	g_autoptr(LatticeRoomListItem) first = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_nonnull(lattice_smart_folders_add(folders, "Photos", "attachments | filter kind == \"image\"", &error));
	g_assert_cmpuint(lattice_room_list_model_get_n_smart_folders(rooms), ==, 1);
	first = g_list_model_get_item(G_LIST_MODEL(rooms), 0);
	g_assert_cmpstr(lattice_room_list_item_get_smart_folder_id(first), ==, "photos");
	g_assert_cmpstr(lattice_room_list_item_get_name(first), ==, "Photos");
	/* a room cannot be put there */
	{
		g_autoptr(LatticeRoomListItem) second = g_list_model_get_item(G_LIST_MODEL(rooms), 1);

		g_assert_false(lattice_app_set_room_group(app, lattice_room_list_item_get_room_id(second),
		                                          LATTICE_ROOM_GROUP_SMART_FOLDERS, &error));
	}
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* the folder's rows: its whole query, nothing of it new */
	{
		GAsyncResult *result = NULL;
		g_autoptr(LatticeQueryResult) rows = NULL;

		lattice_smart_folders_run_async(folders, "photos", NULL, mock_store_result, &result);
		mock_await(&result);
		rows = lattice_smart_folders_run_finish(folders, result, &error);
		g_clear_object(&result);
		g_assert_no_error(error);
		g_assert_cmpuint(lattice_query_result_get_n_rows(rows), >, 0);
		g_assert_nonnull(lattice_query_result_get_row_event_id(rows, 0));
		lattice_smart_folders_run_async(folders, "nope", NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_null(lattice_smart_folders_run_finish(folders, result, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
		g_clear_error(&error);
		g_clear_object(&result);
	}
	TH_WAIT_UNTIL(!lattice_smart_folders_get_busy(folders));
	g_assert_cmpuint(lattice_smart_folder_get_unread(lattice_smart_folders_lookup(folders, "photos")), ==, 0);
	g_assert_true(lattice_smart_folders_remove(folders, "photos"));
	g_assert_cmpuint(lattice_room_list_model_get_n_smart_folders(rooms), ==, 0);
}

/* ── with an account ─────────────────────────────────────────────────── */

#define TEST_TYPE_NOTIFIER (test_notifier_get_type())
G_DECLARE_FINAL_TYPE(TestNotifier, test_notifier, TEST, NOTIFIER, GObject)

struct _TestNotifier
{
	GObject    parent_instance;
	GPtrArray *watch;      /* LatticeNotification refs, REASON_WATCH only */
};

static void test_notifier_iface_init(LatticeNotifierInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestNotifier, test_notifier, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, test_notifier_iface_init))

static gboolean
test_notifier_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	(void)error;
	if (lattice_notification_get_reason(notification) == LATTICE_NOTIFICATION_REASON_WATCH)
		g_ptr_array_add(TEST_NOTIFIER(notifier)->watch, g_object_ref(notification));
	return TRUE;
}

static void
test_notifier_withdraw(
	LatticeNotifier *notifier,
	const gchar     *account_id,
	const gchar     *room_id
){
	(void)notifier;
	(void)account_id;
	(void)room_id;
}

static void
test_notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = test_notifier_show;
	iface->withdraw = test_notifier_withdraw;
}

static void
test_notifier_finalize(
	GObject *object
){
	g_ptr_array_unref(TEST_NOTIFIER(object)->watch);
	G_OBJECT_CLASS(test_notifier_parent_class)->finalize(object);
}

static void
test_notifier_class_init(
	TestNotifierClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = test_notifier_finalize;
}

static void
test_notifier_init(
	TestNotifier *self
){
	self->watch = g_ptr_array_new_with_free_func(g_object_unref);
}

static LatticeNotification *
watched(
	TestNotifier *notifier,
	const gchar  *event_id
){
	guint i;

	for (i = 0; i < notifier->watch->len; i++)
		if (g_strcmp0(lattice_notification_get_event_id(notifier->watch->pdata[i]), event_id) == 0)
			return notifier->watch->pdata[i];
	return NULL;
}

/* one message event of a timeline, at @ts_ms */
static gchar *
message(
	const gchar *sender,
	const gchar *event_id,
	gint64       ts_ms,
	const gchar *body
){
	return g_strdup_printf("{\"type\":\"m.room.message\",\"sender\":\"%s\",\"event_id\":\"%s\","
	                       "\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":{\"msgtype\":\"m.text\","
	                       "\"body\":\"%s\"}}", sender, event_id, ts_ms, body);
}

/* a sync batch @batch with @events (comma-joined JSON) in the main room */
static void
push_events(
	ThServer    *th,
	const gchar *batch,
	const gchar *events,
	gboolean     with_state
){
	g_autofree gchar *body = NULL;

	body = g_strdup_printf("{\"next_batch\":\"%s\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":{%s"
	                       "\"timeline\":{\"events\":[%s]}}}}}", batch,
	                       with_state
	                       ? "\"state\":{\"events\":["
	                         "{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\","
	                         "\"event_id\":\"$c\",\"origin_server_ts\":1,\"content\":{\"room_version\":\"11\"}},"
	                         "{\"type\":\"m.room.name\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\","
	                         "\"event_id\":\"$n\",\"origin_server_ts\":2,\"content\":{\"name\":\"Ops\"}},"
	                         "{\"type\":\"m.room.member\",\"state_key\":\"" TH_ALICE "\",\"sender\":\"" TH_ALICE "\","
	                         "\"event_id\":\"$ma\",\"origin_server_ts\":3,\"content\":{\"membership\":\"join\"}},"
	                         "{\"type\":\"m.room.member\",\"state_key\":\"" TH_BOB "\",\"sender\":\"" TH_BOB "\","
	                         "\"event_id\":\"$mb\",\"origin_server_ts\":4,\"content\":{\"membership\":\"join\","
	                         "\"displayname\":\"Bob\"}}]},"
	                       : "",
	                       events);
	th_push_sync(th, TH_ALICE_TOKEN, body);
	TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
}

/* a message time @ms after now: after anything seen so far, never far
 * ahead (a later "seen" must cover it) */
static gint64
soon(
	gint64 ms
){
	return g_get_real_time() / 1000 + ms;
}

#define FOLDERS_PATH "/_matrix/client/v3/user/" TH_ALICE "/account_data/" LATTICE_SMART_FOLDERS_EVENT

static void
test_account_watch(void)
{
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(TestNotifier) notifier = g_object_new(TEST_TYPE_NOTIFIER, NULL);
	g_autoptr(LatticeAccount) account = NULL;
	g_autofree gchar *dir = th_fresh_dir();
	g_autoptr(GError) error = NULL;
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	LatticeSmartFolders *folders;
	LatticeSmartFolder *deploys;
	LatticeNotification *n;
	const MockRequest *request;
	g_autofree gchar *old = message(TH_BOB, "$old", 1000, "deploy of last year");
	guint i;

	lattice_app_set_notifier(app, LATTICE_NOTIFIER(notifier));
	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	folders = lattice_app_get_smart_folders(app);
	lattice_smart_folders_set_watch_interval(folders, 0);
	/* history: an old match */
	push_events(th, "s1", old, TRUE);
	th_spin(50);

	/* a watched folder: stored once, nothing new in it */
	deploys = lattice_smart_folders_add(folders, "Deploys", DEPLOYS, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_smart_folders_set_watch(folders, "deploys", TRUE, FALSE, &error));
	TH_WAIT_UNTIL(th_count_prefix(th, "PUT", FOLDERS_PATH) == 1);
	request = th_last_prefix(th, "PUT", FOLDERS_PATH);
	g_assert_nonnull(request);
	if (request == NULL)
		return;
	g_assert_nonnull(strstr(request->body, "\"Deploys\""));
	g_assert_nonnull(strstr(request->body, "\"enabled\":true"));
	TH_WAIT_UNTIL(!lattice_smart_folders_get_busy(folders));
	g_assert_cmpuint(lattice_smart_folder_get_unread(deploys), ==, 0);

	/* two new matches, one that is not, one of our own: two notifications */
	{
		g_autofree gchar *a = message(TH_BOB, "$d1", soon(1), "deploy started");
		g_autofree gchar *b = message(TH_BOB, "$x1", soon(2), "lunch?");
		g_autofree gchar *c = message(TH_ALICE, "$mine", soon(3), "my deploy");
		g_autofree gchar *d = message(TH_BOB, "$d2", soon(4), "deploy finished");
		g_autofree gchar *events = g_strjoin(",", a, b, c, d, NULL);

		push_events(th, "s2", events, FALSE);
	}
	TH_WAIT_UNTIL(notifier->watch->len >= 2 && !lattice_smart_folders_get_busy(folders));
	th_spin(100);
	g_assert_cmpuint(notifier->watch->len, ==, 2);
	n = watched(notifier, "$d1");
	g_assert_nonnull(n);
	g_assert_nonnull(watched(notifier, "$d2"));
	g_assert_null(watched(notifier, "$old"));
	g_assert_null(watched(notifier, "$mine"));
	g_assert_cmpstr(lattice_notification_get_title(n), ==, "Deploys");
	g_assert_cmpstr(lattice_notification_get_room_id(n), ==, MAIN_ROOM);
	g_assert_cmpstr(lattice_notification_get_account_id(n), ==, TH_ALICE);
	/* notifications.show_content is off: who and where, not what */
	g_assert_null(strstr(lattice_notification_get_body(n), "deploy"));
	g_assert_true(lattice_notification_get_sound(n) == lattice_config_get_boolean(config, "notifications.sound"));
	TH_WAIT_UNTIL(lattice_smart_folder_get_unread(deploys) == 2);
	{
		g_autoptr(LatticeRoomListItem) row = g_list_model_get_item(G_LIST_MODEL(lattice_app_get_rooms(app)), 0);

		g_assert_cmpstr(lattice_room_list_item_get_smart_folder_id(row), ==, "deploys");
		g_assert_cmpuint(lattice_room_list_item_get_unread_count(row), ==, 2);
	}

	/* one more: one more notification, the first two not again */
	{
		g_autofree gchar *a = message(TH_BOB, "$d3", soon(1), "deploy rolled back");

		push_events(th, "s3", a, FALSE);
	}
	TH_WAIT_UNTIL(notifier->watch->len >= 3 && !lattice_smart_folders_get_busy(folders));
	th_spin(100);
	g_assert_cmpuint(notifier->watch->len, ==, 3);
	g_assert_nonnull(watched(notifier, "$d3"));
	TH_WAIT_UNTIL(lattice_smart_folder_get_unread(deploys) == 3);
	/* a batch with nothing new notifies of nothing */
	{
		g_autofree gchar *a = message(TH_BOB, "$x2", soon(1), "coffee");

		push_events(th, "s4", a, FALSE);
	}
	th_spin(200);
	TH_WAIT_UNTIL(!lattice_smart_folders_get_busy(folders));
	g_assert_cmpuint(notifier->watch->len, ==, 3);

	/* opened: nothing new any more */
	th_spin(20);
	lattice_smart_folders_mark_seen(folders, "deploys");
	g_assert_cmpuint(lattice_smart_folder_get_unread(deploys), ==, 0);
	th_spin(20);

	/* quiet, with the text, and many at once: three, then "and 2 more" */
	g_assert_true(lattice_smart_folders_set_watch(folders, "deploys", TRUE, TRUE, &error));
	g_assert_true(lattice_config_set_boolean(config, "notifications.show_content", TRUE, &error));
	g_assert_no_error(error);
	{
		GString *events = g_string_new(NULL);

		for (i = 0; i < 5; i++)
		{
			g_autofree gchar *id = g_strdup_printf("$m%u", i);
			g_autofree gchar *a = message(TH_BOB, id, soon(1) + i, "deploy wave");

			g_string_append_printf(events, "%s%s", i > 0 ? "," : "", a);
		}
		push_events(th, "s5", events->str, FALSE);
		g_string_free(events, TRUE);
	}
	TH_WAIT_UNTIL(notifier->watch->len >= 7 && !lattice_smart_folders_get_busy(folders));
	th_spin(100);
	g_assert_cmpuint(notifier->watch->len, ==, 7);
	n = notifier->watch->pdata[3];
	g_assert_nonnull(strstr(lattice_notification_get_body(n), "deploy wave"));
	g_assert_false(lattice_notification_get_sound(n));
	n = notifier->watch->pdata[6];
	g_assert_cmpstr(lattice_notification_get_body(n), ==, "and 2 more");
	g_assert_null(lattice_notification_get_event_id(n));
	TH_WAIT_UNTIL(lattice_smart_folder_get_unread(deploys) == 5);

	/* the app lock closed: nothing runs, nothing notifies */
	{
		LatticeAppLock *lock = lattice_app_get_app_lock(app);
		GAsyncResult *result = NULL;
		g_autofree gchar *a = message(TH_BOB, "$locked", soon(1), "deploy while locked");

		lattice_app_lock_set_secret_async(lock, "2468", NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_true(lattice_app_lock_set_secret_finish(lock, result, &error));
		g_assert_no_error(error);
		g_clear_object(&result);
		g_assert_true(lattice_app_lock_lock(lock, &error));
		push_events(th, "s6", a, FALSE);
		th_spin(300);
		TH_WAIT_UNTIL(!lattice_smart_folders_get_busy(folders));
		g_assert_cmpuint(notifier->watch->len, ==, 7);
		g_assert_null(watched(notifier, "$locked"));
		g_assert_cmpuint(lattice_smart_folder_get_unread(deploys), ==, 5);
	}

	/* the folders from another device replace ours; ours went out once more
	 * first (the quiet watch's save: an edit of ours still waiting to go
	 * out would be written over theirs, by design) */
	TH_WAIT_UNTIL(th_count_prefix(th, "PUT", FOLDERS_PATH) == 2);
	th_push_sync(th, TH_ALICE_TOKEN, "{\"next_batch\":\"s7\",\"account_data\":{\"events\":[{\"type\":\""
	             LATTICE_SMART_FOLDERS_EVENT "\",\"content\":{\"version\":1,\"folders\":["
	             "{\"id\":\"tv\",\"name\":\"From the TV\",\"query\":\"attachments\"}]}}]}}");
	TH_WAIT_UNTIL(lattice_smart_folders_lookup(folders, "tv") != NULL);
	g_assert_null(lattice_smart_folders_lookup(folders, "deploys"));
	g_assert_cmpuint(lattice_room_list_model_get_n_smart_folders(lattice_app_get_rooms(app)), ==, 1);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&account);
	g_clear_object(&app);
	th_server_free(th);
}

/* the default dashboard's "Messages this week", drawn before there are any:
 * it does not stay at "No results" until its interval is over */
static void
test_query_widget_follows(void)
{
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(LatticeWidgetInstance) w = NULL;
	g_autoptr(GHashTable) options = g_hash_table_new(g_str_hash, g_str_equal);
	g_autofree gchar *dir = th_fresh_dir();
	g_autofree gchar *event = message(TH_BOB, "$today", soon(0), "hello");
	g_autoptr(GError) error = NULL;
	LatticeAccountManager *manager = lattice_app_get_accounts(app);

	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	g_hash_table_insert(options, (gpointer)"query",
	                    (gpointer)"messages | filter ts > ago(7d) | summarize n = count(), by: {day = bin(ts, 1d)}"
	                              " | sort day");
	w = lattice_widget_registry_create_instance(lattice_app_get_widget_registry(app), "lql.query", NULL, options, &error);
	g_assert_no_error(error);
	/* the shortest interval is longer than the wait below */
	lattice_widget_instance_set_visible(w, TRUE);
	account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	th_spin(1500);
	TH_WAIT_UNTIL(lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_READY);
	g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(w)), ==, LATTICE_WIDGET_DATA_EMPTY);

	push_events(th, "s1", event, TRUE);
	TH_WAIT_UNTIL(lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_READY &&
	              lattice_widget_data_get_kind(lattice_widget_instance_get_data(w)) != LATTICE_WIDGET_DATA_EMPTY);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&w);
	g_clear_object(&account);
	g_clear_object(&app);
	th_server_free(th);
}

static void
on_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	(void)account;
	g_assert_nonnull(strstr(message, "smart folders"));
	(*(guint *)user_data)++;
}

/* a refused write is told to the user and tried again; what was written
 * before it, coming back late, takes nothing away */
static void
test_save_retry(void)
{
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeAccount) account = NULL;
	g_autofree gchar *dir = th_fresh_dir();
	g_autofree gchar *echo = NULL;
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	LatticeSmartFolders *folders;
	const MockRequest *request;
	guint failed = 0;

	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	folders = lattice_app_get_smart_folders(app);
	g_signal_connect(account, "action-failed", G_CALLBACK(on_failed), &failed);
	g_assert_nonnull(lattice_smart_folders_add(folders, "One", DEPLOYS, NULL));
	TH_WAIT_UNTIL(th_count_prefix(th, "PUT", FOLDERS_PATH) == 1);
	request = th_last_prefix(th, "PUT", FOLDERS_PATH);
	echo = g_strdup_printf("{\"next_batch\":\"f1\",\"account_data\":{\"events\":[{\"type\":\""
	                       LATTICE_SMART_FOLDERS_EVENT "\",\"content\":%s}]}}", request->body);
	th_spin(100);

	th->fail_account_data = 1;
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "could not store the smart folders*");
	g_assert_nonnull(lattice_smart_folders_add(folders, "Two", DEPLOYS, NULL));
	TH_WAIT_UNTIL(failed == 1);
	g_test_assert_expected_messages();
	th_push_sync(th, TH_ALICE_TOKEN, echo);
	TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
	th_spin(50);
	g_assert_nonnull(lattice_smart_folders_lookup(folders, "two"));
	TH_WAIT_UNTIL(th_count_prefix(th, "PUT", FOLDERS_PATH) == 3);
	request = th_last_prefix(th, "PUT", FOLDERS_PATH);
	g_assert_nonnull(strstr(request->body, "\"Two\""));
	th_spin(100);
	th_push_sync(th, TH_ALICE_TOKEN, echo);
	TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
	th_spin(50);
	g_assert_nonnull(lattice_smart_folders_lookup(folders, "two"));
	g_assert_cmpuint(failed, ==, 1);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&account);
	g_clear_object(&app);
	th_server_free(th);
}

/* @events in @room_id for the account of @token, @user having joined it */
static void
push_room(
	ThServer    *th,
	const gchar *token,
	const gchar *user,
	const gchar *batch,
	const gchar *room_id,
	const gchar *events
){
	g_autofree gchar *body = NULL;

	body = g_strdup_printf("{\"next_batch\":\"%s\",\"rooms\":{\"join\":{\"%s\":{\"state\":{\"events\":["
	                       "{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\","
	                       "\"event_id\":\"$c%s\",\"origin_server_ts\":1,\"content\":{\"room_version\":\"11\"}},"
	                       "{\"type\":\"m.room.member\",\"state_key\":\"%s\",\"sender\":\"%s\","
	                       "\"event_id\":\"$j%s\",\"origin_server_ts\":3,\"content\":{\"membership\":\"join\"}}]},"
	                       "\"timeline\":{\"events\":[%s]}}}}}", batch, room_id, batch, user, user, batch, events);
	th_push_sync(th, token, body);
	TH_WAIT_UNTIL(th_sync_idle(th, token));
}

/* the rows of @query, their first column joined by spaces */
static gchar *
first_column(
	LatticeApp  *app,
	const gchar *query
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) result = NULL;
	GString *out = g_string_new(NULL);
	guint r;

	result = lattice_query_engine_run_sync(lattice_app_get_query_engine(app), query, NULL, &error);
	g_assert_no_error(error);
	for (r = 0; r < lattice_query_result_get_n_rows(result); r++)
		g_string_append_printf(out, "%s%s", r > 0 ? " " : "", lattice_query_result_get_cell(result, r, 0));
	return g_string_free(out, FALSE);
}

/*
 * Two accounts, one of the rooms shared: a message is one row, once in a
 * count and in a limit; what either account sent is the user's own; and a
 * watch's notification names the account that has the room.
 */
static void
test_two_accounts(void)
{
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(TestNotifier) notifier = g_object_new(TEST_TYPE_NOTIFIER, NULL);
	g_autoptr(LatticeAccount) alice = NULL;
	g_autoptr(LatticeAccount) bob = NULL;
	g_autofree gchar *dir = th_fresh_dir();
	g_autoptr(GError) error = NULL;
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	LatticeSmartFolders *folders;
	LatticeSmartFolder *deploys;

	lattice_app_set_notifier(app, LATTICE_NOTIFIER(notifier));
	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	alice = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	bob = th_login(th, manager, TH_BOB, "battery staple", TH_BOB_TOKEN);
	lattice_account_manager_set_active(manager, TH_ALICE, NULL);
	folders = lattice_app_get_smart_folders(app);
	lattice_smart_folders_set_watch_interval(folders, 0);
	deploys = lattice_smart_folders_add(folders, "Deploys", DEPLOYS, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_smart_folders_set_watch(folders, "deploys", TRUE, FALSE, &error));
	TH_WAIT_UNTIL(!lattice_smart_folders_get_busy(folders));

	/* the same three messages for both, one of them from each account */
	{
		g_autofree gchar *a = message("@carol:mock.test", "$s1", soon(1), "deploy one");
		g_autofree gchar *b = message(TH_BOB, "$s2", soon(2), "deploy two");
		g_autofree gchar *c = message(TH_ALICE, "$s3", soon(3), "deploy three");
		g_autofree gchar *events = g_strjoin(",", a, b, c, NULL);

		push_room(th, TH_BOB_TOKEN, TH_BOB, "b1", MAIN_ROOM, events);
		push_room(th, TH_ALICE_TOKEN, TH_ALICE, "a1", MAIN_ROOM, events);
	}
	{
		g_autofree gchar *ids = first_column(app, "messages | sort ts | fields event_id");
		g_autofree gchar *limited = first_column(app, "messages | limit 2 | fields event_id");
		g_autofree gchar *counted = first_column(app, "messages | summarize n = count()");
		g_autofree gchar *mine = first_column(app, "messages | filter mine | sort ts | fields event_id");
		g_autofree gchar *accounts = first_column(app, "messages | dedup account | fields account");

		g_assert_cmpstr(ids, ==, "$s1 $s2 $s3");
		g_assert_cmpstr(limited, ==, "$s3 $s2");
		g_assert_cmpstr(counted, ==, "3");
		g_assert_cmpstr(mine, ==, "$s2 $s3");
		g_assert_cmpstr(accounts, ==, TH_ALICE);
	}
	TH_WAIT_UNTIL(notifier->watch->len >= 1 && !lattice_smart_folders_get_busy(folders));
	th_spin(100);
	g_assert_cmpuint(notifier->watch->len, ==, 1);
	g_assert_nonnull(watched(notifier, "$s1"));
	g_assert_cmpstr(lattice_notification_get_account_id(watched(notifier, "$s1")), ==, TH_ALICE);
	TH_WAIT_UNTIL(lattice_smart_folder_get_unread(deploys) == 1);

	/* a match in a room only bob has */
	{
		g_autofree gchar *a = message("@carol:mock.test", "$o1", soon(1), "deploy four");
		g_autofree gchar *b = message("@carol:mock.test", "$x9", soon(1), "lunch");

		push_room(th, TH_BOB_TOKEN, TH_BOB, "b2", "!bobs:mock.test", a);
		push_room(th, TH_ALICE_TOKEN, TH_ALICE, "a2", MAIN_ROOM, b);
	}
	TH_WAIT_UNTIL(notifier->watch->len >= 2 && !lattice_smart_folders_get_busy(folders));
	g_assert_nonnull(watched(notifier, "$o1"));
	g_assert_cmpstr(lattice_notification_get_account_id(watched(notifier, "$o1")), ==, TH_BOB);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&alice);
	g_clear_object(&bob);
	g_clear_object(&app);
	th_server_free(th);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/smart-folders/query-widget-follows", test_query_widget_follows);
	g_test_add_func("/smart-folders/round-trip", test_round_trip);
	g_test_add_func("/smart-folders/limits", test_limits);
	g_test_add_func("/smart-folders/invalid-query", test_invalid_query);
	g_test_add_func("/smart-folders/untrusted", test_untrusted);
	g_test_add_func("/smart-folders/no-server-search", test_no_server_search);
	g_test_add_func("/smart-folders/room-list-section", test_room_list_section);
	g_test_add_func("/smart-folders/demo-rows", test_demo_rows);
	g_test_add_func("/smart-folders/account-watch", test_account_watch);
	g_test_add_func("/smart-folders/two-accounts", test_two_accounts);
	g_test_add_func("/smart-folders/save-retry", test_save_retry);
	return g_test_run();
}
