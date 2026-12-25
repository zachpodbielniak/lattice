/* test-threads.c - threads (m.thread): the list, summaries, views, replies
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeThread on its own (setters, cleaning, notifications, ordering),
 * the offline demo's threads through LatticeApp, and a real MatrixClient
 * against the in-process mock homeserver (lattice-test-homeserver.h):
 * threads from sync (a bundled summary and a live reply), the thread
 * view, thread replies hidden from the main timeline (and shown with
 * ui.thread_replies_in_timeline), the shape of a thread reply, a
 * threaded read receipt, per-thread unread counts and /threads.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#define THR_ROOM "!thr:mock.test"

/* ── LatticeThread ───────────────────────────────────────────────────── */

static void
on_changed_count(
	LatticeThread *thread,
	gpointer       user_data
){
	(void)thread;
	(*(guint *)user_data)++;
}

static void
test_thread_object(void)
{
	g_autoptr(LatticeThread) a = NULL;
	g_autoptr(LatticeThread) b = NULL;
	g_autofree gchar *summary = NULL;
	guint changed;

	a = lattice_thread_new("!r:x", "$root");
	g_assert_cmpstr(lattice_thread_get_room_id(a), ==, "!r:x");
	g_assert_cmpstr(lattice_thread_get_root_id(a), ==, "$root");
	g_assert_cmpuint(lattice_thread_get_reply_count(a), ==, 0);
	summary = lattice_thread_describe(a);
	g_assert_cmpstr(summary, ==, "No replies yet");
	g_clear_pointer(&summary, g_free);

	changed = 0;
	g_signal_connect(a, "changed", G_CALLBACK(on_changed_count), &changed);
	/* untrusted text: control characters stripped, plain text kept */
	g_assert_true(lattice_thread_set_root(a, "Ali\x1b[31mce", "Alice: <b>hi</b>\x07", 1000));
	g_assert_cmpuint(changed, ==, 1);
	g_assert_null(strchr(lattice_thread_get_root_sender(a), '\x1b'));
	g_assert_null(strchr(lattice_thread_get_root_preview(a), '\x07'));
	g_assert_nonnull(strstr(lattice_thread_get_root_preview(a), "<b>hi</b>"));
	/* nothing changes: no signal */
	g_assert_false(lattice_thread_set_root(a, lattice_thread_get_root_sender(a), lattice_thread_get_root_preview(a),
	                                       1000));
	g_assert_cmpuint(changed, ==, 1);

	g_assert_true(lattice_thread_set_summary(a, 1, FALSE));
	summary = lattice_thread_describe(a);
	g_assert_cmpstr(summary, ==, "1 reply");
	g_clear_pointer(&summary, g_free);
	g_assert_true(lattice_thread_set_latest(a, "Bob", "Bob: sounds good", 5000));
	g_assert_true(lattice_thread_set_summary(a, 3, TRUE));
	summary = lattice_thread_describe(a);
	g_assert_cmpstr(summary, ==, "3 replies \xc2\xb7 Bob: sounds good");
	g_assert_true(lattice_thread_get_participated(a));
	g_assert_cmpint(lattice_thread_get_activity(a), ==, 5000);
	g_assert_true(lattice_thread_set_unread(a, 2, 1));
	g_assert_cmpuint(lattice_thread_get_unread_count(a), ==, 2);
	g_assert_cmpuint(lattice_thread_get_highlight_count(a), ==, 1);
	g_assert_cmpuint(changed, ==, 5);

	/* newest activity first */
	b = lattice_thread_new("!r:x", "$other");
	lattice_thread_set_root(b, "Carol", "Carol: newer", 9000);
	g_assert_cmpint(lattice_thread_compare_activity(b, a, NULL), <, 0);
	g_assert_cmpint(lattice_thread_compare_activity(a, b, NULL), >, 0);
	g_assert_cmpint(lattice_thread_compare_activity(a, a, NULL), ==, 0);
}

/* ── the demo account ────────────────────────────────────────────────── */

static gboolean
timeline_has(
	LatticeTimelineModel *timeline,
	const gchar          *event_id
){
	return lattice_timeline_model_lookup(timeline, event_id, NULL) != NULL;
}

/* The event ids of a timeline's message rows, space-separated. */
static gchar *
event_ids(
	LatticeTimelineModel *timeline
){
	GString *out;
	guint i;

	out = g_string_new(NULL);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		if (lattice_timeline_item_get_event_id(item) == NULL)
			continue;
		if (out->len > 0)
			g_string_append_c(out, ' ');
		g_string_append(out, lattice_timeline_item_get_event_id(item));
	}
	return g_string_free(out, FALSE);
}

static void
test_demo_threads(void)
{
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeThread) newest = NULL;
	g_autofree gchar *ids = NULL;
	LatticeTimelineModel *main_tl;
	LatticeTimelineModel *view;
	LatticeChatController *controller;
	LatticeTimelineItem *root;
	LatticeThread *thread;
	GListModel *threads;

	config = lattice_config_new();
	app = lattice_app_new(config);
	lattice_app_activate_demo(app);
	main_tl = lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID);
	g_assert_nonnull(main_tl);

	/* two threads, newest activity first; today's has an unread reply */
	threads = lattice_app_get_threads(app, LATTICE_DEMO_ROOM_ID);
	g_assert_nonnull(threads);
	g_assert_cmpuint(g_list_model_get_n_items(threads), ==, 2);
	newest = g_list_model_get_item(threads, 0);
	g_assert_cmpstr(lattice_thread_get_root_id(newest), ==, "$dev-11");
	g_assert_cmpuint(lattice_thread_get_reply_count(newest), ==, 2);
	g_assert_cmpuint(lattice_thread_get_unread_count(newest), ==, 1);
	g_assert_true(lattice_thread_get_participated(newest));

	/* the summary under the root; replies are not in the main timeline */
	root = lattice_timeline_model_lookup(main_tl, "$dev-02", NULL);
	g_assert_nonnull(root);
	thread = lattice_timeline_item_get_thread(root);
	g_assert_nonnull(thread);
	g_assert_cmpuint(lattice_thread_get_reply_count(thread), ==, 3);
	g_assert_false(timeline_has(main_tl, "$thr-01"));
	g_assert_null(lattice_timeline_item_get_thread(lattice_timeline_model_lookup(main_tl, "$dev-03", NULL)));

	/* the thread view: the root, then the replies */
	view = lattice_app_get_thread_timeline(app, LATTICE_DEMO_ROOM_ID, "$dev-02");
	g_assert_nonnull(view);
	th_catch_up();
	ids = event_ids(view);
	g_assert_cmpstr(ids, ==, "$dev-02 $thr-01 $thr-02 $thr-03");
	g_assert_true(view == lattice_app_get_thread_timeline(app, LATTICE_DEMO_ROOM_ID, "$dev-02"));

	/* replying in the thread: an echo in the view, then the summary */
	controller = lattice_app_get_thread_controller(app, LATTICE_DEMO_ROOM_ID, "$dev-02");
	g_assert_nonnull(controller);
	g_assert_true(controller != lattice_app_get_chat_controller(app, LATTICE_DEMO_ROOM_ID));
	g_assert_cmpstr(lattice_chat_controller_get_thread_root(controller), ==, "$dev-02");
	g_assert_true(lattice_chat_controller_send_text(controller, "one more thing", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_timeline_model_get_n_events(view), ==, 5);
	TH_WAIT_UNTIL(lattice_thread_get_reply_count(thread) == 4);
	g_assert_cmpstr(lattice_thread_get_latest_preview(thread), ==, "You: one more thing");
	g_assert_cmpuint(lattice_timeline_model_get_n_events(view), ==, 5);
	/* the newest activity moved to the front */
	{
		g_autoptr(LatticeThread) first = g_list_model_get_item(threads, 0);

		g_assert_true(first == thread);
	}

	/* attachments are not sent into threads (yet) */
	g_assert_false(lattice_chat_controller_send_attachment(controller, "/etc/hostname", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	/* reading the thread clears its counts */
	lattice_app_mark_thread_read(app, LATTICE_DEMO_ROOM_ID, "$dev-11");
	g_assert_cmpuint(lattice_thread_get_unread_count(newest), ==, 0);

	/* any message can start a thread */
	view = lattice_app_get_thread_timeline(app, LATTICE_DEMO_ROOM_ID, "$dev-03");
	g_assert_nonnull(view);
	g_assert_cmpuint(lattice_timeline_model_get_n_events(view), ==, 1);
	g_assert_null(lattice_app_get_thread_timeline(app, LATTICE_DEMO_ROOM_ID, "$nope"));
}

/* ── against the mock homeserver ─────────────────────────────────────── */

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	gchar          *dir;
} Fixture;

/* The room with a thread: $root carries a bundled summary (5 replies),
 * $r1 replies to it, $plain does not; the server counts 2 unread. */
static const gchar *thread_sync =
	"{\"next_batch\":\"s1\",\"rooms\":{\"join\":{\"" THR_ROOM "\":{"
	"\"summary\":{\"m.joined_member_count\":2},"
	"\"state\":{\"events\":["
	"{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$c0\","
	"\"origin_server_ts\":100,\"content\":{\"creator\":\"@bob:mock.test\",\"room_version\":\"11\"}},"
	"{\"type\":\"m.room.member\",\"state_key\":\"@alice:mock.test\",\"sender\":\"@alice:mock.test\","
	"\"event_id\":\"$c1\",\"origin_server_ts\":101,\"content\":{\"membership\":\"join\",\"displayname\":\"Alice\"}},"
	"{\"type\":\"m.room.member\",\"state_key\":\"@bob:mock.test\",\"sender\":\"@bob:mock.test\","
	"\"event_id\":\"$c2\",\"origin_server_ts\":102,\"content\":{\"membership\":\"join\",\"displayname\":\"Bob\"}}"
	"]},"
	"\"timeline\":{\"limited\":false,\"prev_batch\":\"p0\",\"events\":["
	"{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$root\",\"origin_server_ts\":1000,"
	"\"content\":{\"msgtype\":\"m.text\",\"body\":\"Shall we split the release?\"},"
	"\"unsigned\":{\"m.relations\":{\"m.thread\":{\"count\":5,\"current_user_participated\":false,"
	"\"latest_event\":{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$latest\","
	"\"origin_server_ts\":3000,\"room_id\":\"" THR_ROOM "\",\"content\":{\"msgtype\":\"m.text\",\"body\":\"bundled latest\","
	"\"m.relates_to\":{\"rel_type\":\"m.thread\",\"event_id\":\"$root\"}}}}}}},"
	"{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$r1\",\"origin_server_ts\":2000,"
	"\"content\":{\"msgtype\":\"m.text\",\"body\":\"yes, two tarballs\","
	"\"m.relates_to\":{\"rel_type\":\"m.thread\",\"event_id\":\"$root\",\"is_falling_back\":true,"
	"\"m.in_reply_to\":{\"event_id\":\"$root\"}}}},"
	"{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$plain\",\"origin_server_ts\":2500,"
	"\"content\":{\"msgtype\":\"m.text\",\"body\":\"unrelated\"}}"
	"]},"
	"\"unread_thread_notifications\":{\"$root\":{\"notification_count\":2,\"highlight_count\":1}}"
	"}}}}";

static void
fixture_init(
	Fixture  *f,
	gboolean  inline_replies
){
	LatticeAccountManager *manager;
	g_autoptr(GError) error = NULL;

	f->th = th_server_new(FALSE);
	f->config = th_config_new();
	if (inline_replies)
	{
		g_assert_true(lattice_config_set_boolean(f->config, "ui.thread_replies_in_timeline", TRUE, &error));
		g_assert_no_error(error);
	}
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	th_push_sync(f->th, TH_ALICE_TOKEN, thread_sync);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	TH_WAIT_UNTIL(lattice_app_get_threads(f->app, THR_ROOM) != NULL &&
	              g_list_model_get_n_items(lattice_app_get_threads(f->app, THR_ROOM)) == 1);
	th_spin(20);
	th_settle(f->account);
}

static void
fixture_clear(
	Fixture *f
){
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

static JsonObject *
body_object(
	const MockRequest *request,
	JsonParser        *parser
){
	g_assert_nonnull(request);
	g_assert_true(json_parser_load_from_data(parser, request->body, -1, NULL));
	g_assert_true(JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)));
	return json_node_get_object(json_parser_get_root(parser));
}

static void
test_sync_threads(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeThread) thread = NULL;
	g_autofree gchar *ids = NULL;
	LatticeTimelineModel *main_tl;
	LatticeTimelineModel *view;
	GListModel *threads;

	fixture_init(&f, FALSE);
	threads = lattice_app_get_threads(f.app, THR_ROOM);
	thread = g_list_model_get_item(threads, 0);
	g_assert_cmpstr(lattice_thread_get_root_id(thread), ==, "$root");
	g_assert_cmpstr(lattice_thread_get_room_id(thread), ==, THR_ROOM);
	/* the server's count (bundled) wins over the one loaded reply */
	g_assert_cmpuint(lattice_thread_get_reply_count(thread), ==, 5);
	g_assert_cmpstr(lattice_thread_get_root_sender(thread), ==, "Bob");
	g_assert_cmpstr(lattice_thread_get_root_preview(thread), ==, "Bob: Shall we split the release?");
	g_assert_nonnull(lattice_thread_get_latest_preview(thread));
	g_assert_false(lattice_thread_get_participated(thread));
	/* the server's per-thread counts (an unencrypted room) */
	g_assert_cmpuint(lattice_thread_get_unread_count(thread), ==, 2);
	g_assert_cmpuint(lattice_thread_get_highlight_count(thread), ==, 1);
	g_assert_true(lattice_account_get_thread(f.account, THR_ROOM, "$root") == thread);

	/* the main timeline: the root carries the summary, the reply is hidden */
	main_tl = lattice_app_get_timeline(f.app, THR_ROOM);
	g_assert_nonnull(main_tl);
	ids = event_ids(main_tl);
	g_assert_cmpstr(ids, ==, "$root $plain");
	g_clear_pointer(&ids, g_free);
	g_assert_true(lattice_timeline_item_get_thread(lattice_timeline_model_lookup(main_tl, "$root", NULL)) == thread);
	g_assert_null(lattice_timeline_item_get_thread(lattice_timeline_model_lookup(main_tl, "$plain", NULL)));

	/* the thread view: root, then the loaded reply */
	view = lattice_app_get_thread_timeline(f.app, THR_ROOM, "$root");
	g_assert_nonnull(view);
	th_catch_up();
	ids = event_ids(view);
	g_assert_cmpstr(ids, ==, "$root $r1");
	g_clear_pointer(&ids, g_free);
	g_assert_null(lattice_app_get_thread_timeline(f.app, THR_ROOM, "not-an-event-id"));

	/* a live reply arrives: into the view, the summary follows */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" THR_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$r2\","
	             "\"origin_server_ts\":4000,\"content\":{\"msgtype\":\"m.text\",\"body\":\"and a checksum file\","
	             "\"m.relates_to\":{\"rel_type\":\"m.thread\",\"event_id\":\"$root\"}}}]}}}}}");
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	TH_WAIT_UNTIL(timeline_has(view, "$r2"));
	ids = event_ids(view);
	g_assert_cmpstr(ids, ==, "$root $r1 $r2");
	g_clear_pointer(&ids, g_free);
	g_assert_false(timeline_has(main_tl, "$r2"));
	/* through the daemon the row and the summary are two messages */
	TH_WAIT_UNTIL(lattice_thread_get_latest_timestamp(thread) == 4000);
	g_assert_cmpstr(lattice_thread_get_latest_preview(thread), ==, "Bob: and a checksum file");

	/* /threads asked of the server */
	lattice_app_refresh_threads(f.app, THR_ROOM);
	TH_WAIT_UNTIL(th_last_prefix(f.th, "GET", "/_matrix/client/v1/rooms/" THR_ROOM "/threads") != NULL);
	th_spin(50);

	fixture_clear(&f);
}

static void
test_inline_option(void)
{
	Fixture f = { 0 };
	g_autofree gchar *ids = NULL;
	LatticeTimelineModel *main_tl;

	/* ui.thread_replies_in_timeline: replies in the main timeline too */
	fixture_init(&f, TRUE);
	main_tl = lattice_app_get_timeline(f.app, THR_ROOM);
	ids = event_ids(main_tl);
	g_assert_cmpstr(ids, ==, "$root $r1 $plain");
	g_clear_pointer(&ids, g_free);
	(void)lattice_app_get_thread_timeline(f.app, THR_ROOM, "$root");
	th_catch_up();
	ids = event_ids(lattice_app_get_thread_timeline(f.app, THR_ROOM, "$root"));
	g_assert_cmpstr(ids, ==, "$root $r1");
	fixture_clear(&f);
}

static void
test_reply_and_receipt(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeChatController *controller;
	LatticeTimelineModel *view;
	const MockRequest *request;
	JsonObject *body;
	JsonObject *relates;

	fixture_init(&f, FALSE);
	view = lattice_app_get_thread_timeline(f.app, THR_ROOM, "$root");
	controller = lattice_app_get_thread_controller(f.app, THR_ROOM, "$root");
	g_assert_nonnull(controller);
	g_assert_true(controller == lattice_app_get_thread_controller(f.app, THR_ROOM, "$root"));
	g_assert_true(lattice_chat_controller_get_timeline(controller) == view);

	/* a plain thread reply: m.thread with the reply fallback */
	g_assert_true(lattice_chat_controller_send_text(controller, "count me in", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" THR_ROOM "/send/m.room.message/") != NULL);
	{
		g_autoptr(JsonParser) parser = json_parser_new();

		request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" THR_ROOM "/send/m.room.message/");
		body = body_object(request, parser);
		g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "count me in");
		relates = json_object_get_object_member(body, "m.relates_to");
		g_assert_nonnull(relates);
		g_assert_cmpstr(json_object_get_string_member(relates, "rel_type"), ==, "m.thread");
		g_assert_cmpstr(json_object_get_string_member(relates, "event_id"), ==, "$root");
		g_assert_true(json_object_get_boolean_member(relates, "is_falling_back"));
	}
	/* the echo is in the thread view, not in the main timeline */
	g_assert_cmpuint(lattice_timeline_model_get_n_events(view), ==, 3);
	g_assert_cmpuint(lattice_timeline_model_get_n_events(lattice_app_get_timeline(f.app, THR_ROOM)), ==, 2);

	/* an explicit reply inside the thread: a real rich reply */
	g_assert_true(lattice_chat_controller_set_reply_to(controller, "$r1"));
	g_assert_true(lattice_chat_controller_send_text(controller, "to you, Bob", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" THR_ROOM "/send/m.room.message/") == 2);
	{
		g_autoptr(JsonParser) parser = json_parser_new();

		request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" THR_ROOM "/send/m.room.message/");
		body = body_object(request, parser);
		relates = json_object_get_object_member(body, "m.relates_to");
		g_assert_cmpstr(json_object_get_string_member(relates, "rel_type"), ==, "m.thread");
		g_assert_false(json_object_get_boolean_member(relates, "is_falling_back"));
		g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(relates, "m.in_reply_to"),
		                                              "event_id"), ==, "$r1");
	}

	/* an emote in the thread */
	g_assert_true(lattice_chat_controller_send_text(controller, "/me nods", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" THR_ROOM "/send/m.room.message/") == 3);
	{
		g_autoptr(JsonParser) parser = json_parser_new();

		request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" THR_ROOM "/send/m.room.message/");
		body = body_object(request, parser);
		g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.emote");
		relates = json_object_get_object_member(body, "m.relates_to");
		g_assert_cmpstr(json_object_get_string_member(relates, "rel_type"), ==, "m.thread");
		g_assert_cmpstr(json_object_get_string_member(relates, "event_id"), ==, "$root");
	}

	/* reading the thread: a threaded receipt on its newest reply */
	lattice_app_mark_thread_read(f.app, THR_ROOM, "$root");
	TH_WAIT_UNTIL(th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/") != NULL);
	{
		g_autoptr(JsonParser) parser = json_parser_new();

		request = th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/");
		g_assert_true(g_str_has_suffix(request->path, "/receipt/m.read/$r1") ||
		              g_str_has_suffix(request->path, "/receipt/m.read/%24r1"));
		body = body_object(request, parser);
		g_assert_cmpstr(json_object_get_string_member(body, "thread_id"), ==, "$root");
	}
	g_assert_cmpuint(lattice_thread_get_unread_count(lattice_account_get_thread(f.account, THR_ROOM, "$root")), ==, 0);

	fixture_clear(&f);
}

#define COUNTS_SYNC(batch, thread_counts) \
	"{\"next_batch\":\"" batch "\",\"rooms\":{\"join\":{\"" THR_ROOM "\":{" \
	"\"unread_notifications\":{\"notification_count\":0,\"highlight_count\":0}" thread_counts "}}}}"

/*
 * Threads stay read: the server lists only threads with notifications,
 * so a room entry without the thread clears it (it was read here or on
 * another device); "Mark all as read" marks a room whose only unread
 * replies are in a thread (the room list's counts leave threads out),
 * with a threaded receipt; and reading a thread again with nothing new
 * sends nothing.
 */
static void
test_threads_stay_read(void)
{
	Fixture f = { 0 };
	LatticeThread *thread;
	LatticeRoomListItem *item;
	guint receipts;

	fixture_init(&f, FALSE);
	thread = lattice_account_get_thread(f.account, THR_ROOM, "$root");
	g_assert_nonnull(thread);
	g_assert_cmpuint(lattice_thread_get_unread_count(thread), ==, 2);

	/* read elsewhere: the room comes back without the thread */
	th_push_sync(f.th, TH_ALICE_TOKEN, COUNTS_SYNC("s2", ""));
	TH_WAIT_UNTIL(lattice_thread_get_unread_count(thread) == 0);
	g_assert_cmpuint(lattice_thread_get_highlight_count(thread), ==, 0);

	/* unread again, in the thread only */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             COUNTS_SYNC("s3", ",\"unread_thread_notifications\":{\"$root\":{\"notification_count\":1}}"));
	TH_WAIT_UNTIL(lattice_thread_get_unread_count(thread) == 1);
	item = lattice_room_list_model_lookup(lattice_app_get_rooms(f.app), THR_ROOM);
	g_assert_nonnull(item);
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(item), ==, 0);

	/* "Mark all as read" still marks the room, and the thread with a
	 * threaded receipt */
	receipts = th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/");
	g_assert_cmpuint(lattice_app_mark_all_read(f.app, NULL), ==, 1);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/") == receipts + 1);
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		const MockRequest *request;
		JsonObject *body;

		request = th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/");
		body = body_object(request, parser);
		g_assert_cmpstr(json_object_get_string_member(body, "thread_id"), ==, "$root");
	}
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/read_markers") == 1);
	g_assert_cmpuint(lattice_thread_get_unread_count(thread), ==, 0);
	th_spin(20);

	/* nothing unread left: mark all marks nothing; the thread's bottom
	 * seen again with nothing new sends no second receipt */
	receipts = th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/");
	g_assert_cmpuint(lattice_app_mark_all_read(f.app, NULL), ==, 0);
	lattice_app_mark_thread_read(f.app, THR_ROOM, "$root");
	th_spin(20);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/"), ==, receipts);

	/* a thread known from its bundled summary only (no reply loaded):
	 * reading it receipts the summary's newest reply */
	th_push_sync(f.th, TH_ALICE_TOKEN,
		"{\"next_batch\":\"s4\",\"rooms\":{\"join\":{\"" THR_ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$root2\","
		"\"origin_server_ts\":4000,\"content\":{\"msgtype\":\"m.text\",\"body\":\"another\"},"
		"\"unsigned\":{\"m.relations\":{\"m.thread\":{\"count\":3,\"current_user_participated\":false,"
		"\"latest_event\":{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$late2\","
		"\"origin_server_ts\":5000,\"room_id\":\"" THR_ROOM "\",\"content\":{\"msgtype\":\"m.text\","
		"\"body\":\"r\",\"m.relates_to\":{\"rel_type\":\"m.thread\",\"event_id\":\"$root2\"}}}}}}}]},"
		"\"unread_notifications\":{\"notification_count\":0,\"highlight_count\":0},"
		"\"unread_thread_notifications\":{\"$root2\":{\"notification_count\":3}}}}}}");
	TH_WAIT_UNTIL(lattice_account_get_thread(f.account, THR_ROOM, "$root2") != NULL &&
	              lattice_thread_get_unread_count(lattice_account_get_thread(f.account, THR_ROOM, "$root2")) == 3);
	lattice_app_mark_thread_read(f.app, THR_ROOM, "$root2");
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/") == receipts + 1);
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		const MockRequest *request;
		JsonObject *body;

		request = th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" THR_ROOM "/receipt/");
		g_assert_true(g_str_has_suffix(request->path, "/receipt/m.read/$late2") ||
		              g_str_has_suffix(request->path, "/receipt/m.read/%24late2"));
		body = body_object(request, parser);
		g_assert_cmpstr(json_object_get_string_member(body, "thread_id"), ==, "$root2");
	}
	th_spin(20);
	g_assert_cmpuint(lattice_thread_get_unread_count(lattice_account_get_thread(f.account, THR_ROOM, "$root2")), ==, 0);
	fixture_clear(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/threads/thread-object", test_thread_object);
	g_test_add_func("/threads/demo", test_demo_threads);
	g_test_add_func("/threads/sync", test_sync_threads);
	g_test_add_func("/threads/inline-option", test_inline_option);
	g_test_add_func("/threads/reply-and-receipt", test_reply_and_receipt);
	g_test_add_func("/threads/stay-read", test_threads_stay_read);
	return g_test_run();
}
