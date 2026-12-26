/* test-room-sidebar.c - the room info sidebar's model, and room links
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * On the offline demo: the header (name, badges), the entries in order
 * and in sections, their counts (members, threads, pins, widgets), Leave
 * and Invite following membership and power, the Favourite switch moving
 * the room in and out of Favourites, Copy link, the page widgets, and a
 * room the app does not know.  lattice_permalink_for_room(): by alias,
 * by id with via servers, and refused input.
 */

#include <lattice.h>
#include <string.h>

/* runs the main loop until @cond (or 5 s) */
#define WAIT_UNTIL(cond)                                                                \
	G_STMT_START                                                                        \
	{                                                                                   \
		gint64 until_ = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;                    \
		while (!(cond) && g_get_monotonic_time() < until_)                              \
			g_main_context_iteration(NULL, FALSE);                                      \
		g_assert_true(cond);                                                            \
	}                                                                                   \
	G_STMT_END

static void
drain(void)
{
	while (g_main_context_iteration(NULL, FALSE))
		;
}

static void
test_permalink(void)
{
	static const gchar * const users[] = { "@me:home.org", "@x:example.org", "@y:third.org", "@z:fourth.org", NULL };
	g_autofree gchar *by_alias = lattice_permalink_for_room("!r:example.org", "#lattice:example.org", users);
	g_autofree gchar *by_id = lattice_permalink_for_room("!r:example.org", NULL, users);
	g_autofree gchar *bad_alias = lattice_permalink_for_room("!r:example.org", "#no server", NULL);
	g_autofree gchar *event = lattice_permalink_for_event("!r:example.org", "$e", users);

	g_assert_cmpstr(by_alias, ==, "https://matrix.to/#/#lattice:example.org");
	/* the room's server first, then the users' (each once, at most three) */
	g_assert_cmpstr(by_id, ==, "https://matrix.to/#/!r:example.org?via=example.org&via=home.org&via=third.org");
	/* an alias that is not one falls back to the id */
	g_assert_cmpstr(bad_alias, ==, "https://matrix.to/#/!r:example.org?via=example.org");
	/* the event link is unchanged by the shared code */
	g_assert_cmpstr(event, ==, "https://matrix.to/#/!r:example.org/$e?via=example.org&via=home.org&via=third.org");
	/* a room of version 12 has no server in its id: the users' are named */
	{
		g_autofree gchar *v12 = lattice_permalink_for_room("!opaque", NULL, users);

		g_assert_cmpstr(v12, ==, "https://matrix.to/#/!opaque?via=home.org&via=example.org&via=third.org");
	}
	g_assert_null(lattice_permalink_for_room("!", NULL, NULL));
	g_assert_null(lattice_permalink_for_room("not a room", NULL, NULL));
	g_assert_null(lattice_permalink_for_room(NULL, NULL, NULL));
}

static void
test_demo_room(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeRoomSidebar) sidebar = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *link = NULL;
	LatticeRoom *room;
	LatticeRoomSidebarEntry *e;
	GListModel *entries;
	GListModel *threads;
	guint changes = 0;
	guint last_section = 0;
	guint n;
	guint i;

	lattice_app_activate_demo(app);
	room = lattice_app_get_room(app, LATTICE_DEMO_ROOM_ID);
	g_assert_nonnull(room);
	sidebar = lattice_room_sidebar_new(app, LATTICE_DEMO_ROOM_ID);
	g_signal_connect_swapped(sidebar, "changed", G_CALLBACK(g_atomic_int_inc), &changes);
	drain();

	/* the header */
	g_assert_cmpstr(lattice_room_sidebar_get_room_id(sidebar), ==, LATTICE_DEMO_ROOM_ID);
	g_assert_cmpstr(lattice_room_sidebar_get_name(sidebar), ==, lattice_room_get_display_name(room));
	g_assert_cmpint(lattice_room_sidebar_get_encrypted(sidebar), ==, lattice_room_get_encrypted(room));
	g_assert_cmpstr(lattice_room_sidebar_get_encryption_label(sidebar), ==,
	                lattice_room_get_encrypted(room) ? "Encrypted" : "Not encrypted");
	g_assert_nonnull(lattice_room_sidebar_get_history_label(sidebar));
	g_assert_nonnull(lattice_room_sidebar_get_join_label(sidebar));

	/* the entries: every kind once, sections never going back */
	entries = lattice_room_sidebar_get_entries(sidebar);
	n = g_list_model_get_n_items(entries);
	g_assert_cmpuint(n, ==, 12);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);

		g_assert_true(lattice_room_sidebar_lookup_entry(sidebar, lattice_room_sidebar_entry_get_kind(entry)) == entry);
		g_assert_cmpuint(lattice_room_sidebar_entry_get_section(entry), >=, last_section);
		last_section = lattice_room_sidebar_entry_get_section(entry);
		g_assert_nonnull(lattice_room_sidebar_entry_get_label(entry));
		g_assert_true(g_str_has_suffix(lattice_room_sidebar_entry_get_icon(entry), "-symbolic"));
		g_assert_nonnull(lattice_room_sidebar_entry_get_key(entry));
	}
	e = lattice_room_sidebar_lookup_entry(sidebar, LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE);
	g_assert_true(lattice_room_sidebar_entry_get_destructive(e));
	g_assert_cmpuint(lattice_room_sidebar_entry_get_section(e), ==, 3);
	g_assert_false(lattice_room_sidebar_entry_get_destructive(
		lattice_room_sidebar_lookup_entry(sidebar, LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE)));

	/* counts */
	g_assert_cmpint(lattice_room_sidebar_entry_get_count(lattice_room_sidebar_lookup_entry(sidebar,
	                LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE)), ==, (gint)lattice_room_get_joined_member_count(room));
	WAIT_UNTIL(lattice_room_sidebar_entry_get_count(lattice_room_sidebar_lookup_entry(sidebar,
	           LATTICE_ROOM_SIDEBAR_ENTRY_PINNED)) == 2);
	threads = lattice_app_get_threads(app, LATTICE_DEMO_ROOM_ID);
	if (threads != NULL)
		g_assert_cmpint(lattice_room_sidebar_entry_get_count(lattice_room_sidebar_lookup_entry(sidebar,
		                LATTICE_ROOM_SIDEBAR_ENTRY_THREADS)), ==, (gint)g_list_model_get_n_items(threads));
	/* the default sidebar widget */
	g_assert_cmpint(lattice_room_sidebar_entry_get_count(lattice_room_sidebar_lookup_entry(sidebar,
	                LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS)), ==,
	                (gint)g_list_model_get_n_items(lattice_room_sidebar_get_widgets(sidebar)));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_room_sidebar_get_widgets(sidebar)), >=, 1);
	g_assert_true(lattice_room_sidebar_get_widgets(sidebar) ==
	              lattice_dashboard_get_room_widgets(lattice_app_get_dashboard(app), LATTICE_DEMO_ROOM_ID));

	/* joined: Leave and Copy link work; Invite follows the power to invite */
	g_assert_true(lattice_room_sidebar_entry_get_sensitive(lattice_room_sidebar_lookup_entry(sidebar,
	              LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE)));
	g_assert_true(lattice_room_sidebar_entry_get_sensitive(lattice_room_sidebar_lookup_entry(sidebar,
	              LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK)));
	g_assert_cmpint(lattice_room_sidebar_entry_get_sensitive(lattice_room_sidebar_lookup_entry(sidebar,
	                LATTICE_ROOM_SIDEBAR_ENTRY_INVITE)), ==, lattice_room_can(room, LATTICE_ROOM_PERMISSION_INVITE));
	link = lattice_room_sidebar_get_permalink(sidebar);
	g_assert_true(g_str_has_prefix(link, "https://matrix.to/#/"));

	/* the Favourite switch */
	{
		gboolean was = lattice_room_sidebar_get_favourite(sidebar);

		changes = 0;
		g_assert_true(lattice_room_sidebar_set_favourite(sidebar, !was, &error));
		g_assert_no_error(error);
		WAIT_UNTIL(lattice_room_sidebar_get_favourite(sidebar) == !was);
		g_assert_cmpuint(changes, >=, 1);
		/* setting what it already is does nothing */
		g_assert_true(lattice_room_sidebar_set_favourite(sidebar, !was, NULL));
		g_assert_true(lattice_room_sidebar_set_favourite(sidebar, was, NULL));
		WAIT_UNTIL(lattice_room_sidebar_get_favourite(sidebar) == was);
	}

	/* page widgets: only for files, polls and extensions */
	g_assert_null(lattice_room_sidebar_create_page_widget(sidebar, LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE));
}

static void
test_unknown_room(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeRoomSidebar) sidebar = NULL;

	lattice_app_activate_demo(app);
	sidebar = lattice_room_sidebar_new(app, "!nowhere:example.org");
	drain();
	/* the id stands in for the name; nothing that needs the room works */
	g_assert_cmpstr(lattice_room_sidebar_get_name(sidebar), ==, "!nowhere:example.org");
	g_assert_false(lattice_room_sidebar_entry_get_sensitive(lattice_room_sidebar_lookup_entry(sidebar,
	               LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE)));
	g_assert_false(lattice_room_sidebar_entry_get_sensitive(lattice_room_sidebar_lookup_entry(sidebar,
	               LATTICE_ROOM_SIDEBAR_ENTRY_INVITE)));
	g_assert_cmpint(lattice_room_sidebar_entry_get_count(lattice_room_sidebar_lookup_entry(sidebar,
	                LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE)), ==, -1);
	g_assert_null(lattice_room_sidebar_get_topic(sidebar));
	g_assert_false(lattice_room_sidebar_get_favourite(sidebar));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/room-sidebar/permalink", test_permalink);
	g_test_add_func("/room-sidebar/demo-room", test_demo_room);
	g_test_add_func("/room-sidebar/unknown-room", test_unknown_room);
	return g_test_run();
}
