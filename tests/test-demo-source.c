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
/*
 * The animated GIF in Alice's room: an image/gif item whose media the
 * demo makes itself, decoding (with glycin) into several frames.  The
 * screenshots and make gui-drive use it.
 */
static void
test_gif(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	LatticeTimelineModel *tl = lattice_demo_source_get_timeline(demo, "!dm-alice:lattice.demo");
	LatticeTimelineItem *gif = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	g_assert_nonnull(tl);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(tl)) && gif == NULL; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(tl), i);

		if (g_strcmp0(lattice_timeline_item_get_media_mimetype(item), "image/gif") == 0)
			gif = g_steal_pointer(&item);
	}
	g_assert_nonnull(gif);
	g_assert_cmpint(lattice_timeline_item_get_kind(gif), ==, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_assert_cmpuint(lattice_timeline_item_get_media_width(gif), ==, 240);
	g_assert_cmpuint(lattice_timeline_item_get_media_height(gif), ==, 150);
	g_assert_true(lattice_blurhash_is_valid(lattice_timeline_item_get_media_blurhash(gif)));

	bytes = lattice_demo_source_get_media(demo, lattice_timeline_item_get_media_mxc(gif), &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_bytes_get_size(bytes), ==, lattice_timeline_item_get_media_size(gif));
	g_assert_cmpint(memcmp(g_bytes_get_data(bytes, NULL), "GIF89a", 6), ==, 0);
	if (lattice_media_can_decode_animation())
	{
		g_autoptr(LatticeAnimation) anim = lattice_media_decode_animation(bytes, 240, 150, &error);

		g_assert_no_error(error);
		g_assert_cmpuint(lattice_animation_get_n_frames(anim), ==, 12);
		g_assert_cmpuint(lattice_animation_get_delay_ms(anim, 0), ==, 80);
	}
	g_object_unref(gif);
}

/*
 * The demo's video file (m.video): an uncompressed AVI the demo makes
 * itself, the size the event says, with an index of every frame.  The
 * GTK card plays it (make gui-drive, the screenshots).
 */
static void
test_video(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	LatticeTimelineModel *tl = lattice_demo_source_get_timeline(demo, "!dm-alice:lattice.demo");
	LatticeTimelineItem *video = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	const guint8 *data;
	gsize size;
	guint i;

	g_assert_nonnull(tl);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(tl)) && video == NULL; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(tl), i);

		if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO)
			video = g_steal_pointer(&item);
	}
	g_assert_nonnull(video);
	g_assert_cmpstr(lattice_timeline_item_get_media_mimetype(video), ==, "video/x-msvideo");
	g_assert_cmpstr(lattice_timeline_item_get_media_filename(video), ==, "lattice-weave.avi");
	g_assert_cmpuint(lattice_timeline_item_get_media_width(video), ==, 128);
	g_assert_cmpuint(lattice_timeline_item_get_media_height(video), ==, 72);
	g_assert_true(lattice_blurhash_is_valid(lattice_timeline_item_get_media_blurhash(video)));

	bytes = lattice_demo_source_get_media(demo, lattice_timeline_item_get_media_mxc(video), &error);
	g_assert_no_error(error);
	data = g_bytes_get_data(bytes, &size);
	g_assert_cmpuint(size, ==, lattice_timeline_item_get_media_size(video));
	g_assert_cmpint(memcmp(data, "RIFF", 4), ==, 0);
	g_assert_cmpint(memcmp(data + 8, "AVI LIST", 8), ==, 0);
	/* the RIFF size covers the file; the index (16 bytes a frame) ends it */
	g_assert_cmpuint(data[4] | (data[5] << 8) | (data[6] << 16) | ((guint)data[7] << 24), ==, size - 8);
	g_assert_cmpint(memcmp(data + size - 16 * 100 - 8, "idx1", 4), ==, 0);
	g_assert_cmpint(memcmp(data + size - 16, "00db", 4), ==, 0);
	g_object_unref(video);
}

/*
 * What follows the demo's GIF in Alice's chat is short: the room opens at
 * its end, and a tall card there (the video's, a picture) would push the
 * GIF out of view, where the list does not even build its row.  Then
 * make gui-drive finds no GIF and its screenshot shows none.
 */
static void
test_gif_in_view(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	LatticeTimelineModel *tl = lattice_demo_source_get_timeline(demo, "!dm-alice:lattice.demo");
	gboolean after = FALSE;
	guint below = 0;
	guint i;

	g_assert_nonnull(tl);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(tl)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(tl), i);
		LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);

		if (after)
		{
			g_assert_cmpint(kind, !=, LATTICE_TIMELINE_ITEM_KIND_VIDEO);
			g_assert_cmpint(kind, !=, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
			below++;
		}
		if (g_strcmp0(lattice_timeline_item_get_media_filename(item), "lattice-drift.gif") == 0)
			after = TRUE;
	}
	g_assert_true(after);
	g_assert_cmpuint(below, <=, 4);
}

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

/* A frontend with the room in view: it marks the room read as rows come. */
static void
on_rows_in_view(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	lattice_app_mark_read(LATTICE_APP(user_data), LATTICE_DEMO_ROOM_ID);
}

static void
say(
	LatticeTimelineModel *tl,
	const gchar          *id
){
	g_autoptr(LatticeEventData) data = lattice_event_data_new(id, "@alice:lattice.demo", NOW_MS,
	                                                          LATTICE_TIMELINE_ITEM_KIND_TEXT);

	lattice_event_data_set_body(data, id, NULL);
	lattice_timeline_model_append_event(tl, data);
}

/* The id of the message above the "New messages" row, or NULL without one. */
static const gchar *
read_up_to(
	LatticeTimelineModel *tl
){
	const gchar *above = NULL;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(tl)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(tl), i);

		if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER)
			return above;
		above = lattice_timeline_item_get_event_id(item);
	}
	return NULL;
}

/* No "New messages" for what arrives in front of the reader.  The demo
 * has no server, so nothing but the model can take the row out. */
static void
test_marker_in_view(void)
{
	g_autoptr(LatticeApp) app = lattice_app_new(NULL);
	LatticeTimelineModel *tl;
	gulong handler;

	lattice_app_activate_demo(app);
	tl = lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID);
	say(tl, "$v1");
	lattice_timeline_model_set_fully_read(tl, "$v1");
	g_assert_null(read_up_to(tl));

	/* in view: none, also when the server's answer is behind what came
	 * meanwhile; the fully-read event stays the server's */
	handler = g_signal_connect(tl, "items-changed", G_CALLBACK(on_rows_in_view), app);
	say(tl, "$v2");
	g_assert_null(read_up_to(tl));
	say(tl, "$v3");
	g_assert_null(read_up_to(tl));
	lattice_timeline_model_set_fully_read(tl, "$v2");
	g_assert_null(read_up_to(tl));
	g_assert_cmpstr(lattice_timeline_model_get_fully_read(tl), ==, "$v2");
	g_signal_handler_disconnect(tl, handler);

	/* not in view: after the last message that was */
	say(tl, "$v4");
	g_assert_cmpstr(read_up_to(tl), ==, "$v3");

	/* back in the room it stays until the fully-read event moves, also
	 * when another message comes */
	lattice_app_mark_read(app, LATTICE_DEMO_ROOM_ID);
	g_assert_cmpstr(read_up_to(tl), ==, "$v3");
	handler = g_signal_connect(tl, "items-changed", G_CALLBACK(on_rows_in_view), app);
	say(tl, "$v5");
	g_assert_cmpstr(read_up_to(tl), ==, "$v3");
	lattice_timeline_model_set_fully_read(tl, "$v5");
	g_assert_null(read_up_to(tl));
	g_signal_handler_disconnect(tl, handler);
}

/* What was read as it came stays read when the newest of it goes, and when
 * the timeline is read anew before the server has answered. */
static void
test_marker_kept_away(void)
{
	g_autoptr(LatticeApp) app = lattice_app_new(NULL);
	LatticeTimelineModel *tl;
	gulong handler;
	guint round;

	lattice_app_activate_demo(app);
	tl = lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID);
	say(tl, "$v1");
	lattice_timeline_model_set_fully_read(tl, "$v1");
	handler = g_signal_connect(tl, "items-changed", G_CALLBACK(on_rows_in_view), app);
	say(tl, "$v2");
	say(tl, "$v3");
	g_signal_handler_disconnect(tl, handler);

	/* the newest one goes: nothing is new, and what comes next is */
	g_assert_true(lattice_timeline_model_remove_event(tl, "$v3"));
	g_assert_null(read_up_to(tl));
	say(tl, "$v4");
	g_assert_cmpstr(read_up_to(tl), ==, "$v2");

	/* the same events once more, as other items; the second time the one
	 * that goes is known by its id alone */
	for (round = 0; round < 2; round++)
	{
		lattice_timeline_model_clear(tl);
		say(tl, "$v1");
		say(tl, "$v2");
		g_assert_null(read_up_to(tl));
		say(tl, "$v4");
		g_assert_cmpstr(read_up_to(tl), ==, "$v2");
	}
	g_assert_true(lattice_timeline_model_remove_event(tl, "$v2"));
	g_assert_cmpstr(read_up_to(tl), ==, "$v1");
}

/* An own message that is still on its way has no id to be known by: when
 * the timeline is read anew, the one before it stands for it. */
static void
test_marker_echo(void)
{
	g_autoptr(LatticeApp) app = lattice_app_new(NULL);
	g_autoptr(LatticeEventData) echo = NULL;
	LatticeTimelineModel *tl;
	gulong handler;

	lattice_app_activate_demo(app);
	tl = lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID);
	say(tl, "$v1");
	lattice_timeline_model_set_fully_read(tl, "$v1");
	handler = g_signal_connect(tl, "items-changed", G_CALLBACK(on_rows_in_view), app);
	say(tl, "$v2");
	echo = lattice_event_data_new(NULL, LATTICE_DEMO_OWN_USER_ID, NOW_MS, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	echo->txn_id = g_strdup("t1");
	lattice_event_data_set_body(echo, "mine", NULL);
	lattice_timeline_model_add_local_echo(tl, echo);
	g_signal_handler_disconnect(tl, handler);
	g_assert_null(read_up_to(tl));

	lattice_timeline_model_clear(tl);
	say(tl, "$v1");
	say(tl, "$v2");
	g_assert_null(read_up_to(tl));
	say(tl, "$v3");
	g_assert_cmpstr(read_up_to(tl), ==, "$v2");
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

static void
on_room_changed(
	LatticeRoom *room,
	gpointer     user_data
){
	(void)room;
	(*(guint *)user_data)++;
}

static void
on_pin_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError **error = user_data;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, error) && *error == NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "failed");
}

static void
pin(
	LatticeRoom *room,
	const gchar *event_id,
	gboolean     pinned
){
	g_autoptr(GError) error = NULL;

	lattice_room_set_pinned_async(room, event_id, pinned, NULL, on_pin_done, &error);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_no_error(error);
}

/* the demo's rooms keep pins themselves: pinned, unpinned, at most
 * LATTICE_ROOM_PINNED_MAX (the oldest goes), a change told */
static void
test_pins(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	LatticeRoom *room = lattice_demo_source_get_room(demo, "!weekend:lattice.demo");
	g_auto(GStrv) showcase = lattice_room_get_pinned_events(lattice_demo_source_get_room(demo, LATTICE_DEMO_ROOM_ID));
	g_auto(GStrv) pins = NULL;
	guint changes = 0;
	guint i;

	g_assert_nonnull(room);
	/* the showcase starts with two */
	g_assert_cmpuint(g_strv_length(showcase), ==, 2);
	g_assert_cmpstr(showcase[1], ==, "$dev-12");
	g_assert_true(lattice_room_can(room, LATTICE_ROOM_PERMISSION_PIN));
	g_signal_connect(room, "changed", G_CALLBACK(on_room_changed), &changes);
	g_assert_false(lattice_room_is_pinned(room, "$a"));
	pin(room, "$a", TRUE);
	pin(room, "$b", TRUE);
	pin(room, "$a", TRUE);  /* again: moved last, not twice */
	pins = lattice_room_get_pinned_events(room);
	g_assert_cmpuint(g_strv_length(pins), ==, 2);
	g_assert_cmpstr(pins[0], ==, "$b");
	g_assert_cmpstr(pins[1], ==, "$a");
	g_assert_cmpuint(changes, ==, 3);
	pin(room, "$b", FALSE);
	g_assert_false(lattice_room_is_pinned(room, "$b"));
	g_assert_true(lattice_room_is_pinned(room, "$a"));
	for (i = 0; i < LATTICE_ROOM_PINNED_MAX + 5; i++)
	{
		g_autofree gchar *id = g_strdup_printf("$m%u", i);

		pin(room, id, TRUE);
	}
	g_clear_pointer(&pins, g_strfreev);
	pins = lattice_room_get_pinned_events(room);
	g_assert_cmpuint(g_strv_length(pins), ==, LATTICE_ROOM_PINNED_MAX);
	g_assert_false(lattice_room_is_pinned(room, "$a"));
	g_assert_true(lattice_room_is_pinned(room, "$m104"));
	g_signal_handlers_disconnect_by_func(room, on_room_changed, &changes);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/demo/rooms", test_rooms);
	g_test_add_func("/demo/showcase", test_showcase);
	g_test_add_func("/demo/gif", test_gif);
	g_test_add_func("/demo/video", test_video);
	g_test_add_func("/demo/gif-in-view", test_gif_in_view);
	g_test_add_func("/demo/server", test_server);
	g_test_add_func("/demo/pins", test_pins);
	g_test_add_func("/demo/app", test_app);
	g_test_add_func("/demo/marker-in-view", test_marker_in_view);
	g_test_add_func("/demo/marker-kept-away", test_marker_kept_away);
	g_test_add_func("/demo/marker-echo", test_marker_echo);
	return g_test_run();
}
