/* test-demo-source.c - the offline demo account
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The demo is what screenshots and smoke tests show, so its contents are
 * pinned: every kind of row the frontends draw is present in the showcase
 * room, and the pretend server confirms what a controller sends.
 */

#include <lattice.h>
#include <string.h>

/*
 * The day dividers are labelled against the real clock ("Today",
 * "Yesterday"), so the demo is placed at today's local 15:00: a fixed
 * date would read "Yesterday" from the next day on.
 */
static gint64
demo_now_ms(void)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) afternoon = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now),
	                                                        g_date_time_get_day_of_month(now), 15, 0, 0.0);

	return g_date_time_to_unix(afternoon) * 1000;
}
#define NOW_MS (demo_now_ms())

static LatticeTimelineItem *
find_kind(
	GListModel              *list,
	LatticeTimelineItemKind  kind,
	guint                    nth
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, i);

		if (lattice_timeline_item_get_kind(item) == kind && nth-- == 0)
			return item; /* the model keeps a reference */
	}
	return NULL;
}

static void
test_rooms(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	LatticeRoomListModel *rooms = lattice_demo_source_get_rooms(demo);
	g_autoptr(LatticeRoomListItem) first = NULL;
	LatticeRoomListItem *hq;
	LatticeRoomListItem *invite;
	guint i;

	g_assert_cmpuint(lattice_room_list_model_get_n_rooms(rooms), >=, 6);
	/* invitations first (their own group), then the showcase, a favourite */
	first = g_list_model_get_item(G_LIST_MODEL(rooms), 0);
	g_assert_cmpstr(lattice_room_list_item_get_room_id(first), ==, "!gtk:lattice.demo");
	g_clear_object(&first);
	first = g_list_model_get_item(G_LIST_MODEL(rooms), 1);
	g_assert_cmpstr(lattice_room_list_item_get_room_id(first), ==, LATTICE_DEMO_ROOM_ID);
	g_assert_true((lattice_room_list_item_get_flags(first) & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0);
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(first), ==, 2);

	hq = lattice_room_list_model_lookup(rooms, "!hq:matrix.org");
	g_assert_nonnull(hq);
	g_assert_cmpuint(lattice_room_list_item_get_highlight_count(hq), ==, 1);
	invite = lattice_room_list_model_lookup(rooms, "!gtk:lattice.demo");
	g_assert_true((lattice_room_list_item_get_flags(invite) & LATTICE_ROOM_FLAGS_INVITE) != 0);

	/* every room has a timeline, members and a preview; DMs exist */
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(rooms)); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(rooms), i);
		const gchar *id = lattice_room_list_item_get_room_id(room);

		g_assert_nonnull(lattice_demo_source_get_timeline(demo, id));
		g_assert_cmpuint(g_list_model_get_n_items(lattice_demo_source_get_members(demo, id)), >=, 2);
		g_assert_nonnull(lattice_room_list_item_get_last_message(room));
	}
	lattice_room_list_model_set_filter(rooms, LATTICE_ROOM_FILTER_DMS);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(rooms)), ==, 2);
	g_assert_null(lattice_demo_source_get_timeline(demo, "!nope:x"));
}

static void
test_showcase(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	LatticeTimelineModel *tl = lattice_demo_source_get_timeline(demo, LATTICE_DEMO_ROOM_ID);
	GListModel *list = G_LIST_MODEL(tl);
	LatticeTimelineItem *item;
	gboolean own_reaction = FALSE;
	gboolean unverified = FALSE;
	gboolean code = FALSE;
	gboolean big = FALSE;
	g_autoptr(GHashTable) senders = g_hash_table_new(g_str_hash, g_str_equal);
	guint runs = 0;
	guint i;

	/* two days, one unread marker */
	g_assert_nonnull(find_kind(list, LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER, 0));
	g_assert_nonnull(find_kind(list, LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER, 1));
	g_assert_null(find_kind(list, LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER, 2));
	g_assert_cmpstr(lattice_timeline_item_get_body(find_kind(list, LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER, 1)), ==,
	                "Today");
	g_assert_nonnull(find_kind(list, LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER, 0));

	/* every message kind the frontends draw */
	g_assert_nonnull(find_kind(list, LATTICE_TIMELINE_ITEM_KIND_EMOTE, 0));
	g_assert_nonnull(find_kind(list, LATTICE_TIMELINE_ITEM_KIND_NOTICE, 0));
	item = find_kind(list, LATTICE_TIMELINE_ITEM_KIND_IMAGE, 0);
	g_assert_nonnull(item);
	g_assert_true(lattice_blurhash_is_valid(lattice_timeline_item_get_media_blurhash(item)));
	g_assert_cmpuint(lattice_timeline_item_get_media_width(item), >, 0);
	item = find_kind(list, LATTICE_TIMELINE_ITEM_KIND_FILE, 0);
	g_assert_nonnull(item);
	g_assert_cmpuint(lattice_timeline_item_get_media_size(item), >, 1000000);

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeTimelineItem) row = g_list_model_get_item(list, i);
		GListModel *reactions = lattice_timeline_item_get_reactions(row);
		guint r;

		if (lattice_timeline_item_is_virtual(row))
			continue;
		g_hash_table_add(senders, (gpointer)lattice_timeline_item_get_sender_id(row));
		if (lattice_timeline_item_get_run_start(row))
			runs++;
		for (r = 0; r < g_list_model_get_n_items(reactions); r++)
		{
			g_autoptr(LatticeReaction) reaction = g_list_model_get_item(reactions, r);

			own_reaction = own_reaction || lattice_reaction_get_mine(reaction);
		}
		unverified = unverified || lattice_timeline_item_get_verification(row) == LATTICE_VERIFICATION_UNVERIFIED;
		code = code || (lattice_timeline_item_get_formatted_body(row) != NULL &&
		                strstr(lattice_timeline_item_get_formatted_body(row), "<pre>") != NULL);
		big = big || lattice_timeline_item_get_big_emoji(row);
	}
	g_assert_cmpuint(g_hash_table_size(senders), >=, 5);
	g_assert_cmpuint(runs, >=, 8);
	g_assert_true(own_reaction);
	g_assert_true(unverified);
	g_assert_true(code);
	g_assert_true(big);

	/* a reply with its preview, an edit */
	item = lattice_timeline_model_lookup(tl, "$dev-08", NULL);
	g_assert_cmpstr(lattice_timeline_item_get_reply_to(item), ==, "$dev-07");
	g_assert_true(g_str_has_prefix(lattice_timeline_item_get_reply_preview(item), "Bob Martin: "));
	item = lattice_timeline_model_lookup(tl, "$dev-13", NULL);
	g_assert_true(lattice_timeline_item_get_edited(item));
	g_assert_nonnull(strstr(lattice_timeline_item_get_body(item), "docs/rendering/index.org"));

	/* the last row is our failed message */
	item = lattice_timeline_model_lookup_txn(tl, "lattice.demo.failed");
	g_assert_nonnull(item);
	g_assert_cmpint(lattice_timeline_item_get_send_state(item), ==, LATTICE_SEND_STATE_FAILED);
	g_assert_true(lattice_timeline_item_get_is_own(item));
}

/* The pretend server: a message is confirmed in place, a reaction echoed. */
static void
test_server(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(0);
	LatticeTimelineModel *tl = lattice_demo_source_get_timeline(demo, LATTICE_DEMO_ROOM_ID);
	g_autoptr(LatticeChatController) controller = lattice_chat_controller_new(LATTICE_DEMO_ROOM_ID, tl, NULL, NULL);
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *echo;
	LatticeTimelineItem *failed;
	LatticeRoomListItem *room;
	gint64 deadline;

	lattice_demo_source_attach(demo, controller);
	g_assert_true(lattice_chat_controller_get_encrypted(controller));

	g_assert_true(lattice_chat_controller_send_text(controller, "hello demo", NULL, &error));
	g_assert_no_error(error);
	echo = lattice_timeline_model_lookup_txn(tl, NULL);
	g_assert_null(echo);
	{
		guint n = g_list_model_get_n_items(G_LIST_MODEL(tl));

		echo = g_list_model_get_item(G_LIST_MODEL(tl), n - 1);
		g_object_unref(echo);
	}
	g_assert_cmpint(lattice_timeline_item_get_send_state(echo), ==, LATTICE_SEND_STATE_SENDING);
	g_assert_cmpstr(lattice_timeline_item_get_sender_name(echo), ==, "You");

	/* retry the failed one too */
	failed = lattice_timeline_model_lookup_txn(tl, "lattice.demo.failed");
	g_assert_true(lattice_chat_controller_retry(controller, "lattice.demo.failed", &error));

	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while ((lattice_timeline_item_get_send_state(echo) != LATTICE_SEND_STATE_SENT ||
	        lattice_timeline_item_get_send_state(failed) != LATTICE_SEND_STATE_SENT) &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(lattice_timeline_item_get_send_state(echo), ==, LATTICE_SEND_STATE_SENT);
	g_assert_cmpint(lattice_timeline_item_get_send_state(failed), ==, LATTICE_SEND_STATE_SENT);
	g_assert_nonnull(lattice_timeline_item_get_event_id(echo));

	/* the room's preview follows */
	room = lattice_room_list_model_lookup(lattice_demo_source_get_rooms(demo), LATTICE_DEMO_ROOM_ID);
	g_assert_nonnull(strstr(lattice_room_list_item_get_last_message(room), "You: "));

	/* a reaction comes back at once */
	g_assert_true(lattice_chat_controller_toggle_reaction(controller, "$dev-15", "\xf0\x9f\x91\x8d", &error));
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_nonnull(lattice_timeline_model_find_reaction(tl, "$dev-15", "\xf0\x9f\x91\x8d", NULL));
}

/* The app: --demo / LATTICE_DEMO, and the accessors frontends use. */
static void
test_app(void)
{
	g_autoptr(LatticeApp) app = lattice_app_new(NULL);
	LatticeChatController *controller;
	g_autofree gchar *label = NULL;

	g_assert_false(lattice_app_get_demo(app));
	g_assert_cmpint(lattice_app_get_sync_state(app), ==, LATTICE_SYNC_STATE_SIGNED_OUT);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(lattice_app_get_rooms(app))), ==, 0);
	g_assert_null(lattice_app_get_chat_controller(app, LATTICE_DEMO_ROOM_ID));
	g_assert_null(lattice_app_get_account_label(app));

	g_assert_false(lattice_app_wants_demo(app, FALSE));
	g_assert_true(lattice_app_wants_demo(app, TRUE));
	g_setenv("LATTICE_DEMO", "1", TRUE);
	g_assert_true(lattice_app_wants_demo(app, FALSE));
	g_unsetenv("LATTICE_DEMO");

	lattice_app_activate_demo(app);
	lattice_app_activate_demo(app);
	g_assert_true(lattice_app_get_demo(app));
	g_assert_cmpint(lattice_app_get_sync_state(app), ==, LATTICE_SYNC_STATE_OFFLINE);
	g_assert_cmpstr(lattice_sync_state_get_label(LATTICE_SYNC_STATE_OFFLINE), ==, "Offline");
	g_assert_cmpstr(lattice_app_get_own_user_id(app), ==, LATTICE_DEMO_OWN_USER_ID);
	label = lattice_app_get_account_label(app);
	g_assert_nonnull(strstr(label, "Demo"));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(lattice_app_get_rooms(app))), >=, 6);
	g_assert_nonnull(lattice_app_get_members(app, LATTICE_DEMO_ROOM_ID));

	/* one controller per room, kept */
	controller = lattice_app_get_chat_controller(app, LATTICE_DEMO_ROOM_ID);
	g_assert_nonnull(controller);
	g_assert_true(controller == lattice_app_get_chat_controller(app, LATTICE_DEMO_ROOM_ID));
	g_assert_true(lattice_chat_controller_get_timeline(controller) ==
	              lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID));

	/* drafts live in the private XDG state dir */
	g_assert_nonnull(lattice_app_get_drafts(app));
	g_assert_true(lattice_app_get_drafts(app) == lattice_app_get_drafts(app));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/demo/rooms", test_rooms);
	g_test_add_func("/demo/showcase", test_showcase);
	g_test_add_func("/demo/server", test_server);
	g_test_add_func("/demo/app", test_app);
	return g_test_run();
}
