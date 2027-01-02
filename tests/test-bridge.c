/* test-bridge.c - matrix-glib's rooms and timelines as lattice models, and back
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeApp signs in to the in-process mock homeserver
 * (lattice-test-homeserver.h) and receives tests/fixtures/bridge-sync-*.json:
 * every kind of room and timeline event lattice draws.  The tests check
 * the room list and timeline rows the bridge makes from them, that edits,
 * reactions, redactions and receipts arriving later change the existing
 * rows, that what a LatticeChatController emits becomes the right HTTP
 * request (method, path, body), that encrypted rooms refuse plaintext,
 * that attachments are uploaded without their metadata, that
 * notifications honour notifications.show_content, and that plugins see
 * the message_received and room_opened hooks.
 */

#define _GNU_SOURCE
#include "lattice-test-heic.h"
#include "lattice-test-homeserver.h"
#include "plugin-test-util.h"

#include <glib/gstdio.h>

#define MAIN_ROOM "!main:mock.test"
#define DM_ROOM   "!dm:mock.test"
#define ENC_ROOM  "!enc:mock.test"

/* ── a notifier that records ─────────────────────────────────────────── */

#define TEST_TYPE_NOTIFIER (test_notifier_get_type())
G_DECLARE_FINAL_TYPE(TestNotifier, test_notifier, TEST, NOTIFIER, GObject)

struct _TestNotifier
{
	GObject    parent_instance;
	GPtrArray *shown;      /* LatticeNotification refs */
	guint      withdrawn;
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
	g_ptr_array_add(TEST_NOTIFIER(notifier)->shown, g_object_ref(notification));
	return TRUE;
}

static void
test_notifier_withdraw(
	LatticeNotifier *notifier,
	const gchar     *account_id,
	const gchar     *room_id
){
	(void)account_id;
	(void)room_id;
	TEST_NOTIFIER(notifier)->withdrawn++;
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
	g_ptr_array_unref(TEST_NOTIFIER(object)->shown);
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
	self->shown = g_ptr_array_new_with_free_func(g_object_unref);
}

/* ── fixture ─────────────────────────────────────────────────────────── */

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	TestNotifier   *notifier;
	gchar          *dir;
} Fixture;

static gchar *
read_fixture(
	const gchar *name
){
	g_autofree gchar *path = g_build_filename(LATTICE_TEST_FIXTURES, name, NULL);
	gchar *text;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

static void
push_fixture(
	Fixture     *f,
	const gchar *name
){
	g_autofree gchar *body = read_fixture(name);

	th_push_sync(f->th, TH_ALICE_TOKEN, body);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	th_spin(20);
}

/* Signs alice in through a LatticeApp and delivers the initial fixture. */
static void
fixture_init_versions(
	Fixture     *f,
	const gchar *versions
){
	LatticeAccountManager *manager;

	f->th = th_server_new(FALSE);
	if (versions != NULL)
		f->th->versions_body = g_strdup(versions);
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	f->notifier = g_object_new(TEST_TYPE_NOTIFIER, NULL);
	lattice_app_set_notifier(f->app, LATTICE_NOTIFIER(f->notifier));
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	g_assert_true(lattice_app_get_active_account(f->app) == f->account);
	push_fixture(f, "bridge-sync-initial.json");
	th_settle(f->account);
}

static void
fixture_init(
	Fixture *f
){
	fixture_init_versions(f, NULL);
}

static void
fixture_clear(
	Fixture *f
){
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->notifier);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

static LatticeRoomListItem *
room_item(
	Fixture     *f,
	const gchar *room_id
){
	return lattice_room_list_model_lookup(lattice_app_get_rooms(f->app), room_id);
}

static LatticeTimelineItem *
event_item(
	LatticeTimelineModel *timeline,
	const gchar          *event_id
){
	return lattice_timeline_model_lookup(timeline, event_id, NULL);
}

static guint
reaction_count(
	LatticeTimelineItem *item,
	const gchar         *key
){
	GListModel *reactions;
	guint i;

	reactions = lattice_timeline_item_get_reactions(item);
	for (i = 0; i < g_list_model_get_n_items(reactions); i++)
	{
		g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, i);

		if (g_strcmp0(lattice_reaction_get_key(r), key) == 0)
			return lattice_reaction_get_count(r);
	}
	return 0;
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

/* The transaction id: the last path segment of a send. */
static const gchar *
txn_of(
	const MockRequest *request
){
	return strrchr(request->path, '/') + 1;
}

/* ── the room list ───────────────────────────────────────────────────── */

static void
test_room_list(void)
{
	Fixture f = { 0 };
	LatticeRoomListModel *rooms;
	LatticeRoomListItem *item;

	fixture_init(&f);
	rooms = lattice_app_get_rooms(f.app);
	g_assert_true(rooms == lattice_account_get_rooms(f.account));
	g_assert_cmpuint(lattice_room_list_model_get_n_rooms(rooms), ==, 5);

	item = room_item(&f, MAIN_ROOM);
	g_assert_nonnull(item);
	g_assert_cmpstr(lattice_room_list_item_get_name(item), ==, "Main Hall");
	g_assert_cmpstr(lattice_room_list_item_get_canonical_alias(item), ==, "#main:mock.test");
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(item), ==, 3);
	g_assert_cmpuint(lattice_room_list_item_get_highlight_count(item), ==, 1);
	g_assert_true(lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_FAVOURITE);
	g_assert_false(lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_DM);
	g_assert_true(lattice_room_list_item_in_space(item, "!space:mock.test"));
	g_assert_cmpstr(lattice_room_list_item_get_last_message(item), ==, "Bob: replying");
	g_assert_cmpint(lattice_room_list_item_get_last_activity(item), ==, 1019);

	item = room_item(&f, DM_ROOM);
	g_assert_true(lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_DM);
	g_assert_cmpstr(lattice_room_list_item_get_last_message(item), ==, "Bob: hi alice");

	item = room_item(&f, ENC_ROOM);
	g_assert_true(lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_ENCRYPTED);
	g_assert_cmpstr(lattice_room_list_item_get_name(item), ==, "Secret Room");
	g_assert_cmpstr(lattice_room_list_item_get_last_message(item), ==, "Bob: Encrypted message");

	item = room_item(&f, "!space:mock.test");
	g_assert_true(lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_SPACE);

	item = room_item(&f, "!inv:mock.test");
	g_assert_true(lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE);
	g_assert_cmpstr(lattice_room_list_item_get_name(item), ==, "Invited Room");
	g_assert_cmpstr(lattice_room_list_item_get_last_message(item), ==, "Invitation");

	/* the room details behind the list */
	{
		LatticeRoom *room = lattice_app_get_room(f.app, MAIN_ROOM);
		GListModel *members;

		g_assert_nonnull(room);
		g_assert_cmpstr(lattice_room_get_display_name(room), ==, "Main Hall");
		g_assert_cmpint(lattice_room_get_join_rule(room), ==, LATTICE_JOIN_RULE_INVITE);
		g_assert_cmpint(lattice_room_get_own_power_level(room), ==, 100);
		g_assert_true(lattice_room_can(room, LATTICE_ROOM_PERMISSION_KICK));
		g_assert_true(lattice_room_can(room, LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION));
		g_assert_false(lattice_room_can(lattice_app_get_room(f.app, ENC_ROOM),
		                                LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION));
		members = lattice_room_get_members(room);
		g_assert_cmpuint(g_list_model_get_n_items(members), ==, 3);
		g_assert_true(members == lattice_app_get_members(f.app, MAIN_ROOM));
	}

	/* the typing label leaves the user out */
	{
		g_autofree gchar *typing = lattice_app_get_typing_label(f.app, MAIN_ROOM);

		g_assert_nonnull(typing);
		g_assert_nonnull(strstr(typing, "Bob"));
	}
	fixture_clear(&f);
}

/* ── timeline rows of every kind ─────────────────────────────────────── */

static void
test_timeline_kinds(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	g_autoptr(GError) error = NULL;
	guint i;
	gboolean marker;

	fixture_init(&f);
	timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);
	g_assert_nonnull(timeline);

	item = event_item(timeline, "$t1");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	g_assert_cmpstr(lattice_timeline_item_get_sender_name(item), ==, "Bob");
	g_assert_nonnull(strstr(lattice_timeline_item_get_markup(item), "world"));
	g_assert_null(strstr(lattice_timeline_item_get_markup(item), "script"));
	g_assert_null(strstr(lattice_timeline_item_get_markup(item), "alert"));
	g_assert_cmpuint(reaction_count(item, "\xf0\x9f\x91\x8d"), ==, 2);

	g_assert_cmpint(lattice_timeline_item_get_kind(event_item(timeline, "$t2")), ==, LATTICE_TIMELINE_ITEM_KIND_NOTICE);
	g_assert_cmpint(lattice_timeline_item_get_kind(event_item(timeline, "$t3")), ==, LATTICE_TIMELINE_ITEM_KIND_EMOTE);
	item = event_item(timeline, "$t4");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_assert_cmpstr(lattice_timeline_item_get_media_mxc(item), ==, "mxc://mock.test/cat");
	g_assert_cmpstr(lattice_timeline_item_get_media_mimetype(item), ==, "image/png");
	g_assert_cmpuint(lattice_timeline_item_get_media_width(item), ==, 64);
	g_assert_cmpuint(lattice_timeline_item_get_media_height(item), ==, 48);
	g_assert_cmpuint(lattice_timeline_item_get_media_size(item), ==, 1234);
	g_assert_cmpstr(lattice_timeline_item_get_media_blurhash(item), ==, "LEHV6nWB2yk8pyo0adR*.7kCMdnj");
	g_assert_cmpint(lattice_timeline_item_get_kind(event_item(timeline, "$t5")), ==, LATTICE_TIMELINE_ITEM_KIND_FILE);
	g_assert_cmpint(lattice_timeline_item_get_kind(event_item(timeline, "$t6")), ==, LATTICE_TIMELINE_ITEM_KIND_AUDIO);
	g_assert_cmpint(lattice_timeline_item_get_kind(event_item(timeline, "$t7")), ==, LATTICE_TIMELINE_ITEM_KIND_VIDEO);
	g_assert_cmpint(lattice_timeline_item_get_kind(event_item(timeline, "$t8")), ==,
	                LATTICE_TIMELINE_ITEM_KIND_STICKER);
	g_assert_cmpint(lattice_timeline_item_get_kind(event_item(timeline, "$t9")), ==,
	                LATTICE_TIMELINE_ITEM_KIND_LOCATION);

	/* an in-room verification request is a summary row, not its fallback
	 * body; a malformed "to" (not a string) is ignored */
	item = event_item(timeline, "$tv1");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_STATE);
	g_assert_null(strstr(lattice_timeline_item_get_body(item), "does not support"));
	g_assert_nonnull(strstr(lattice_timeline_item_get_body(item), "asked"));
	g_assert_nonnull(strstr(lattice_timeline_item_get_body(item), "to verify"));
	item = event_item(timeline, "$tv2");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_STATE);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "Bob asked to verify");

	/* state: human summaries */
	item = event_item(timeline, "$t10");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_STATE);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "Carol joined");
	item = event_item(timeline, "$t11");
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "Alice Liddell changed the room name to Main Hall");

	/* edits, redactions; relations are never rows */
	item = event_item(timeline, "$t12");
	g_assert_true(lattice_timeline_item_get_edited(item));
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "edited text");
	g_assert_null(event_item(timeline, "$t13"));
	g_assert_null(event_item(timeline, "$t14"));
	g_assert_cmpint(lattice_timeline_item_get_kind(event_item(timeline, "$t16")), ==,
	                LATTICE_TIMELINE_ITEM_KIND_REDACTED);
	g_assert_null(event_item(timeline, "$t17"));

	/* hidden by default */
	g_assert_null(event_item(timeline, "$t18"));
	g_assert_null(event_item(timeline, "$t19"));

	/* replies with their preview, receipts, the read marker */
	item = event_item(timeline, "$t20");
	g_assert_cmpstr(lattice_timeline_item_get_reply_to(item), ==, "$t1");
	g_assert_nonnull(lattice_timeline_item_get_reply_preview(item));
	g_assert_nonnull(lattice_timeline_item_get_read_by(item));
	g_assert_true(g_strv_contains(lattice_timeline_item_get_read_by(item), TH_BOB));
	g_assert_cmpstr(lattice_timeline_model_get_fully_read(timeline), ==, "$t10");
	marker = FALSE;
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) row = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		if (lattice_timeline_item_get_kind(row) == LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER)
			marker = TRUE;
	}
	g_assert_true(marker);

	/* ui.show_hidden_events brings the rest in */
	g_assert_true(lattice_config_set_boolean(f.config, "ui.show_hidden_events", TRUE, &error));
	th_catch_up();
	g_assert_cmpstr(lattice_timeline_item_get_body(event_item(timeline, "$t18")), ==,
	                "Alice Liddell changed the power levels");
	g_assert_cmpstr(lattice_timeline_item_get_body(event_item(timeline, "$t19")), ==, "[org.example.custom]");

	/* an encrypted event without decryption: undecryptable, encrypted */
	item = event_item(lattice_app_get_timeline(f.app, ENC_ROOM), "$e5");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE);
	g_assert_true(lattice_timeline_item_get_encrypted(item));
	g_assert_null(strstr(lattice_timeline_item_get_body(item), "Y2lwaGVy"));
	fixture_clear(&f);
}

/* ── later changes reach existing rows ───────────────────────────────── */

static void
test_updates_propagate(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	GListModel *members;
	guint i;
	gboolean found_bob;

	fixture_init(&f);
	timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);
	members = lattice_app_get_members(f.app, MAIN_ROOM);
	push_fixture(&f, "bridge-sync-update.json");

	item = event_item(timeline, "$t1");
	g_assert_true(lattice_timeline_item_get_edited(item));
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "hello edited");
	/* bob's reaction was redacted, carol's stays */
	g_assert_cmpuint(reaction_count(item, "\xf0\x9f\x91\x8d"), ==, 1);
	g_assert_cmpuint(reaction_count(event_item(timeline, "$t3"), "\xf0\x9f\x8e\x89"), ==, 1);
	g_assert_nonnull(event_item(timeline, "$u4"));
	g_assert_null(event_item(timeline, "$u1"));

	/* a key with a line and a user id in it is a reaction of its own: it
	 * neither counts for the first line nor names another sender */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"forged\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.reaction\",\"sender\":\"@evil:mock.test\",\"event_id\":\"$forged\","
	             "\"origin_server_ts\":1900,\"content\":{\"m.relates_to\":{\"rel_type\":\"m.annotation\","
	             "\"event_id\":\"$t3\",\"key\":\"\xf0\x9f\x8e\x89\\n@victim:mock.test\"}}}]}}}}}");
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_timeline_item_get_reactions(event_item(timeline, "$t3"))) == 2);
	g_assert_cmpuint(reaction_count(event_item(timeline, "$t3"), "\xf0\x9f\x8e\x89"), ==, 1);

	/* the room list follows: counts, preview */
	item = NULL;
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(room_item(&f, MAIN_ROOM)), ==, 4);
	g_assert_cmpuint(lattice_room_list_item_get_highlight_count(room_item(&f, MAIN_ROOM)), ==, 2);
	g_assert_cmpstr(lattice_room_list_item_get_last_message(room_item(&f, DM_ROOM)), ==, "Bob: ping");
	{
		g_autofree gchar *typing = lattice_app_get_typing_label(f.app, MAIN_ROOM);

		g_assert_null(typing);
	}

	/* members: power levels from the newest power_levels event */
	found_bob = FALSE;
	for (i = 0; i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

		if (g_strcmp0(lattice_member_get_user_id(m), TH_BOB) == 0)
		{
			found_bob = TRUE;
			g_assert_cmpint(lattice_member_get_power_level(m), ==, 50);
			g_assert_cmpint(lattice_member_get_membership(m), ==, LATTICE_MEMBERSHIP_JOIN);
		}
	}
	g_assert_true(found_bob);
	fixture_clear(&f);
}

/* ── outgoing: what the composer does becomes the right request ──────── */

static void
test_outgoing(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	const MockRequest *put;
	JsonObject *body;
	JsonObject *relates;
	g_autofree gchar *sent_id = NULL;
	g_autofree gchar *echo = NULL;
	g_autofree gchar *reaction_id = NULL;
	guint puts;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);
	g_assert_true(lattice_chat_controller_get_timeline(controller) == timeline);

	/* text with Markdown: local echo, then the PUT, then SENT */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/");
	g_assert_true(lattice_chat_controller_send_text(controller, "hello **there**", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") ==
	              puts + 1);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/");
	body = body_object(put, parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.text");
	g_assert_cmpstr(json_object_get_string_member(body, "format"), ==, "org.matrix.custom.html");
	g_assert_nonnull(strstr(json_object_get_string_member(body, "formatted_body"), "<strong>there</strong>"));
	sent_id = g_strdup_printf("$sent%u", f.th->next_event);
	TH_WAIT_UNTIL(event_item(timeline, sent_id) != NULL);
	item = event_item(timeline, sent_id);
	g_assert_cmpint(lattice_timeline_item_get_send_state(item), ==, LATTICE_SEND_STATE_SENT);
	g_assert_true(lattice_timeline_item_get_is_own(item));
	/* one row for it, not two (the lattice and matrix echoes are one) */
	{
		g_autofree gchar *text = g_strdup(lattice_timeline_item_get_body(item));
		guint n = 0;
		guint i;

		for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
		{
			g_autoptr(LatticeTimelineItem) row = g_list_model_get_item(G_LIST_MODEL(timeline), i);

			if (g_strcmp0(lattice_timeline_item_get_body(row), text) == 0)
				n++;
		}
		g_assert_cmpuint(n, ==, 1);
		g_assert_nonnull(strstr(text, "there"));
	}

	/* the remote echo (same transaction) keeps the one row */
	echo = g_strdup_printf("{\"next_batch\":\"s9\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":{\"timeline\":{\"events\":["
	                       "{\"type\":\"m.room.message\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"%s\","
	                       "\"origin_server_ts\":9000,\"unsigned\":{\"transaction_id\":\"%s\"},"
	                       "\"content\":{\"msgtype\":\"m.text\",\"body\":\"hello there\"}}]}}}}}",
	                       sent_id, txn_of(put));
	th_push_sync(f.th, TH_ALICE_TOKEN, echo);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	g_assert_cmpint(lattice_timeline_item_get_send_state(event_item(timeline, sent_id)), ==,
	                LATTICE_SEND_STATE_SENT);

	/* the server's copy (with the transaction) before the send's answer:
	 * still one row.  matrix-glib marks its echo sent while the echo
	 * still has its "$local." id; that once made the row take that id, so
	 * the server's copy arrived as a second row */
	{
		g_autofree gchar *early = NULL;
		g_autofree gchar *early_id = NULL;
		const MockRequest *held;
		guint n = 0;
		guint i;

		f.th->hold_sends = TRUE;
		g_assert_true(lattice_chat_controller_send_text(controller, "\xf0\x9f\x98\x82", NULL, &error));
		TH_WAIT_UNTIL(f.th->held_send != NULL);
		held = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/");
		early_id = g_strdup_printf("$sent%u", f.th->next_event);
		early = g_strdup_printf("{\"next_batch\":\"s10\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":{\"timeline\":{"
		                        "\"events\":[{\"type\":\"m.room.message\",\"sender\":\"" TH_ALICE "\","
		                        "\"event_id\":\"%s\",\"origin_server_ts\":9100,"
		                        "\"unsigned\":{\"transaction_id\":\"%s\"},"
		                        "\"content\":{\"msgtype\":\"m.text\",\"body\":\"\xf0\x9f\x98\x82\"}}]}}}}}",
		                        early_id, txn_of(held));
		th_push_sync(f.th, TH_ALICE_TOKEN, early);
		TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN) && event_item(timeline, early_id) != NULL);
		th_release_send(f.th);
		th_spin(200);
		for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
		{
			g_autoptr(LatticeTimelineItem) row = g_list_model_get_item(G_LIST_MODEL(timeline), i);

			if (g_strcmp0(lattice_timeline_item_get_body(row), "\xf0\x9f\x98\x82") == 0)
				n++;
		}
		g_assert_cmpuint(n, ==, 1);
		g_assert_cmpint(lattice_timeline_item_get_send_state(event_item(timeline, early_id)), ==,
		                LATTICE_SEND_STATE_SENT);
	}
	/* the sends below count from here (one PUT more than before) */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") - 1;

	/* /me */
	g_assert_true(lattice_chat_controller_send_text(controller, "/me waves back", NULL, &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") ==
	              puts + 2);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.emote");
	g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "waves back");

	/* a pill: the member's name as the link text, the id in m.mentions */
	g_assert_true(lattice_chat_controller_send_text(controller, "ping @bob:mock.test and @nobody:mock.test",
	                                                NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") ==
	              puts + 3);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "ping @bob:mock.test and @nobody:mock.test");
	g_assert_nonnull(strstr(json_object_get_string_member(body, "formatted_body"),
	                        "<a href=\"https://matrix.to/#/@bob:mock.test\">Bob</a>"));
	g_assert_nonnull(strstr(json_object_get_string_member(body, "formatted_body"),
	                        "<a href=\"https://matrix.to/#/@nobody:mock.test\">@nobody:mock.test</a>"));
	{
		JsonArray *users = json_object_get_array_member(json_object_get_object_member(body, "m.mentions"),
		                                                "user_ids");

		g_assert_cmpuint(json_array_get_length(users), ==, 2);
		g_assert_cmpstr(json_array_get_string_element(users, 0), ==, "@bob:mock.test");
		g_assert_cmpstr(json_array_get_string_element(users, 1), ==, "@nobody:mock.test");
	}

	/* a reply */
	g_assert_true(lattice_chat_controller_set_reply_to(controller, "$t1"));
	g_assert_true(lattice_chat_controller_send_text(controller, "agreed", NULL, &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") ==
	              puts + 4);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	relates = json_object_get_object_member(body, "m.relates_to");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(relates, "m.in_reply_to"),
	                                              "event_id"), ==, "$t1");

	/* an edit of the own message */
	g_assert_true(lattice_chat_controller_edit(controller, sent_id, "hello *again*", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") ==
	              puts + 5);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	relates = json_object_get_object_member(body, "m.relates_to");
	g_assert_cmpstr(json_object_get_string_member(relates, "rel_type"), ==, "m.replace");
	g_assert_cmpstr(json_object_get_string_member(relates, "event_id"), ==, sent_id);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(body, "m.new_content"), "body"),
	                ==, "hello *again*");

	/* an edit that mentions people: all of them in the new content; the
	 * outer mentions, which notify, only who was not named before */
	g_assert_true(lattice_chat_controller_edit(controller, sent_id, "hello @bob:mock.test", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") ==
	              puts + 6);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "* hello @bob:mock.test");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(body, "m.relates_to"), "event_id"), ==,
	                sent_id);
	g_assert_nonnull(strstr(json_object_get_string_member(json_object_get_object_member(body, "m.new_content"),
	                                                      "formatted_body"), "matrix.to/#/@bob:mock.test"));
	{
		JsonObject *outer = json_object_get_object_member(body, "m.mentions");
		JsonObject *inner = json_object_get_object_member(json_object_get_object_member(body, "m.new_content"),
		                                                  "m.mentions");

		g_assert_cmpuint(json_array_get_length(json_object_get_array_member(outer, "user_ids")), ==, 1);
		g_assert_cmpstr(json_array_get_string_element(json_object_get_array_member(inner, "user_ids"), 0), ==,
		                "@bob:mock.test");
	}

	/* a reaction, then taking it back (a redaction of the reaction) */
	g_assert_true(lattice_chat_controller_toggle_reaction(controller, "$t2", "\xe2\x9c\x85", &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.reaction/") == 1);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.reaction/");
	body = body_object(put, parser);
	relates = json_object_get_object_member(body, "m.relates_to");
	g_assert_cmpstr(json_object_get_string_member(relates, "rel_type"), ==, "m.annotation");
	g_assert_cmpstr(json_object_get_string_member(relates, "key"), ==, "\xe2\x9c\x85");
	/* once sent, the own reaction carries the id the server returned, before any sync */
	g_free(reaction_id);
	reaction_id = g_strdup_printf("$sent%u", f.th->next_event);
	TH_WAIT_UNTIL(g_strcmp0(lattice_timeline_model_find_reaction(timeline, "$t2", "\xe2\x9c\x85", NULL),
	                        reaction_id) == 0);
	{
		/* the server's copy, with the id the send returned */
		g_autofree gchar *reaction = NULL;

		g_free(reaction_id);
		reaction_id = g_strdup_printf("$sent%u", f.th->next_event);
		reaction = g_strdup_printf(
			"{\"next_batch\":\"s10\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":{\"timeline\":{\"events\":["
			"{\"type\":\"m.reaction\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"%s\","
			"\"origin_server_ts\":9100,\"unsigned\":{\"transaction_id\":\"%s\"},"
			"\"content\":{\"m.relates_to\":{\"rel_type\":\"m.annotation\",\"event_id\":\"$t2\",\"key\":\"\xe2\x9c\x85\"}}}"
			"]}}}}}", reaction_id, txn_of(put));

		th_push_sync(f.th, TH_ALICE_TOKEN, reaction);
		TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	}
	g_assert_cmpuint(reaction_count(event_item(timeline, "$t2"), "\xe2\x9c\x85"), ==, 1);
	g_assert_cmpstr(lattice_timeline_model_find_reaction(timeline, "$t2", "\xe2\x9c\x85", NULL), ==, reaction_id);
	g_assert_true(lattice_chat_controller_toggle_reaction(controller, "$t2", "\xe2\x9c\x85", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/redact/") == 1);
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/redact/")->path,
	                        reaction_id));

	/* deleting an own message */
	g_assert_true(lattice_chat_controller_redact(controller, sent_id, "typo", &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/redact/") == 2);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/redact/");
	g_assert_true(g_str_has_prefix(put->path, "/_matrix/client/v3/rooms/" MAIN_ROOM "/redact/"));
	g_assert_nonnull(strstr(put->path, sent_id));
	g_assert_nonnull(strstr(put->body, "typo"));
	fixture_clear(&f);
}

/* A refused send fails with its reason; retry resends; discard cancels. */
static void
test_failed_send(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *txn = NULL;
	guint puts;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);
	f.th->fail_sends = 1;
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/");
	g_assert_true(lattice_chat_controller_send_text(controller, "will fail", NULL, &error));
	item = lattice_chat_controller_get_last_failed(controller);
	TH_WAIT_UNTIL((item = lattice_chat_controller_get_last_failed(controller)) != NULL);
	g_assert_nonnull(lattice_timeline_item_get_send_error(item));
	g_assert_nonnull(strstr(lattice_timeline_item_get_send_error(item), "not allowed"));
	txn = g_strdup(lattice_timeline_item_get_txn_id(item));

	/* retry: the same row goes out again and is sent */
	g_assert_true(lattice_chat_controller_retry(controller, txn, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/") == puts + 2);
	item = lattice_timeline_model_lookup_txn(timeline, txn);
	TH_WAIT_UNTIL(lattice_timeline_item_get_send_state(lattice_timeline_model_lookup_txn(timeline, txn)) ==
	              LATTICE_SEND_STATE_SENT);
	g_assert_null(lattice_timeline_item_get_send_error(lattice_timeline_model_lookup_txn(timeline, txn)));

	/* discard: a failed message leaves the timeline */
	f.th->fail_sends = 1;
	g_assert_true(lattice_chat_controller_send_text(controller, "give up on this", NULL, &error));
	TH_WAIT_UNTIL((item = lattice_chat_controller_get_last_failed(controller)) != NULL);
	g_free(txn);
	txn = g_strdup(lattice_timeline_item_get_txn_id(item));
	g_assert_true(lattice_chat_controller_discard(controller, txn, &error));
	g_assert_null(lattice_timeline_model_lookup_txn(timeline, txn));
	th_spin(50);
	g_assert_null(lattice_timeline_model_lookup_txn(timeline, txn));
	g_assert_false(lattice_chat_controller_discard(controller, txn, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	fixture_clear(&f);
}

/* Plaintext never goes to an encrypted room: it leaves as m.room.encrypted. */
static void
test_encrypted_refused(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	const MockRequest *put;
	g_autoptr(GError) error = NULL;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, ENC_ROOM);
	g_assert_true(lattice_chat_controller_get_encrypted(controller));
	g_assert_true(lattice_chat_controller_send_text(controller, "top secret", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/send/m.room.encrypted/") == 1);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/send/");
	g_assert_null(strstr(put->body, "top secret"));
	g_assert_nonnull(strstr(put->body, "m.megolm.v1.aes-sha2"));
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/send/m.room.message/"), ==, 0);
	fixture_clear(&f);
}

/* ── attachments ─────────────────────────────────────────────────────── */

/* A small PNG with a text chunk and EXIF that must not be uploaded. */
static gchar *
write_leaky_png(void)
{
	static const guint8 png[] = {
		0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
		0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 2, 0, 0, 0, 2, 8, 2, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 0, 21, 't', 'E', 'X', 't', 'L', 'o', 'c', 0, 'G', 'P', 'S', '5', '2', '.', '3', '6', 'N', ' ',
		'h', 'o', 'm', 'e', '!', '!', '!', 0, 0, 0, 0,
		0, 0, 0, 12, 'e', 'X', 'I', 'f', 'M', 'M', '*', 0, 'S', 'E', 'R', 'I', 'A', 'L', '9', '9', 0, 0, 0, 0,
		0, 0, 0, 6, 'I', 'D', 'A', 'T', 'P', 'I', 'X', 'E', 'L', 'S', 0, 0, 0, 0,
		0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82
	};
	gchar *path;

	path = g_build_filename(g_get_tmp_dir(), "holiday.png", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)png, sizeof png, NULL));
	return path;
}

/*
 * A sticker from a local pack, sent twice to a plain room: its file is
 * hashed (on a worker thread) and the second send reuses the first
 * upload instead of uploading again.
 */
static void
test_sticker_upload_reused(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	g_autoptr(LatticeSticker) sticker = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	path = write_leaky_png();
	sticker = lattice_sticker_new("wave", &error);
	g_assert_no_error(error);
	lattice_sticker_set_path(sticker, path);
	g_assert_true(lattice_chat_controller_send_sticker(controller, sticker, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.sticker/") == 1);
	g_assert_cmpuint(f.th->uploads, ==, 1);
	g_assert_true(lattice_chat_controller_send_sticker(controller, sticker, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.sticker/") == 2);
	g_assert_cmpuint(f.th->uploads, ==, 1);
	fixture_clear(&f);
}

/*
 * A PNG the size probe refuses (wider than 65535 pixels: a panorama) still
 * carries its text and EXIF chunks: it is stripped all the same (or not
 * sent at all), never uploaded with them.
 */
static void
test_attachment_stripped_unprobed(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *png = NULL;
	gsize png_len;
	const gchar *data;
	gsize len;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	path = write_leaky_png();
	/* IHDR width 70000 (0x00011170) */
	g_assert_true(g_file_get_contents(path, &png, &png_len, NULL));
	png[16] = 0x00;
	png[17] = 0x01;
	png[18] = 0x11;
	png[19] = 0x70;
	g_assert_true(g_file_set_contents(path, png, (gssize)png_len, NULL));
	g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(f.th->uploads == 1);
	data = g_bytes_get_data(f.th->last_upload, &len);
	g_assert_null(memmem(data, len, "GPS52", 5));
	g_assert_null(memmem(data, len, "SERIAL99", 8));
	g_assert_nonnull(memmem(data, len, "PIXELS", 6));
	fixture_clear(&f);
}

/* @len bytes of HEIC, and after them what a phone writes down, as @name. */
static gchar *
write_leaky_heic(
	const gchar *name,
	gsize        len
){
	static const gchar leak[] = "\0\0\0\x20" "freeGPS52.36N SERIAL99 home";
	g_autoptr(GByteArray) bytes = g_byte_array_new();
	gchar *path;

	g_byte_array_append(bytes, HEIC, (guint)len);
	g_byte_array_append(bytes, (const guint8 *)leak, 32);
	path = g_build_filename(g_get_tmp_dir(), name, NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)bytes->data, (gssize)bytes->len, NULL));
	return path;
}

/*
 * An iPhone's photo goes out as a JPEG made from its pixels, named like
 * one, or (no decoder here) as a HEIC without its details: never as it was.
 */
static void
test_attachment_heic(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *path = NULL;
	JsonObject *body;
	JsonObject *info;
	const guint8 *data;
	gsize len;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	path = write_leaky_heic("IMG_5825.HEIC", sizeof(HEIC) - 1);
	g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 1);
	data = g_bytes_get_data(f.th->last_upload, &len);
	g_assert_cmpuint(len, >, 12);
	g_assert_null(memmem(data, len, "GPS52", 5));
	g_assert_null(memmem(data, len, "SERIAL99", 8));
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	if (memcmp(data + 4, "ftyp", 4) == 0)
	{
		/* the picture itself is all there */
		g_assert_cmpmem(data, sizeof(HEIC) - 1, HEIC, sizeof(HEIC) - 1);
		g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(body, "info"), "mimetype"), ==,
		                "image/heic");
		g_test_skip("no decoder for HEIC here: it was sent as one, without its details");
		fixture_clear(&f);
		return;
	}
	g_assert_cmpmem(data, 3, "\xFF\xD8\xFF", 3);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.image");
	/* the old name as the body would be read as a caption */
	g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "IMG_5825.jpg");
	info = json_object_get_object_member(body, "info");
	g_assert_cmpstr(json_object_get_string_member(info, "mimetype"), ==, "image/jpeg");
	g_assert_cmpint(json_object_get_int_member(info, "w"), ==, 128);
	g_assert_cmpint(json_object_get_int_member(info, "h"), ==, 64);

	/* a caption stays one */
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(controller, path, "our holiday", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 2);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "our holiday");
	g_assert_cmpstr(json_object_get_string_member(body, "filename"), ==, "IMG_5825.jpg");
	fixture_clear(&f);
}

/* A HEIC that can be neither converted nor cleaned is not sent: a damaged one,
 * and what only its name calls one. */
static void
test_attachment_heic_refused(void)
{
	static const gchar *const names[] = { "damaged.bin", "sequence.heic" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		Fixture f = { 0 };
		LatticeChatController *controller;
		LatticeTimelineItem *failed = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *path = NULL;

		fixture_init(&f);
		controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
		/* cut in its header; or no header at all */
		path = write_leaky_heic(names[i], i == 0 ? 200 : 4);
		g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
		g_assert_no_error(error);
		TH_WAIT_UNTIL((failed = lattice_chat_controller_get_last_failed(controller)) != NULL);
		g_assert_nonnull(strstr(lattice_timeline_item_get_send_error(failed), "location"));
		g_assert_cmpuint(f.th->uploads, ==, 0);
		fixture_clear(&f);
	}
}

/* ── files a camera writes ───────────────────────────────────────────── */

static void
put(
	GByteArray   *bytes,
	gconstpointer data,
	gsize         n
){
	g_byte_array_append(bytes, data, (guint)n);
}

/* @v in @n bytes, the most significant first */
static void
put_be(
	GByteArray *bytes,
	guint       n,
	guint64     v
){
	while (n-- > 0)
	{
		guint8 b = (guint8)(v >> (8 * n));

		g_byte_array_append(bytes, &b, 1);
	}
}

/* Begins an ISO box; box_close() writes its length. */
static guint
box_open(
	GByteArray  *bytes,
	const gchar *type
){
	guint at = bytes->len;

	put_be(bytes, 4, 0);
	put(bytes, type, 4);
	return at;
}

static void
box_close(
	GByteArray *bytes,
	guint       at
){
	guint n = bytes->len - at;
	guint i;

	for (i = 0; i < 4; i++)
		bytes->data[at + i] = (guint8)(n >> (8 * (3 - i)));
}

static void
put_box(
	GByteArray  *bytes,
	const gchar *type,
	const gchar *text
){
	guint at = box_open(bytes, type);

	put(bytes, text, strlen(text));
	box_close(bytes, at);
}

/* A track of @handler with one sample of @size bytes at @place. */
static void
put_track(
	GByteArray  *bytes,
	const gchar *handler,
	guint32      place,
	guint32      size
){
	guint trak = box_open(bytes, "trak");
	guint mdia;
	guint minf;
	guint stbl;
	guint at;

	at = box_open(bytes, "tkhd");
	put_be(bytes, 4, 0);
	put_be(bytes, 8, G_GUINT64_CONSTANT(0x4745435245544745));
	put(bytes, "track header", 12);
	box_close(bytes, at);
	put_box(bytes, "meta", "LEAK of the track");
	mdia = box_open(bytes, "mdia");
	at = box_open(bytes, "hdlr");
	put_be(bytes, 8, 0);
	put(bytes, handler, 4);
	put_be(bytes, 8, 0);
	box_close(bytes, at);
	minf = box_open(bytes, "minf");
	stbl = box_open(bytes, "stbl");
	at = box_open(bytes, "stsz");
	put_be(bytes, 4, 0);
	put_be(bytes, 4, 0);
	put_be(bytes, 4, 1);
	put_be(bytes, 4, size);
	box_close(bytes, at);
	at = box_open(bytes, "stsc");
	put_be(bytes, 4, 0);
	put_be(bytes, 4, 1);
	put_be(bytes, 4, 1);
	put_be(bytes, 4, 1);
	put_be(bytes, 4, 1);
	box_close(bytes, at);
	at = box_open(bytes, "stco");
	put_be(bytes, 4, 0);
	put_be(bytes, 4, 1);
	put_be(bytes, 4, place);
	box_close(bytes, at);
	box_close(bytes, stbl);
	box_close(bytes, minf);
	box_close(bytes, mdia);
	box_close(bytes, trak);
}

/* A film: its picture, and what an action camera writes beside it.  The place
 * is in a tag, in a track of its own and in a box nobody knows. */
static GByteArray *
film_mp4(void)
{
	GByteArray *b = g_byte_array_new();
	guint moov;
	guint at;

	put_box(b, "ftyp", "isom\1\1\1\1isom");
	/* the samples begin 8 bytes into it, at 28 */
	put_box(b, "mdat", "THE PICTURELEAK of the GPS log");
	moov = box_open(b, "moov");
	at = box_open(b, "mvhd");
	put_be(b, 4, 0);
	put_be(b, 8, G_GUINT64_CONSTANT(0x4745435245544745));
	put(b, "movie header", 12);
	box_close(b, at);
	put_track(b, "vide", 28, 11);
	put_track(b, "meta", 39, 19);
	put_box(b, "udta", "LEAK +52.36+004.90/");
	box_close(b, moov);
	put_box(b, "made", "LEAK of the maker");
	return b;
}

/* A picture whose metadata is one of its items, beside the picture. */
static GByteArray *
picture_avif(void)
{
	GByteArray *b = g_byte_array_new();
	guint meta;
	guint list;
	guint at;
	guint places;

	put_box(b, "ftyp", "avif\1\1\1\1avifmif1");
	meta = box_open(b, "meta");
	put_be(b, 4, 0);
	at = box_open(b, "hdlr");
	put_be(b, 8, 0);
	put(b, "pict", 4);
	put_be(b, 8, 0);
	box_close(b, at);
	list = box_open(b, "iinf");
	put_be(b, 4, 0);
	put_be(b, 2, 2);
	at = box_open(b, "infe");
	put_be(b, 4, 0x02000000);
	put_be(b, 2, 1);
	put_be(b, 2, 0);
	put(b, "av01", 5);
	box_close(b, at);
	at = box_open(b, "infe");
	put_be(b, 4, 0x02000000);
	put_be(b, 2, 2);
	put_be(b, 2, 0);
	put(b, "Exif", 5);
	box_close(b, at);
	box_close(b, list);
	at = box_open(b, "iloc");
	put_be(b, 4, 0);
	put_be(b, 2, 0x4400);
	put_be(b, 2, 2);
	places = b->len;
	put_be(b, 2, 1);
	put_be(b, 2, 0);
	put_be(b, 2, 1);
	put_be(b, 4, 0);
	put_be(b, 4, 11);
	put_be(b, 2, 2);
	put_be(b, 2, 0);
	put_be(b, 2, 1);
	put_be(b, 4, 0);
	put_be(b, 4, 27);
	box_close(b, at);
	box_close(b, meta);
	/* where the box after this begins is known now */
	b->data[places + 9] = (guint8)(b->len + 8);
	b->data[places + 23] = (guint8)(b->len + 8 + 11);
	put_box(b, "mdat", "THE PICTURELEAK LEAK LEAK LEAK LEAK 12");
	return b;
}

/* A JPEG XL made from a JPEG, with what is needed to make that one again:
 * its comments are in there. */
static GByteArray *
picture_jxl(void)
{
	GByteArray *b = g_byte_array_new();

	put_box(b, "JXL ", "\x0D\x0A\x87\x0A");
	put_box(b, "ftyp", "jxl \1\1\1\1jxl ");
	put_box(b, "jbrd", "LEAK of the JPEG's comment");
	put_box(b, "Exif", "LEAK of the camera");
	put_box(b, "jxlc", "THE PICTURE");
	return b;
}

static GByteArray *
film_mkv(void)
{
	static const gchar header[] = "\x1A\x45\xDF\xA3\x87\x42\x82\x84" "webm";
	static const gchar info[] = "\x15\x49\xA9\x66\x92" "\x7B\xA9\x8A" "LEAK title" "\x44\x61\x82" "42";
	static const gchar tags[] = "\x12\x54\xC3\x67\x8C" "LEAK of tags";
	static const gchar cluster[] = "\x1F\x43\xB6\x75\xFF" "\xA3\x8B" "THE PICTURE";
	GByteArray *b = g_byte_array_new();

	put(b, header, sizeof(header) - 1);
	/* a segment and a cluster of unknown length, as in a live recording */
	put(b, "\x18\x53\x80\x67\xFF", 5);
	put(b, info, sizeof(info) - 1);
	put(b, cluster, sizeof(cluster) - 1);
	put(b, tags, sizeof(tags) - 1);
	return b;
}

static GByteArray *
film_avi(void)
{
	static const gchar avi[] =
		"RIFF\x60\0\0\0" "AVI "
		"LIST\x1C\0\0\0" "hdrl" "avih\4\0\0\0" "head" "IDIT\x4\0\0\0" "LEAK"
		"LIST\x10\0\0\0" "INFO" "IGPS\4\0\0\0" "LEAK"
		"LIST\x18\0\0\0" "movi" "00dc\x0B\0\0\0" "THE PICTURE\0";
	GByteArray *b = g_byte_array_new();

	put(b, avi, sizeof(avi) - 1);
	return b;
}

/* One strip, and a GPS directory of its own. */
static GByteArray *
picture_tiff(void)
{
	static const gchar tiff[] =
		"MM\0*\0\0\0\x08"
		"\0\x03" "\x01\x0F\0\x02\0\0\0\x0C\0\0\0\x32"   /* make */
		"\x01\x11\0\x04\0\0\0\x01\0\0\0\x5C"              /* the strip */
		"\x88\x25\0\x04\0\0\0\x01\0\0\0\x3E" "\0\0\0\0"  /* GPS */
		"LEAK camera\0"
		"\0\x01" "\0\x1D\0\x02\0\0\0\x0C\0\0\0\x50" "\0\0\0\0"
		"LEAK of day\0" "THE PICTURE";
	GByteArray *b = g_byte_array_new();

	put(b, tiff, sizeof(tiff) - 1);
	return b;
}

/*
 * What a camera writes beside picture and sound does not leave this computer:
 * films, and pictures that are not written anew.  Everything else in the file
 * stays where it is.
 */
static void
test_attachment_location(void)
{
	static const struct
	{
		const gchar *name;
		GByteArray *(*make)(void);
	} files[] = {
		{ "holiday.mp4", film_mp4 }, { "holiday.avif", picture_avif },
		{ "holiday.jxl", picture_jxl }, { "holiday.webm", film_mkv },
		{ "holiday.avi", film_avi }, { "holiday.tif", picture_tiff }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(files); i++)
	{
		Fixture f = { 0 };
		LatticeChatController *controller;
		g_autoptr(GError) error = NULL;
		g_autoptr(GByteArray) file = files[i].make();
		g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), files[i].name, NULL);
		const guint8 *data;
		const guint8 *was;
		const guint8 *is;
		gsize len;

		g_test_message("%s", files[i].name);
		g_assert_nonnull(memmem(file->data, file->len, "LEAK", 4));
		g_assert_true(g_file_set_contents(path, (const gchar *)file->data, (gssize)file->len, NULL));
		fixture_init(&f);
		controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
		g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
		g_assert_no_error(error);
		TH_WAIT_UNTIL(f.th->uploads == 1 || lattice_chat_controller_get_last_failed(controller) != NULL);
		g_assert_null(lattice_chat_controller_get_last_failed(controller));
		data = g_bytes_get_data(f.th->last_upload, &len);
		g_assert_cmpuint(len, ==, file->len);
		g_assert_null(memmem(data, len, "LEAK", 4));
		g_assert_null(memmem(data, len, "GECRET", 6));
		was = memmem(file->data, file->len, "THE PICTURE", 11);
		is = memmem(data, len, "THE PICTURE", 11);
		g_assert_nonnull(is);
		g_assert_cmpint(is - data, ==, was - file->data);
		TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT",
		                              "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 1);
		fixture_clear(&f);
	}
}

/* What cannot be cleaned is not sent, and the message says why. */
static void
test_attachment_location_refused(void)
{
	static const gchar *const names[] = { "raw.dng", "camera.mts", "cut.mp4", "renamed.mov" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		Fixture f = { 0 };
		LatticeChatController *controller;
		LatticeTimelineItem *failed = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(GByteArray) file = NULL;
		g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), names[i], NULL);

		if (i == 0)
			file = picture_tiff();
		else if (i == 1)
		{
			file = g_byte_array_new();
			g_byte_array_set_size(file, 188 * 4);
			memset(file->data, 0, file->len);
			file->data[0] = file->data[188] = file->data[376] = file->data[564] = 0x47;
		}
		else
		{
			file = film_mp4();
			if (i == 2)
				g_byte_array_set_size(file, file->len - 30);
			else
				memcpy(file->data + 4, "what", 4);
		}
		g_assert_true(g_file_set_contents(path, (const gchar *)file->data, (gssize)file->len, NULL));
		fixture_init(&f);
		controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
		g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
		g_assert_no_error(error);
		TH_WAIT_UNTIL((failed = lattice_chat_controller_get_last_failed(controller)) != NULL);
		g_assert_nonnull(strstr(lattice_timeline_item_get_send_error(failed), "location"));
		g_assert_cmpuint(f.th->uploads, ==, 0);
		fixture_clear(&f);
	}
}

/*
 * An upload that fails, tried again, is that file again with its caption:
 * never the file's name or the caption as a text message.
 */
static void
test_attachment_retry(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	LatticeTimelineItem *item = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *path = NULL;
	g_autofree gchar *txn = NULL;
	JsonObject *body;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	path = write_leaky_png();
	f.th->fail_uploads = 1;
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(controller, path, "our holiday", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = lattice_chat_controller_get_last_failed(controller)) != NULL);
	txn = g_strdup(lattice_timeline_item_get_txn_id(item));
	g_assert_cmpuint(f.th->uploads, ==, 0);
	g_assert_true(lattice_chat_controller_retry(controller, txn, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 1);
	g_assert_cmpuint(f.th->uploads, ==, 1);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.image");
	g_assert_cmpstr(json_object_get_string_member(body, "filename"), ==, "holiday.png");
	g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "our holiday");

	/* the file went away meanwhile: it fails again, and nothing is sent */
	f.th->fail_uploads = 1;
	g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
	TH_WAIT_UNTIL((item = lattice_chat_controller_get_last_failed(controller)) != NULL);
	g_free(txn);
	txn = g_strdup(lattice_timeline_item_get_txn_id(item));
	g_unlink(path);
	g_assert_true(lattice_chat_controller_retry(controller, txn, &error));
	TH_WAIT_UNTIL(lattice_chat_controller_get_last_failed(controller) != NULL);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"), ==, 1);
	fixture_clear(&f);
}

/* ── photos on their side ────────────────────────────────────────────── */

static void
put_be32(
	GByteArray *out,
	guint32     value
){
	value = GUINT32_TO_BE(value);
	g_byte_array_append(out, (const guint8 *)&value, 4);
}

static void
put_png_chunk(
	GByteArray   *out,
	const gchar  *type,
	const guint8 *data,
	gsize         len
){
	guint32 crc = 0xFFFFFFFFu;
	guint start;
	guint i;
	guint bit;

	put_be32(out, (guint32)len);
	start = out->len;
	g_byte_array_append(out, (const guint8 *)type, 4);
	g_byte_array_append(out, data, (guint)len);
	for (i = start; i < out->len; i++)
	{
		crc ^= out->data[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xEDB88320u : 0);
	}
	put_be32(out, crc ^ 0xFFFFFFFFu);
}

/* An EXIF block as a phone writes it: the camera's name, then Orientation 6
 * (turn right), then the name's text; in the byte order asked for. */
static GByteArray *
phone_exif(
	gboolean little
){
	static const guint8 be[] = {
		'M', 'M', 0, 42, 0, 0, 0, 8, 0, 2,
		0x01, 0x10, 0, 2, 0, 0, 0, 9, 0, 0, 0, 38,
		0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, 6, 0, 0,
		0, 0, 0, 0, 'S', 'E', 'R', 'I', 'A', 'L', '9', '9', 0
	};
	static const guint8 le[] = {
		'I', 'I', 42, 0, 8, 0, 0, 0, 2, 0,
		0x10, 0x01, 2, 0, 9, 0, 0, 0, 38, 0, 0, 0,
		0x12, 0x01, 3, 0, 1, 0, 0, 0, 6, 0, 0, 0,
		0, 0, 0, 0, 'S', 'E', 'R', 'I', 'A', 'L', '9', '9', 0
	};
	GByteArray *exif = g_byte_array_new();

	g_byte_array_append(exif, little ? le : be, sizeof be);
	return exif;
}

/* A real grey PNG of @width x @height with that EXIF. */
static gchar *
write_sideways_png(
	const gchar *name,
	guint        width,
	guint        height
){
	static const guint8 sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	g_autoptr(GByteArray) out = g_byte_array_new();
	g_autoptr(GByteArray) ihdr = g_byte_array_new();
	g_autoptr(GByteArray) exif = phone_exif(FALSE);
	g_autoptr(GZlibCompressor) zlib = g_zlib_compressor_new(G_ZLIB_COMPRESSOR_FORMAT_ZLIB, -1);
	g_autofree guint8 *rows = NULL;
	g_autofree guint8 *packed = NULL;
	gsize raw = (gsize)(width + 1) * height;
	gsize read = 0;
	gsize written = 0;
	guint y;
	gchar *path;

	rows = g_malloc(raw);
	memset(rows, 0x80, raw);
	for (y = 0; y < height; y++)
		rows[(gsize)y * (width + 1)] = 0;   /* no filter */
	packed = g_malloc(raw + 1024);
	g_assert_cmpint(g_converter_convert(G_CONVERTER(zlib), rows, raw, packed, raw + 1024, G_CONVERTER_INPUT_AT_END, &read,
	                                    &written, NULL), ==, G_CONVERTER_FINISHED);
	put_be32(ihdr, width);
	put_be32(ihdr, height);
	g_byte_array_append(ihdr, (const guint8 *)"\x08\x00\x00\x00\x00", 5);
	g_byte_array_append(out, sig, 8);
	put_png_chunk(out, "IHDR", ihdr->data, ihdr->len);
	put_png_chunk(out, "eXIf", exif->data, exif->len);
	put_png_chunk(out, "IDAT", packed, written);
	put_png_chunk(out, "IEND", NULL, 0);
	path = g_build_filename(g_get_tmp_dir(), name, NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)out->data, (gssize)out->len, NULL));
	return path;
}

/* The bytes of a JPEG of 32x16 with that EXIF: enough to be read, not decoded. */
static gchar *
write_sideways_jpeg(void)
{
	static const guint8 rest[] = {
		0xFF, 0xC0, 0, 11, 8, 0, 16, 0, 32, 1, 1, 0x11, 0,
		0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0, 'P', 'I', 'X', 'E', 'L', 'S', 0xFF, 0xD9
	};
	static const guint8 jfif[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
	g_autoptr(GByteArray) out = g_byte_array_new();
	g_autoptr(GByteArray) exif = phone_exif(TRUE);
	guint8 head[10] = { 0xFF, 0xE1, 0, 0, 'E', 'x', 'i', 'f', 0, 0 };
	gchar *path;

	head[3] = (guint8)(exif->len + 8);
	g_byte_array_append(out, jfif, sizeof jfif);
	g_byte_array_append(out, head, sizeof head);
	g_byte_array_append(out, exif->data, exif->len);
	g_byte_array_append(out, rest, sizeof rest);
	path = g_build_filename(g_get_tmp_dir(), "portrait.jpg", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)out->data, (gssize)out->len, NULL));
	return path;
}

/* An extended WebP of 10x5 with that EXIF: read, not decoded. */
static gchar *
write_sideways_webp(void)
{
	static const guint8 head[] = {
		'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P',
		'V', 'P', '8', 'X', 10, 0, 0, 0, 0x08, 0, 0, 0, 9, 0, 0, 4, 0, 0,
		'V', 'P', '8', 'L', 6, 0, 0, 0, 'P', 'I', 'X', 'E', 'L', 'S',
		'E', 'X', 'I', 'F', 0, 0, 0, 0
	};
	g_autoptr(GByteArray) out = g_byte_array_new();
	g_autoptr(GByteArray) exif = phone_exif(FALSE);
	gchar *path;

	g_byte_array_append(out, head, sizeof head);
	out->data[out->len - 4] = (guint8)exif->len;
	g_byte_array_append(out, exif->data, exif->len);
	if (exif->len % 2 != 0)
		g_byte_array_append(out, (const guint8 *)"", 1);
	out->data[4] = (guint8)(out->len - 8);
	path = g_build_filename(g_get_tmp_dir(), "portrait.webp", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)out->data, (gssize)out->len, NULL));
	return path;
}

/*
 * A phone's photo lies on its side in the file, and its EXIF says so.  The
 * EXIF goes, but which way up the picture is stays: on its own in the file
 * (JPEG, PNG, WebP), or turned into the pixels when it is compressed.  The
 * event has the size people see.
 */
static void
test_photo_orientation(void)
{
	static const guint8 kept[] = {
		'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, 6, 0, 0, 0, 0, 0, 0
	};
	static const guint widths[] = { 16, 5, 5 };
	static const guint heights[] = { 32, 9, 10 };
	Fixture f = { 0 };
	LatticeChatController *controller;
	gchar *paths[4] = { NULL };
	g_autoptr(GError) error = NULL;
	guint i;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	paths[0] = write_sideways_jpeg();
	paths[1] = write_sideways_png("portrait.png", 9, 5);
	paths[2] = write_sideways_webp();
	paths[3] = write_sideways_png("panorama.png", LATTICE_MEDIA_COMPRESS_MAX_DIMENSION * 2, 64);
	for (i = 0; i < G_N_ELEMENTS(paths); i++)
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *info;
		const gchar *data;
		gsize len;
		guint width = 0;
		guint height = 0;

		if (i == 3 && !lattice_media_can_decode())
			break;
		g_assert_true(lattice_chat_controller_send_attachment(controller, paths[i], &error));
		g_assert_no_error(error);
		TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") ==
		              i + 1);
		data = g_bytes_get_data(f.th->last_upload, &len);
		g_assert_null(memmem(data, len, "SERIAL99", 8));
		info = json_object_get_object_member(
			body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"), parser),
			"info");
		if (i < 3)
		{
			g_autoptr(GBytes) once = NULL;
			gboolean changed = FALSE;

			/* the one tag, and a file whose structure is whole */
			g_assert_nonnull(memmem(data, len, kept, sizeof kept));
			once = lattice_media_strip_metadata(f.th->last_upload, NULL, &changed, &error);
			g_assert_no_error(error);
			g_assert_true(changed);
			g_assert_null(memmem(g_bytes_get_data(once, NULL), g_bytes_get_size(once), kept, sizeof kept));
			g_assert_cmpint(json_object_get_int_member(info, "w"), ==, widths[i]);
			g_assert_cmpint(json_object_get_int_member(info, "h"), ==, heights[i]);
			continue;
		}
		/* compressed: upright pixels, and nothing left to say about them */
		g_assert_null(memmem(data, len, kept, sizeof kept));
		g_assert_true(lattice_media_probe_image(f.th->last_upload, NULL, &width, &height, &error));
		g_assert_cmpuint(width, ==, 32);
		g_assert_cmpuint(height, ==, LATTICE_MEDIA_COMPRESS_MAX_DIMENSION);
		g_assert_cmpint(json_object_get_int_member(info, "w"), ==, 32);
		g_assert_cmpint(json_object_get_int_member(info, "h"), ==, LATTICE_MEDIA_COMPRESS_MAX_DIMENSION);
	}
	for (i = 0; i < G_N_ELEMENTS(paths); i++)
	{
		g_unlink(paths[i]);
		g_free(paths[i]);
	}
	fixture_clear(&f);
}

/* Whether @content's m.mentions names @user_id. */
static gboolean
mentions_user(
	JsonObject  *content,
	const gchar *user_id
){
	JsonArray *ids = json_object_get_array_member(json_object_get_object_member(content, "m.mentions"), "user_ids");
	guint i;

	for (i = 0; ids != NULL && i < json_array_get_length(ids); i++)
		if (g_strcmp0(json_array_get_string_element(ids, i), user_id) == 0)
			return TRUE;
	return FALSE;
}

static void
test_attachment_stripped(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *path = NULL;
	const MockRequest *upload;
	JsonObject *body;
	const gchar *data;
	gsize len;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	path = write_leaky_png();
	g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(f.th->uploads == 1);
	upload = mock_homeserver_last(f.th->mock, "/_matrix/media/v3/upload");
	g_assert_cmpstr(upload->content_type, ==, "image/png");
	g_assert_nonnull(strstr(upload->query, "filename=holiday.png"));
	/* the request body is the image without its metadata */
	data = g_bytes_get_data(f.th->last_upload, &len);
	g_assert_null(memmem(data, len, "GPS52", 5));
	g_assert_null(memmem(data, len, "SERIAL99", 8));
	g_assert_null(memmem(data, len, "tEXt", 4));
	g_assert_null(memmem(data, len, "eXIf", 4));
	g_assert_nonnull(memmem(data, len, "IHDR", 4));
	g_assert_nonnull(memmem(data, len, "PIXELS", 6));
	g_assert_nonnull(memmem(data, len, "IEND", 4));

	/* then the event, pointing at the upload */
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 1);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.image");
	g_assert_cmpstr(json_object_get_string_member(body, "url"), ==, "mxc://mock.test/up1");
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(body, "info"), "w"), ==, 2);

	/* an encrypted room uploads ciphertext and sends m.room.encrypted */
	controller = lattice_app_get_chat_controller(f.app, ENC_ROOM);
	g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
	TH_WAIT_UNTIL(f.th->uploads == 2);
	data = g_bytes_get_data(f.th->last_upload, &len);
	g_assert_null(memmem(data, len, "PIXELS", 6));
	g_assert_null(memmem(data, len, "IHDR", 4));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/send/m.room.encrypted/") == 1);
	g_assert_null(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/send/")->body,
	                     "holiday"));
	g_assert_null(lattice_chat_controller_get_last_failed(controller));

	/* with a caption (spec v1.10): body the caption, filename the name,
	 * the formatted caption; then the remote echo keeps the caption */
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(controller, path, "our *holiday*", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 2);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.image");
	g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "our *holiday*");
	g_assert_cmpstr(json_object_get_string_member(body, "filename"), ==, "holiday.png");
	g_assert_nonnull(strstr(json_object_get_string_member(body, "formatted_body"), "<em>holiday</em>"));

	/* as a reply, with somebody named in the caption: the relation and the
	 * mention are sent, with the caption and the file as before */
	lattice_chat_controller_set_reply_to(controller, "$t2");
	g_assert_cmpstr(lattice_chat_controller_get_reply_to(controller), ==, "$t2");
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(controller, path, "@bob:mock.test look", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 3);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.image");
	g_assert_nonnull(json_object_get_string_member(body, "url"));
	g_assert_cmpstr(json_object_get_string_member(body, "filename"), ==, "holiday.png");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(json_object_get_object_member(
	                        body, "m.relates_to"), "m.in_reply_to"), "event_id"), ==, "$t2");
	g_assert_true(mentions_user(body, TH_BOB));
	g_unlink(path);
	fixture_clear(&f);
}

/*
 * Room groups on an account: moving a room puts the new group's tag on
 * and takes the favourite off (it is in one group), stores the order of
 * the groups as account data, and the room moves as soon as the server
 * accepts (no sync is served here).  An order arriving by sync re-sorts
 * the list; junk in it is dropped.
 */
#define TAGS_PATH "/_matrix/client/v3/user/" TH_ALICE "/rooms/" MAIN_ROOM "/tags/"
#define GROUPS_PATH "/_matrix/client/v3/user/" TH_ALICE "/account_data/org.lattice.room_groups"

static void
test_room_groups(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeRoomListModel *rooms;
	const MockRequest *request;

	fixture_init(&f);
	rooms = lattice_app_get_rooms(f.app);
	g_assert_cmpstr(lattice_room_list_model_get_group_id(rooms, MAIN_ROOM), ==, "m.favourite");

	g_assert_true(lattice_app_set_room_group(f.app, MAIN_ROOM, "u.Work", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", TAGS_PATH "u.Work") == 1);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "DELETE", TAGS_PATH "m.favourite") == 1);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", GROUPS_PATH) == 1);
	request = th_last_prefix(f.th, "PUT", GROUPS_PATH);
	g_assert_nonnull(strstr(request->body, "\"u.Work\""));
	g_assert_nonnull(strstr(request->body, "\"order\""));
	TH_WAIT_UNTIL(g_strcmp0(lattice_room_list_model_get_group_id(rooms, MAIN_ROOM), "u.Work") == 0);

	/* the order from another device: Work first; junk is dropped */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"g1\",\"account_data\":{\"events\":[{\"type\":"
	             "\"org.lattice.room_groups\",\"content\":{\"order\":[\"u.Work\",42,\"bogus\",\"m.favourite\","
	             "\"people\",\"rooms\",\"m.lowpriority\"]}}]}}");
	TH_WAIT_UNTIL(g_strcmp0(lattice_room_list_model_get_group_order(rooms)[0], "u.Work") == 0);
	g_assert_false(g_strv_contains(lattice_room_list_model_get_group_order(rooms), "bogus"));
	g_assert_true(g_strv_contains(lattice_room_list_model_get_group_order(rooms), "m.favourite"));

	/* collapsing is stored with the order, and read back from a sync */
	g_assert_true(lattice_app_set_room_group_collapsed(f.app, "u.Work", TRUE, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", GROUPS_PATH) == 2);
	request = th_last_prefix(f.th, "PUT", GROUPS_PATH);
	g_assert_nonnull(strstr(request->body, "\"collapsed\":[\"u.Work\"]"));
	g_assert_true(lattice_room_list_model_get_group_folded(rooms, "u.Work"));
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"g2\",\"account_data\":{\"events\":[{\"type\":"
	             "\"org.lattice.room_groups\",\"content\":{\"order\":[\"u.Work\"],\"collapsed\":[\"people\",7]}}]}}");
	TH_WAIT_UNTIL(lattice_room_list_model_get_group_collapsed(rooms, "people"));
	g_assert_false(lattice_room_list_model_get_group_collapsed(rooms, "u.Work"));
	{
		g_autoptr(LatticeRoomListItem) first = g_list_model_get_item(G_LIST_MODEL(rooms), 0);

		/* invitations first, then Work */
		g_assert_true(lattice_room_list_item_get_flags(first) & LATTICE_ROOM_FLAGS_INVITE ||
		              g_strcmp0(lattice_room_list_item_get_room_id(first), MAIN_ROOM) == 0);
	}
	fixture_clear(&f);
}

/*
 * Received captions: an image whose body differs from its filename shows
 * the caption (and the name as the file's), and the room list says what
 * was sent with it; an image whose body is its name has none.  An audio
 * file (not a voice message) keeps the length its sender gave.
 */
static void
test_caption_received(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	g_autofree gchar *preview = NULL;

	fixture_init(&f);
	timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"c1\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":"
	             "{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$cap2\","
	             "\"origin_server_ts\":9501,\"content\":{\"msgtype\":\"m.image\",\"body\":\"dog.jpg\","
	             "\"filename\":\"dog.jpg\",\"url\":\"mxc://mock.test/dog\","
	             "\"info\":{\"mimetype\":\"image/jpeg\",\"size\":10}}},"
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$cap1\","
	             "\"origin_server_ts\":9502,\"content\":{\"msgtype\":\"m.image\",\"body\":\"look at this\","
	             "\"filename\":\"cat.jpg\",\"format\":\"org.matrix.custom.html\","
	             "\"formatted_body\":\"look at <b>this</b>\",\"url\":\"mxc://mock.test/cat\","
	             "\"info\":{\"mimetype\":\"image/jpeg\",\"size\":10}}}]}}}}}");
	TH_WAIT_UNTIL(lattice_timeline_model_lookup(timeline, "$cap1", NULL) != NULL);
	item = lattice_timeline_model_lookup(timeline, "$cap1", NULL);
	g_assert_cmpstr(lattice_timeline_item_get_caption(item), ==, "look at this");
	g_assert_cmpstr(lattice_timeline_item_get_media_filename(item), ==, "cat.jpg");
	/* the formatted caption: "this" in bold */
	g_assert_nonnull(strstr(lattice_timeline_item_get_markup(item), "weight=\"bold\""));
	g_assert_nonnull(strstr(lattice_timeline_item_get_markup(item), "this"));
	item = lattice_timeline_model_lookup(timeline, "$cap2", NULL);
	g_assert_null(lattice_timeline_item_get_caption(item));
	g_assert_cmpstr(lattice_timeline_item_get_media_filename(item), ==, "dog.jpg");
	/* the room list: what was sent, then what was said with it */
	TH_WAIT_UNTIL(lattice_room_list_item_get_last_message(room_item(&f, MAIN_ROOM)) != NULL &&
	              strstr(lattice_room_list_item_get_last_message(room_item(&f, MAIN_ROOM)), "look at this") != NULL);
	preview = g_strdup(lattice_room_list_item_get_last_message(room_item(&f, MAIN_ROOM)));
	g_assert_nonnull(strstr(preview, "sent an image: look at this"));

	/* an audio file that is not a voice message: its length is kept */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"c2\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":"
	             "{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$aud1\","
	             "\"origin_server_ts\":9503,\"content\":{\"msgtype\":\"m.audio\",\"body\":\"song.mp3\","
	             "\"url\":\"mxc://mock.test/song\",\"info\":{\"mimetype\":\"audio/mpeg\",\"size\":10,"
	             "\"duration\":183000}}}]}}}}}");
	TH_WAIT_UNTIL(lattice_timeline_model_lookup(timeline, "$aud1", NULL) != NULL);
	item = lattice_timeline_model_lookup(timeline, "$aud1", NULL);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_AUDIO);
	g_assert_false(lattice_timeline_item_get_is_voice(item));
	g_assert_cmpint(lattice_timeline_item_get_audio_duration(item), ==, 183000);
	fixture_clear(&f);
}

/*
 * A voice message: an Ogg recording uploaded as audio/ogg and sent with the
 * MSC3245 marker, the MSC1767 audio block (duration, waveform) and
 * info.duration; the local echo is a voice row; encrypted rooms send it
 * encrypted; non-Ogg files and bad lengths or waveforms are refused before
 * anything is queued.
 */
static void
test_voice_message(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *path = NULL;
	g_autofree gchar *not_ogg = NULL;
	const guint16 waveform[] = { 0, 256, 1024, 512, 128 };
	const guint16 too_loud[] = { 0, 2000 };
	const MockRequest *upload;
	JsonObject *body;
	JsonArray *wave;
	const guint16 *shown;
	guint n = 0;
	guint before;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	path = g_build_filename(g_get_tmp_dir(), "voice.ogg", NULL);
	g_assert_true(g_file_set_contents(path, "OggS\0\2fake opus pages", 22, NULL));
	not_ogg = g_build_filename(g_get_tmp_dir(), "voice.wav", NULL);
	g_assert_true(g_file_set_contents(not_ogg, "RIFF....WAVE", -1, NULL));

	/* refusals first: nothing queued, nothing uploaded */
	before = g_list_model_get_n_items(G_LIST_MODEL(lattice_chat_controller_get_timeline(controller)));
	g_assert_false(lattice_chat_controller_send_voice(controller, not_ogg, 3000, NULL, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_voice(controller, path, 0, NULL, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_voice(controller, path, LATTICE_VOICE_MAX_DURATION_MS + 1, NULL, 0,
	                                                  &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_voice(controller, path, 3000, too_loud, 2, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(lattice_chat_controller_get_timeline(controller))), ==,
	                 before);
	g_assert_cmpuint(f.th->uploads, ==, 0);

	/* the voice message */
	g_assert_true(lattice_chat_controller_send_voice(controller, path, 12345, waveform, G_N_ELEMENTS(waveform),
	                                                 &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(f.th->uploads == 1);
	upload = mock_homeserver_last(f.th->mock, "/_matrix/media/v3/upload");
	g_assert_cmpstr(upload->content_type, ==, "audio/ogg");
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 1);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.audio");
	g_assert_cmpstr(json_object_get_string_member(body, "url"), ==, "mxc://mock.test/up1");
	g_assert_true(json_object_has_member(body, "org.matrix.msc3245.voice"));
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(body, "info"), "duration"), ==, 12345);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(body, "info"), "mimetype"), ==,
	                "audio/ogg");
	wave = json_object_get_array_member(json_object_get_object_member(body, "org.matrix.msc1767.audio"),
	                                    "waveform");
	g_assert_cmpuint(json_array_get_length(wave), ==, 5);
	g_assert_cmpint(json_array_get_int_element(wave, 2), ==, 1024);

	/* the row is a voice message with its waveform */
	{
		GListModel *items = G_LIST_MODEL(lattice_chat_controller_get_timeline(controller));
		g_autoptr(LatticeTimelineItem) last = g_list_model_get_item(items, g_list_model_get_n_items(items) - 1);

		g_assert_cmpint(lattice_timeline_item_get_kind(last), ==, LATTICE_TIMELINE_ITEM_KIND_AUDIO);
		g_assert_true(lattice_timeline_item_get_is_voice(last));
		g_assert_cmpint(lattice_timeline_item_get_audio_duration(last), ==, 12345);
		shown = lattice_timeline_item_get_waveform(last, &n);
		g_assert_cmpuint(n, ==, 5);
		g_assert_cmpuint(shown[3], ==, 512);
	}

	/* as a reply: still a voice message, with the relation */
	lattice_chat_controller_set_reply_to(controller, "$t2");
	g_assert_true(lattice_chat_controller_send_voice(controller, path, 4000, waveform, G_N_ELEMENTS(waveform),
	                                                 &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/") == 2);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/send/m.room.message/"),
	                   parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.audio");
	g_assert_true(json_object_has_member(body, "org.matrix.msc3245.voice"));
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(body, "info"), "duration"), ==, 4000);
	wave = json_object_get_array_member(json_object_get_object_member(body, "org.matrix.msc1767.audio"),
	                                    "waveform");
	g_assert_cmpuint(json_array_get_length(wave), ==, 5);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(json_object_get_object_member(
	                        body, "m.relates_to"), "m.in_reply_to"), "event_id"), ==, "$t2");
	g_assert_true(json_object_has_member(body, "m.mentions"));

	/* an encrypted room: the upload is ciphertext, the event m.room.encrypted */
	controller = lattice_app_get_chat_controller(f.app, ENC_ROOM);
	g_assert_true(lattice_chat_controller_send_voice(controller, path, 2000, waveform, G_N_ELEMENTS(waveform),
	                                                 &error));
	TH_WAIT_UNTIL(f.th->uploads == 3);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/send/m.room.encrypted/") == 1);
	g_assert_null(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/send/")->body,
	                     "msc3245"));
	g_assert_null(lattice_chat_controller_get_last_failed(controller));
	g_unlink(path);
	g_unlink(not_ogg);
	fixture_clear(&f);
}

/*
 * URL previews (security.url_previews): off by default, nothing is asked;
 * on, the first link of a message in an unencrypted room is previewed
 * once (a second message with the same link reuses it), its strings
 * cleaned and the image kept as mxc:// only; never in an encrypted room,
 * never for a matrix.to permalink.
 */
#define PREVIEW_PATH "/_matrix/client/v1/media/preview_url"
#define LINK_MSG(room, id, ts, body) \
	"\"" room "\":{\"timeline\":{\"events\":[{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\"," \
	"\"event_id\":\"" id "\",\"origin_server_ts\":" ts ",\"content\":{\"msgtype\":\"m.text\",\"body\":\"" body "\"}}]}}"

static void
test_url_preview(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	LatticeUrlPreview *preview;

	fixture_init(&f);
	mock_homeserver_add_response(f.th->mock, "GET", PREVIEW_PATH, 200,
	                             "{\"og:title\":\"Lattice\\n\\u0007 release notes\",\"og:description\":\"What is new\","
	                             "\"og:site_name\":\"example.org\",\"og:image\":\"mxc://example.org/thumb\","
	                             "\"og:image:width\":640,\"og:image:height\":320}", NULL, NULL);
	timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);

	/* off (the default): nothing is asked */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"p1\",\"rooms\":{\"join\":{"
	             LINK_MSG(MAIN_ROOM, "$link1", "9000", "see https://example.org/notes") "}}}");
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN) && lattice_timeline_model_lookup(timeline, "$link1", NULL) != NULL);
	th_spin(50);
	g_assert_cmpuint(th_count_prefix(f.th, "GET", PREVIEW_PATH), ==, 0);
	g_assert_null(lattice_timeline_item_get_url_preview(lattice_timeline_model_lookup(timeline, "$link1", NULL)));

	/* on: one request, the row gets the cleaned preview */
	g_assert_true(lattice_config_needs_confirmation(f.config, "security.url_previews", "true"));
	g_assert_true(lattice_config_set_boolean(f.config, "security.url_previews", TRUE, &error));
	g_assert_no_error(error);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"p2\",\"rooms\":{\"join\":{"
	             LINK_MSG(MAIN_ROOM, "$link2", "9100", "again https://example.org/notes and https://other.example") "}}}");
	TH_WAIT_UNTIL((item = lattice_timeline_model_lookup(timeline, "$link2", NULL)) != NULL &&
	              lattice_timeline_item_get_url_preview(item) != NULL);
	preview = lattice_timeline_item_get_url_preview(item);
	g_assert_cmpstr(lattice_url_preview_get_url(preview), ==, "https://example.org/notes");
	g_assert_cmpstr(lattice_url_preview_get_title(preview), ==, "Lattice release notes");
	g_assert_cmpstr(lattice_url_preview_get_description(preview), ==, "What is new");
	g_assert_cmpstr(lattice_url_preview_get_site_name(preview), ==, "example.org");
	g_assert_cmpstr(lattice_url_preview_get_image_mxc(preview), ==, "mxc://example.org/thumb");
	g_assert_cmpint(lattice_url_preview_get_image_width(preview), ==, 640);
	g_assert_cmpuint(th_count_prefix(f.th, "GET", PREVIEW_PATH), ==, 1);
	g_assert_nonnull(strstr(th_last_prefix(f.th, "GET", PREVIEW_PATH)->query, "example.org%2Fnotes"));

	/* the same link again: no second request */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"p3\",\"rooms\":{\"join\":{"
	             LINK_MSG(MAIN_ROOM, "$link3", "9200", "https://example.org/notes") "}}}");
	TH_WAIT_UNTIL((item = lattice_timeline_model_lookup(timeline, "$link3", NULL)) != NULL &&
	              lattice_timeline_item_get_url_preview(item) != NULL);
	g_assert_cmpuint(th_count_prefix(f.th, "GET", PREVIEW_PATH), ==, 1);

	/* never in an encrypted room, never for a permalink */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"p4\",\"rooms\":{\"join\":{"
	             LINK_MSG(MAIN_ROOM, "$link4", "9300", "https://matrix.to/#/@bob:mock.test") ","
	             LINK_MSG(ENC_ROOM, "$link5", "9301", "https://secret.example/page") "}}}");
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN) && lattice_timeline_model_lookup(timeline, "$link4", NULL) != NULL);
	th_spin(100);
	g_assert_cmpuint(th_count_prefix(f.th, "GET", PREVIEW_PATH), ==, 1);
	fixture_clear(&f);
}

/* ── reading and typing ──────────────────────────────────────────────── */

static void
test_receipts_and_typing(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	guint typing;

	fixture_init(&f);

	/* opening the room marks it read: public receipt by default */
	lattice_app_open_room(f.app, MAIN_ROOM);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers") == 1);
	request = th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers");
	g_assert_nonnull(strstr(request->body, "\"m.read\""));
	g_assert_nonnull(strstr(request->body, "$t20"));
	g_assert_cmpuint(f.notifier->withdrawn, >=, 1);
	/* the server took it: the room's badge goes at once, not with the
	 * next sync (none is served here) */
	TH_WAIT_UNTIL(lattice_room_list_item_get_unread_count(room_item(&f, MAIN_ROOM)) == 0);
	g_assert_cmpuint(lattice_room_list_item_get_highlight_count(room_item(&f, MAIN_ROOM)), ==, 0);
	/* nothing new: nothing sent */
	lattice_app_mark_read(f.app, MAIN_ROOM);
	th_spin(50);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers"), ==, 1);

	/* private receipts with security.send_read_receipts off */
	g_assert_true(lattice_config_set_boolean(f.config, "security.send_read_receipts", FALSE, &error));
	push_fixture(&f, "bridge-sync-update.json");
	lattice_app_mark_read(f.app, MAIN_ROOM);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers") == 2);
	request = th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers");
	g_assert_nonnull(strstr(request->body, "m.read.private"));
	g_assert_null(strstr(request->body, "\"m.read\""));

	/* a refused marker (a 429 while marking every room) is sent again on
	 * the next mark instead of counting as sent */
	f.th->fail_read_markers = 1;
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"r3\",\"rooms\":{\"join\":{"
	             LINK_MSG(MAIN_ROOM, "$unread1", "9400", "one more") "}}}");
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN) &&
	              lattice_timeline_model_lookup(lattice_app_get_timeline(f.app, MAIN_ROOM), "$unread1", NULL) != NULL);
	lattice_app_mark_read(f.app, MAIN_ROOM);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers") == 3);
	TH_WAIT_UNTIL(f.th->fail_read_markers == 0);
	th_spin(100);
	lattice_app_mark_read(f.app, MAIN_ROOM);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers") == 4);
	request = th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers");
	g_assert_nonnull(strstr(request->body, "$unread1"));

	/* typing: one notification while typing on, one "stopped" */
	lattice_app_set_typing(f.app, MAIN_ROOM, TRUE);
	lattice_app_set_typing(f.app, MAIN_ROOM, TRUE);
	lattice_app_set_typing(f.app, MAIN_ROOM, TRUE);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/typing/") == 1);
	request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/typing/");
	g_assert_nonnull(strstr(request->path, TH_ALICE));
	g_assert_nonnull(strstr(request->body, "true"));
	lattice_app_set_typing(f.app, MAIN_ROOM, FALSE);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/typing/") == 2);
	request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/typing/");
	g_assert_nonnull(strstr(request->body, "false"));

	/* security.send_typing off: silence */
	g_assert_true(lattice_config_set_boolean(f.config, "security.send_typing", FALSE, &error));
	typing = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/typing/");
	lattice_app_set_typing(f.app, MAIN_ROOM, TRUE);
	th_spin(50);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/typing/"), ==, typing);
	fixture_clear(&f);
}

/* ── notifications ───────────────────────────────────────────────────── */

static LatticeNotification *
shown_for(
	Fixture     *f,
	const gchar *room_id
){
	guint i;

	for (i = 0; i < f->notifier->shown->len; i++)
	{
		LatticeNotification *n = f->notifier->shown->pdata[i];

		if (g_strcmp0(lattice_notification_get_room_id(n), room_id) == 0)
			return n;
	}
	return NULL;
}

static void
test_notifications(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeNotification *n;

	fixture_init(&f);
	/* the initial sync is history: nothing notifies */
	g_assert_cmpuint(f.notifier->shown->len, ==, 0);

	/* content hidden by default */
	push_fixture(&f, "bridge-sync-update.json");
	n = shown_for(&f, DM_ROOM);
	g_assert_nonnull(n);
	g_assert_cmpint(lattice_notification_get_reason(n), ==, LATTICE_NOTIFICATION_REASON_DIRECT);
	g_assert_cmpstr(lattice_notification_get_title(n), ==, "Bob");
	g_assert_null(lattice_notification_get_body(n));
	g_assert_cmpstr(lattice_notification_get_account_id(n), ==, TH_ALICE);
	g_assert_cmpstr(lattice_notification_get_event_id(n), ==, "$u5");
	n = shown_for(&f, MAIN_ROOM);
	g_assert_nonnull(n);
	g_assert_cmpint(lattice_notification_get_reason(n), ==, LATTICE_NOTIFICATION_REASON_MENTION);
	g_assert_cmpstr(lattice_notification_get_title(n), ==, "Bob in Main Hall");
	g_assert_null(lattice_notification_get_body(n));
	/* an encrypted message without its key waits for it, then is judged
	 * as the server sees it (.m.rule.encrypted): no text, ever */
	TH_WAIT_UNTIL(shown_for(&f, ENC_ROOM) != NULL);
	n = shown_for(&f, ENC_ROOM);
	g_assert_null(lattice_notification_get_body(n));
	g_assert_cmpuint(f.notifier->shown->len, ==, 3);

	/* with show_content: plaintext rooms show the text, encrypted never */
	g_ptr_array_set_size(f.notifier->shown, 0);
	g_assert_true(lattice_config_set_boolean(f.config, "notifications.show_content", TRUE, &error));
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"s3\",\"rooms\":{\"join\":{"
	             "\"" DM_ROOM "\":{\"timeline\":{\"events\":[{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\","
	             "\"event_id\":\"$v1\",\"origin_server_ts\":6000,\"content\":{\"msgtype\":\"m.text\",\"body\":\"pong\"}},"
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$v2\",\"origin_server_ts\":6001,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"my own\"}}]},"
	             "\"unread_notifications\":{\"notification_count\":3}},"
	             "\"" ENC_ROOM "\":{\"timeline\":{\"events\":[{\"type\":\"m.room.encrypted\",\"sender\":\"" TH_BOB "\","
	             "\"event_id\":\"$v3\",\"origin_server_ts\":6002,\"content\":{\"algorithm\":\"m.megolm.v1.aes-sha2\","
	             "\"sender_key\":\"a2V5\",\"device_id\":\"BOBDEV\",\"session_id\":\"c2Vz\",\"ciphertext\":\"bW9yZQ\"}}]},"
	             "\"unread_notifications\":{\"notification_count\":2}}}}}");
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	th_spin(20);
	n = shown_for(&f, DM_ROOM);
	g_assert_nonnull(n);
	g_assert_cmpstr(lattice_notification_get_body(n), ==, "pong");
	TH_WAIT_UNTIL(shown_for(&f, ENC_ROOM) != NULL);
	n = shown_for(&f, ENC_ROOM);
	g_assert_null(lattice_notification_get_body(n));
	/* own messages never notify */
	g_assert_cmpuint(f.notifier->shown->len, ==, 2);

	/* notifications.enabled off: nothing */
	g_ptr_array_set_size(f.notifier->shown, 0);
	g_assert_true(lattice_config_set_boolean(f.config, "notifications.enabled", FALSE, &error));
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"s4\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$w1\",\"origin_server_ts\":7000,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"still there?\"}}]}}}}}");
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	th_spin(20);
	g_assert_cmpuint(f.notifier->shown->len, ==, 0);
	fixture_clear(&f);
}

/* A room is unread from the first message after the user's read position,
 * also one that does not notify (the server counts 0, as for a muted
 * room), and until the receipt or the user's own message moves past it. */
static void
test_unread(void)
{
	Fixture f = { 0 };
	LatticeRoomListItem *item;

	fixture_init(&f);
	item = room_item(&f, DM_ROOM);
	g_assert_nonnull(item);

	/* read up to here on another device */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"r1\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$r1\",\"origin_server_ts\":8000,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"one\"}}]},"
	             "\"ephemeral\":{\"events\":[{\"type\":\"m.receipt\",\"content\":{\"$r1\":{\"m.read\":{"
	             "\"" TH_ALICE "\":{\"ts\":8001}}}}}]},"
	             "\"unread_notifications\":{\"notification_count\":0,\"highlight_count\":0}}}}}");
	TH_WAIT_UNTIL(g_strrstr(lattice_room_list_item_get_last_message(item), "one") != NULL);
	TH_WAIT_UNTIL(!lattice_room_list_item_get_unread(item));

	/* a reaction and a changed topic are nothing to read */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"r2\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.reaction\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$r2\",\"origin_server_ts\":8002,"
	             "\"content\":{\"m.relates_to\":{\"rel_type\":\"m.annotation\",\"event_id\":\"$r1\",\"key\":\"x\"}}},"
	             "{\"type\":\"m.room.topic\",\"state_key\":\"\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$r3\","
	             "\"origin_server_ts\":8003,\"content\":{\"topic\":\"quiet\"}}]}}}}}");
	TH_WAIT_UNTIL(g_strcmp0(lattice_room_list_item_get_topic(item), "quiet") == 0);
	g_assert_false(lattice_room_list_item_get_unread(item));

	/* a message that does not notify */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"r3\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$r4\",\"origin_server_ts\":8004,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"two\"}}]},"
	             "\"unread_notifications\":{\"notification_count\":0,\"highlight_count\":0}}}}}");
	TH_WAIT_UNTIL(lattice_room_list_item_get_unread(item));
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(item), ==, 0);
	g_assert_cmpuint(lattice_room_list_item_get_highlight_count(item), ==, 0);

	/* read on another device */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"r4\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"ephemeral\":{\"events\":["
	             "{\"type\":\"m.receipt\",\"content\":{\"$r4\":{\"m.read\":{\"" TH_ALICE "\":{\"ts\":8005}}}}}]}}}}}");
	TH_WAIT_UNTIL(!lattice_room_list_item_get_unread(item));

	/* unread again, and answered from another device */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"r5\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$r5\",\"origin_server_ts\":8006,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"three\"}}]}}}}}");
	TH_WAIT_UNTIL(lattice_room_list_item_get_unread(item));
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"r6\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$r6\",\"origin_server_ts\":8007,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"mine\"}}]}}}}}");
	TH_WAIT_UNTIL(!lattice_room_list_item_get_unread(item));
	fixture_clear(&f);
}

/*
 * A message changes (it is decrypted, or its sender's session is verified)
 * after the timeline took it in and before it announced it: the change is
 * announced first.
 */
static gboolean
change_before_announced(
	GSignalInvocationHint *hint,
	guint                  n_values,
	const GValue          *values,
	gpointer               user_data
){
	GListModel *model = g_value_get_object(&values[0]);
	gboolean *done = user_data;
	guint added;

	(void)hint;
	(void)n_values;
	if (*done || !MATRIX_IS_TIMELINE(model) || g_value_get_uint(&values[2]) != 0)
		return TRUE;
	added = g_value_get_uint(&values[3]);
	if (added != 2)
		return TRUE;
	*done = TRUE;
	g_list_model_items_changed(model, g_value_get_uint(&values[1]), 1, 1);
	return TRUE;
}

/* The room list's line follows the newest message also after that. */
static void
test_preview_after_early_change(void)
{
	Fixture f = { 0 };
	LatticeRoomListItem *item;
	LatticeTimelineModel *timeline;
	gulong hook;
	gboolean done = FALSE;

	fixture_init(&f);
	item = room_item(&f, DM_ROOM);
	timeline = lattice_app_get_timeline(f.app, DM_ROOM);
	hook = g_signal_add_emission_hook(g_signal_lookup("items-changed", G_TYPE_LIST_MODEL), 0,
	                                  change_before_announced, &done, NULL);
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"e1\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$e1\",\"origin_server_ts\":8000,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"one\"}},"
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$e2\",\"origin_server_ts\":8001,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"two\"}}]}}}}}");
	TH_WAIT_UNTIL(event_item(timeline, "$e2") != NULL);
	g_assert_true(done);
	g_signal_remove_emission_hook(g_signal_lookup("items-changed", G_TYPE_LIST_MODEL), hook);
	g_assert_cmpstr(lattice_room_list_item_get_last_message(item), ==, "Bob: two");

	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"e2\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$e3\",\"origin_server_ts\":8002,"
	             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"three\"}}]}}}}}");
	TH_WAIT_UNTIL(event_item(timeline, "$e3") != NULL);
	g_assert_cmpstr(lattice_room_list_item_get_last_message(item), ==, "Bob: three");
	g_assert_cmpint(lattice_room_list_item_get_last_activity(item), ==, 8002);
	fixture_clear(&f);
}

/* Counts the changes of timelines, whichever they are. */
static gboolean
count_timeline_changes(
	GSignalInvocationHint *hint,
	guint                  n_values,
	const GValue          *values,
	gpointer               user_data
){
	guint *n = user_data;

	(void)hint;
	(void)n_values;
	if (LATTICE_IS_TIMELINE_MODEL(g_value_get_object(&values[0])))
		(*n)++;
	return TRUE;
}

/* A room nobody opened is marked read ("Mark all as read") without its
 * timeline being built for that. */
static void
test_mark_read_builds_nothing(void)
{
	Fixture f = { 0 };
	guint signal_id;
	gulong hook;
	guint changes = 0;

	fixture_init(&f);
	signal_id = g_signal_lookup("items-changed", G_TYPE_LIST_MODEL);
	hook = g_signal_add_emission_hook(signal_id, 0, count_timeline_changes, &changes, NULL);
	lattice_app_mark_read(f.app, MAIN_ROOM);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers") > 0);
	g_assert_cmpuint(changes, ==, 0);
	/* building it is seen here; a client of the daemon gets the messages later */
	g_assert_nonnull(lattice_app_get_timeline(f.app, MAIN_ROOM));
	TH_WAIT_UNTIL(changes > 0);
	g_signal_remove_emission_hook(signal_id, hook);
	fixture_clear(&f);
}

/* ── plugin hooks ────────────────────────────────────────────────────── */

static void
on_plugin_notification(
	LatticeApp  *app,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *body,
	gpointer     user_data
){
	GPtrArray *seen;

	(void)app;
	(void)plugin_id;
	seen = user_data;
	g_ptr_array_add(seen, g_strdup_printf("%s|%s", title, body));
}

static gboolean
seen_contains(
	GPtrArray   *seen,
	const gchar *needle
){
	guint i;

	for (i = 0; i < seen->len; i++)
		if (strstr(seen->pdata[i], needle) != NULL)
			return TRUE;
	return FALSE;
}

static void
test_plugin_hooks(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *root = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *manifest = NULL;
	g_autofree gchar *source = NULL;
	g_autofree gchar *mpath = NULL;
	g_autofree gchar *spath = NULL;
	g_autoptr(TestNotifier) notifier = NULL;
	LatticePluginManager *plugins;
	LatticeNotification *shown;
	const gchar *grants[] = { "watcher:read_messages", "watcher:notify", "watcher:send_messages", NULL };
	const gchar *search[2];
	guint sends;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("built without LuaJIT");
		return;
	}
	fixture_init(&f);
	root = g_build_filename(g_get_tmp_dir(), "bridge-plugins", NULL);
	dir = g_build_filename(root, "watcher", NULL);
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	manifest = g_strdup("id: \"watcher\"\nversion: \"1.0.0\"\nruntime: \"lua\"\nentry: \"main.lua\"\n"
	                    "capabilities: [\"read_messages\", \"notify\", \"send_messages\"]\n"
	                    "hooks: [\"message_received\", \"room_opened\"]\n");
	source = g_strdup("function on_message_received(ev)\n"
	                  "  lattice.notify(\"got\", ev.sender .. \" \" .. ev.room_id .. \" \" .. (ev.body or \"\"))\n"
	                  "  if ev.body == \"ping\" then lattice.send_message(ev.room_id, \"pong from plugin\") end\n"
	                  "end\n"
	                  "function on_room_opened(ev)\n"
	                  "  lattice.notify(\"opened\", ev.room_id .. \" \" .. (ev.name or \"\"))\n"
	                  "end\n");
	mpath = g_build_filename(dir, "plugin.yaml", NULL);
	spath = g_build_filename(dir, "main.lua", NULL);
	g_assert_true(g_file_set_contents(mpath, manifest, -1, NULL));
	g_assert_true(g_file_set_contents(spath, source, -1, NULL));
	g_assert_true(lattice_config_set_string_list(f.config, "plugins.grants", grants, &error));
	g_assert_no_error(error);

	notifier = g_object_new(TEST_TYPE_NOTIFIER, NULL);
	lattice_app_set_notifier(f.app, LATTICE_NOTIFIER(notifier));
	plugins = lattice_app_get_plugins(f.app);
	search[0] = root;
	search[1] = NULL;
	lattice_plugin_manager_set_search_path(plugins, search);
	test_turn_on_all(plugins);
	g_signal_connect(f.app, "plugin-notification", G_CALLBACK(on_plugin_notification), seen);

	/* room_opened: the room id and name, nothing else */
	lattice_app_open_room(f.app, MAIN_ROOM);
	g_assert_true(seen_contains(seen, "opened|" MAIN_ROOM " Main Hall"));
	/* and the user sees it: without the text, which a plugin that reads
	 * messages may have from one, unless that is allowed */
	g_assert_cmpuint(notifier->shown->len, ==, 1);
	shown = notifier->shown->pdata[0];
	g_assert_cmpint(lattice_notification_get_reason(shown), ==, LATTICE_NOTIFICATION_REASON_PLUGIN);
	g_assert_null(lattice_notification_get_room_id(shown));
	g_assert_cmpstr(lattice_notification_get_title(shown), ==, "opened");
	g_assert_null(strstr(lattice_notification_get_body(shown), "Main Hall"));
	g_assert_true(lattice_config_set_boolean(f.config, "notifications.show_content", TRUE, NULL));
	lattice_app_open_room(f.app, DM_ROOM);
	lattice_app_open_room(f.app, MAIN_ROOM);
	shown = notifier->shown->pdata[notifier->shown->len - 1];
	g_assert_cmpstr(lattice_notification_get_body(shown), ==, MAIN_ROOM " Main Hall");
	{
		guint before = notifier->shown->len;

		g_assert_true(lattice_config_set_boolean(f.config, "notifications.enabled", FALSE, NULL));
		lattice_app_open_room(f.app, DM_ROOM);
		g_assert_cmpuint(notifier->shown->len, ==, before);
		g_assert_true(lattice_config_set_boolean(f.config, "notifications.enabled", TRUE, NULL));
	}

	/* message_received for live messages only; the send goes out as the user */
	sends = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/m.room.message/");
	push_fixture(&f, "bridge-sync-update.json");
	g_assert_true(seen_contains(seen, "got|" TH_BOB " " DM_ROOM " ping"));
	g_assert_true(seen_contains(seen, "got|" TH_BOB " " MAIN_ROOM " hey alice liddell"));
	g_assert_false(seen_contains(seen, "hello **world**"));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/m.room.message/") ==
	              sends + 1);
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/")->body,
	                        "pong from plugin"));
	fixture_clear(&f);
}

/* ── back-pagination ─────────────────────────────────────────────────── */

static void
test_load_older(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *timeline;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeTimelineItem) first = NULL;
	GAsyncResult *result;
	const MockRequest *request;

	fixture_init(&f);
	timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);
	f.th->messages_body = g_strdup(
		"{\"start\":\"p1\",\"chunk\":["
		"{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$old2\",\"origin_server_ts\":900,"
		"\"room_id\":\"" MAIN_ROOM "\",\"content\":{\"msgtype\":\"m.text\",\"body\":\"older two\"}},"
		"{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$old1\",\"origin_server_ts\":800,"
		"\"room_id\":\"" MAIN_ROOM "\",\"content\":{\"msgtype\":\"m.text\",\"body\":\"older one\"}}]}");
	g_assert_true(lattice_app_can_load_older(f.app, MAIN_ROOM));
	result = NULL;
	lattice_account_load_older_async(f.account, MAIN_ROOM, 0, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_load_older_finish(f.account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	request = th_last_prefix(f.th, "GET", "/_matrix/client/v3/rooms/" MAIN_ROOM "/messages");
	g_assert_nonnull(request);
	g_assert_nonnull(strstr(request->query, "dir=b"));
	g_assert_nonnull(strstr(request->query, "from=p1"));
	g_assert_nonnull(event_item(timeline, "$old1"));
	g_assert_nonnull(event_item(timeline, "$old2"));
	/* the oldest is first (after its day divider) */
	{
		guint i;

		for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)) && first == NULL; i++)
		{
			g_autoptr(LatticeTimelineItem) row = g_list_model_get_item(G_LIST_MODEL(timeline), i);

			if (!lattice_timeline_item_is_virtual(row))
				first = g_object_ref(row);
		}
	}
	g_assert_cmpstr(lattice_timeline_item_get_event_id(first), ==, "$old1");
	/* no end token: the start of the room */
	g_assert_false(lattice_app_can_load_older(f.app, MAIN_ROOM));
	fixture_clear(&f);
}

/* ── room management and commands ────────────────────────────────────── */

static void
on_action_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	(void)account;
	g_ptr_array_add(user_data, g_strdup(message));
}

static void
store_lock_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/*
 * Nothing is marked read while the app lock is closed (nobody can see
 * the room), whatever a frontend asks; once it is open again, it is.
 */
static void
test_no_read_while_locked(void)
{
	Fixture f = { 0 };
	LatticeAppLock *lock;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;
	guint markers;

	fixture_init(&f);
	lock = lattice_app_get_app_lock(f.app);
	result = NULL;
	lattice_app_lock_set_secret_async(lock, "2468", NULL, store_lock_result, &result);
	mock_await(&result);
	g_assert_true(lattice_app_lock_set_secret_finish(lock, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_true(lattice_app_lock_lock(lock, &error));
	g_assert_no_error(error);

	markers = th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers");
	lattice_app_mark_read(f.app, MAIN_ROOM);
	th_spin(100);
	g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers"), ==,
	                 markers);

	result = NULL;
	lattice_app_lock_unlock_async(lock, "2468", NULL, store_lock_result, &result);
	mock_await(&result);
	g_assert_true(lattice_app_lock_unlock_finish(lock, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	lattice_app_mark_read(f.app, MAIN_ROOM);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/read_markers") > markers);
	fixture_clear(&f);
}

/*
 * A command whose answer comes after sign-out: the account's bridge was
 * shut down, so the late refusal reports nothing (0.46.19 reported through
 * the account, which may be freed by then: a use-after-free).
 */
static void
test_report_after_signout(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	g_autoptr(GPtrArray) failures = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	g_signal_connect(f.account, "action-failed", G_CALLBACK(on_action_failed), failures);
	f.th->hold_posts = TRUE;
	g_assert_true(lattice_chat_controller_send_text(controller, "/invite @carol:mock.test", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(f.th->held_post != NULL);

	/* signed out while the server still holds the answer */
	result = NULL;
	lattice_account_logout_async(f.account, TRUE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_logout_finish(f.account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	g_assert_false(lattice_account_get_signed_in(f.account));

	/* the refusal arrives: nothing is reported for a gone account */
	th_release_post(f.th);
	th_spin(100);
	g_assert_cmpuint(failures->len, ==, 0);
	g_signal_handlers_disconnect_by_data(f.account, failures);
	fixture_clear(&f);
}

/* forwarding: the original content again (an image's url kept, a
 * reply's relation and quoted fallback gone, mentioning nobody), into
 * another room; pinning: m.room.pinned_events with the message added,
 * then without it */
static void
test_forward_and_pin(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *main_timeline;
	LatticeChatController *dm;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	const MockRequest *put;
	JsonObject *body;
	GAsyncResult *result;
	LatticeRoom *room;
	guint puts;

	fixture_init(&f);
	main_timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);
	dm = lattice_app_get_chat_controller(f.app, DM_ROOM);

	/* an image */
	g_assert_true(lattice_chat_controller_can_forward(dm, event_item(main_timeline, "$t4")));
	g_assert_false(lattice_chat_controller_can_forward(dm, NULL));
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/m.room.message/");
	g_assert_true(lattice_chat_controller_forward(dm, event_item(main_timeline, "$t4"), MAIN_ROOM, FALSE, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/m.room.message/") == puts + 1);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/m.room.message/");
	body = body_object(put, parser);
	g_assert_cmpstr(json_object_get_string_member(body, "msgtype"), ==, "m.image");
	g_assert_cmpstr(json_object_get_string_member(body, "url"), ==, "mxc://mock.test/cat");
	g_assert_false(json_object_has_member(body, "m.relates_to"));
	g_assert_cmpuint(json_object_get_size(json_object_get_object_member(body, "m.mentions")), ==, 0);

	/* a reply: forwarded without its relation and its quoted fallback */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"sf1\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$fwd1\","
	             "\"origin_server_ts\":9100,\"content\":{\"msgtype\":\"m.text\","
	             "\"body\":\"> <" TH_ALICE "> hi\\n\\nmy answer\",\"format\":\"org.matrix.custom.html\","
	             "\"formatted_body\":\"<mx-reply><blockquote>hi</blockquote></mx-reply>my <b>answer</b>\","
	             "\"m.mentions\":{\"user_ids\":[\"" TH_ALICE "\"]},"
	             "\"m.relates_to\":{\"m.in_reply_to\":{\"event_id\":\"$t1\"}}}}]}}}}}");
	TH_WAIT_UNTIL(event_item(main_timeline, "$fwd1") != NULL);
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/m.room.message/");
	g_assert_true(lattice_chat_controller_forward(dm, event_item(main_timeline, "$fwd1"), MAIN_ROOM, FALSE, &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/m.room.message/") == puts + 1);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/send/m.room.message/");
	body = body_object(put, parser);
	g_assert_cmpstr(json_object_get_string_member(body, "body"), ==, "my answer");
	g_assert_cmpstr(json_object_get_string_member(body, "formatted_body"), ==, "my <b>answer</b>");
	g_assert_false(json_object_has_member(body, "m.relates_to"));
	g_assert_cmpuint(json_object_get_size(json_object_get_object_member(body, "m.mentions")), ==, 0);

	/* pinning, then unpinning */
	room = lattice_app_get_room(f.app, MAIN_ROOM);
	result = NULL;
	lattice_room_set_pinned_async(room, "$t1", TRUE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_room_action_finish(room, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/state/m.room.pinned_events");
	g_assert_nonnull(put);
	body = body_object(put, parser);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(body, "pinned")), ==, 1);
	g_assert_cmpstr(json_array_get_string_element(json_object_get_array_member(body, "pinned"), 0), ==, "$t1");
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"sf2\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.pinned_events\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\","
	             "\"event_id\":\"$pin1\",\"origin_server_ts\":9200,\"content\":{\"pinned\":[\"$t1\"]}}]}}}}}");
	TH_WAIT_UNTIL(lattice_room_is_pinned(room, "$t1"));
	result = NULL;
	lattice_room_set_pinned_async(room, "$t1", FALSE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_room_action_finish(room, result, &error));
	g_object_unref(result);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/state/m.room.pinned_events");
	body = body_object(put, parser);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(body, "pinned")), ==, 0);
	/* only a sent message's id */
	result = NULL;
	lattice_room_set_pinned_async(room, "not-an-event", TRUE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_room_action_finish(room, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_object_unref(result);
	fixture_clear(&f);
}

/* a pinned message far back (not loaded) is fetched from the homeserver
 * (/context) and listed; one the homeserver does not know is not */
static void
test_pinned_far(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticePinnedMessages) pins = NULL;
	gint64 until;

	fixture_init(&f);
	f.th->context_body = g_strdup("{\"event\":{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\","
	                              "\"event_id\":\"$old\",\"room_id\":\"" MAIN_ROOM "\",\"origin_server_ts\":10,"
	                              "\"content\":{\"msgtype\":\"m.text\",\"body\":\"from long ago\"}},"
	                              "\"events_before\":[],\"events_after\":[],\"start\":\"a\",\"end\":\"b\","
	                              "\"state\":[]}");
	pins = lattice_pinned_messages_new(f.app, MAIN_ROOM);
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"sp1\",\"rooms\":{\"join\":{\"" MAIN_ROOM "\":{\"timeline\":{\"events\":["
	             "{\"type\":\"m.room.pinned_events\",\"state_key\":\"\",\"sender\":\"" TH_BOB "\","
	             "\"event_id\":\"$pinf\",\"origin_server_ts\":9300,\"content\":{\"pinned\":[\"$old\",\"$gone\",\"$t1\"]}}]}}}}}");
	until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while ((g_list_model_get_n_items(lattice_pinned_messages_get_items(pins)) < 2 ||
	        lattice_pinned_messages_get_loading(pins)) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(lattice_pinned_messages_get_n_pinned(pins), ==, 3);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_pinned_messages_get_items(pins)), ==, 2);
	g_assert_false(lattice_pinned_messages_get_loading(pins));
	{
		g_autoptr(LatticeTimelineItem) newest = g_list_model_get_item(lattice_pinned_messages_get_items(pins), 0);
		g_autoptr(LatticeTimelineItem) oldest = g_list_model_get_item(lattice_pinned_messages_get_items(pins), 1);

		/* the loaded one is the timeline's row; the far one was fetched */
		g_assert_cmpstr(lattice_timeline_item_get_event_id(newest), ==, "$t1");
		g_assert_cmpstr(lattice_timeline_item_get_event_id(oldest), ==, "$old");
		g_assert_cmpstr(lattice_timeline_item_get_body(oldest), ==, "from long ago");
	}
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/client/v3/rooms/" MAIN_ROOM "/context/"), ==, 2);
	g_clear_object(&pins);
	fixture_clear(&f);
}

static void
test_room_actions(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeRoom *room;
	LatticeChatController *controller;
	GAsyncResult *result;
	const MockRequest *request;
	g_autoptr(GPtrArray) failures = g_ptr_array_new_with_free_func(g_free);

	fixture_init(&f);
	room = lattice_app_get_room(f.app, MAIN_ROOM);

	result = NULL;
	lattice_room_set_name_async(room, "Renamed", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_room_action_finish(room, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/state/m.room.name");
	g_assert_nonnull(request);
	g_assert_nonnull(strstr(request->body, "Renamed"));

	result = NULL;
	lattice_room_kick_async(room, TH_BOB, "spam", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_room_action_finish(room, result, &error));
	g_object_unref(result);
	request = th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/kick");
	g_assert_nonnull(request);
	g_assert_nonnull(strstr(request->body, TH_BOB));
	g_assert_nonnull(strstr(request->body, "spam"));

	result = NULL;
	lattice_room_enable_encryption_async(room, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_room_action_finish(room, result, &error));
	g_object_unref(result);
	request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/state/m.room.encryption");
	g_assert_nonnull(request);
	g_assert_nonnull(strstr(request->body, "m.megolm.v1.aes-sha2"));

	/* a restricted rule cannot be set from here; nothing is sent */
	result = NULL;
	lattice_room_set_join_rule_async(room, LATTICE_JOIN_RULE_RESTRICTED, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_room_action_finish(room, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	g_object_unref(result);

	/* slash commands through the controller and the bridge */
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "/topic New topic here", NULL, &error));
	TH_WAIT_UNTIL(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM "/state/m.room.topic") != NULL);
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" MAIN_ROOM
	                                       "/state/m.room.topic")->body, "New topic here"));
	g_assert_true(lattice_chat_controller_send_text(controller, "/invite @carol:mock.test", NULL, &error));
	TH_WAIT_UNTIL(th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/invite") != NULL);
	g_assert_true(lattice_chat_controller_send_text(controller, "/join #elsewhere:mock.test", NULL, &error));
	TH_WAIT_UNTIL(th_last_prefix(f.th, "POST", "/_matrix/client/v3/join/") != NULL);
	/* a bad user id never reaches the server */
	g_signal_connect(f.account, "action-failed", G_CALLBACK(on_action_failed), failures);
	g_assert_true(lattice_chat_controller_send_text(controller, "/ban not-a-user", NULL, &error));
	TH_WAIT_UNTIL(failures->len == 1);
	g_assert_null(th_last_prefix(f.th, "POST", "/_matrix/client/v3/rooms/" MAIN_ROOM "/ban"));
	g_ptr_array_set_size(failures, 0);
	g_signal_handlers_disconnect_by_data(f.account, failures);
	fixture_clear(&f);
}

/* One joined room's sync JSON: its summary, then its state events. */
static gchar *
room_json(
	const gchar *room_id,
	const gchar *summary,
	const gchar *state
){
	return g_strdup_printf("\"%s\":{\"summary\":{%s},\"state\":{\"events\":[%s]},"
	                       "\"timeline\":{\"events\":[]}}", room_id, summary, state);
}

#define MEMBER(user, ts, extra) \
	"{\"type\":\"m.room.member\",\"state_key\":\"" user "\",\"sender\":\"" user "\",\"event_id\":\"$m" ts "\"," \
	"\"origin_server_ts\":" ts ",\"content\":{\"membership\":\"join\"" extra "}}"
#define CREATE(ts) \
	"{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"@alice:mock.test\",\"event_id\":\"$c" ts "\"," \
	"\"origin_server_ts\":" ts ",\"content\":{\"room_version\":\"11\"}}"

/*
 * A room with no avatar of its own shows the other person's when it is a
 * direct chat or a room of two (the bug: DMs had initials only): from
 * the heroes (even when the server lists the own user among them), else
 * from the members; a group room does not; a room's own avatar wins; the
 * other person changing theirs changes the row.
 */
static void
test_dm_avatar(void)
{
	Fixture f;
	g_autofree gchar *dm = room_json("!dmav:mock.test",
	                                 "\"m.heroes\":[\"@alice:mock.test\",\"@dora:mock.test\"],"
	                                 "\"m.joined_member_count\":2",
	                                 CREATE("1") "," MEMBER("@alice:mock.test", "2", "")
	                                 "," MEMBER("@dora:mock.test", "3", ",\"avatar_url\":\"mxc://mock.test/dora\""));
	g_autofree gchar *pair = room_json("!pair:mock.test", "\"m.joined_member_count\":2",
	                                   CREATE("4") "," MEMBER("@alice:mock.test", "5", "")
	                                   "," MEMBER("@ed:mock.test", "6", ",\"avatar_url\":\"mxc://mock.test/ed\""));
	g_autofree gchar *group = room_json("!group:mock.test", "\"m.joined_member_count\":3",
	                                    CREATE("7") "," MEMBER("@alice:mock.test", "8", "")
	                                    "," MEMBER("@ed:mock.test", "9", ",\"avatar_url\":\"mxc://mock.test/ed\"")
	                                    "," MEMBER("@fay:mock.test", "10", ""));
	g_autofree gchar *own = room_json("!own:mock.test", "\"m.joined_member_count\":2",
	                                  CREATE("11") "," MEMBER("@alice:mock.test", "12", "")
	                                  "," MEMBER("@gus:mock.test", "13", ",\"avatar_url\":\"mxc://mock.test/gus\"")
	                                  ",{\"type\":\"m.room.avatar\",\"state_key\":\"\",\"sender\":\"@gus:mock.test\","
	                                  "\"event_id\":\"$a14\",\"origin_server_ts\":14,"
	                                  "\"content\":{\"url\":\"mxc://mock.test/room\"}}");
	g_autofree gchar *sync = g_strdup_printf("{\"next_batch\":\"s-av\",\"rooms\":{\"join\":{%s,%s,%s,%s}}}", dm,
	                                         pair, group, own);
	g_autofree gchar *later = room_json("!dmav:mock.test", "",
	                                    MEMBER("@dora:mock.test", "20", ",\"avatar_url\":\"mxc://mock.test/dora2\""));
	g_autofree gchar *sync2 = g_strdup_printf("{\"next_batch\":\"s-av2\",\"rooms\":{\"join\":{%s}}}", later);

	fixture_init(&f);
	th_push_sync(f.th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(room_item(&f, "!own:mock.test") != NULL);
	th_spin(20);
	g_assert_cmpstr(lattice_room_list_item_get_avatar_mxc(room_item(&f, "!dmav:mock.test")), ==, "mxc://mock.test/dora");
	g_assert_cmpstr(lattice_room_list_item_get_avatar_mxc(room_item(&f, "!pair:mock.test")), ==, "mxc://mock.test/ed");
	g_assert_null(lattice_room_list_item_get_avatar_mxc(room_item(&f, "!group:mock.test")));
	g_assert_cmpstr(lattice_room_list_item_get_avatar_mxc(room_item(&f, "!own:mock.test")), ==, "mxc://mock.test/room");

	th_push_sync(f.th, TH_ALICE_TOKEN, sync2);
	TH_WAIT_UNTIL(g_strcmp0(lattice_room_list_item_get_avatar_mxc(room_item(&f, "!dmav:mock.test")),
	                        "mxc://mock.test/dora2") == 0);
	fixture_clear(&f);
}

/*
 * Search reads the account's event index (matrix-glib, in its encrypted
 * store): what the sync brought is searchable at once, edits searched by
 * their new text, redacted messages gone, attachments by kind, every room
 * at once; turning search off empties the index.
 */
static guint
query_rows(
	Fixture     *f,
	const gchar *query
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) result = NULL;

	result = lattice_query_engine_run_sync(lattice_app_get_query_engine(f->app), query, NULL, &error);
	g_assert_no_error(error);
	return lattice_query_result_get_n_rows(result);
}

static gchar *
query_column(
	Fixture     *f,
	const gchar *query
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) result = NULL;
	GString *out = g_string_new(NULL);
	guint r;

	result = lattice_query_engine_run_sync(lattice_app_get_query_engine(f->app), query, NULL, &error);
	g_assert_no_error(error);
	for (r = 0; r < lattice_query_result_get_n_rows(result); r++)
		g_string_append_printf(out, "%s%s", r > 0 ? " " : "", lattice_query_result_get_cell(result, r, 0));
	return g_string_free(out, FALSE);
}

/*
 * server_messages: the homeserver's POST /search, for history this
 * device never synced.  The words and the room filter go out; what comes
 * back is filtered again here; an encrypted event the server sent anyway
 * and an event naming an invalid room are dropped; nothing is asked
 * without words, nor when search.server is never.
 */
static void
test_server_search(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) result = NULL;
	g_autofree gchar *bodies = NULL;
	const MockRequest *request;

	fixture_init(&f);
	mock_homeserver_add_response(f.th->mock, "POST", "/_matrix/client/v3/search", 200,
	                             "{\"search_categories\":{\"room_events\":{\"count\":4,\"results\":["
	                             "{\"rank\":1,\"result\":{\"type\":\"m.room.message\",\"event_id\":\"$old1\","
	                             "\"room_id\":\"!main:mock.test\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":5,"
	                             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"old steak night\"}}},"
	                             "{\"rank\":1,\"result\":{\"type\":\"m.room.message\",\"event_id\":\"$old2\","
	                             "\"room_id\":\"!main:mock.test\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":6,"
	                             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"no match here\"}}},"
	                             "{\"rank\":1,\"result\":{\"type\":\"m.room.encrypted\",\"event_id\":\"$enc\","
	                             "\"room_id\":\"!main:mock.test\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":7,"
	                             "\"content\":{\"algorithm\":\"m.megolm.v1.aes-sha2\",\"ciphertext\":\"AAAA\"}}},"
	                             "{\"rank\":1,\"result\":{\"type\":\"m.room.message\",\"event_id\":\"$bad\","
	                             "\"room_id\":\"not a room\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":8,"
	                             "\"content\":{\"msgtype\":\"m.text\",\"body\":\"steak elsewhere\"}}}]}}}",
	                             NULL, NULL);
	bodies = query_column(&f, "server_messages | filter contains(body, \"steak\") and room_id == \"!main:mock.test\" "
	                          "| fields body, event_id");
	g_assert_cmpstr(bodies, ==, "old steak night");
	request = mock_homeserver_last(f.th->mock, "/_matrix/client/v3/search");
	g_assert_nonnull(request);
	g_assert_nonnull(strstr(request->body, "\"search_term\":\"steak\""));
	g_assert_nonnull(strstr(request->body, "\"rooms\":[\"!main:mock.test\"]"));

	/* the query pane (what "search the server too" opens) asks as well: it
	 * is a query, not words to look for in local messages */
	{
		g_autoptr(LatticeQueryPane) pane = lattice_query_pane_new(lattice_app_get_query_engine(f.app));

		lattice_query_pane_set_text(pane, "server_messages | filter contains(body, \"steak\")");
		lattice_query_pane_run(pane);
		TH_WAIT_UNTIL(lattice_query_pane_get_state(pane) != LATTICE_QUERY_PANE_RUNNING);
		g_assert_cmpint(lattice_query_pane_get_state(pane), ==, LATTICE_QUERY_PANE_DONE);
		g_assert_cmpuint(lattice_query_result_get_n_rows(lattice_query_pane_get_result(pane)), ==, 1);
		g_assert_cmpuint(th_count_prefix(f.th, "POST", "/_matrix/client/v3/search"), ==, 2);
	}

	/* no words: refused before anything is sent */
	result = lattice_query_engine_run_sync(lattice_app_get_query_engine(f.app), "server_messages", NULL, &error);
	g_assert_null(result);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "needs words"));
	g_clear_error(&error);

	/* search.server never: refused */
	g_assert_true(lattice_config_set_string(f.config, "search.server", "never", &error));
	g_assert_no_error(error);
	result = lattice_query_engine_run_sync(lattice_app_get_query_engine(f.app),
	                                       "server_messages | filter contains(body, \"steak\")", NULL, &error);
	g_assert_null(result);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "turned off"));
	fixture_clear(&f);
}

/*
 * Send later.  On a homeserver that holds delayed events (MSC4140) the
 * message is handed to it with the delay, kept in the list as "on the
 * server", and cancel / send now reach the server; elsewhere lattice
 * keeps it and "send now" sends it through the room's controller.
 * Commands, edits and times under a minute are refused; the list is kept
 * in the account's store across a restart.
 */
#define VERSIONS_4140 "{\"versions\":[\"v1.11\"],\"unstable_features\":{\"org.matrix.msc4140\":true}}"

static LatticeScheduledMessage *
scheduled_at(
	Fixture *f,
	guint    i
){
	GListModel *list = lattice_app_get_scheduled_messages(f->app);
	LatticeScheduledMessage *m;

	if (list == NULL || i >= g_list_model_get_n_items(list))
		return NULL;
	m = g_list_model_get_item(list, i);
	g_object_unref(m);   /* the list keeps it */
	return m;
}

static guint
n_scheduled(
	Fixture *f
){
	GListModel *list = lattice_app_get_scheduled_messages(f->app);

	return list != NULL ? g_list_model_get_n_items(list) : 0;
}

static void
test_send_later_server(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	LatticeChatController *controller;
	gint64 in_two_hours = g_get_real_time() / 1000 + 2 * 3600 * 1000;
	guint puts;

	fixture_init_versions(&f, VERSIONS_4140);
	TH_WAIT_UNTIL(room_item(&f, MAIN_ROOM) != NULL);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);

	/* refused: a command, too soon */
	g_assert_false(lattice_chat_controller_schedule_text(controller, "/leave", in_two_hours, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_schedule_text(controller, "hi", g_get_real_time() / 1000 + 5000, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* handed to the server, with the delay; no echo in the timeline */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/!main:mock.test/send/");
	g_assert_true(lattice_chat_controller_schedule_text(controller, "later **bold**", in_two_hours, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(n_scheduled(&f) == 1 && lattice_scheduled_message_get_on_server(scheduled_at(&f, 0)));
	g_assert_cmpuint(f.th->delayed->len, ==, 1);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/!main:mock.test/send/"), ==, puts + 1);
	g_assert_nonnull(strstr(lattice_scheduled_message_get_formatted_body(scheduled_at(&f, 0)), "<strong>bold</strong>"));
	g_assert_cmpint(lattice_scheduled_message_get_state(scheduled_at(&f, 0)), ==, LATTICE_SCHEDULED_STATE_WAITING);

	/* cancel: the server lets it go; the text comes back */
	text = lattice_app_cancel_scheduled(f.app, lattice_scheduled_message_get_id(scheduled_at(&f, 0)), &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(text, "later"));
	TH_WAIT_UNTIL(n_scheduled(&f) == 0);
	TH_WAIT_UNTIL(f.th->delayed->len == 0);

	/* send now: the server is asked to */
	g_assert_true(lattice_chat_controller_schedule_text(controller, "now please", in_two_hours, &error));
	TH_WAIT_UNTIL(n_scheduled(&f) == 1 && lattice_scheduled_message_get_on_server(scheduled_at(&f, 0)));
	g_assert_true(lattice_app_send_scheduled_now(f.app, lattice_scheduled_message_get_id(scheduled_at(&f, 0)),
	                                             &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(n_scheduled(&f) == 0);
	TH_WAIT_UNTIL(f.th->delayed->len == 0);

	/* cancelled before the server said that it has it: it lets it go too */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/!main:mock.test/send/");
	g_assert_true(lattice_chat_controller_schedule_text(controller, "changed my mind", in_two_hours, &error));
	TH_WAIT_UNTIL(n_scheduled(&f) == 1);
	g_clear_pointer(&text, g_free);
	text = lattice_app_cancel_scheduled(f.app, lattice_scheduled_message_get_id(scheduled_at(&f, 0)), &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(n_scheduled(&f) == 0);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/!main:mock.test/send/") == puts + 1);
	TH_WAIT_UNTIL(f.th->delayed->len == 0);

	/* the server does not do it: the message is listed again and says so,
	 * because it will be sent at its time */
	g_assert_true(lattice_chat_controller_schedule_text(controller, "still there", in_two_hours, &error));
	TH_WAIT_UNTIL(n_scheduled(&f) == 1 && lattice_scheduled_message_get_on_server(scheduled_at(&f, 0)));
	f.th->delayed_down = TRUE;
	g_clear_pointer(&text, g_free);
	text = lattice_app_cancel_scheduled(f.app, lattice_scheduled_message_get_id(scheduled_at(&f, 0)), &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(n_scheduled(&f) == 1 &&
	              lattice_scheduled_message_get_state(scheduled_at(&f, 0)) == LATTICE_SCHEDULED_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_scheduled_message_get_error(scheduled_at(&f, 0)), "will be sent at its time"));
	g_assert_true(lattice_app_send_scheduled_now(f.app, lattice_scheduled_message_get_id(scheduled_at(&f, 0)),
	                                             &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(n_scheduled(&f) == 1 &&
	              lattice_scheduled_message_get_state(scheduled_at(&f, 0)) == LATTICE_SCHEDULED_STATE_FAILED &&
	              strstr(lattice_scheduled_message_get_error(scheduled_at(&f, 0)), "not sent now") != NULL);
	g_assert_cmpuint(f.th->delayed->len, ==, 1);
	f.th->delayed_down = FALSE;
	g_clear_pointer(&text, g_free);
	text = lattice_app_cancel_scheduled(f.app, lattice_scheduled_message_get_id(scheduled_at(&f, 0)), &error);
	TH_WAIT_UNTIL(n_scheduled(&f) == 0 && f.th->delayed->len == 0);

	/* composer.send_later.server never: kept here even so */
	g_assert_true(lattice_config_set_string(f.config, "composer.send_later.server", "never", &error));
	g_assert_true(lattice_chat_controller_schedule_text(controller, "kept here", in_two_hours, &error));
	th_spin(20);
	TH_WAIT_UNTIL(n_scheduled(&f) == 1);
	g_assert_false(lattice_scheduled_message_get_on_server(scheduled_at(&f, 0)));
	g_assert_cmpuint(f.th->delayed->len, ==, 0);
	fixture_clear(&f);
}

/* the minibuffer: @text typed key by key, then RET */
static void
answer_with(
	LatticeMinibuffer *mb,
	const gchar       *text
){
	const gchar *p;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gchar one[8] = { 0 };

		g_unichar_to_utf8(g_utf8_get_char(p), one);
		g_assert_true(lattice_minibuffer_handle_key(mb, *p == ' ' ? "SPC" : one));
	}
	g_assert_true(lattice_minibuffer_handle_key(mb, "RET"));
}

static void
on_composer_text(
	LatticeCommands *cmds,
	const gchar     *text,
	gpointer         user_data
){
	gchar **out = user_data;

	(void)cmds;
	g_free(*out);
	*out = g_strdup(text);
}

/*
 * test_scheduled_messages_command:
 *
 * M-x scheduled-messages (the GTK "Scheduled (N)" button runs it): the
 * list, then Send now, Edit (cancelled, the text back in the composer)
 * and Cancel; an empty list says how to schedule.
 */
static void
test_scheduled_messages_command(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_DOOM);
	g_autoptr(LatticeCommands) cmds = NULL;
	g_autofree gchar *composer = NULL;
	LatticeChatController *controller;
	gint64 later = g_get_real_time() / 1000 + 3600 * 1000;
	guint puts;

	fixture_init(&f);
	TH_WAIT_UNTIL(room_item(&f, MAIN_ROOM) != NULL);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	cmds = lattice_commands_new(f.app, mb, map);
	g_signal_connect(cmds, "composer-text", G_CALLBACK(on_composer_text), &composer);

	g_assert_true(lattice_commands_run(cmds, "scheduled-messages"));
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "Nothing is scheduled: /later 30m text sends a message later");

	g_assert_true(lattice_chat_controller_schedule_text(controller, "first one", later, &error));
	g_assert_true(lattice_chat_controller_schedule_text(controller, "second one", later + 60000, &error));
	g_assert_true(lattice_chat_controller_schedule_text(controller, "third one", later + 120000, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(n_scheduled(&f) == 3);

	/* Edit: cancelled, the text back in the composer */
	g_assert_true(lattice_commands_run(cmds, "scheduled-messages"));
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 3);
	answer_with(mb, "first");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(mb), ==, "Scheduled message:");
	answer_with(mb, "Edit");
	g_assert_cmpstr(composer, ==, "first one");
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "Cancelled; the text is back in the composer");
	TH_WAIT_UNTIL(n_scheduled(&f) == 2);

	/* Cancel: gone, nothing sent */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/");
	g_assert_true(lattice_commands_run(cmds, "scheduled-messages"));
	answer_with(mb, "second");
	answer_with(mb, "Cancel");
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "Cancelled");
	TH_WAIT_UNTIL(n_scheduled(&f) == 1);

	/* Send now: sent, and off the list */
	g_assert_true(lattice_commands_run(cmds, "scheduled-messages"));
	answer_with(mb, "third");
	answer_with(mb, "Send now");
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "Sent");
	TH_WAIT_UNTIL(n_scheduled(&f) == 0);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/") > puts);
	fixture_clear(&f);
}

static void
test_send_later_local(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeChatController *controller;
	LatticeTimelineModel *timeline;
	gint64 in_an_hour = g_get_real_time() / 1000 + 3600 * 1000;
	guint puts;
	guint i;
	gboolean seen;

	fixture_init(&f);
	TH_WAIT_UNTIL(room_item(&f, MAIN_ROOM) != NULL);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);

	/* /later: parsed, prepared, kept here (no MSC4140) */
	{
		g_autofree gchar *feedback = NULL;

		g_assert_true(lattice_chat_controller_send_text(controller, "/later 1h /me waves later", &feedback, &error));
		g_assert_no_error(error);
		g_assert_true(g_str_has_prefix(feedback, "Scheduled for "));
	}
	TH_WAIT_UNTIL(n_scheduled(&f) == 1);
	g_assert_false(lattice_scheduled_message_get_on_server(scheduled_at(&f, 0)));
	g_assert_cmpint(lattice_scheduled_message_get_kind(scheduled_at(&f, 0)), ==, LATTICE_TIMELINE_ITEM_KIND_EMOTE);
	{
		g_autofree gchar *line = lattice_scheduled_message_describe(scheduled_at(&f, 0));

		g_assert_nonnull(strstr(line, "kept by lattice"));
	}

	/* a second one, earliest first */
	g_assert_true(lattice_chat_controller_schedule_text(controller, "sooner", in_an_hour - 600 * 1000, &error));
	TH_WAIT_UNTIL(n_scheduled(&f) == 2);
	g_assert_cmpstr(lattice_scheduled_message_get_body(scheduled_at(&f, 0)), ==, "sooner");

	/* send now: through the controller, into the room */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/!main:mock.test/send/");
	g_assert_true(lattice_app_send_scheduled_now(f.app, lattice_scheduled_message_get_id(scheduled_at(&f, 0)),
	                                             &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(n_scheduled(&f) == 1);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/!main:mock.test/send/") == puts + 1);
	timeline = lattice_app_get_timeline(f.app, MAIN_ROOM);
	seen = FALSE;
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		seen = seen || g_strcmp0(lattice_timeline_item_get_body(item), "sooner") == 0;
	}
	g_assert_true(seen);

	/* the other one waits on */
	g_assert_cmpint(lattice_scheduled_message_get_kind(scheduled_at(&f, 0)), ==, LATTICE_TIMELINE_ITEM_KIND_EMOTE);
	g_assert_cmpint(lattice_scheduled_message_get_state(scheduled_at(&f, 0)), ==, LATTICE_SCHEDULED_STATE_WAITING);
	/* cancel: nothing left, nothing sent */
	{
		g_autofree gchar *text = lattice_app_cancel_scheduled(f.app, lattice_scheduled_message_get_id(scheduled_at(&f, 0)),
		                                                      &error);

		g_assert_cmpstr(text, ==, "waves later");
	}
	TH_WAIT_UNTIL(n_scheduled(&f) == 0);
	g_assert_false(lattice_app_send_scheduled_now(f.app, "no-such-id", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	fixture_clear(&f);
}

/*
 * Presence.  By default nothing is shared: every /sync says
 * set_presence=offline and nothing is PUT; /status is refused.  A direct
 * chat's row shows the other person's presence and status (hidden with
 * security.show_presence off).  With security.send_presence on, lattice
 * PUTs online, unavailable while the user is away, the status /status
 * sets, and offline when it is turned off again.
 */
#define DM_ROOM "!dm:mock.test"
#define OWN_PRESENCE_PATH "/_matrix/client/v3/presence/@alice:mock.test/status"

static const gchar *
last_body(
	Fixture     *f,
	const gchar *path
){
	const MockRequest *request = mock_homeserver_last(f->th->mock, path);

	return request != NULL ? request->body : "";
}

static void
test_presence(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	LatticeChatController *controller;
	const MockRequest *sync;

	fixture_init(&f);
	TH_WAIT_UNTIL(room_item(&f, DM_ROOM) != NULL);
	g_assert_true((lattice_room_list_item_get_flags(room_item(&f, DM_ROOM)) & LATTICE_ROOM_FLAGS_DM) != 0);

	/* 1. nothing shared by default */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"pr0\"}");
	TH_WAIT_UNTIL((sync = mock_homeserver_last(f.th->mock, "/_matrix/client/v3/sync")) != NULL &&
	              sync->query != NULL && strstr(sync->query, "set_presence=offline") != NULL);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", OWN_PRESENCE_PATH), ==, 0);

	/* 2. Bob comes online with a status: his direct chat shows it */
	g_assert_cmpint(lattice_room_list_item_get_presence(room_item(&f, DM_ROOM)), ==, LATTICE_PRESENCE_UNKNOWN);
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"pr1\",\"presence\":{\"events\":[{\"type\":\"m.presence\",\"sender\":\"@bob:mock.test\","
	             "\"content\":{\"presence\":\"online\",\"status_msg\":\"at lunch\"}}]}}");
	TH_WAIT_UNTIL(lattice_room_list_item_get_presence(room_item(&f, DM_ROOM)) == LATTICE_PRESENCE_ONLINE);
	g_assert_cmpstr(lattice_room_list_item_get_status_message(room_item(&f, DM_ROOM)), ==, "at lunch");
	/* the member list says it too, in the words every frontend shows */
	{
		GListModel *members = lattice_app_get_members(f.app, DM_ROOM);
		gboolean seen = FALSE;
		guint i;

		th_catch_up();
		TH_WAIT_UNTIL(members != NULL && g_list_model_get_n_items(members) >= 2);
		for (i = 0; i < g_list_model_get_n_items(members); i++)
		{
			g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

			if (g_strcmp0(lattice_member_get_user_id(m), "@bob:mock.test") != 0)
				continue;
			g_assert_cmpint(lattice_member_get_presence(m), ==, LATTICE_PRESENCE_ONLINE);
			g_assert_cmpstr(lattice_member_get_status_message(m), ==, "at lunch");
			{
				g_autofree gchar *words = lattice_presence_describe(lattice_member_get_presence(m),
				                                                    lattice_member_get_status_message(m));

				g_assert_cmpstr(words, ==, "Online \xc2\xb7 at lunch");
			}
			seen = TRUE;
		}
		g_assert_true(seen);
	}
	/* not a direct chat: nothing */
	g_assert_cmpint(lattice_room_list_item_get_presence(room_item(&f, MAIN_ROOM)), ==, LATTICE_PRESENCE_UNKNOWN);
	/* away */
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"pr2\",\"presence\":{\"events\":[{\"type\":\"m.presence\",\"sender\":\"@bob:mock.test\","
	             "\"content\":{\"presence\":\"unavailable\"}}]}}");
	TH_WAIT_UNTIL(lattice_room_list_item_get_presence(room_item(&f, DM_ROOM)) == LATTICE_PRESENCE_UNAVAILABLE);
	g_assert_null(lattice_room_list_item_get_status_message(room_item(&f, DM_ROOM)));

	/* 3. show_presence off hides it; on shows it again */
	g_assert_true(lattice_config_set_boolean(f.config, "security.show_presence", FALSE, &error));
	th_catch_up();
	g_assert_cmpint(lattice_room_list_item_get_presence(room_item(&f, DM_ROOM)), ==, LATTICE_PRESENCE_UNKNOWN);
	g_assert_true(lattice_config_set_boolean(f.config, "security.show_presence", TRUE, &error));
	th_catch_up();
	g_assert_cmpint(lattice_room_list_item_get_presence(room_item(&f, DM_ROOM)), ==, LATTICE_PRESENCE_UNAVAILABLE);

	/* 4. /status, the status API and /presence need presence on */
	g_assert_false(lattice_app_set_status_message(f.app, "busy", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	controller = lattice_app_get_chat_controller(f.app, MAIN_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "/status brb", &feedback, &error));
	th_spin(20);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", OWN_PRESENCE_PATH), ==, 0);

	/* 5. sharing on: online, away, a status, then off again */
	g_assert_true(lattice_config_set_boolean(f.config, "security.send_presence", TRUE, &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", OWN_PRESENCE_PATH) == 1);
	g_assert_nonnull(strstr(last_body(&f, OWN_PRESENCE_PATH), "\"presence\":\"online\""));
	lattice_app_set_user_active(f.app, FALSE);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", OWN_PRESENCE_PATH) == 2);
	g_assert_nonnull(strstr(last_body(&f, OWN_PRESENCE_PATH), "\"presence\":\"unavailable\""));
	lattice_app_set_user_active(f.app, FALSE);
	th_spin(10);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", OWN_PRESENCE_PATH), ==, 2);
	lattice_app_set_user_active(f.app, TRUE);
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(controller, "/status brb", &feedback, &error));
	TH_WAIT_UNTIL(strstr(last_body(&f, OWN_PRESENCE_PATH), "\"status_msg\":\"brb\"") != NULL);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"pr3\"}");
	TH_WAIT_UNTIL((sync = mock_homeserver_last(f.th->mock, "/_matrix/client/v3/sync")) != NULL &&
	              sync->query != NULL && strstr(sync->query, "set_presence=online") != NULL);
	/* the status API, then /presence away and /presence offline */
	g_assert_true(lattice_app_set_status_message(f.app, "in a meeting", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(strstr(last_body(&f, OWN_PRESENCE_PATH), "\"status_msg\":\"in a meeting\"") != NULL);
	g_assert_cmpstr(lattice_account_get_status_message(f.account), ==, "in a meeting");
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(controller, "/presence away", &feedback, &error));
	TH_WAIT_UNTIL(strstr(last_body(&f, OWN_PRESENCE_PATH), "\"presence\":\"unavailable\"") != NULL);
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(controller, "/presence offline", &feedback, &error));
	TH_WAIT_UNTIL(strstr(last_body(&f, OWN_PRESENCE_PATH), "\"presence\":\"offline\"") != NULL);
	g_assert_false(lattice_config_get_boolean(f.config, "security.send_presence"));
	fixture_clear(&f);
}

static void
test_search_index(void)
{
	Fixture f = { 0 };
	g_autofree gchar *kinds = NULL;
	g_autofree gchar *edited = NULL;
	g_autofree gchar *rooms = NULL;
	g_autofree gchar *names = NULL;

	fixture_init(&f);
	/* every message, sticker and attachment of the sync, in both rooms */
	g_assert_cmpuint(query_rows(&f, "messages"), >=, 12);
	g_assert_cmpuint(query_rows(&f, "messages | filter contains(text, \"hi alice\", TRUE)"), ==, 1);
	rooms = query_column(&f, "messages | summarize n = count(), by: {room_id} | sort room_id | fields room_id");
	g_assert_cmpstr(rooms, ==, "!dm:mock.test !main:mock.test");
	/* attachments by kind */
	kinds = query_column(&f, "attachments | sort kind | fields kind");
	g_assert_cmpstr(kinds, ==, "audio file image sticker video");
	g_assert_cmpuint(query_rows(&f, "attachments | filter kind == \"image\" and filename == \"cat.png\""), ==, 1);
	/* an edit is searched by its new text; a redacted message is gone */
	edited = query_column(&f, "messages | filter event_id == \"$t12\" | fields body");
	g_assert_cmpstr(edited, ==, "edited text");
	g_assert_cmpuint(query_rows(&f, "messages | filter contains(text, \"original\", TRUE)"), ==, 0);
	g_assert_cmpuint(query_rows(&f, "messages | filter contains(text, \"secret\", TRUE)"), ==, 0);
	/* names from the room lists and members */
	names = query_column(&f, "messages | filter event_id == \"$t1\" | fields sender_name");
	g_assert_cmpstr(names, ==, "Bob");
	/* quick search over the account */
	{
		g_autofree gchar *query = lattice_query_quick_to_lql("from:bob has:file", NULL, NULL);

		g_assert_cmpuint(query_rows(&f, query), ==, 1);
	}

	/* search off: the index is emptied, nothing is found */
	g_assert_true(lattice_config_set_boolean(f.config, "search.enabled", FALSE, NULL));
	th_spin(50);
	g_assert_cmpuint(query_rows(&f, "messages"), ==, 0);
	/* on again: the stored history is indexed again, every room */
	g_assert_true(lattice_config_set_boolean(f.config, "search.enabled", TRUE, NULL));
	TH_WAIT_UNTIL(query_rows(&f, "messages") >= 12);
	g_assert_cmpuint(query_rows(&f, "messages | filter contains(text, \"hi alice\", TRUE)"), ==, 1);
	g_assert_cmpuint(query_rows(&f, "messages | filter contains(text, \"secret\", TRUE)"), ==, 0);
	fixture_clear(&f);
}

/*
 * @-mentions want every member, not only those lazy loading brought:
 * opening a room fetches the full member list once, and the members model
 * (which mention completion reads) grows with it.
 */
static gboolean
has_member(
	GListModel  *members,
	const gchar *user_id
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

		if (g_strcmp0(lattice_member_get_user_id(m), user_id) == 0)
			return TRUE;
	}
	return FALSE;
}

static void
test_full_member_list(void)
{
	Fixture f = { 0 };
	GListModel *members;

	fixture_init(&f);
	f.th->members_body = g_strdup(
		"{\"chunk\":[{\"type\":\"m.room.member\",\"state_key\":\"@quiet:mock.test\",\"event_id\":\"$q\","
		"\"sender\":\"@quiet:mock.test\",\"origin_server_ts\":1,"
		"\"content\":{\"membership\":\"join\",\"displayname\":\"Quiet Quinn\"}}]}");
	members = lattice_app_get_members(f.app, MAIN_ROOM);
	g_assert_false(has_member(members, "@quiet:mock.test"));

	lattice_app_open_room(f.app, MAIN_ROOM);
	TH_WAIT_UNTIL(has_member(members, "@quiet:mock.test"));
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/client/v3/rooms/" MAIN_ROOM "/members"), ==, 1);
	/* once per room and session */
	lattice_app_open_room(f.app, MAIN_ROOM);
	th_spin(50);
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/client/v3/rooms/" MAIN_ROOM "/members"), ==, 1);
	fixture_clear(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/bridge/room-list", test_room_list);
	g_test_add_func("/bridge/full-member-list", test_full_member_list);
	g_test_add_func("/bridge/search-index", test_search_index);
	g_test_add_func("/bridge/presence", test_presence);
	g_test_add_func("/bridge/send-later-server", test_send_later_server);
	g_test_add_func("/bridge/send-later-local", test_send_later_local);
	g_test_add_func("/bridge/scheduled-messages-command", test_scheduled_messages_command);
	g_test_add_func("/bridge/server-search", test_server_search);
	g_test_add_func("/bridge/timeline-kinds", test_timeline_kinds);
	g_test_add_func("/bridge/updates-propagate", test_updates_propagate);
	g_test_add_func("/bridge/outgoing", test_outgoing);
	g_test_add_func("/bridge/failed-send", test_failed_send);
	g_test_add_func("/bridge/encrypted-refused", test_encrypted_refused);
	g_test_add_func("/bridge/attachment-stripped", test_attachment_stripped);
	g_test_add_func("/bridge/attachment-stripped-unprobed", test_attachment_stripped_unprobed);
	g_test_add_func("/bridge/attachment-heic", test_attachment_heic);
	g_test_add_func("/bridge/attachment-heic-refused", test_attachment_heic_refused);
	g_test_add_func("/bridge/attachment-location", test_attachment_location);
	g_test_add_func("/bridge/attachment-location-refused", test_attachment_location_refused);
	g_test_add_func("/bridge/caption-received", test_caption_received);
	g_test_add_func("/bridge/room-groups", test_room_groups);
	g_test_add_func("/bridge/voice-message", test_voice_message);
	g_test_add_func("/bridge/url-preview", test_url_preview);
	g_test_add_func("/bridge/receipts-and-typing", test_receipts_and_typing);
	g_test_add_func("/bridge/notifications", test_notifications);
	g_test_add_func("/bridge/unread", test_unread);
	g_test_add_func("/bridge/preview-after-early-change", test_preview_after_early_change);
	g_test_add_func("/bridge/plugin-hooks", test_plugin_hooks);
	g_test_add_func("/bridge/load-older", test_load_older);
	g_test_add_func("/bridge/room-actions", test_room_actions);
	g_test_add_func("/bridge/forward-and-pin", test_forward_and_pin);
	g_test_add_func("/bridge/pinned-far", test_pinned_far);
	g_test_add_func("/bridge/dm-avatar", test_dm_avatar);
	g_test_add_func("/bridge/report-after-signout", test_report_after_signout);
	g_test_add_func("/bridge/no-read-while-locked", test_no_read_while_locked);
	g_test_add_func("/bridge/mark-read-builds-nothing", test_mark_read_builds_nothing);
	g_test_add_func("/bridge/sticker-upload-reused", test_sticker_upload_reused);
	g_test_add_func("/bridge/attachment-retry", test_attachment_retry);
	g_test_add_func("/bridge/photo-orientation", test_photo_orientation);
	return g_test_run();
}
