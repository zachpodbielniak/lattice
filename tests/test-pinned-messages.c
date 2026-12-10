/* test-pinned-messages.c - a room's pinned messages, as rows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * On the offline demo: the showcase's two pins, newest first, are the
 * timeline's own rows (an edit shows); pinning and unpinning update the
 * list on the next idle; a pin that cannot be found counts but is not
 * listed, and loading ends; the one-line descriptions (an attachment by
 * its kind, line breaks gone, long text cut).
 */

#include <lattice.h>
#include <string.h>

/* the main loop run until @model has @n items (or 5 s) */
static void
settle(
	LatticePinnedMessages *model,
	guint                  n
){
	gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

	while ((g_list_model_get_n_items(lattice_pinned_messages_get_items(model)) != n ||
	        lattice_pinned_messages_get_loading(model)) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	while (g_main_context_iteration(NULL, FALSE))
		;
}

static const gchar *
id_at(
	LatticePinnedMessages *model,
	guint                  i
){
	g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(lattice_pinned_messages_get_items(model), i);

	return lattice_timeline_item_get_event_id(item);
}

static void
test_showcase(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticePinnedMessages) model = NULL;
	LatticeRoom *room;
	g_autoptr(LatticeTimelineItem) newest = NULL;
	g_autofree gchar *line = NULL;
	guint changes = 0;

	lattice_app_activate_demo(app);
	model = lattice_pinned_messages_new(app, LATTICE_DEMO_ROOM_ID);
	g_signal_connect_swapped(model, "changed", G_CALLBACK(g_atomic_int_inc), &changes);
	settle(model, 2);
	g_assert_cmpstr(lattice_pinned_messages_get_room_id(model), ==, LATTICE_DEMO_ROOM_ID);
	g_assert_cmpuint(lattice_pinned_messages_get_n_pinned(model), ==, 2);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_pinned_messages_get_items(model)), ==, 2);
	/* newest pin first; the timeline's own row */
	g_assert_cmpstr(id_at(model, 0), ==, "$dev-12");
	g_assert_cmpstr(id_at(model, 1), ==, "$dev-01");
	newest = g_list_model_get_item(lattice_pinned_messages_get_items(model), 0);
	g_assert_true(newest == lattice_timeline_model_lookup(lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID),
	                                                      "$dev-12", NULL));
	line = lattice_pinned_messages_describe(newest);
	g_assert_cmpstr(line, ==, "Alice Chen: File \xc2\xb7 lattice-0.2.0.tar.xz");

	/* pinning one more (an edited message: its new text) */
	room = lattice_app_get_room(app, LATTICE_DEMO_ROOM_ID);
	lattice_room_set_pinned_async(room, "$dev-13", TRUE, NULL, NULL, NULL);
	settle(model, 3);
	g_assert_cmpstr(id_at(model, 0), ==, "$dev-13");
	{
		g_autoptr(LatticeTimelineItem) edited = g_list_model_get_item(lattice_pinned_messages_get_items(model), 0);
		g_autofree gchar *text = lattice_pinned_messages_describe(edited);

		g_assert_nonnull(strstr(text, "docs/rendering/index.org"));
	}
	g_assert_cmpuint(changes, >, 0);

	/* unpinned: gone */
	lattice_room_set_pinned_async(room, "$dev-01", FALSE, NULL, NULL, NULL);
	settle(model, 2);
	g_assert_cmpstr(id_at(model, 1), ==, "$dev-12");

	/* a pin nobody can find: counted, not listed, not loading for ever */
	lattice_room_set_pinned_async(room, "$nowhere", TRUE, NULL, NULL, NULL);
	settle(model, 2);
	g_assert_cmpuint(lattice_pinned_messages_get_n_pinned(model), ==, 3);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_pinned_messages_get_items(model)), ==, 2);
	g_assert_false(lattice_pinned_messages_get_loading(model));
}

/* a room without pins, and one that does not exist */
static void
test_empty(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticePinnedMessages) quiet = NULL;
	g_autoptr(LatticePinnedMessages) none = NULL;

	lattice_app_activate_demo(app);
	quiet = lattice_pinned_messages_new(app, "!weekend:lattice.demo");
	none = lattice_pinned_messages_new(app, "!no-such-room:lattice.demo");
	settle(quiet, 0);
	g_assert_cmpuint(lattice_pinned_messages_get_n_pinned(quiet), ==, 0);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_pinned_messages_get_items(quiet)), ==, 0);
	g_assert_cmpuint(lattice_pinned_messages_get_n_pinned(none), ==, 0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/pinned-messages/showcase", test_showcase);
	g_test_add_func("/pinned-messages/empty", test_empty);
	return g_test_run();
}
