/* test-dashboard.c - dashboards and room sidebar widgets, and their sync
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * In memory (a registry with a fake provider of two types):
 *
 *   - the default layout: Home, its widgets laid out without overlaps,
 *     and the default sidebar widget; to_json() / load_json() round trip;
 *   - dashboards: add (names, ids, the cap), remove (not the last; the
 *     active one moves), rename, active;
 *   - the grid: first free spot, move and resize push others down, never
 *     an overlap, columns narrowing widgets, keyboard neighbours;
 *   - a stored layout from a stranger: not JSON, not an object, too big,
 *     too deep, a newer format (refused, layout unchanged); bad ids,
 *     duplicates, bad room ids, non-string settings, overlaps, counts over
 *     the caps (skipped or fixed); an unknown type kept, UNAVAILABLE, and
 *     written back as read;
 *   - reloading keeps the widgets that stayed (same objects, same data);
 *   - room sidebar widgets: every room and one room, an edit of an every
 *     room widget seen in all rooms, removing, the caps.
 *
 * With an account (the in-process mock homeserver): the stored layout
 * follows the account, an edit is written once after the delay, a layout
 * from another device replaces ours, our own write echoed back is not
 * read again, and a newer format is never written over.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#include <string.h>

/* ── a fake provider: test.card (anywhere), test.room (rooms only) ───── */

#define TEST_TYPE_PROVIDER (test_provider_get_type())
G_DECLARE_FINAL_TYPE(TestProvider, test_provider, TEST, PROVIDER, GObject)

struct _TestProvider
{
	GObject parent_instance;
	guint   renders;
};

static void test_provider_iface_init(LatticeWidgetProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestProvider, test_provider, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_WIDGET_PROVIDER, test_provider_iface_init))

static GPtrArray *
provider_list_types(
	LatticeWidgetProvider *provider
){
	GPtrArray *types = g_ptr_array_new_with_free_func(g_object_unref);
	LatticeWidgetType *card;
	LatticeWidgetType *room;
	g_autoptr(LatticeWidgetField) text = NULL;

	card = lattice_widget_type_new("test.card", "Card", NULL,
	                               LATTICE_WIDGET_CONTEXT_DASHBOARD | LATTICE_WIDGET_CONTEXT_ROOM, NULL);
	lattice_widget_type_set_size(card, 2, 1);
	text = lattice_widget_field_new("text", LATTICE_WIDGET_FIELD_TEXT, "Text", NULL);
	lattice_widget_field_set_default(text, "hello", NULL);
	lattice_widget_type_add_field(card, text);
	g_ptr_array_add(types, card);
	room = lattice_widget_type_new("test.room", "Room card", NULL, LATTICE_WIDGET_CONTEXT_ROOM, NULL);
	g_ptr_array_add(types, room);
	return types;
}

static void
provider_render_async(
	LatticeWidgetProvider *provider,
	LatticeWidgetType     *type,
	LatticeWidgetInstance *instance,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task = g_task_new(provider, cancellable, callback, user_data);

	TEST_PROVIDER(provider)->renders++;
	g_task_return_pointer(task, lattice_widget_data_new_text(lattice_widget_instance_get_config(instance, "text")),
	                      g_object_unref);
	g_object_unref(task);
}

static LatticeWidgetData *
provider_render_finish(
	LatticeWidgetProvider  *provider,
	GAsyncResult           *result,
	GError                **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_provider_iface_init(
	LatticeWidgetProviderInterface *iface
){
	iface->list_types = provider_list_types;
	iface->render_async = provider_render_async;
	iface->render_finish = provider_render_finish;
}

static void
test_provider_class_init(
	TestProviderClass *klass
){
	(void)klass;
}

static void
test_provider_init(
	TestProvider *self
){
	(void)self;
}

static LatticeWidgetRegistry *
registry_new(void)
{
	LatticeWidgetRegistry *registry = lattice_widget_registry_new();
	g_autoptr(TestProvider) p = g_object_new(TEST_TYPE_PROVIDER, NULL);

	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(p));
	return registry;
}

/* ── helpers ─────────────────────────────────────────────────────────── */

/* no two widgets of @board share a cell, and every widget is inside the grid */
static void
assert_no_overlap(
	LatticeDashboardBoard *board
){
	GListModel *widgets = lattice_dashboard_board_get_widgets(board);
	g_autoptr(GHashTable) cells = g_hash_table_new(g_direct_hash, g_direct_equal);
	guint columns = lattice_dashboard_board_get_columns(board);
	guint n = g_list_model_get_n_items(widgets);
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(widgets, i);
		guint c;
		guint r;
		guint width;
		guint height;
		guint x;
		guint y;

		lattice_widget_instance_get_geometry(w, &c, &r, &width, &height);
		g_assert_cmpuint(c + width, <=, columns);
		for (y = r; y < r + height; y++)
		{
			for (x = c; x < c + width; x++)
			{
				gpointer key = GUINT_TO_POINTER(y * 100 + x + 1);

				if (g_hash_table_contains(cells, key))
					g_error("cell %u,%u is taken twice", x, y);
				g_hash_table_add(cells, key);
			}
		}
	}
}

static void
geometry(
	LatticeWidgetInstance *w,
	guint                 *c,
	guint                 *r,
	guint                 *width,
	guint                 *height
){
	lattice_widget_instance_get_geometry(w, c, r, width, height);
}

static void
spin(
	guint ms
){
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

/* ── the default layout ──────────────────────────────────────────────── */

static void
test_default_layout(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = registry_new();
	g_autoptr(LatticeDashboard) dashboard = lattice_dashboard_new(registry);
	g_autoptr(LatticeDashboard) copy = lattice_dashboard_new(registry);
	LatticeDashboardBoard *home;
	g_autofree gchar *json = NULL;
	g_autofree gchar *again = NULL;
	g_autoptr(GError) error = NULL;
	GListModel *room;

	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_get_boards(dashboard)), ==, 1);
	home = lattice_dashboard_get_active(dashboard);
	g_assert_cmpstr(lattice_dashboard_board_get_id(home), ==, "home");
	g_assert_cmpstr(lattice_dashboard_board_get_name(home), ==, "Home");
	g_assert_cmpuint(lattice_dashboard_board_get_columns(home), ==, 4);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_board_get_widgets(home)), ==, 6);
	assert_no_overlap(home);
	g_assert_nonnull(lattice_dashboard_board_lookup(home, "inbox"));
	g_assert_cmpuint(lattice_dashboard_board_get_n_rows(home), ==, 6);
	/* memory only, and nothing edited yet */
	g_assert_false(lattice_dashboard_get_synced(dashboard));
	g_assert_false(lattice_dashboard_get_dirty(dashboard));

	/* the default sidebar widget, made for the room */
	room = lattice_dashboard_get_room_widgets(dashboard, "!a:example.org");
	g_assert_cmpuint(g_list_model_get_n_items(room), ==, 1);
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(room, 0);

		g_assert_cmpstr(lattice_widget_instance_get_type_id(w), ==, "lql.query");
		g_assert_cmpstr(lattice_widget_instance_get_room_id(w), ==, "!a:example.org");
		g_assert_cmpstr(lattice_widget_instance_get_title(w), ==, "Who talks here");
		/* the type is not in this registry: unavailable, settings kept */
		g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_UNAVAILABLE);
		g_assert_nonnull(strstr(lattice_widget_instance_get_config(w, "query"), "here()"));
		g_assert_true(lattice_dashboard_is_every_room_widget(dashboard, w));
	}
	/* the same list again (kept, not rebuilt) */
	g_assert_true(lattice_dashboard_get_room_widgets(dashboard, "!a:example.org") == room);

	/* the JSON round trip is exact */
	json = lattice_dashboard_to_json(dashboard);
	g_assert_nonnull(strstr(json, "\"version\":1"));
	g_assert_true(lattice_dashboard_load_json(copy, json, &error));
	g_assert_no_error(error);
	again = lattice_dashboard_to_json(copy);
	g_assert_cmpstr(json, ==, again);
}

/* ── dashboards ──────────────────────────────────────────────────────── */

static void
test_boards(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = registry_new();
	g_autoptr(LatticeDashboard) dashboard = lattice_dashboard_new(registry);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *long_name = g_strnfill(LATTICE_DASHBOARD_NAME_MAX + 1, 'n');
	LatticeDashboardBoard *work;
	LatticeDashboardBoard *work2;
	guint changes = 0;
	guint i;

	g_signal_connect_swapped(dashboard, "changed", G_CALLBACK(g_atomic_int_inc), &changes);
	work = lattice_dashboard_add_board(dashboard, "  Work: Ops!  ", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_dashboard_board_get_name(work), ==, "Work: Ops!");
	g_assert_cmpstr(lattice_dashboard_board_get_id(work), ==, "work-ops");
	g_assert_cmpuint(changes, ==, 1);
	g_assert_true(lattice_dashboard_get_dirty(dashboard));
	/* the same name again: a unique id */
	work2 = lattice_dashboard_add_board(dashboard, "Work: Ops!", NULL);
	g_assert_cmpstr(lattice_dashboard_board_get_id(work2), ==, "work-ops-2");

	/* bad names */
	g_assert_null(lattice_dashboard_add_board(dashboard, "   ", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_dashboard_add_board(dashboard, long_name, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_dashboard_board_rename(work, "", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_true(lattice_dashboard_board_rename(work, "On call", NULL));
	g_assert_cmpstr(lattice_dashboard_board_get_name(work), ==, "On call");

	/* the active one */
	g_assert_false(lattice_dashboard_set_active(dashboard, "nope"));
	g_assert_true(lattice_dashboard_set_active(dashboard, "work-ops"));
	g_assert_true(lattice_dashboard_get_active(dashboard) == work);
	/* removing it: the first becomes active */
	g_assert_true(lattice_dashboard_remove_board(dashboard, "work-ops", NULL));
	g_assert_cmpstr(lattice_dashboard_board_get_id(lattice_dashboard_get_active(dashboard)), ==, "home");
	g_assert_false(lattice_dashboard_remove_board(dashboard, "work-ops", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* the cap */
	for (i = g_list_model_get_n_items(lattice_dashboard_get_boards(dashboard)); i < LATTICE_DASHBOARD_MAX_BOARDS; i++)
		g_assert_nonnull(lattice_dashboard_add_board(dashboard, "more", NULL));
	g_assert_null(lattice_dashboard_add_board(dashboard, "one too many", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* never the last one */
	while (g_list_model_get_n_items(lattice_dashboard_get_boards(dashboard)) > 1)
	{
		g_autoptr(LatticeDashboardBoard) b = g_list_model_get_item(lattice_dashboard_get_boards(dashboard), 0);

		g_assert_true(lattice_dashboard_remove_board(dashboard, lattice_dashboard_board_get_id(b), NULL));
	}
	{
		LatticeDashboardBoard *last = lattice_dashboard_get_active(dashboard);

		g_assert_false(lattice_dashboard_remove_board(dashboard, lattice_dashboard_board_get_id(last), &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	}
}

/* ── the grid ────────────────────────────────────────────────────────── */

static void
test_grid(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = registry_new();
	g_autoptr(LatticeDashboard) dashboard = lattice_dashboard_new(registry);
	g_autoptr(GError) error = NULL;
	LatticeDashboardBoard *board;
	LatticeWidgetInstance *a;
	LatticeWidgetInstance *b;
	LatticeWidgetInstance *c;
	g_autoptr(LatticeWidgetInstance) room_widget = NULL;
	guint col;
	guint row;
	guint width;
	guint height;
	guint i;

	board = lattice_dashboard_add_board(dashboard, "Grid", NULL);
	/* 2 wide each: a at 0,0, b at 2,0, c at 0,1 */
	a = lattice_dashboard_add_widget(dashboard, board, "test.card", NULL, &error);
	g_assert_no_error(error);
	b = lattice_dashboard_add_widget(dashboard, board, "test.card", NULL, NULL);
	c = lattice_dashboard_add_widget(dashboard, board, "test.card", NULL, NULL);
	geometry(a, &col, &row, &width, &height);
	g_assert_cmpuint(col, ==, 0);
	g_assert_cmpuint(row, ==, 0);
	g_assert_cmpuint(width, ==, 2);
	geometry(b, &col, &row, NULL, NULL);
	g_assert_cmpuint(col, ==, 2);
	g_assert_cmpuint(row, ==, 0);
	geometry(c, &col, &row, NULL, NULL);
	g_assert_cmpuint(col, ==, 0);
	g_assert_cmpuint(row, ==, 1);
	assert_no_overlap(board);

	/* a room-only type, a room widget, a widget twice: refused */
	g_assert_null(lattice_dashboard_add_widget(dashboard, board, "test.room", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	room_widget = lattice_widget_registry_create_instance(registry, "test.card", "!r:example.org", NULL, NULL);
	g_assert_false(lattice_dashboard_board_add(board, room_widget, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_dashboard_board_add(board, a, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* moving c onto a: c keeps the spot, a moves down */
	g_assert_true(lattice_dashboard_board_move(board, lattice_widget_instance_get_id(c), 0, 0));
	geometry(c, &col, &row, NULL, NULL);
	g_assert_cmpuint(col, ==, 0);
	g_assert_cmpuint(row, ==, 0);
	geometry(a, NULL, &row, NULL, NULL);
	g_assert_cmpuint(row, >=, 1);
	assert_no_overlap(board);
	/* moving past the edge: kept inside */
	g_assert_true(lattice_dashboard_board_move(board, lattice_widget_instance_get_id(b), 99, 0));
	geometry(b, &col, NULL, NULL, NULL);
	g_assert_cmpuint(col, ==, 2);
	assert_no_overlap(board);
	g_assert_false(lattice_dashboard_board_move(board, "nope", 0, 0));

	/* resizing: clamped to the grid, others pushed */
	g_assert_true(lattice_dashboard_board_resize(board, lattice_widget_instance_get_id(c), 9, 2));
	geometry(c, &col, &row, &width, &height);
	g_assert_cmpuint(width, ==, 4);
	g_assert_cmpuint(height, ==, 2);
	assert_no_overlap(board);

	/* fewer columns: narrowed, still no overlap */
	lattice_dashboard_board_set_columns(board, 1);
	geometry(c, NULL, NULL, &width, NULL);
	g_assert_cmpuint(width, ==, 1);
	assert_no_overlap(board);
	lattice_dashboard_board_set_columns(board, 4);

	/* neighbours: from nothing, the top-left; then down from it */
	g_assert_true(lattice_dashboard_board_find_neighbour(board, NULL, 0, 1) == c);
	g_assert_nonnull(lattice_dashboard_board_find_neighbour(board, lattice_widget_instance_get_id(c), 0, 1));
	g_assert_null(lattice_dashboard_board_find_neighbour(board, lattice_widget_instance_get_id(c), 0, -1));

	/* removing (the board held the only reference: keep the id) */
	{
		g_autofree gchar *b_id = g_strdup(lattice_widget_instance_get_id(b));

		g_assert_true(lattice_dashboard_board_remove(board, b_id));
		g_assert_false(lattice_dashboard_board_remove(board, b_id));
		g_assert_null(lattice_dashboard_board_lookup(board, b_id));
	}

	/* the cap */
	for (i = g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board)); i < LATTICE_DASHBOARD_MAX_WIDGETS;
	     i++)
		g_assert_nonnull(lattice_dashboard_add_widget(dashboard, board, "test.card", NULL, NULL));
	g_assert_null(lattice_dashboard_add_widget(dashboard, board, "test.card", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	assert_no_overlap(board);
}

/* ── a stranger's layout ─────────────────────────────────────────────── */

static void
assert_load_fails(
	LatticeDashboard *dashboard,
	const gchar      *json,
	gint              code
){
	g_autofree gchar *before = lattice_dashboard_to_json(dashboard);
	g_autofree gchar *after = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_false(lattice_dashboard_load_json(dashboard, json, &error));
	g_assert_error(error, LATTICE_ERROR, code);
	after = lattice_dashboard_to_json(dashboard);
	g_assert_cmpstr(before, ==, after);
}

static void
test_untrusted(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = registry_new();
	g_autoptr(LatticeDashboard) dashboard = lattice_dashboard_new(registry);
	g_autoptr(GString) deep = g_string_new("{\"x\":");
	g_autoptr(GString) big = g_string_new("{\"pad\":\"");
	g_autoptr(GString) many = g_string_new("{\"version\":1,\"dashboards\":[");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *json = NULL;
	LatticeDashboardBoard *main_board;
	LatticeWidgetInstance *w;
	GListModel *room;
	guint i;

	/* not a layout at all: nothing changes */
	assert_load_fails(dashboard, "not json", LATTICE_ERROR_INVALID);
	assert_load_fails(dashboard, "[1,2]", LATTICE_ERROR_INVALID);
	for (i = 0; i < 20; i++)
		g_string_append_c(deep, '[');
	for (i = 0; i < 20; i++)
		g_string_append_c(deep, ']');
	g_string_append_c(deep, '}');
	assert_load_fails(dashboard, deep->str, LATTICE_ERROR_INVALID);
	while (big->len <= LATTICE_DASHBOARD_JSON_MAX)
		g_string_append(big, "xxxxxxxxxxxxxxxx");
	g_string_append(big, "\"}");
	assert_load_fails(dashboard, big->str, LATTICE_ERROR_INVALID);
	assert_load_fails(dashboard, "{\"version\":2,\"dashboards\":[]}", LATTICE_ERROR_NOT_SUPPORTED);

	/* junk among good entries: the junk goes, the rest stays, overlaps are fixed */
	g_assert_true(lattice_dashboard_load_json(dashboard,
		"{\"version\":1,\"active\":\"gone\",\"dashboards\":["
		" {\"id\":\"main\",\"name\":\"Main\\u0007board\",\"columns\":99,\"widgets\":["
		"  {\"id\":\"one\",\"type\":\"test.card\",\"col\":0,\"row\":0,\"w\":2,\"h\":1,"
		"   \"config\":{\"text\":\"hi\",\"num\":5,\"Bad Key\":\"x\"}},"
		"  {\"id\":\"one\",\"type\":\"test.card\"},"
		"  {\"id\":\"two\",\"type\":\"test.card\",\"col\":0,\"row\":0,\"w\":2,\"h\":1,\"title\":\"Two\"},"
		"  {\"id\":\"../x\",\"type\":\"test.card\"},"
		"  {\"id\":\"three\",\"type\":\"NOT A TYPE\"},"
		"  {\"id\":\"ghost\",\"type\":\"plugin.missing.thing\",\"col\":3,\"row\":5,\"refresh\":600,"
		"   \"config\":{\"secret_url\":\"https://example.org\"}},"
		"  \"not an object\"]},"
		" {\"id\":\"main\",\"name\":\"duplicate\"},"
		" {\"id\":\"Bad Id\",\"name\":\"bad\"}],"
		"\"room_sidebar\":{\"all\":[{\"id\":\"r1\",\"type\":\"test.room\"}],"
		" \"rooms\":{\"!a:example.org\":[{\"id\":\"r2\",\"type\":\"test.card\",\"title\":\"Mine\"}],"
		"  \"#alias:example.org\":[{\"id\":\"r3\",\"type\":\"test.card\"}],"
		"  \"!empty:example.org\":[]}}}", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_get_boards(dashboard)), ==, 1);
	main_board = lattice_dashboard_get_active(dashboard);
	g_assert_cmpstr(lattice_dashboard_board_get_id(main_board), ==, "main");
	g_assert_cmpstr(lattice_dashboard_board_get_name(main_board), ==, "Main board");
	/* columns out of range: the default */
	g_assert_cmpuint(lattice_dashboard_board_get_columns(main_board), ==, 4);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_board_get_widgets(main_board)), ==, 3);
	assert_no_overlap(main_board);
	w = lattice_dashboard_board_lookup(main_board, "one");
	g_assert_cmpstr(lattice_widget_instance_get_config(w, "text"), ==, "hi");
	g_assert_null(lattice_widget_instance_get_config(w, "num"));
	g_assert_cmpstr(lattice_widget_instance_get_title(lattice_dashboard_board_lookup(main_board, "two")), ==, "Two");
	/* an unknown type: kept, unavailable, settings as read */
	w = lattice_dashboard_board_lookup(main_board, "ghost");
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_UNAVAILABLE);
	g_assert_cmpstr(lattice_widget_instance_get_config(w, "secret_url"), ==, "https://example.org");
	json = lattice_dashboard_to_json(dashboard);
	g_assert_nonnull(strstr(json, "\"type\":\"plugin.missing.thing\""));
	g_assert_nonnull(strstr(json, "\"refresh\":600"));
	g_assert_nonnull(strstr(json, "\"secret_url\":\"https://example.org\""));
	g_assert_null(strstr(json, "#alias"));
	g_assert_null(strstr(json, "!empty"));

	/* sidebars: the room's own after every room's; bad room ids skipped */
	room = lattice_dashboard_get_room_widgets(dashboard, "!a:example.org");
	g_assert_cmpuint(g_list_model_get_n_items(room), ==, 2);
	{
		g_autoptr(LatticeWidgetInstance) first = g_list_model_get_item(room, 0);
		g_autoptr(LatticeWidgetInstance) second = g_list_model_get_item(room, 1);

		g_assert_cmpstr(lattice_widget_instance_get_id(first), ==, "r1");
		g_assert_cmpstr(lattice_widget_instance_get_title(second), ==, "Mine");
		g_assert_false(lattice_dashboard_is_every_room_widget(dashboard, second));
	}
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_get_room_widgets(dashboard, "!b:example.org")), ==, 1);

	/* counts over the caps are cut */
	for (i = 0; i < LATTICE_DASHBOARD_MAX_BOARDS + 4; i++)
		g_string_append_printf(many, "%s{\"id\":\"b%u\",\"name\":\"B\",\"widgets\":[]}", i > 0 ? "," : "", i);
	g_string_append(many, "]}");
	g_assert_true(lattice_dashboard_load_json(dashboard, many->str, NULL));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_get_boards(dashboard)), ==,
	                 LATTICE_DASHBOARD_MAX_BOARDS);

	/* nothing usable: the default dashboard, and the default sidebar when none was stored */
	g_assert_true(lattice_dashboard_load_json(dashboard, "{\"dashboards\":[{\"id\":\"Bad\"}]}", NULL));
	g_assert_cmpstr(lattice_dashboard_board_get_id(lattice_dashboard_get_active(dashboard)), ==, "home");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_get_room_widgets(dashboard, "!a:example.org")), ==, 1);
}

static void
test_reload_keeps_widgets(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = registry_new();
	g_autoptr(LatticeDashboard) dashboard = lattice_dashboard_new(registry);
	LatticeDashboardBoard *board;
	LatticeWidgetInstance *before;
	LatticeWidgetInstance *after;
	g_autofree gchar *json = NULL;
	gint64 until;

	g_assert_true(lattice_dashboard_load_json(dashboard,
		"{\"dashboards\":[{\"id\":\"d\",\"name\":\"D\",\"widgets\":["
		"{\"id\":\"keep\",\"type\":\"test.card\",\"config\":{\"text\":\"one\"}}]}]}", NULL));
	board = lattice_dashboard_get_active(dashboard);
	before = lattice_dashboard_board_lookup(board, "keep");
	lattice_widget_instance_set_visible(before, TRUE);
	until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	while (lattice_widget_instance_get_state(before) != LATTICE_WIDGET_STATE_READY && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(before)), ==, "one");

	/* the same widget arrives again with a new setting and a new place */
	g_assert_true(lattice_dashboard_load_json(dashboard,
		"{\"dashboards\":[{\"id\":\"d\",\"name\":\"D\",\"widgets\":["
		"{\"id\":\"keep\",\"type\":\"test.card\",\"row\":3,\"config\":{\"text\":\"two\"}}]}]}", NULL));
	after = lattice_dashboard_board_lookup(lattice_dashboard_get_active(dashboard), "keep");
	g_assert_true(after == before);
	g_assert_cmpstr(lattice_widget_instance_get_config(after, "text"), ==, "two");
	/* the data is still there to show while it refreshes */
	g_assert_nonnull(lattice_widget_instance_get_data(after));
	json = lattice_dashboard_to_json(dashboard);
	g_assert_nonnull(strstr(json, "\"row\":3"));
	/* reading a layout is not an edit */
	g_assert_false(lattice_dashboard_get_dirty(dashboard));
}

/* ── room sidebar widgets ────────────────────────────────────────────── */

static void
test_room_widgets(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = registry_new();
	g_autoptr(LatticeDashboard) dashboard = lattice_dashboard_new(registry);
	g_autoptr(GHashTable) config = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GError) error = NULL;
	LatticeWidgetInstance *mine;
	LatticeWidgetInstance *all;
	GListModel *a;
	GListModel *b;
	guint changes = 0;
	guint i;

	g_signal_connect_swapped(dashboard, "room-widgets-changed", G_CALLBACK(g_atomic_int_inc), &changes);
	a = lattice_dashboard_get_room_widgets(dashboard, "!a:example.org");
	b = lattice_dashboard_get_room_widgets(dashboard, "!b:example.org");
	g_assert_cmpuint(g_list_model_get_n_items(a), ==, 1);

	/* this room only */
	mine = lattice_dashboard_add_room_widget(dashboard, "!a:example.org", FALSE, "test.room", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(mine);
	g_assert_cmpstr(lattice_widget_instance_get_room_id(mine), ==, "!a:example.org");
	g_assert_cmpuint(g_list_model_get_n_items(a), ==, 2);
	g_assert_cmpuint(g_list_model_get_n_items(b), ==, 1);
	g_assert_cmpuint(changes, >=, 1);

	/* every room */
	g_hash_table_insert(config, "text", "shared");
	all = lattice_dashboard_add_room_widget(dashboard, "!a:example.org", TRUE, "test.card", config, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_dashboard_is_every_room_widget(dashboard, all));
	g_assert_cmpuint(g_list_model_get_n_items(a), ==, 3);
	g_assert_cmpuint(g_list_model_get_n_items(b), ==, 2);

	/* renamed in room a, it changes in room b */
	g_assert_true(lattice_widget_instance_set_title(all, "Everywhere", NULL));
	{
		g_autoptr(LatticeWidgetInstance) in_b = g_list_model_get_item(b, 1);

		g_assert_cmpstr(lattice_widget_instance_get_id(in_b), ==, lattice_widget_instance_get_id(all));
		g_assert_cmpstr(lattice_widget_instance_get_title(in_b), ==, "Everywhere");
		g_assert_cmpstr(lattice_widget_instance_get_room_id(in_b), ==, "!b:example.org");
	}

	/* bad input */
	g_assert_null(lattice_dashboard_add_room_widget(dashboard, "#alias:example.org", FALSE, "test.room", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_dashboard_add_room_widget(dashboard, "!a:example.org", FALSE, "test.nope", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* removing: every room's leaves every room */
	g_assert_true(lattice_dashboard_remove_room_widget(dashboard, "!b:example.org", lattice_widget_instance_get_id(all)));
	g_assert_cmpuint(g_list_model_get_n_items(a), ==, 2);
	g_assert_cmpuint(g_list_model_get_n_items(b), ==, 1);
	g_assert_true(lattice_dashboard_remove_room_widget(dashboard, "!a:example.org",
	                                                   lattice_widget_instance_get_id(mine)));
	g_assert_cmpuint(g_list_model_get_n_items(a), ==, 1);
	g_assert_false(lattice_dashboard_remove_room_widget(dashboard, "!a:example.org", "nope"));

	/* the cap of one room's sidebar */
	for (i = 0; i < LATTICE_DASHBOARD_MAX_ROOM_WIDGETS; i++)
		g_assert_nonnull(lattice_dashboard_add_room_widget(dashboard, "!c:example.org", FALSE, "test.room", NULL,
		                                                   NULL));
	g_assert_null(lattice_dashboard_add_room_widget(dashboard, "!c:example.org", FALSE, "test.room", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* ── with an account ─────────────────────────────────────────────────── */

#define LAYOUT_PATH "/_matrix/client/v3/user/" TH_ALICE "/account_data/" LATTICE_DASHBOARD_EVENT

static void
test_account_sync(void)
{
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeAccount) account = NULL;
	g_autofree gchar *dir = th_fresh_dir();
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	LatticeDashboard *dashboard;
	LatticeDashboardBoard *board;
	const MockRequest *request;
	g_autofree gchar *board_id = NULL;

	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	dashboard = lattice_app_get_dashboard(app);
	account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	th_push_sync(th, TH_ALICE_TOKEN, "{\"next_batch\":\"s1\"}");
	TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
	TH_WAIT_UNTIL(lattice_dashboard_get_synced(dashboard));
	/* nothing stored: the default, not written until edited */
	g_assert_cmpstr(lattice_dashboard_board_get_id(lattice_dashboard_get_active(dashboard)), ==, "home");
	spin(700);
	g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, 0);

	/* an edit (two quick ones): one write after the delay */
	board = lattice_dashboard_add_board(dashboard, "Ops", NULL);
	g_assert_true(lattice_dashboard_board_rename(board, "Ops desk", NULL));
	TH_WAIT_UNTIL(th_count_prefix(th, "PUT", LAYOUT_PATH) == 1);
	request = th_last_prefix(th, "PUT", LAYOUT_PATH);
	g_assert_nonnull(request);
	if (request == NULL)
		return;
	g_assert_nonnull(strstr(request->body, "\"Ops desk\""));
	g_assert_nonnull(strstr(request->body, "\"version\":1"));
	spin(700);
	g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, 1);
	g_assert_false(lattice_dashboard_get_dirty(dashboard));

	/* our own write coming back is not read again (the board object stays) */
	{
		g_autofree gchar *echo = g_strdup_printf("{\"next_batch\":\"s3\",\"account_data\":{\"events\":[{\"type\":\""
		                                         LATTICE_DASHBOARD_EVENT "\",\"content\":%s}]}}", request->body);

		th_push_sync(th, TH_ALICE_TOKEN, echo);
	}
	TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
	spin(50);
	g_assert_true(lattice_dashboard_lookup_board(dashboard, lattice_dashboard_board_get_id(board)) == board);

	/* ... nor when its members come back in another order (a server or a
	 * store may reorder them): the same layout, compared as JSON.  The id
	 * is kept aside: a reload would free the board. */
	board_id = g_strdup(lattice_dashboard_board_get_id(board));
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autoptr(JsonObject) reversed = json_object_new();
		g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
		g_autoptr(GList) names = NULL;
		g_autofree gchar *body = NULL;
		g_autofree gchar *echo = NULL;
		JsonObject *mine;
		GList *l;

		g_assert_true(json_parser_load_from_data(parser, request->body, -1, NULL));
		mine = json_node_get_object(json_parser_get_root(parser));
		names = g_list_reverse(json_object_get_members(mine));
		for (l = names; l != NULL; l = l->next)
			json_object_set_member(reversed, l->data, json_node_copy(json_object_get_member(mine, l->data)));
		json_node_set_object(node, reversed);
		body = json_to_string(node, FALSE);
		g_assert_cmpstr(body, !=, request->body);
		echo = g_strdup_printf("{\"next_batch\":\"s3b\",\"account_data\":{\"events\":[{\"type\":\""
		                       LATTICE_DASHBOARD_EVENT "\",\"content\":%s}]}}", body);
		th_push_sync(th, TH_ALICE_TOKEN, echo);
	}
	TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
	spin(50);
	g_assert_true(lattice_dashboard_lookup_board(dashboard, board_id) == board);

	/* a layout from another device replaces ours */
	th_push_sync(th, TH_ALICE_TOKEN, "{\"next_batch\":\"s4\",\"account_data\":{\"events\":[{\"type\":\""
	             LATTICE_DASHBOARD_EVENT "\",\"content\":{\"version\":1,\"active\":\"tv\",\"dashboards\":["
	             "{\"id\":\"tv\",\"name\":\"From the TV\",\"widgets\":[]}]}}]}}");
	TH_WAIT_UNTIL(g_strcmp0(lattice_dashboard_board_get_id(lattice_dashboard_get_active(dashboard)), "tv") == 0);
	g_assert_cmpstr(lattice_dashboard_board_get_name(lattice_dashboard_get_active(dashboard)), ==, "From the TV");
	spin(700);
	/* reading it wrote nothing */
	g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, 1);

	/* a newer format: not read, and never written over */
	th_push_sync(th, TH_ALICE_TOKEN, "{\"next_batch\":\"s5\",\"account_data\":{\"events\":[{\"type\":\""
	             LATTICE_DASHBOARD_EVENT "\",\"content\":{\"version\":9,\"dashboards\":[]}}]}}");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*newer lattice*");
	TH_WAIT_UNTIL(!lattice_dashboard_get_synced(dashboard));
	g_test_assert_expected_messages();
	g_assert_cmpstr(lattice_dashboard_board_get_id(lattice_dashboard_get_active(dashboard)), ==, "tv");
	g_assert_nonnull(lattice_dashboard_add_board(dashboard, "Local", NULL));
	spin(800);
	g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, 1);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&account);
	g_clear_object(&app);
	th_server_free(th);
}

/* @content comes back as the layout, in a sync */
static void
push_layout(
	ThServer    *th,
	const gchar *batch,
	const gchar *content
){
	g_autofree gchar *body = g_strdup_printf("{\"next_batch\":\"%s\",\"account_data\":{\"events\":[{\"type\":\""
	                                         LATTICE_DASHBOARD_EVENT "\",\"content\":%s}]}}", batch, content);

	th_push_sync(th, TH_ALICE_TOKEN, body);
	TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
	th_spin(50);
}

static gchar *
last_layout(
	ThServer *th
){
	const MockRequest *request = th_last_prefix(th, "PUT", LAYOUT_PATH);

	g_assert_nonnull(request);
	return request != NULL ? g_strdup(request->body) : NULL;
}

static gboolean
has_board(
	LatticeDashboard *dashboard,
	const gchar      *id
){
	return lattice_dashboard_lookup_board(dashboard, id) != NULL;
}

/* An edit made while the one before is on its way goes out after it, and
 * neither coming back late takes the newer one away. */
static void
test_late_echo(void)
{
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeAccount) account = NULL;
	g_autofree gchar *dir = th_fresh_dir();
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	LatticeDashboard *dashboard;
	g_autofree gchar *one = NULL;
	g_autofree gchar *two = NULL;

	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	dashboard = lattice_app_get_dashboard(app);
	account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(lattice_dashboard_get_synced(dashboard));

	/* the first write's answer is slow: the second one waits for it */
	th->hold_account_data = TRUE;
	g_assert_nonnull(lattice_dashboard_add_board(dashboard, "One", NULL));
	TH_WAIT_UNTIL(th->held_account_data != NULL);
	one = last_layout(th);
	g_assert_nonnull(lattice_dashboard_add_board(dashboard, "Two", NULL));
	th_spin(800);
	g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, 1);
	g_assert_true(lattice_dashboard_get_dirty(dashboard));
	/* ... and the first one's echo is faster than its answer */
	push_layout(th, "e1", one);
	g_assert_true(has_board(dashboard, "two"));
	th_release_account_data(th);
	TH_WAIT_UNTIL(th_count_prefix(th, "PUT", LAYOUT_PATH) == 2);
	TH_WAIT_UNTIL(!lattice_dashboard_get_dirty(dashboard));
	two = last_layout(th);
	g_assert_nonnull(strstr(two, "\"Two\""));

	/* both come back again, late */
	push_layout(th, "e2", one);
	g_assert_true(has_board(dashboard, "two"));
	push_layout(th, "e3", two);
	g_assert_true(has_board(dashboard, "two"));
	/* the first one once more is another device putting it back */
	push_layout(th, "e4", one);
	TH_WAIT_UNTIL(!has_board(dashboard, "two"));
	g_assert_true(has_board(dashboard, "one"));
	th_spin(700);
	g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, 2);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&account);
	g_clear_object(&app);
	th_server_free(th);
}

static void
on_count(
	LatticeDashboard *dashboard,
	const gchar      *message,
	gpointer          user_data
){
	(void)dashboard;
	g_assert_nonnull(message);
	(*(guint *)user_data)++;
}

/* a refused write is said once and tried again; an older layout from the
 * account meanwhile does not take the edit away */
static void
test_save_retry(void)
{
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeAccount) account = NULL;
	g_autofree gchar *dir = th_fresh_dir();
	g_autofree gchar *body = NULL;
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	LatticeDashboard *dashboard;
	guint failed = 0;

	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_use_memory_secrets(manager);
	dashboard = lattice_app_get_dashboard(app);
	g_signal_connect(dashboard, "save-failed", G_CALLBACK(on_count), &failed);
	account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	TH_WAIT_UNTIL(lattice_dashboard_get_synced(dashboard));

	th->fail_account_data = 1;
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "could not store the dashboards*");
	g_assert_nonnull(lattice_dashboard_add_board(dashboard, "Kept", NULL));
	TH_WAIT_UNTIL(failed == 1);
	g_test_assert_expected_messages();
	g_assert_true(lattice_dashboard_get_dirty(dashboard));
	push_layout(th, "r1", "{\"version\":1,\"active\":\"old\",\"dashboards\":[{\"id\":\"old\",\"name\":\"Old\","
	            "\"widgets\":[]}]}");
	g_assert_true(has_board(dashboard, "kept"));
	TH_WAIT_UNTIL(th_count_prefix(th, "PUT", LAYOUT_PATH) == 2);
	TH_WAIT_UNTIL(!lattice_dashboard_get_dirty(dashboard));
	body = last_layout(th);
	g_assert_nonnull(strstr(body, "\"Kept\""));
	g_assert_cmpuint(failed, ==, 1);

	/* a waiting edit does not go over what a newer lattice wrote */
	g_assert_nonnull(lattice_dashboard_add_board(dashboard, "Late", NULL));
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*newer lattice*");
	push_layout(th, "r2", "{\"version\":9,\"dashboards\":[]}");
	g_test_assert_expected_messages();
	g_assert_false(lattice_dashboard_get_synced(dashboard));
	th_spin(700);
	g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, 2);

	lattice_account_manager_stop_all(manager);
	g_clear_object(&account);
	g_clear_object(&app);
	th_server_free(th);
}

/* lattice started on the store in @dir, @secrets signing alice in */
static LatticeApp *
start_again(
	ThServer      *th,
	LatticeConfig *config,
	const gchar   *dir,
	GObject       *secrets
){
	LatticeApp *app = lattice_app_new(config);
	LatticeAccountManager *manager = lattice_app_get_accounts(app);
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	lattice_account_manager_set_data_dir(manager, dir);
	g_assert_true(lattice_account_manager_set_secret_store(manager, secrets, &error));
	th_use_daemon(th, manager);
	(void)lattice_app_get_dashboard(app);
	lattice_account_manager_load_async(manager, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(manager, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	TH_WAIT_UNTIL(lattice_dashboard_get_synced(lattice_app_get_dashboard(app)));
	return app;
}

/* lattice quits right after an edit: the next start sends it, unless
 * another device wrote meanwhile */
static void
test_unsaved_at_quit(void)
{
	gboolean through_daemon = g_getenv("LATTICE_TEST_DAEMON") != NULL;
	guint round;

	for (round = 0; round < 2; round++)
	{
		ThServer *th = th_server_new(FALSE);
		g_autoptr(LatticeConfig) config = th_config_new();
		g_autoptr(LatticeApp) app = lattice_app_new(config);
		g_autoptr(MatrixSecretStoreMemory) secrets = matrix_secret_store_memory_new();
		g_autofree gchar *dir = th_fresh_dir();
		g_autofree gchar *body = NULL;
		LatticeAccountManager *manager = lattice_app_get_accounts(app);
		LatticeDashboard *dashboard;
		LatticeAccount *account;
		ThSyncQueue *queue;
		guint before;
		guint requests;

		lattice_account_manager_set_data_dir(manager, dir);
		g_assert_true(lattice_account_manager_set_secret_store(manager, G_OBJECT(secrets), NULL));
		dashboard = lattice_app_get_dashboard(app);
		account = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
		g_object_unref(account);
		TH_WAIT_UNTIL(lattice_dashboard_get_synced(dashboard));
		push_layout(th, "q1", "{\"version\":1,\"active\":\"old\",\"dashboards\":[{\"id\":\"old\",\"name\":"
		            "\"Old\",\"widgets\":[]}]}");
		TH_WAIT_UNTIL(has_board(dashboard, "old"));

		/* half a second is not waited for; what is sent now is refused */
		th->fail_account_data = 100;
		g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "could not store the dashboards*");
		g_assert_nonnull(lattice_dashboard_add_board(dashboard, "Kept", NULL));
		th_spin(1000);
		g_test_assert_expected_messages();
		g_assert_nonnull(lattice_dashboard_add_board(dashboard, "Last", NULL));
		/* not even the tenth of a second before the copy on this computer */
		lattice_account_manager_stop_all(manager);
		g_clear_object(&app);
		th_leave_daemon(th);
		th_spin(200);
		lattice_io_flush();

		th->fail_account_data = 0;
		before = th_count_prefix(th, "PUT", LAYOUT_PATH);
		/* the mock still holds the poll of the lattice that quit: the
		 * next start's are told apart by their number.  A daemon does
		 * not quit with its client: its poll goes on. */
		queue = th_queue(th, TH_ALICE_TOKEN);
		requests = queue->requests;
		if (round == 1)
		{
			const gchar *batch = "{\"next_batch\":\"q2\",\"account_data\":{\"events\":[{\"type\":\""
			             LATTICE_DASHBOARD_EVENT "\",\"content\":{\"version\":1,\"active\":\"tv\",\"dashboards\":["
			             "{\"id\":\"tv\",\"name\":\"TV\",\"widgets\":[]}]}}]}}";

			if (through_daemon)
			{
				/* the daemon has it before anybody connects again */
				th_push_sync(th, TH_ALICE_TOKEN, batch);
				TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
			}
			else
				g_queue_push_tail(&queue->bodies, g_strdup(batch));
		}
		app = start_again(th, config, dir, G_OBJECT(secrets));
		/* a client of the same daemon, not a second lattice on its store */
		g_assert_true(!through_daemon || lattice_app_get_daemon_client(app) != NULL);
		dashboard = lattice_app_get_dashboard(app);
		if (round == 0)
		{
			TH_WAIT_UNTIL(has_board(dashboard, "last"));
			g_assert_true(has_board(dashboard, "kept"));
			/* sent once a sync brought nothing of another device's */
			g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, before);
			TH_WAIT_UNTIL((through_daemon || queue->requests > requests) && th_sync_idle(th, TH_ALICE_TOKEN));
			th_push_sync(th, TH_ALICE_TOKEN, "{\"next_batch\":\"q3\"}");
			TH_WAIT_UNTIL(th_count_prefix(th, "PUT", LAYOUT_PATH) > before);
			TH_WAIT_UNTIL(!lattice_dashboard_get_dirty(dashboard));
			body = last_layout(th);
			g_assert_nonnull(strstr(body, "\"Last\""));
		}
		else
		{
			TH_WAIT_UNTIL(has_board(dashboard, "tv"));
			g_assert_false(has_board(dashboard, "last"));
			th_spin(700);
			g_assert_false(lattice_dashboard_get_dirty(dashboard));
			g_assert_cmpuint(th_count_prefix(th, "PUT", LAYOUT_PATH), ==, before);
		}
		lattice_account_manager_stop_all(lattice_app_get_accounts(app));
		g_clear_object(&app);
		th_spin(100);
		th_server_free(th);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/dashboard/default", test_default_layout);
	g_test_add_func("/dashboard/boards", test_boards);
	g_test_add_func("/dashboard/grid", test_grid);
	g_test_add_func("/dashboard/untrusted", test_untrusted);
	g_test_add_func("/dashboard/reload-keeps-widgets", test_reload_keeps_widgets);
	g_test_add_func("/dashboard/room-widgets", test_room_widgets);
	g_test_add_func("/dashboard/account-sync", test_account_sync);
	g_test_add_func("/dashboard/late-echo", test_late_echo);
	g_test_add_func("/dashboard/save-retry", test_save_retry);
	g_test_add_func("/dashboard/unsaved-at-quit", test_unsaved_at_quit);
	return g_test_run();
}
