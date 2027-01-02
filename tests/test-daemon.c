/* test-daemon.c - the lattice daemon and its clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The daemon and its clients in one process, on a real unix socket in the
 * test's private runtime directory, against the scripted homeserver:
 *
 *   - the journal: a client that opens a room late shows the rows of one
 *     that was there from the start;
 *   - a client's rooms, timeline, members and details are the daemon's,
 *     and stay so through live changes, in two clients at once;
 *   - what a client writes is sent once, with one echo;
 *   - the unverified-session gate holds in the daemon, whatever a client
 *     claims;
 *   - signing in through a client, a daemon that comes back, the
 *     passphrase, the settings file;
 *   - an empty room list is said only when it is one, a room opens where
 *     it was made, and "there is older history" ends when it does;
 *   - who may connect, what is refused, and that no token crosses.
 */

#include "lattice-test-e2ee.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <sys/stat.h>

#define ROOM "!main:mock.test"

/* ── a prompt that answers ───────────────────────────────────────────── */

#define TEST_TYPE_PROMPT (test_prompt_get_type ())
G_DECLARE_FINAL_TYPE(TestPrompt, test_prompt, TEST, PROMPT, GObject)

struct _TestPrompt
{
	GObject      parent_instance;
	const gchar *answer;   /* NULL: the user cancels */
	gboolean     wait;     /* leave the question open until it is cancelled */
	guint        asked;
	guint        dropped;
};

static void test_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestPrompt, test_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, test_prompt_iface_init))

static void
test_prompt_class_init(
	TestPromptClass *klass
){
	(void)klass;
}

static void
test_prompt_init(
	TestPrompt *self
){
	(void)self;
}

static void
on_prompt_cancelled(
	GCancellable *cancellable,
	gpointer      user_data
){
	GTask *task = user_data;

	(void)cancellable;
	TEST_PROMPT(g_task_get_source_object(task))->dropped++;
	g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
}

static void
test_prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	TestPrompt *self = TEST_PROMPT(prompt);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

	(void)title;
	(void)description;
	(void)create;
	self->asked++;
	if (self->wait)
	{
		g_assert_nonnull(cancellable);
		g_signal_connect_data(cancellable, "cancelled", G_CALLBACK(on_prompt_cancelled), g_object_ref(task),
		                      (GClosureNotify)(void (*)(void))g_object_unref, 0);
		return;
	}
	if (self->answer != NULL)
		g_task_return_pointer(task, g_strdup(self->answer), g_free);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
}

static gchar *
test_prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	(void)prompt;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = test_prompt_ask_async;
	iface->ask_passphrase_finish = test_prompt_ask_finish;
}

/* ── one daemon and its clients ──────────────────────────────────────── */

typedef struct
{
	ThServer      *th;
	GObject       *secrets;
	gchar         *dir;
	LatticeConfig *config;
	LatticeApp    *app;
	LatticeDaemon *daemon;
} Side;

typedef struct
{
	LatticeConfig       *config;
	LatticeApp          *app;
	LatticeDaemonClient *client;
} Client;

static LatticeAccountManager *
manager_of(
	LatticeApp *app
){
	return lattice_app_get_accounts(app);
}

/* The daemon of @side's store; what an earlier one left is there. */
static void
side_start(
	Side *side
){
	g_autoptr(GError) error = NULL;

	side->config = th_config_new();
	side->app = lattice_app_new(side->config);
	lattice_account_manager_set_data_dir(manager_of(side->app), side->dir);
	g_assert_true(lattice_account_manager_set_secret_store(manager_of(side->app), side->secrets, &error));
	side->daemon = lattice_daemon_new(side->app);
	g_assert_true(lattice_daemon_start(side->daemon, &error));
	g_assert_no_error(error);
}

static void
side_stop(
	Side *side
){
	gpointer daemon = side->daemon;
	gpointer app = side->app;
	gpointer manager = manager_of(side->app);
	gpointer account = lattice_account_manager_get_active(manager_of(side->app));

	if (account != NULL)
		g_object_add_weak_pointer(account, &account);
	g_object_add_weak_pointer(daemon, &daemon);
	g_object_add_weak_pointer(app, &app);
	g_object_add_weak_pointer(manager, &manager);
	lattice_daemon_shutdown(side->daemon);
	g_clear_object(&side->daemon);
	g_clear_object(&side->app);
	g_clear_object(&side->config);
	/* really gone: an account that lives on is a second copy of its device
	 * beside the next daemon's */
	TH_WAIT_UNTIL(daemon == NULL && app == NULL && manager == NULL && account == NULL);
}

static void
side_init(
	Side     *side,
	ThServer *th
){
	memset(side, 0, sizeof *side);
	side->th = th;
	side->secrets = G_OBJECT(matrix_secret_store_memory_new());
	side->dir = th_fresh_dir();
	side_start(side);
}

static void
side_clear(
	Side *side
){
	if (side->daemon != NULL)
		side_stop(side);
	g_object_unref(side->secrets);
	g_free(side->dir);
}

static void
client_start(
	Client *c,
	Side   *side,
	const gchar *name
){
	g_autoptr(GError) error = NULL;

	c->config = th_config_new();
	c->app = lattice_app_new(c->config);
	lattice_account_manager_set_data_dir(manager_of(c->app), side->dir);
	lattice_account_manager_use_memory_secrets(manager_of(c->app));
	c->client = lattice_daemon_client_attach(c->app, name, LATTICE_DAEMON_CLIENT_WINDOW, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(c->client);
	g_assert_true(lattice_app_get_daemon_client(c->app) == c->client);
}

static void
client_load(
	Client *c
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	lattice_account_manager_load_async(manager_of(c->app), NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(manager_of(c->app), result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
}

static void
client_init(
	Client      *c,
	Side        *side,
	const gchar *name
){
	client_start(c, side, name);
	client_load(c);
}

static void
client_clear(
	Client *c
){
	g_clear_object(&c->app);
	g_clear_object(&c->client);
	g_clear_object(&c->config);
	th_spin(20);
}

static gchar *
fixture_text(
	const gchar *name
){
	g_autofree gchar *path = g_build_filename(g_getenv("LATTICE_TEST_SRCDIR"), "tests", "fixtures", name, NULL);
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

/* the rooms and invitations in bridge-sync-initial.json */
#define FIXTURE_ROOMS (5)

/* alice, signed in at the daemon, with the fixture's rooms. */
static LatticeAccount *
side_alice(
	Side *side
){
	g_autofree gchar *sync = fixture_text("bridge-sync-initial.json");
	LatticeAccount *account = th_login(side->th, manager_of(side->app), "alice", "correct horse", TH_ALICE_TOKEN);

	th_push_sync(side->th, TH_ALICE_TOKEN, sync);
	/* every one of them: a test may count them */
	TH_WAIT_UNTIL(lattice_room_list_model_get_n_rooms(lattice_account_get_rooms(account)) == FIXTURE_ROOMS &&
	              lattice_room_list_model_lookup(lattice_account_get_rooms(account), ROOM) != NULL);
	return account;
}

/* Every row of @model, one line each. */
static gchar *
dump(
	LatticeTimelineModel *model
){
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(model), i);
		GListModel *reactions = lattice_timeline_item_get_reactions(item);
		LatticeThread *thread = lattice_timeline_item_get_thread(item);
		LatticePoll *poll = lattice_timeline_item_get_poll(item);
		guint k;

		g_string_append_printf(out, "%d %s %s %s [%s] <%s> run=%d edited=%d state=%d enc=%d ver=%d",
		                       (gint)lattice_timeline_item_get_kind(item), lattice_timeline_item_get_event_id(item),
		                       lattice_timeline_item_get_sender_id(item), lattice_timeline_item_get_sender_name(item),
		                       lattice_timeline_item_get_body(item), lattice_timeline_item_get_markup(item),
		                       lattice_timeline_item_get_run_start(item), lattice_timeline_item_get_edited(item),
		                       (gint)lattice_timeline_item_get_send_state(item),
		                       lattice_timeline_item_get_encrypted(item),
		                       (gint)lattice_timeline_item_get_verification(item));
		for (k = 0; reactions != NULL && k < g_list_model_get_n_items(reactions); k++)
		{
			g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, k);

			g_string_append_printf(out, " %s*%u", lattice_reaction_get_key(r), lattice_reaction_get_count(r));
		}
		if (thread != NULL)
			g_string_append_printf(out, " thread=%u", lattice_thread_get_reply_count(thread));
		if (poll != NULL)
			g_string_append_printf(out, " poll=%u", lattice_poll_get_n_voters(poll));
		g_string_append_c(out, '\n');
	}
	return g_string_free(out, FALSE);
}

static gboolean
same_rows(
	LatticeTimelineModel *a,
	LatticeTimelineModel *b
){
	g_autofree gchar *one = dump(a);
	g_autofree gchar *two = dump(b);

	return strcmp(one, two) == 0;
}

static LatticeTimelineItem *
find_body(
	LatticeTimelineModel *model,
	const gchar          *body,
	guint                *count
){
	LatticeTimelineItem *found = NULL;
	guint n = 0;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(model), i);

		if (g_strcmp0(lattice_timeline_item_get_body(item), body) == 0)
		{
			found = item;
			n++;
		}
	}
	if (count != NULL)
		*count = n;
	return found;
}

/* ── the journal ─────────────────────────────────────────────────────── */

/* A room with everything in it, fed live, late and out of order: a client
 * that opened it at the start and one that opens it now show the same. */
static void
test_snapshot_equals_live(void)
{
	Side side;
	Client early;
	Client late;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	LatticeTimelineModel *model;
	LatticeTimelineModel *live;
	guint i;

	side_init(&side, th);
	real = side_alice(&side);
	client_init(&early, &side, "early");
	TH_WAIT_UNTIL((live = lattice_app_get_timeline(early.app, ROOM)) != NULL);
	model = lattice_account_get_timeline(real, ROOM);

	for (i = 0; i < 260; i++)
	{
		g_autofree gchar *id = g_strdup_printf("$m%u", i);
		g_autofree gchar *relation_id = g_strdup_printf("$r%u", i);
		g_autofree gchar *body = g_strdup_printf("message %u", i);
		g_autoptr(LatticeEventData) data = lattice_event_data_new(id, i % 3 == 0 ? TH_BOB : TH_ALICE,
		                                                          G_GINT64_CONSTANT(1700000000000) + i * 7000000,
		                                                          LATTICE_TIMELINE_ITEM_KIND_TEXT);
		g_autoptr(LatticeEventData) relation = lattice_event_data_new(relation_id, i % 3 == 0 ? TH_BOB : TH_ALICE,
		                                                              G_GINT64_CONSTANT(1700000000500) + i * 7000000,
		                                                              LATTICE_TIMELINE_ITEM_KIND_TEXT);

		lattice_event_data_set_body(data, body, i % 4 == 0 ? "<b>bold</b> <i>text</i>" : NULL);
		if (i > 5)
		{
			g_autofree gchar *target = g_strdup_printf("$m%u", i - 5);

			lattice_event_data_set_reply(data, target, NULL);
		}
		/* relations before and after what they are about */
		if (i % 5 == 0)
		{
			lattice_event_data_set_relation(relation, LATTICE_EVENT_RELATION_ANNOTATION, id, "+1");
			lattice_timeline_model_append_event(model, relation);
		}
		if (i % 2 == 0)
			lattice_timeline_model_append_event(model, data);
		else
			lattice_timeline_model_prepend_event(model, data);
		if (i % 7 == 0)
		{
			lattice_event_data_set_body(relation, "edited", NULL);
			lattice_event_data_set_relation(relation, LATTICE_EVENT_RELATION_REPLACE, id, NULL);
			g_free(relation->event_id);
			relation->event_id = g_strdup_printf("$e%u", i);
			lattice_timeline_model_append_event(model, relation);
		}
		if (i % 11 == 0)
			lattice_timeline_model_remove_event(model, id);
		if (i % 13 == 0)
			lattice_timeline_model_set_receipt(model, TH_BOB, id);
	}
	{
		g_autoptr(LatticeEventData) echo = lattice_event_data_new(NULL, TH_ALICE, G_GINT64_CONSTANT(1800000000000),
		                                                          LATTICE_TIMELINE_ITEM_KIND_TEXT);
		g_autoptr(LatticePoll) poll = lattice_poll_new("$m20", TH_ALICE, "Tea?", LATTICE_POLL_KIND_DISCLOSED, 1);

		lattice_event_data_set_txn_id(echo, "echo1");
		lattice_event_data_set_body(echo, "not sent", NULL);
		lattice_timeline_model_add_local_echo(model, echo);
		lattice_timeline_model_set_send_failed(model, "echo1", "because");
		lattice_poll_add_answer(poll, "a", "Yes");
		lattice_poll_add_answer(poll, "b", "No");
		lattice_timeline_model_set_poll(model, poll);
		lattice_poll_set_answer_count(poll, "a", 3);
		lattice_poll_set_state(poll, 3, FALSE, TRUE);
	}
	lattice_timeline_model_set_fully_read(model, "$m100");
	TH_WAIT_UNTIL(same_rows(live, model));

	client_init(&late, &side, "late");
	TH_WAIT_UNTIL(lattice_app_get_timeline(late.app, ROOM) != NULL &&
	              same_rows(lattice_app_get_timeline(late.app, ROOM), model));
	g_assert_cmpstr(lattice_timeline_item_get_send_error(find_body(lattice_app_get_timeline(late.app, ROOM), "not sent",
	                                                               NULL)), ==, "because");
	client_clear(&early);
	client_clear(&late);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/* ── the models ──────────────────────────────────────────────────────── */

/* A client's view of a room is the daemon's, and follows it. */
static void
test_mirror(void)
{
	Side side;
	Client c;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	g_autofree gchar *update = fixture_text("bridge-sync-update.json");
	LatticeAccount *account;
	LatticeTimelineModel *timeline;
	LatticeRoom *room;
	GListModel *members;
	guint rooms;

	side_init(&side, th);
	real = side_alice(&side);
	client_init(&c, &side, "test");
	account = lattice_app_get_active_account(c.app);
	g_assert_nonnull(account);
	g_assert_true(account != real);
	g_assert_cmpstr(lattice_account_get_user_id(account), ==, TH_ALICE);
	g_assert_true(lattice_account_get_signed_in(account));
	rooms = lattice_room_list_model_get_n_rooms(lattice_account_get_rooms(real));
	g_assert_cmpuint(rooms, >, 1);
	TH_WAIT_UNTIL(lattice_room_list_model_get_n_rooms(lattice_app_get_rooms(c.app)) == rooms);

	/* before the rows are there the model is */
	timeline = lattice_app_get_timeline(c.app, ROOM);
	g_assert_nonnull(timeline);
	TH_WAIT_UNTIL(g_list_model_get_n_items(G_LIST_MODEL(timeline)) > 0 &&
	              same_rows(timeline, lattice_account_get_timeline(real, ROOM)));
	g_assert_null(lattice_app_get_timeline(c.app, "!nowhere:mock.test"));

	members = lattice_app_get_members(c.app, ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(members) ==
	              g_list_model_get_n_items(lattice_account_get_members(real, ROOM)));
	room = lattice_account_get_room(account, ROOM);
	g_assert_nonnull(room);
	TH_WAIT_UNTIL(lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_NAME));
	g_assert_cmpstr(lattice_room_get_topic(room), ==, lattice_room_get_topic(lattice_account_get_room(real, ROOM)));
	g_assert_cmpint(lattice_room_get_own_power_level(room), ==, 100);
	g_assert_cmpint(lattice_room_get_join_rule(room), ==,
	                lattice_room_get_join_rule(lattice_account_get_room(real, ROOM)));

	/* live: edits, reactions, redactions, receipts */
	th_push_sync(th, TH_ALICE_TOKEN, update);
	TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
	TH_WAIT_UNTIL(same_rows(timeline, lattice_account_get_timeline(real, ROOM)));
	g_assert_cmpuint(lattice_room_list_model_get_total_unread(lattice_app_get_rooms(c.app)), ==,
	                 lattice_room_list_model_get_total_unread(lattice_account_get_rooms(real)));

	/* searching runs where the index is */
	{
		g_autoptr(LatticeQueryResult) found = NULL;
		g_autoptr(GError) error = NULL;
		GAsyncResult *result = NULL;
		gint column;

		lattice_query_engine_run_async(lattice_app_get_query_engine(c.app), "rooms | sort name", NULL,
		                               mock_store_result, &result);
		mock_await(&result);
		found = lattice_query_engine_run_finish(lattice_app_get_query_engine(c.app), result, &error);
		g_assert_no_error(error);
		g_clear_object(&result);
		g_assert_cmpuint(lattice_query_result_get_n_rows(found), ==, rooms);
		column = lattice_query_result_find_column(found, "name");
		g_assert_cmpint(column, >=, 0);
		g_assert_cmpstr(lattice_query_result_get_cell(found, 0, (guint)column), !=, "");
		g_assert_nonnull(lattice_query_result_get_row_room_id(found, 0));
		lattice_query_engine_run_async(lattice_app_get_query_engine(c.app), "rooms | nonsense", NULL,
		                               mock_store_result, &result);
		mock_await(&result);
		g_assert_null(lattice_query_engine_run_finish(lattice_app_get_query_engine(c.app), result, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY);
		g_clear_object(&result);
	}
	/* encryption is as the daemon has it, in the same words */
	{
		g_autofree gchar *summary = lattice_security_center_dup_summary(lattice_account_get_security(account));
		g_autofree gchar *theirs = lattice_security_center_dup_summary(
			lattice_account_get_security(lattice_account_manager_get_active(manager_of(side.app))));

		g_assert_cmpstr(summary, ==, theirs);
	}

	client_clear(&c);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/* One client writes, both show it once, the server gets it once. */
static void
test_send(void)
{
	Side side;
	Client a;
	Client b;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	g_autoptr(GError) error = NULL;
	LatticeChatController *controller;
	LatticeTimelineModel *one;
	LatticeTimelineModel *two;
	LatticeTimelineItem *item;
	guint n;

	side_init(&side, th);
	real = side_alice(&side);
	client_init(&a, &side, "one");
	client_init(&b, &side, "two");
	TH_WAIT_UNTIL(lattice_app_get_timeline(a.app, ROOM) != NULL && lattice_app_get_timeline(b.app, ROOM) != NULL);
	g_assert_cmpuint(lattice_daemon_get_n_clients(side.daemon), ==, 2);
	one = lattice_app_get_timeline(a.app, ROOM);
	two = lattice_app_get_timeline(b.app, ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(G_LIST_MODEL(two)) > 0 && same_rows(one, two));

	controller = lattice_app_get_chat_controller(a.app, ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "hello from *one*", NULL, &error));
	g_assert_no_error(error);
	/* the own echo at once, the other client's soon */
	g_assert_nonnull(find_body(one, "hello from *one*", &n));
	g_assert_cmpuint(n, ==, 1);
	TH_WAIT_UNTIL((item = find_body(two, "hello from *one*", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT);
	TH_WAIT_UNTIL(same_rows(one, two) && same_rows(one, lattice_account_get_timeline(real, ROOM)));
	find_body(one, "hello from *one*", &n);
	g_assert_cmpuint(n, ==, 1);
	g_assert_cmpuint(th_count_prefix(th, "PUT", "/_matrix/client/v3/rooms/" ROOM "/send/m.room.message"), ==, 1);

	/* a refused one fails in both, and is not lost */
	th->fail_sends = 1;
	g_assert_true(lattice_chat_controller_send_text(controller, "refused", NULL, &error));
	TH_WAIT_UNTIL((item = find_body(one, "refused", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED);
	TH_WAIT_UNTIL(same_rows(one, two));
	/* thrown away in one, gone in both */
	g_assert_true(lattice_chat_controller_discard(controller, lattice_timeline_item_get_txn_id(item), &error));
	TH_WAIT_UNTIL(find_body(two, "refused", NULL) == NULL && find_body(one, "refused", NULL) == NULL);

	/* a client that goes leaves the other and the daemon alone */
	client_clear(&a);
	TH_WAIT_UNTIL(lattice_daemon_get_n_clients(side.daemon) == 1);
	controller = lattice_app_get_chat_controller(b.app, ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "still here", NULL, &error));
	TH_WAIT_UNTIL((item = find_body(two, "still here", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT);
	client_clear(&b);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/* ── connecting ──────────────────────────────────────────────────────── */

/* A client that connects first signs in; the daemon keeps the account. */
static void
test_login(void)
{
	Side side;
	Client c;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *list = NULL;
	GAsyncResult *result = NULL;

	side_init(&side, th);
	client_init(&c, &side, "test");
	g_assert_null(lattice_app_get_active_account(c.app));

	account = lattice_account_manager_new_account(manager_of(c.app), th_url(th), &error);
	lattice_account_login_password_async(account, "alice", "wrong", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_login_finish(account, result, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_null(lattice_app_get_active_account(c.app));

	lattice_account_login_password_async(account, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(account, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	/* the object that signed in is the account, once */
	g_assert_true(lattice_app_get_active_account(c.app) == account);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(manager_of(c.app))), ==, 1);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(manager_of(side.app))), ==, 1);
	g_assert_cmpstr(lattice_account_get_user_id(account), ==, TH_ALICE);
	{
		g_autofree gchar *sync = fixture_text("bridge-sync-initial.json");

		TH_WAIT_UNTIL(th_sync_idle(th, TH_ALICE_TOKEN));
		th_push_sync(th, TH_ALICE_TOKEN, sync);
	}
	TH_WAIT_UNTIL(lattice_room_list_model_lookup(lattice_app_get_rooms(c.app), ROOM) != NULL);

	/* signed out in the client: gone in both */
	lattice_account_logout_async(account, TRUE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_logout_finish(account, result, &error));
	g_clear_object(&result);
	TH_WAIT_UNTIL(lattice_app_get_active_account(c.app) == NULL);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_manager_get_accounts(manager_of(side.app))), ==, 0);

	g_clear_object(&account);
	client_clear(&c);
	side_clear(&side);
	th_server_free(th);
}

/* The daemon stops: the client is offline, keeps its rows, and is back by
 * itself with what happened meanwhile. */
static void
test_reconnect(void)
{
	Side side;
	Client c;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	g_autoptr(GError) error = NULL;
	LatticeAccount *account;
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;
	LatticeTimelineItem *item;
	g_autofree gchar *file = NULL;
	guint rows;

	side_init(&side, th);
	real = side_alice(&side);
	g_clear_object(&real);
	client_init(&c, &side, "test");
	TH_WAIT_UNTIL((timeline = lattice_app_get_timeline(c.app, ROOM)) != NULL &&
	              g_list_model_get_n_items(G_LIST_MODEL(timeline)) > 0);
	rows = g_list_model_get_n_items(G_LIST_MODEL(timeline));
	account = lattice_app_get_active_account(c.app);
	controller = lattice_app_get_chat_controller(c.app, ROOM);

	side_stop(&side);
	TH_WAIT_UNTIL(!lattice_daemon_client_get_connected(c.client));
	g_assert_cmpint(lattice_account_get_sync_state(account), ==, LATTICE_SYNC_STATE_OFFLINE);
	g_assert_nonnull(strstr(lattice_account_get_error(account), "daemon"));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(timeline)), ==, rows);
	/* written meanwhile: it fails and stays, to be sent again */
	g_assert_true(lattice_chat_controller_send_text(controller, "nobody there", NULL, &error));
	TH_WAIT_UNTIL((item = find_body(timeline, "nobody there", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED);
	g_assert_true(lattice_chat_controller_send_text(controller, "never mind", NULL, &error));
	TH_WAIT_UNTIL((item = find_body(timeline, "never mind", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED);
	{
		g_autofree gchar *txn_id = g_strdup(lattice_timeline_item_get_txn_id(item));

		g_assert_true(lattice_chat_controller_discard(controller, txn_id, &error));
	}
	/* discarded while it is on its way */
	g_assert_true(lattice_chat_controller_send_text(controller, "gone at once", NULL, &error));
	{
		g_autofree gchar *txn_id = g_strdup(lattice_timeline_item_get_txn_id(find_body(timeline, "gone at once", NULL)));

		g_assert_true(lattice_chat_controller_discard(controller, txn_id, &error));
	}
	/* a file: tried again it is that file, not its name as a message */
	file = g_build_filename(side.dir, "notes.txt", NULL);
	g_assert_true(g_file_set_contents(file, "bread, milk", -1, &error));
	g_assert_true(lattice_chat_controller_send_attachment(controller, file, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(timeline, "notes.txt", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED);

	side_start(&side);
	TH_WAIT_UNTIL(lattice_daemon_client_get_connected(c.client));
	TH_WAIT_UNTIL(lattice_account_get_error(account) == NULL);
	/* the same objects, filled again */
	g_assert_true(lattice_app_get_active_account(c.app) == account);
	g_assert_true(lattice_app_get_timeline(c.app, ROOM) == timeline);
	/* what could not be sent is still there, and can be sent now */
	th_spin(100);
	item = find_body(timeline, "nobody there", NULL);
	g_assert_nonnull(item);
	g_assert_cmpint(lattice_timeline_item_get_send_state(item), ==, LATTICE_SEND_STATE_FAILED);
	{
		g_autofree gchar *txn_id = g_strdup(lattice_timeline_item_get_txn_id(item));

		g_assert_true(lattice_chat_controller_retry(controller, txn_id, &error));
		g_assert_no_error(error);
	}
	TH_WAIT_UNTIL((item = find_body(timeline, "nobody there", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT);
	g_assert_null(find_body(timeline, "never mind", NULL));
	g_assert_null(find_body(timeline, "gone at once", NULL));
	item = find_body(timeline, "notes.txt", &rows);
	g_assert_nonnull(item);
	g_assert_cmpuint(rows, ==, 1);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_FILE);
	{
		g_autofree gchar *txn_id = g_strdup(lattice_timeline_item_get_txn_id(item));
		guint uploads = mock_homeserver_count(th->mock, "/_matrix/media/v3/upload");

		g_assert_true(lattice_chat_controller_retry(controller, txn_id, &error));
		TH_WAIT_UNTIL((item = find_body(timeline, "notes.txt", NULL)) != NULL &&
		              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT);
		g_assert_cmpuint(mock_homeserver_count(th->mock, "/_matrix/media/v3/upload"), ==, uploads + 1);
	}
	/* once each, also after another restart */
	side_stop(&side);
	TH_WAIT_UNTIL(!lattice_daemon_client_get_connected(c.client));
	side_start(&side);
	TH_WAIT_UNTIL(lattice_daemon_client_get_connected(c.client));
	TH_WAIT_UNTIL(lattice_account_get_error(account) == NULL);
	th_spin(200);
	(void)find_body(timeline, "nobody there", &rows);
	g_assert_cmpuint(rows, <=, 1);
	g_assert_true(lattice_chat_controller_send_text(controller, "back again", NULL, &error));
	TH_WAIT_UNTIL((item = find_body(timeline, "back again", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT);

	client_clear(&c);
	side_clear(&side);
	th_server_free(th);
}

/* ── encryption: the gate is the daemon's ────────────────────────────── */

typedef struct
{
	GSocketConnection *connection;
	GDataInputStream  *in;
	GString           *seen;     /* everything that came */
	GQueue             lines;
	gboolean           closed;
} Raw;

static void
raw_on_line(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Raw *raw = user_data;
	gchar *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source), result, NULL, NULL);

	if (line == NULL)
	{
		raw->closed = TRUE;
		return;
	}
	g_string_append(raw->seen, line);
	g_string_append_c(raw->seen, '\n');
	g_queue_push_tail(&raw->lines, line);
	g_data_input_stream_read_line_async(raw->in, 0, NULL, raw_on_line, raw);
}

static void
raw_open(
	Raw  *raw,
	Side *side
){
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = g_unix_socket_address_new(lattice_daemon_get_socket_path(side->daemon));

	memset(raw, 0, sizeof *raw);
	g_queue_init(&raw->lines);
	raw->seen = g_string_new(NULL);
	raw->connection = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(address), NULL, NULL);
	g_assert_nonnull(raw->connection);
	raw->in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(raw->connection)));
	g_data_input_stream_read_line_async(raw->in, 0, NULL, raw_on_line, raw);
}

static void
raw_close(
	Raw *raw
){
	g_socket_shutdown(g_socket_connection_get_socket(raw->connection), TRUE, TRUE, NULL);
	TH_WAIT_UNTIL(raw->closed);
	g_io_stream_close(G_IO_STREAM(raw->connection), NULL, NULL);
	g_clear_object(&raw->in);
	g_clear_object(&raw->connection);
	g_string_free(raw->seen, TRUE);
	g_queue_clear_full(&raw->lines, g_free);
}

static void
raw_write(
	Raw         *raw,
	const gchar *text
){
	g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(raw->connection)), text, strlen(text), NULL,
	                          NULL, NULL);
}

/* The answer to request @id: its line (events in between are kept). */
static gchar *
raw_ask(
	Raw         *raw,
	guint        id,
	const gchar *method,
	const gchar *params
){
	g_autofree gchar *line = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"%s\",\"params\":%s}\n", id,
	                                         method, params);
	g_autofree gchar *mark = g_strdup_printf("\"id\":%u", id);
	gint64 deadline = g_get_monotonic_time() + TH_WAIT_US;

	raw_write(raw, line);
	for (;;)
	{
		gchar *got = g_queue_pop_head(&raw->lines);

		if (got != NULL && strstr(got, mark) != NULL && strstr(got, "\"method\"") == NULL)
			return got;
		g_free(got);
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		if (g_queue_is_empty(&raw->lines))
			g_main_context_iteration(NULL, TRUE);
	}
}

/* An unverified session in the room: a client that asks its user and one
 * that does not are held to the same rule. */
static void
test_trust_gate(void)
{
	static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };
	Side side;
	Client c;
	Raw raw;
	E2Server *server = e2_server_new();
	g_autoptr(LatticeConfig) bob_config = th_config_new();
	g_autoptr(MatrixSecretStoreMemory) bob_secrets = matrix_secret_store_memory_new();
	g_autofree gchar *bob_dir = th_fresh_dir();
	g_autoptr(LatticeAccountManager) bob_manager = lattice_account_manager_new(bob_config);
	g_autoptr(LatticeAccount) alice = NULL;
	g_autoptr(LatticeAccount) bob = NULL;
	g_autoptr(GError) error = NULL;
	LatticeChatController *controller;
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	GAsyncResult *result = NULL;

	e2_create_room(server, E2_ROOM, both);
	lattice_account_manager_set_data_dir(bob_manager, bob_dir);
	lattice_account_manager_set_secret_store(bob_manager, G_OBJECT(bob_secrets), NULL);
	bob = lattice_account_manager_new_account(bob_manager, th_url(server->th), &error);
	lattice_account_login_password_async(bob, "bob", "battery staple", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(bob, result, &error));
	g_clear_object(&result);

	side_init(&side, server->th);
	alice = lattice_account_manager_new_account(manager_of(side.app), th_url(server->th), &error);
	lattice_account_login_password_async(alice, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(alice, result, &error));
	g_clear_object(&result);
	TH_WAIT_UNTIL(lattice_room_list_model_lookup(lattice_account_get_rooms(alice), E2_ROOM) != NULL &&
	              lattice_room_list_item_get_flags(lattice_room_list_model_lookup(lattice_account_get_rooms(alice),
	                                                                              E2_ROOM)) &
	              LATTICE_ROOM_FLAGS_UNVERIFIED);

	/* the daemon has learnt of bob's session: before that there is nothing
	 * to ask about, with or without a daemon */
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(lattice_account_get_security(alice),
	                                                                           TH_BOB)) == 1);

	/* a program that never asks: refused, and nothing went out */
	raw_open(&raw, &side);
	g_free(raw_ask(&raw, 1, "hello", "{\"protocol\":1,\"name\":\"raw\"}"));
	{
		g_autofree gchar *plain = raw_ask(&raw, 2, "chat.text",
		                                  "{\"room\":\"" E2_ROOM "\",\"text\":\"sneaked past\"}");
		g_autofree gchar *sent = raw_ask(&raw, 3, "chat.send", "{\"room\":\"" E2_ROOM "\",\"event\":{\"kind\":"
		                                 "\"text\",\"txn_id\":\"t1\",\"body\":\"sneaked past\"}}");
		g_autofree gchar *wrong = raw_ask(&raw, 4, "chat.accept_unverified",
		                                  "{\"room\":\"" E2_ROOM "\",\"unverified\":\"something else\"}");
		LatticeChatController *here = lattice_app_get_chat_controller(side.app, E2_ROOM);
		g_autofree gchar *reads_the_same = g_strdup_printf("{\"room\":\"" E2_ROOM "\",\"unverified\":\"%s\","
		                                                   "\"unverified_key\":\"0123\"}",
		                                                   lattice_chat_controller_get_unverified(here));
		/* the right words, for other sessions */
		g_autofree gchar *others = raw_ask(&raw, 5, "chat.accept_unverified", reads_the_same);

		g_assert_nonnull(strstr(plain, "not verified"));
		g_assert_nonnull(strstr(sent, "\"error\""));
		g_assert_nonnull(strstr(sent, "not verified"));
		g_assert_nonnull(strstr(wrong, "\"error\""));
		g_assert_nonnull(strstr(others, "\"error\""));
	}
	g_assert_cmpuint(th_count_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/" E2_ROOM "/send/"), ==, 0);
	raw_close(&raw);

	/* a real client: its own gate asks, the user agrees, it is sent */
	client_init(&c, &side, "test");
	TH_WAIT_UNTIL((controller = lattice_app_get_chat_controller(c.app, E2_ROOM)) != NULL);
	/* encrypted from the first look: the room list says so before the
	 * daemon tells the rest (what plays, and what AI may see, goes by it) */
	g_assert_nonnull(lattice_app_get_room(c.app, E2_ROOM));
	g_assert_true(lattice_room_get_encrypted(lattice_app_get_room(c.app, E2_ROOM)));
	TH_WAIT_UNTIL(lattice_chat_controller_get_unverified(controller) != NULL);
	g_assert_true(lattice_chat_controller_get_encrypted(controller));
	g_assert_false(lattice_chat_controller_send_text(controller, "asked first", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	{
		g_autofree gchar *asked = g_strdup(lattice_chat_controller_get_unverified_key(controller));

		/* the daemon's name for them, not their description */
		g_assert_cmpstr(asked, !=, lattice_chat_controller_get_unverified(controller));
		g_assert_true(lattice_chat_controller_accept_unverified_seen(controller, asked));
	}
	g_assert_true(lattice_chat_controller_send_text(controller, "asked first", NULL, &error));
	g_assert_no_error(error);
	timeline = lattice_app_get_timeline(c.app, E2_ROOM);
	TH_WAIT_UNTIL((item = find_body(timeline, "asked first", NULL)) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT);
	/* the server's copy came back through sync: marked as the daemon has it */
	TH_WAIT_UNTIL((item = find_body(timeline, "asked first", NULL)) != NULL &&
	              lattice_timeline_item_get_encrypted(item));
	TH_WAIT_UNTIL(same_rows(timeline, lattice_account_get_timeline(alice, E2_ROOM)));
	{
		const MockRequest *put = th_last_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/" E2_ROOM "/send/");

		g_assert_true(put != NULL && strstr(put->body, "asked first") == NULL);
	}

	client_clear(&c);
	g_clear_object(&alice);
	lattice_account_manager_stop_all(bob_manager);
	side_clear(&side);
	g_clear_object(&bob);
	g_clear_object(&bob_manager);
	e2_server_free(server);
}

/* ── encryption settings ─────────────────────────────────────────────── */

static void
on_requested(
	LatticeSecurityCenter      *center,
	LatticeVerificationSession *session,
	gpointer                    user_data
){
	(void)center;
	g_set_object((LatticeVerificationSession **)user_data, session);
}

/* Bob and the daemon's alice, both signed in, in one encrypted room. */
static LatticeAccount *
e2_sign_in(
	LatticeAccountManager *manager,
	E2Server              *server,
	const gchar           *user,
	const gchar           *password
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	LatticeAccount *account = lattice_account_manager_new_account(manager, th_url(server->th), &error);

	g_assert_no_error(error);
	lattice_account_login_password_async(account, user, password, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	return account;
}

static gboolean
bob_verified(
	LatticeSecurityCenter *security
){
	GListModel *devices = lattice_security_center_get_devices(security, TH_BOB);
	g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, 0);

	return device != NULL && lattice_device_get_verified(device);
}

/* Recovery, the sessions, verifying, blocking: all from a client, while
 * another one and a bare program watch. */
static void
test_security(void)
{
	static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };
	Side side;
	Client one;
	Client two;
	Raw raw;
	E2Server *server = e2_server_new();
	g_autoptr(LatticeConfig) bob_config = th_config_new();
	g_autoptr(MatrixSecretStoreMemory) bob_secrets = matrix_secret_store_memory_new();
	g_autofree gchar *bob_dir = th_fresh_dir();
	g_autoptr(LatticeAccountManager) bob_manager = lattice_account_manager_new(bob_config);
	g_autoptr(LatticeAccount) alice = NULL;
	g_autoptr(LatticeAccount) bob = NULL;
	g_autoptr(LatticeVerificationSession) outgoing = NULL;
	g_autoptr(LatticeVerificationSession) incoming = NULL;
	g_autoptr(LatticeVerificationSession) seen = NULL;
	g_autoptr(TestPrompt) prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	g_autoptr(GError) error = NULL;
	LatticeSecurityCenter *a;
	LatticeSecurityCenter *b;
	LatticeSecurityCenter *real;
	GAsyncResult *result = NULL;
	gchar *key;
	guint i;

	e2_create_room(server, E2_ROOM, both);
	lattice_account_manager_set_data_dir(bob_manager, bob_dir);
	lattice_account_manager_set_secret_store(bob_manager, G_OBJECT(bob_secrets), NULL);
	bob = e2_sign_in(bob_manager, server, "bob", "battery staple");
	side_init(&side, server->th);
	alice = e2_sign_in(manager_of(side.app), server, "alice", "correct horse");
	real = lattice_account_get_security(alice);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(real) == LATTICE_CROSS_SIGNING_NOT_SET_UP);

	client_init(&one, &side, "one");
	client_init(&two, &side, "two");
	raw_open(&raw, &side);
	g_free(raw_ask(&raw, 1, "hello", "{\"protocol\":1,\"name\":\"raw\"}"));
	prompt->answer = "correct horse";
	lattice_account_manager_set_secret_prompt(manager_of(one.app), LATTICE_SECRET_PROMPT(prompt));
	a = lattice_account_get_security(lattice_account_manager_get_active(manager_of(one.app)));
	b = lattice_account_get_security(lattice_account_manager_get_active(manager_of(two.app)));
	TH_WAIT_UNTIL(lattice_security_center_get_crypto_state(a) == LATTICE_CRYPTO_STATE_READY);
	g_assert_true(lattice_security_center_needs_setup(a));
	g_assert_cmpstr(lattice_security_center_get_fingerprint(a), ==, lattice_security_center_get_fingerprint(real));
	g_assert_cmpstr(lattice_security_center_get_device_id(a), ==, lattice_security_center_get_device_id(real));

	/* the password is asked for in the client that needs it, nowhere else,
	 * and its user can say no */
	{
		g_autoptr(TestPrompt) other = g_object_new(TEST_TYPE_PROMPT, NULL);

		other->answer = "correct horse";
		lattice_account_manager_set_secret_prompt(manager_of(two.app), LATTICE_SECRET_PROMPT(other));
		prompt->answer = NULL;
		lattice_security_center_setup_recovery_async(a, NULL, FALSE, NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_null(lattice_security_center_setup_recovery_finish(a, result, &error));
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
		g_clear_error(&error);
		g_clear_object(&result);
		g_assert_cmpuint(prompt->asked, ==, 1);
		g_assert_cmpuint(other->asked, ==, 0);
		TH_WAIT_UNTIL(!lattice_security_center_get_busy(a) && !lattice_security_center_get_busy(b));
		prompt->answer = "correct horse";
		prompt->asked = 0;
	}

	/* recovery: the password is asked for in the client, the key comes to it */
	lattice_security_center_setup_recovery_async(a, NULL, FALSE, NULL, mock_store_result, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(a, result, &error);
	g_assert_no_error(error);
	g_assert_nonnull(key);
	g_clear_object(&result);
	g_assert_cmpuint(prompt->asked, ==, 1);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(a) == LATTICE_CROSS_SIGNING_TRUSTED &&
	              lattice_security_center_get_key_backup(b) == LATTICE_KEY_BACKUP_ENABLED &&
	              lattice_security_center_get_has_secret_storage(b));
	/* and to nobody else */
	{
		GList *l;

		g_assert_cmpuint(g_queue_get_length(&raw.lines), >, 0);
		for (l = raw.lines.head; l != NULL; l = l->next)
		{
			g_assert_null(strstr(l->data, key));
			g_assert_null(strstr(l->data, "correct horse"));
		}
	}
	/* it opens what it was made for */
	lattice_security_center_unlock_async(b, key, FALSE, NULL, mock_store_result, &result);
	mock_await(&result);
	lattice_security_center_finish(b, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	lattice_security_center_unlock_async(b, "EsTc 1234 5678 9abc", FALSE, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_security_center_finish(b, result, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_clear_object(&result);
	lattice_secret_free(key);

	/* the sessions of a user, asked for once and followed */
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(a, TH_BOB)) == 1 &&
	              g_list_model_get_n_items(lattice_security_center_get_devices(b, TH_BOB)) == 1);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(a, NULL)) >= 1);
	g_assert_false(bob_verified(a));

	/* verifying bob from one client, with the other looking on */
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(lattice_account_get_security(bob),
	                                                                           TH_ALICE)) == 1);
	g_signal_connect(lattice_account_get_security(bob), "verification-requested", G_CALLBACK(on_requested),
	                 &incoming);
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(lattice_security_center_get_devices(a, TH_BOB), 0);

		outgoing = lattice_security_center_verify_device(a, TH_BOB, lattice_device_get_device_id(device), &error);
	}
	g_assert_no_error(error);
	g_assert_cmpint(lattice_verification_session_get_state(outgoing), ==, LATTICE_VERIFICATION_STATE_REQUESTED);
	TH_WAIT_UNTIL(incoming != NULL);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_sessions(b)) == 1);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_security_center_get_sessions(a)), ==, 1);
	g_assert_true(lattice_verification_session_accept(incoming, &error));
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_READY);
	g_assert_true(lattice_verification_session_start_sas(outgoing, &error));
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED);
	{
		g_auto(GStrv) mine = lattice_verification_session_get_emoji(outgoing);
		g_auto(GStrv) theirs = lattice_verification_session_get_emoji(incoming);
		guint x[3];
		guint y[3];

		g_assert_nonnull(mine);
		g_assert_true(g_strv_equal((const gchar * const *)mine, (const gchar * const *)theirs));
		g_assert_true(lattice_verification_session_get_decimals(outgoing, &x[0], &x[1], &x[2]));
		g_assert_true(lattice_verification_session_get_decimals(incoming, &y[0], &y[1], &y[2]));
		for (i = 0; i < 3; i++)
			g_assert_cmpuint(x[i], ==, y[i]);
	}
	g_assert_true(lattice_verification_session_confirm(outgoing, &error));
	g_assert_true(lattice_verification_session_confirm(incoming, &error));
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_DONE);
	TH_WAIT_UNTIL(bob_verified(a) && bob_verified(b));
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_sessions(b)) == 0);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_security_center_get_sessions(a)), ==, 0);
	TH_WAIT_UNTIL(lattice_security_center_get_user_trust(b, TH_BOB) == LATTICE_TRUST_LEVEL_VERIFIED);

	/* bob asks: both clients hear it, either may answer */
	g_signal_connect(b, "verification-requested", G_CALLBACK(on_requested), &seen);
	g_clear_object(&outgoing);
	outgoing = lattice_security_center_verify_device(lattice_account_get_security(bob), TH_ALICE,
	                                                 lattice_security_center_get_device_id(real), &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(seen != NULL && g_list_model_get_n_items(lattice_security_center_get_sessions(a)) == 1);
	g_assert_true(lattice_verification_session_get_incoming(seen));
	lattice_verification_session_cancel(seen);
	TH_WAIT_UNTIL(lattice_verification_session_is_finished(outgoing));
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_sessions(a)) == 0);
	g_assert_cmpint(lattice_verification_session_get_state(seen), ==, LATTICE_VERIFICATION_STATE_CANCELLED);
	g_assert_false(lattice_verification_session_accept(seen, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* bob's session answers without encryption, as Element does: the daemon
	 * does not take it, and the client is told why nothing goes on */
	{
		const gchar *mine = lattice_security_center_get_device_id(real);
		const gchar *his = lattice_security_center_get_device_id(lattice_account_get_security(bob));
		g_autofree gchar *status = NULL;

		g_clear_object(&seen);
		e2_send_plain_verification(server, TH_BOB, his, TH_ALICE, mine, "plain-daemon", FALSE);
		TH_WAIT_UNTIL(seen != NULL);
		g_assert_true(lattice_verification_session_accept(seen, &error));
		TH_WAIT_UNTIL(lattice_verification_session_get_state(seen) == LATTICE_VERIFICATION_STATE_READY);
		e2_send_plain_verification(server, TH_BOB, his, TH_ALICE, mine, "plain-daemon", TRUE);
		TH_WAIT_UNTIL((g_free(status), status = lattice_verification_session_dup_status_text(seen),
		               strstr(status, "without encryption") != NULL));
		g_assert_cmpint(lattice_verification_session_get_state(seen), ==, LATTICE_VERIFICATION_STATE_READY);
		lattice_verification_session_cancel(seen);
		TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_sessions(a)) == 0);
	}

	/* a session nobody has: the refusal is how the verification ends */
	g_clear_object(&outgoing);
	outgoing = lattice_security_center_verify_device(a, TH_BOB, "NOSUCH", &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_is_finished(outgoing));
	g_assert_nonnull(lattice_verification_session_get_cancel_reason(outgoing));

	/* blocking */
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(lattice_security_center_get_devices(a, TH_BOB), 0);

		g_assert_true(lattice_security_center_block_device(a, TH_BOB, lattice_device_get_device_id(device), TRUE,
		                                                   &error));
		g_assert_false(lattice_security_center_verify_device_manually(a, TH_BOB, lattice_device_get_device_id(device),
		                                                              "not it", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
		g_clear_error(&error);
	}
#define BLOCKED(center) \
	({ g_autoptr(LatticeDevice) d_ = g_list_model_get_item(lattice_security_center_get_devices(center, TH_BOB), 0); \
	   d_ != NULL && lattice_device_get_blocked(d_); })
	TH_WAIT_UNTIL(BLOCKED(b) && BLOCKED(real));

	/* behind a closed lock nothing of this answers */
	g_free(raw_ask(&raw, 2, "client.state", "{\"locked\":true}"));
	{
		g_autofree gchar *refused = raw_ask(&raw, 3, "security.devices", "{\"user_id\":\"" TH_BOB "\"}");
		g_autofree gchar *unknown = NULL;

		g_assert_nonnull(strstr(refused, "locked"));
		g_free(raw_ask(&raw, 4, "client.state", "{\"locked\":false}"));
		unknown = raw_ask(&raw, 5, "security.unlock", "{}");
		g_assert_nonnull(strstr(unknown, "\"error\""));
	}
	raw_close(&raw);
	client_clear(&two);
	client_clear(&one);
	g_clear_object(&alice);
	lattice_account_manager_stop_all(bob_manager);
	side_clear(&side);
	g_clear_object(&bob);
	g_clear_object(&bob_manager);
	e2_server_free(server);
}

/* ── the socket ──────────────────────────────────────────────────────── */

static void
on_stop_requested(
	LatticeDaemon *daemon,
	gboolean       restart,
	gpointer       user_data
){
	(void)daemon;
	*(gint *)user_data = restart;
}

static void
test_socket(void)
{
	Side side;
	Raw raw;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *parent = NULL;
	struct stat info;

	side_init(&side, th);
	real = side_alice(&side);
	path = g_strdup(lattice_daemon_get_socket_path(side.daemon));
	parent = g_path_get_dirname(path);
	g_assert_cmpint(g_stat(path, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);
	g_assert_cmpint(g_stat(parent, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0700);

	raw_open(&raw, &side);
	{
		g_autofree gchar *early = raw_ask(&raw, 1, "chat.text", "{\"room\":\"" ROOM "\",\"text\":\"x\"}");
		g_autofree gchar *status = raw_ask(&raw, 2, "daemon.status", "{}");
		g_autofree gchar *other = raw_ask(&raw, 3, "hello", "{\"protocol\":99}");
		g_autofree gchar *hello = raw_ask(&raw, 4, "hello", "{\"protocol\":1,\"name\":\"raw\"}");
		g_autofree gchar *unknown = raw_ask(&raw, 5, "no.such", "{}");
		g_autofree gchar *nobody = raw_ask(&raw, 6, "timeline.open", "{\"account\":\"@eve:x\",\"room\":\"" ROOM "\"}");
		g_autofree gchar *nowhere = raw_ask(&raw, 7, "timeline.open", "{\"room\":\"!eve:x\"}");
		g_autofree gchar *types = raw_ask(&raw, 8, "timeline.open", "{\"room\":[1,{}]}");
		g_autofree gchar *file = raw_ask(&raw, 9, "chat.attach", "{\"room\":\"" ROOM "\",\"path\":\"../x\"}");
		g_autofree gchar *open = NULL;

		g_assert_nonnull(strstr(early, "hello first"));
		g_assert_nonnull(strstr(status, "\"clients\":[]"));
		g_assert_nonnull(strstr(other, "another protocol"));
		g_assert_nonnull(strstr(hello, TH_ALICE));
		g_assert_nonnull(strstr(unknown, "no such method"));
		g_assert_nonnull(strstr(nobody, "no such account"));
		g_assert_nonnull(strstr(nowhere, "\"error\""));
		g_assert_nonnull(strstr(types, "\"error\""));
		g_assert_nonnull(strstr(file, "absolute path"));
		/* the account may be left out */
		open = raw_ask(&raw, 10, "timeline.open", "{\"room\":\"" ROOM "\"}");
		g_assert_nonnull(strstr(open, "\"result\""));
		g_free(raw_ask(&raw, 11, "members.open", "{\"room\":\"" ROOM "\"}"));
		g_free(raw_ask(&raw, 12, "room.open", "{\"room\":\"" ROOM "\"}"));
		g_free(raw_ask(&raw, 13, "emotes.compare", "{\"room\":\"" ROOM "\"}"));
		g_free(raw_ask(&raw, 14, "emotes.share", "{\"room\":\"" ROOM "\",\"shortcodes\":[1,{}]}"));
		g_free(raw_ask(&raw, 15, "emotes.remove_doubled", "{\"room\":\"" ROOM "\"}"));
	}
	TH_WAIT_UNTIL(strstr(raw.seen->str, "timeline.changes") != NULL && strstr(raw.seen->str, "rooms.changed") != NULL);
	/* whatever it asked for, no token and no key came */
	g_assert_null(strstr(raw.seen->str, TH_ALICE_TOKEN));
	g_assert_null(strstr(raw.seen->str, "access_token"));
	g_assert_null(strstr(raw.seen->str, "store-key"));
	raw_close(&raw);

	/* what is no message ends that connection and only that */
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*no message*");
	raw_open(&raw, &side);
	raw_write(&raw, "GET / HTTP/1.1\r\n\r\n");
	TH_WAIT_UNTIL(raw.closed);
	raw_close(&raw);
	g_test_assert_expected_messages();
	raw_open(&raw, &side);
	g_free(raw_ask(&raw, 1, "daemon.status", "{}"));
	raw_close(&raw);

	/* its socket is taken away: it cannot be reached, and asks to end */
	{
		gint asked = -1;

		g_signal_connect(side.daemon, "stop-requested", G_CALLBACK(on_stop_requested), &asked);
		g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*was removed; stopping*");
		g_assert_cmpint(g_unlink(path), ==, 0);
		TH_WAIT_UNTIL(asked != -1);
		g_test_assert_expected_messages();
		g_assert_cmpint(asked, ==, FALSE);
	}
	g_clear_object(&real);
	side_stop(&side);
	/* it takes its socket along */
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	side_clear(&side);
	th_server_free(th);
}

/* No daemon, and a lattice without one on the store. */
static void
test_attach_refused(void)
{
	static const gchar *const no_program[] = { "/nonexistent/lattice", "daemon", "run", NULL };
	g_autofree gchar *dir = th_fresh_dir();
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeInstance) other = lattice_instance_new(dir);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *status = NULL;

	lattice_account_manager_set_data_dir(manager_of(app), dir);
	g_assert_null(lattice_daemon_client_attach(app, "test", LATTICE_DAEMON_CLIENT_NONE, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_null(lattice_daemon_client_attach(app, "test", LATTICE_DAEMON_CLIENT_START, no_program, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	/* the store is taken: said, not waited for until the end */
	g_assert_true(lattice_instance_lock(other, 0, NULL));
	g_assert_null(lattice_daemon_client_attach(app, "test", LATTICE_DAEMON_CLIENT_START, no_program, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	g_assert_null(lattice_app_get_daemon_client(app));
	status = lattice_daemon_client_call_sync(dir, "daemon.status", NULL, &error);
	g_assert_null(status);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
}

static void
on_show_window(
	LatticeDaemonClient *client,
	const gchar         *account_id,
	const gchar         *room_id,
	const gchar         *token,
	gpointer             user_data
){
	gchar **shown = user_data;

	(void)client;
	g_free(*shown);
	*shown = g_strdup_printf("%s|%s|%s", account_id, room_id, token);
}

static void
on_open_window(
	LatticeDaemon *daemon,
	const gchar   *token,
	gpointer       user_data
){
	(void)daemon;
	(void)token;
	(*(guint *)user_data)++;
}

/* A click on the icon or a notification finds a window, or asks for one. */
static void
test_present(void)
{
	Side side;
	Client c;
	ThServer *th = th_server_new(FALSE);
	g_autofree gchar *shown = NULL;
	guint asked = 0;

	side_init(&side, th);
	g_signal_connect(side.daemon, "open-window", G_CALLBACK(on_open_window), &asked);
	lattice_daemon_present(side.daemon, TH_ALICE, ROOM, "token");
	g_assert_cmpuint(asked, ==, 1);
	/* the window that was started for it shows the room */
	client_start(&c, &side, "gtk4");
	g_signal_connect(c.client, "show-window", G_CALLBACK(on_show_window), &shown);
	client_load(&c);
	TH_WAIT_UNTIL(shown != NULL);
	g_assert_cmpstr(shown, ==, TH_ALICE "|" ROOM "|(null)");
	g_clear_pointer(&shown, g_free);
	lattice_daemon_present(side.daemon, NULL, NULL, "again");
	TH_WAIT_UNTIL(shown != NULL);
	g_assert_cmpstr(shown, ==, "(null)|(null)|again");
	g_assert_cmpuint(asked, ==, 1);
	client_clear(&c);
	side_clear(&side);
	th_server_free(th);
}

static void
on_plugin_text(
	LatticeApp  *app,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *text,
	gpointer     user_data
){
	GString *seen = user_data;

	(void)app;
	g_string_append_printf(seen, "%s|%s|%s;", plugin_id, title, text);
}

/* Text of a plugin whose timer ran in the daemon: to one client, and kept
 * until there is one. */
static void
test_plugin_text(void)
{
	static const gchar manifest[] =
		"id: show-test\nname: Show\nversion: \"1.0.0\"\ndescription: For the test\nruntime: lua\nentry: main.lua\n"
		"capabilities:\n  - commands\nhooks:\n  - command\n";
	static const gchar script[] =
		"lattice.register_command('digest', 'x')\n"
		"function on_command(ev) lattice.show('Digest', ev.args) end\n";
	Side side;
	Client one;
	Client two;
	ThServer *th;
	g_autofree gchar *plugins = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *lua = NULL;
	g_autoptr(GString) first = g_string_new(NULL);
	g_autoptr(GString) second = g_string_new(NULL);
	g_autoptr(GError) error = NULL;
	const gchar *path[] = { NULL, NULL };
	LatticePluginManager *manager;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	th = th_server_new(FALSE);
	plugins = th_fresh_dir();
	dir = g_build_filename(plugins, "show-test", NULL);
	yaml = g_build_filename(dir, "plugin.yaml", NULL);
	lua = g_build_filename(dir, "main.lua", NULL);
	path[0] = plugins;
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(yaml, manifest, -1, NULL));
	g_assert_true(g_file_set_contents(lua, script, -1, NULL));
	side_init(&side, th);
	manager = lattice_app_get_plugins(side.app);
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_reload(manager);
	g_assert_true(lattice_plugin_manager_approve(manager, lattice_plugin_manager_lookup(manager, "show-test"), &error));
	g_assert_no_error(error);
	lattice_plugin_manager_reload(manager);

	/* nobody there: the newest waits */
	g_assert_true(lattice_plugin_manager_run_command(manager, ROOM, "/digest old", NULL, &error));
	g_assert_true(lattice_plugin_manager_run_command(manager, ROOM, "/digest new", NULL, &error));
	g_assert_no_error(error);
	client_start(&one, &side, "gtk4");
	g_signal_connect(one.app, "plugin-show", G_CALLBACK(on_plugin_text), first);
	client_load(&one);
	TH_WAIT_UNTIL(first->len > 0);
	g_assert_cmpstr(first->str, ==, "show-test|Digest|new;");
	g_string_truncate(first, 0);

	/* two there: one of them, once */
	client_start(&two, &side, "tui");
	g_signal_connect(two.app, "plugin-show", G_CALLBACK(on_plugin_text), second);
	client_load(&two);
	th_spin(50);
	g_assert_true(lattice_plugin_manager_run_command(manager, ROOM, "/digest third", NULL, &error));
	TH_WAIT_UNTIL(first->len + second->len > 0);
	th_spin(50);
	g_assert_cmpuint(first->len + second->len, ==, strlen("show-test|Digest|third;"));
	client_clear(&two);
	client_clear(&one);
	side_clear(&side);
	th_server_free(th);
}

static void
passphrase_side_start(
	Side *side
){
	g_autoptr(GError) error = NULL;

	side->config = th_config_new();
	g_assert_true(lattice_config_set_string(side->config, "security.secret_backend", "passphrase", &error));
	side->app = lattice_app_new(side->config);
	lattice_account_manager_set_data_dir(manager_of(side->app), side->dir);
	side->daemon = lattice_daemon_new(side->app);
	g_assert_true(lattice_daemon_start(side->daemon, &error));
	g_assert_no_error(error);
}

/* The passphrase store is the daemon's; its clients are where it asks. */
static void
test_passphrase(void)
{
	Side side;
	Client c;
	Client second;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(TestPrompt) prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	g_autoptr(TestPrompt) other = g_object_new(TEST_TYPE_PROMPT, NULL);
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	memset(&side, 0, sizeof side);
	side.th = th;
	side.secrets = G_OBJECT(matrix_secret_store_memory_new());
	side.dir = th_fresh_dir();
	passphrase_side_start(&side);
	prompt->answer = "open sesame";
	client_start(&c, &side, "test");
	lattice_account_manager_set_secret_prompt(manager_of(c.app), LATTICE_SECRET_PROMPT(prompt));
	client_load(&c);
	g_assert_cmpuint(prompt->asked, ==, 0);
	account = lattice_account_manager_new_account(manager_of(c.app), th_url(th), &error);
	lattice_account_login_password_async(account, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(account, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpuint(prompt->asked, ==, 1);
	g_clear_object(&account);
	client_clear(&c);
	side_stop(&side);

	/* the next start needs it: the daemon waits until a client can ask.
	 * The first one's user is away, the second one's answers, and the
	 * first one's question goes */
	passphrase_side_start(&side);
	prompt->answer = NULL;
	prompt->wait = TRUE;
	client_start(&c, &side, "first");
	lattice_account_manager_set_secret_prompt(manager_of(c.app), LATTICE_SECRET_PROMPT(prompt));
	lattice_account_manager_load_async(manager_of(c.app), NULL, mock_store_result, &result);
	TH_WAIT_UNTIL(prompt->asked == 2);
	th_spin(50);
	g_assert_null(result);
	other->answer = "open sesame";
	client_start(&second, &side, "second");
	lattice_account_manager_set_secret_prompt(manager_of(second.app), LATTICE_SECRET_PROMPT(other));
	client_load(&second);
	g_assert_cmpuint(other->asked, ==, 1);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(manager_of(c.app), result, &error));
	g_clear_object(&result);
	g_assert_true(lattice_account_get_signed_in(lattice_app_get_active_account(c.app)));
	g_assert_true(lattice_account_get_signed_in(lattice_app_get_active_account(second.app)));
	g_assert_cmpuint(prompt->dropped, ==, 1);

	/* the app lock with this passphrase: a client that comes later was
	 * never asked for it, so it starts locked and opens with it */
	{
		Client locked;
		LatticeAppLock *lock;

		locked.config = th_config_new();
		g_assert_true(lattice_config_set_string(locked.config, "security.secret_backend", "passphrase", &error));
		g_assert_true(lattice_config_set_boolean(locked.config, "security.app_lock", TRUE, &error));
		g_assert_no_error(error);
		locked.app = lattice_app_new(locked.config);
		lattice_account_manager_set_data_dir(manager_of(locked.app), side.dir);
		lock = lattice_app_get_app_lock(locked.app);
		g_assert_false(lattice_app_lock_get_locked(lock));
		locked.client = lattice_daemon_client_attach(locked.app, "locked", LATTICE_DAEMON_CLIENT_NONE, NULL, &error);
		g_assert_no_error(error);
		g_assert_true(lattice_app_lock_get_locked(lock));
		client_load(&locked);
		g_assert_true(lattice_app_lock_get_locked(lock));
		g_assert_cmpint(lattice_app_lock_get_method(lock), ==, LATTICE_APP_LOCK_METHOD_PASSPHRASE);
		lattice_app_lock_unlock_async(lock, "wrong", NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_false(lattice_app_lock_unlock_finish(lock, result, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
		g_clear_error(&error);
		g_clear_object(&result);
		lattice_app_lock_unlock_async(lock, "open sesame", NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_true(lattice_app_lock_unlock_finish(lock, result, &error));
		g_assert_no_error(error);
		g_clear_object(&result);
		g_assert_false(lattice_app_lock_get_locked(lock));
		client_clear(&locked);
	}

	/* the secrets a client uses itself go through the daemon; nothing of
	 * an account does */
	{
		Raw raw;
		g_autofree gchar *stored = NULL;
		g_autofree gchar *found = NULL;
		g_autofree gchar *none = NULL;
		g_autofree gchar *session = NULL;

		raw_open(&raw, &side);
		g_free(raw_ask(&raw, 1, "hello", "{\"protocol\":1,\"name\":\"raw\"}"));
		stored = raw_ask(&raw, 2, "secrets.store", "{\"owner\":\"lattice-ai\",\"name\":\"x\",\"value\":\"a2V5\"}");
		g_assert_null(strstr(stored, "\"error\""));
		found = raw_ask(&raw, 3, "secrets.lookup", "{\"owner\":\"lattice-ai\",\"name\":\"x\"}");
		g_assert_nonnull(strstr(found, "a2V5"));
		none = raw_ask(&raw, 4, "secrets.lookup", "{\"owner\":\"lattice-ai\",\"name\":\"y\"}");
		g_assert_null(strstr(none, "\"error\""));
		g_assert_null(strstr(none, "value"));
		session = raw_ask(&raw, 5, "secrets.lookup", "{\"owner\":\"" TH_ALICE "\",\"name\":\"session\"}");
		g_assert_nonnull(strstr(session, "\"error\""));
		raw_close(&raw);
	}
	client_clear(&c);
	client_clear(&second);
	side_clear(&side);
	th_server_free(th);
}

/* The settings file is everybody's: the daemon follows what a client saves. */
static void
test_settings_followed(void)
{
	Side side;
	ThServer *th = th_server_new(FALSE);
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;

	memset(&side, 0, sizeof side);
	side.th = th;
	side.secrets = G_OBJECT(matrix_secret_store_memory_new());
	side.dir = th_fresh_dir();
	path = g_build_filename(side.dir, "config.yaml", NULL);
	side.config = th_config_new();
	lattice_config_set_save_path(side.config, path);
	g_assert_true(lattice_config_save(side.config, &error));
	side.app = lattice_app_new(side.config);
	lattice_account_manager_set_data_dir(manager_of(side.app), side.dir);
	g_assert_true(lattice_account_manager_set_secret_store(manager_of(side.app), side.secrets, &error));
	side.daemon = lattice_daemon_new(side.app);
	g_assert_true(lattice_daemon_start(side.daemon, &error));
	g_assert_false(lattice_config_get_boolean(side.config, "notifications.show_content"));
	{
		g_autoptr(LatticeConfig) client = lattice_config_new_from_file(path, &error);

		g_assert_no_error(error);
		g_assert_true(lattice_config_set_boolean(client, "notifications.show_content", TRUE, &error));
		g_assert_true(lattice_config_save(client, &error));
	}
	TH_WAIT_UNTIL(lattice_config_get_boolean(side.config, "notifications.show_content"));
	/* a broken file changes nothing */
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*not read again*");
	g_assert_true(g_file_set_contents(path, "notifications: [", -1, NULL));
	th_spin(900);
	g_test_assert_expected_messages();
	g_assert_true(lattice_config_get_boolean(side.config, "notifications.show_content"));
	side_clear(&side);
	th_server_free(th);
}

/* ── what the daemon runs for a client without the library ───────────── */

/* The answer to @method, which has to have worked and to say @has. */
static void
raw_says(
	Raw         *raw,
	guint       *id,
	const gchar *method,
	const gchar *params,
	const gchar *has
){
	g_autofree gchar *line = raw_ask(raw, ++*id, method, params);

	if (strstr(line, "\"error\":{") != NULL || (has != NULL && strstr(line, has) == NULL))
		g_error("%s %s: wanted %s, got %s", method, params, has != NULL ? has : "an answer", line);
}

static void
raw_refuses(
	Raw         *raw,
	guint       *id,
	const gchar *method,
	const gchar *params,
	const gchar *has
){
	g_autofree gchar *line = raw_ask(raw, ++*id, method, params);

	if (strstr(line, "\"error\":{") == NULL || (has != NULL && strstr(line, has) == NULL))
		g_error("%s %s: wanted the refusal %s, got %s", method, params, has != NULL ? has : "", line);
}

/* An event @method that says @has came, or comes. */
static void
raw_hears(
	Raw         *raw,
	const gchar *method,
	const gchar *has
){
	g_autofree gchar *mark = g_strdup_printf("\"method\":\"%s\"", method);
	gint64 deadline = g_get_monotonic_time() + TH_WAIT_US;

	for (;;)
	{
		g_auto(GStrv) lines = g_strsplit(raw->seen->str, "\n", -1);
		guint i;

		for (i = 0; lines[i] != NULL; i++)
			if (strstr(lines[i], mark) != NULL && strstr(lines[i], has) != NULL)
				return;
		if (g_get_monotonic_time() > deadline)
			g_error("no %s with %s", method, has);
		g_main_context_iteration(NULL, TRUE);
	}
}

#define HOST_SYNC(batch, events) \
	"{\"next_batch\":\"" batch "\",\"rooms\":{\"join\":{\"" ROOM "\":{\"timeline\":{\"events\":[" events \
	"],\"limited\":false}}}}}"
#define HOST_START(id, ts, game) \
	"{\"type\":\"org.lattice.game.start\",\"event_id\":\"" id "\",\"sender\":\"" TH_ALICE "\"," \
	"\"origin_server_ts\":" ts ",\"content\":{\"body\":\"Started a game.\",\"game\":\"" game "\"," \
	"\"version\":1,\"players\":[\"" TH_ALICE "\",\"" TH_BOB "\"]}}"
#define HOST_ACTION(id, sender, ts, target, fields) \
	"{\"type\":\"org.lattice.game.action\",\"event_id\":\"" id "\",\"sender\":\"" sender "\"," \
	"\"origin_server_ts\":" ts ",\"content\":{\"body\":\"move\",\"m.relates_to\":{\"rel_type\":" \
	"\"m.reference\",\"event_id\":\"" target "\"}," fields "}}"
#define HOST_GAME(id) "{\"room\":\"" ROOM "\",\"event_id\":\"" id "\"}"

static void
test_host_games(void)
{
	Side side;
	Raw raw;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	guint id = 1;

	side_init(&side, th);
	real = side_alice(&side);
	raw_open(&raw, &side);
	raw_refuses(&raw, &id, "play.open", HOST_GAME("$chess"), "hello");
	raw_says(&raw, &id, "hello", "{\"protocol\":1,\"name\":\"raw\"}", NULL);
	raw_refuses(&raw, &id, "play.open", HOST_GAME("$chess"), "no such game");
	th_push_sync(th, TH_ALICE_TOKEN,
	             HOST_SYNC("h1", HOST_START("$chess", "90000000000001", "chess") ","
	                       HOST_ACTION("$cj", TH_BOB, "90000000000002", "$chess", "\"action\":\"join\"") ","
	                       HOST_START("$sea", "90000000000003", "battleship") ","
	                       HOST_ACTION("$sj", TH_BOB, "90000000000004", "$sea", "\"action\":\"join\"") ","
	                       HOST_START("$cards", "90000000000005", "poker")));
	TH_WAIT_UNTIL(lattice_timeline_model_lookup_game(lattice_account_get_timeline(real, ROOM), "$cards") != NULL);
	th_spin(20);

	/* a message that failed goes again when asked to, from here too */
	{
		LatticeTimelineModel *timeline = lattice_account_get_timeline(real, ROOM);
		LatticeTimelineItem *item;
		g_autofree gchar *params = NULL;

		th->fail_sends = 1;
		raw_says(&raw, &id, "chat.text", "{\"room\":\"" ROOM "\",\"text\":\"once more\"}", NULL);
		TH_WAIT_UNTIL((item = find_body(timeline, "once more", NULL)) != NULL &&
		              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED);
		raw_refuses(&raw, &id, "chat.retry", "{\"room\":\"" ROOM "\",\"txn_id\":\"none\"}", "no failed");
		params = g_strdup_printf("{\"room\":\"" ROOM "\",\"txn_id\":\"%s\"}",
		                         lattice_timeline_item_get_txn_id(item));
		raw_says(&raw, &id, "chat.retry", params, NULL);
		TH_WAIT_UNTIL((item = find_body(timeline, "once more", NULL)) != NULL &&
		              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT);
	}

	/* chess: the board, whose turn, and only what the rules allow */
	raw_says(&raw, &id, "play.open", HOST_GAME("$chess"), "\"own_turn\":true");
	raw_says(&raw, &id, "play.open", HOST_GAME("$chess"), "\"e2e4\"");
	raw_refuses(&raw, &id, "play.act",
	            "{\"room\":\"" ROOM "\",\"event_id\":\"$chess\",\"action\":\"move\",\"text\":\"e2e5\"}", NULL);
	raw_refuses(&raw, &id, "play.act",
	            "{\"room\":\"" ROOM "\",\"event_id\":\"$chess\",\"action\":\"fire\",\"number\":3}", "not possible");
	raw_says(&raw, &id, "play.act",
	         "{\"room\":\"" ROOM "\",\"event_id\":\"$chess\",\"action\":\"move\",\"text\":\"e2e4\"}", NULL);
	TH_WAIT_UNTIL(th_last_prefix(th, "PUT", "/_matrix/client/v3/rooms/" ROOM "/send/org.lattice.game.action") != NULL);
	th_push_sync(th, TH_ALICE_TOKEN,
	             HOST_SYNC("h2", HOST_ACTION("$c1", TH_ALICE, "90000000000010", "$chess",
	                                         "\"action\":\"move\",\"move\":\"e2e4\"")));
	raw_hears(&raw, "play.changed", "\"last_move\":\"e2e4\"");

	/* a fleet: a layout to look at, then placed */
	raw_says(&raw, &id, "play.layout", "{}", "\"ships\"");
	raw_says(&raw, &id, "play.open", HOST_GAME("$sea"), "\"needs_layout\":true");
	raw_refuses(&raw, &id, "play.act",
	            "{\"room\":\"" ROOM "\",\"event_id\":\"$sea\",\"action\":\"place\",\"text\":\"nonsense\"}", NULL);
	raw_refuses(&raw, &id, "play.act",
	            "{\"room\":\"" ROOM "\",\"event_id\":\"$sea\",\"action\":\"fire\",\"number\":100}", "not possible");
	{
		g_autofree gchar *layout = lattice_battleship_layout_random(NULL);
		g_autofree gchar *params = g_strdup_printf("{\"room\":\"" ROOM "\",\"event_id\":\"$sea\",\"action\":"
		                                           "\"place\",\"text\":\"%s\"}", layout);

		raw_says(&raw, &id, "play.act", params, NULL);
	}

	/* cards: nothing to do before everybody joined */
	raw_says(&raw, &id, "play.open", HOST_GAME("$cards"), "\"seats\"");
	raw_refuses(&raw, &id, "play.act",
	            "{\"room\":\"" ROOM "\",\"event_id\":\"$cards\",\"action\":\"raise\",\"number\":50}", "not possible");
	raw_says(&raw, &id, "play.close", HOST_GAME("$chess"), NULL);
	raw_says(&raw, &id, "play.close", HOST_GAME("$chess"), NULL);

	/* behind the lock there is none of it */
	raw_says(&raw, &id, "client.state", "{\"locked\":true}", NULL);
	raw_refuses(&raw, &id, "play.open", HOST_GAME("$sea"), "locked");
	raw_refuses(&raw, &id, "config.list", "{}", "locked");
	raw_close(&raw);
	th_spin(20);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/* A daemon that keeps no search index tells of a sync all the same: an edit
 * an earlier run could not send waits for one. */
static void
test_synced_without_index(void)
{
	Side side;
	Raw raw;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAccount) real = NULL;
	guint id = 0;

	side_init(&side, th);
	g_assert_true(lattice_config_set_boolean(lattice_app_get_config(side.app), "search.enabled", FALSE, &error));
	g_assert_no_error(error);
	real = side_alice(&side);
	raw_open(&raw, &side);
	raw_says(&raw, &id, "hello", "{\"protocol\":1,\"name\":\"raw\"}", NULL);
	th_push_sync(th, TH_ALICE_TOKEN, "{\"next_batch\":\"quiet\"}");
	raw_hears(&raw, "account.synced", TH_ALICE);
	g_assert_null(strstr(raw.seen->str, "\"account.indexed\""));
	raw_close(&raw);
	th_spin(20);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

static void
test_host_board(void)
{
	Side side;
	Raw raw;
	Raw other;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	LatticeDashboard *dashboard;
	LatticeWidgetInstance *widget;
	g_autofree gchar *params = NULL;
	guint id = 1;

	side_init(&side, th);
	real = side_alice(&side);
	raw_open(&raw, &side);
	raw_open(&other, &side);
	raw_says(&raw, &id, "hello", "{\"protocol\":1,\"name\":\"raw\"}", NULL);
	raw_says(&other, &id, "hello", "{\"protocol\":1,\"name\":\"other\"}", NULL);
	raw_says(&raw, &id, "board.types", "{}", "\"fields\"");
	raw_says(&raw, &id, "board.open", "{}", "\"boards\"");
	raw_says(&raw, &id, "board.new", "{\"name\":\"Mine\"}", NULL);
	raw_hears(&raw, "board.changed", "\"Mine\"");
	raw_says(&raw, &id, "board.pin", "{\"query\":\"messages | limit 3\",\"name\":\"Newest\"}", NULL);
	raw_hears(&raw, "board.changed", "\"Newest\"");
	raw_refuses(&raw, &id, "board.add", "{\"type\":\"no-such-widget\"}", NULL);
	raw_refuses(&raw, &id, "board.refresh", "{\"id\":\"none\"}", "no such widget");

	/* a widget runs while somebody looks at it, and only then */
	dashboard = lattice_app_get_dashboard(side.app);
	widget = lattice_dashboard_pin_query(dashboard, "messages | limit 2", "Second", NULL);
	g_assert_nonnull(widget);
	raw_says(&raw, &id, "board.open", "{}", "\"Second\"");
	raw_says(&other, &id, "board.open", "{}", "\"Second\"");
	g_assert_true(lattice_widget_instance_get_visible(widget));
	raw_hears(&raw, "widget.changed", "\"data\"");
	raw_says(&raw, &id, "board.close", "{}", NULL);
	g_assert_true(lattice_widget_instance_get_visible(widget));
	raw_close(&other);
	TH_WAIT_UNTIL(!lattice_widget_instance_get_visible(widget));
	raw_says(&raw, &id, "board.open", "{}", NULL);
	params = g_strdup_printf("{\"id\":\"%s\",\"title\":\"Renamed\"}", lattice_widget_instance_get_id(widget));
	raw_says(&raw, &id, "board.change", params, NULL);
	raw_hears(&raw, "widget.changed", "\"Renamed\"");
	raw_says(&raw, &id, "board.drop", params, NULL);
	raw_refuses(&raw, &id, "board.drop", params, "no such widget");
	raw_says(&raw, &id, "board.room", "{\"room\":\"" ROOM "\"}", "\"widgets\"");
	raw_says(&raw, &id, "board.types", "{\"room\":\"" ROOM "\"}", "\"lql.query\"");
	raw_says(&raw, &id, "board.add", "{\"room\":\"" ROOM "\",\"type\":\"lql.query\",\"config\":"
	         "{\"query\":\"messages | limit 1\"}}", NULL);
	raw_hears(&raw, "board.room_changed", "messages | limit 1");

	/* an editor of queries */
	raw_says(&raw, &id, "query.describe", "{}", "sender_name");
	raw_says(&raw, &id, "query.complete", "{\"query\":\"messages | filt\",\"cursor\":15}", "\"filter\"");

	/* smart folders */
	raw_says(&raw, &id, "folders.open", "{}", "\"folders\"");
	raw_refuses(&raw, &id, "folders.add", "{\"name\":\"Bad\",\"query\":\"messages | nonsense\"}", NULL);
	raw_says(&raw, &id, "folders.add", "{\"name\":\"Mentions\",\"query\":\"messages | limit 5\"}", NULL);
	raw_hears(&raw, "folders.changed", "\"Mentions\"");
	{
		LatticeSmartFolder *folder = lattice_smart_folders_find(lattice_app_get_smart_folders(side.app), "Mentions");
		g_autofree gchar *which = g_strdup_printf("{\"id\":\"%s\",\"enabled\":true,\"quiet\":true}",
		                                          lattice_smart_folder_get_id(folder));

		raw_says(&raw, &id, "folders.watch", which, NULL);
		/* its row in the daemon's own room list is no room of anybody's */
		th_spin(50);
		g_assert_null(strstr(raw.seen->str, "\"smart-folder\""));
		g_assert_true(lattice_smart_folder_get_watch(folder));
		raw_says(&raw, &id, "folders.seen", which, NULL);
		raw_says(&raw, &id, "folders.remove", which, NULL);
		raw_refuses(&raw, &id, "folders.remove", which, "no such");
	}
	raw_close(&raw);
	th_spin(20);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/* how often @what came to @raw */
static guint
raw_count(
	Raw         *raw,
	const gchar *what
){
	const gchar *p = raw->seen->str;
	guint n = 0;

	while ((p = strstr(p, what)) != NULL)
	{
		p += strlen(what);
		n++;
	}
	return n;
}

/* A plugin's media picker, to a client without the library: it opens, a
 * tab that comes later is told, one that closes says so and is gone. */
static void
test_host_picker(void)
{
	static const gchar manifest[] =
		"id: pick-test\nname: Pick\nversion: \"1.0.0\"\ndescription: For the test\nruntime: lua\nentry: main.lua\n"
		"capabilities:\n  - commands\n  - network\n  - media\n  - choices\nhooks:\n  - command\n  - http_response\n"
		"  - choice\nnetwork:\n  - https://pictures.invalid\n";
	static const gchar script[] =
		"lattice.register_command('pick', 'x')\n"
		"local open\n"
		"function on_http_response(ev) end\n"
		"function on_command(ev)\n"
		"  if ev.args == 'tab' then lattice.media_picker_group(open, 'Tab one') return nil end\n"
		"  if ev.args == 'card' then lattice.choice_add(open, 'Films', 'f1', 'A film', '2021', 'Sand.', '', 'Request')\n"
		"    lattice.media_picker_done(open, 'Films') return nil end\n"
		"  open = lattice.media_picker_open('Pictures')\n"
		"end\n"
		"function on_choice(ev) lattice.choice_update(ev.name, ev.args, ev.body .. ': done') end\n";
	Side side;
	Raw raw;
	ThServer *th;
	g_autoptr(LatticeAccount) real = NULL;
	g_autofree gchar *plugins = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *lua = NULL;
	const gchar *path[] = { NULL, NULL };
	g_autoptr(GError) error = NULL;
	LatticePluginManager *manager;
	guint id = 1;
	guint told;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	th = th_server_new(FALSE);
	plugins = th_fresh_dir();
	dir = g_build_filename(plugins, "pick-test", NULL);
	yaml = g_build_filename(dir, "plugin.yaml", NULL);
	lua = g_build_filename(dir, "main.lua", NULL);
	path[0] = plugins;
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(yaml, manifest, -1, NULL));
	g_assert_true(g_file_set_contents(lua, script, -1, NULL));
	side_init(&side, th);
	real = side_alice(&side);
	manager = lattice_app_get_plugins(side.app);
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_reload(manager);
	g_assert_true(lattice_plugin_manager_approve(manager, lattice_plugin_manager_lookup(manager, "pick-test"), &error));
	g_assert_no_error(error);
	lattice_plugin_manager_reload(manager);
	raw_open(&raw, &side);
	raw_says(&raw, &id, "hello", "{\"protocol\":1,\"name\":\"raw\"}", NULL);
	raw_says(&raw, &id, "plugins.open", "{}", "pick-test");

	g_assert_true(lattice_plugin_manager_run_command(manager, ROOM, "/pick", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(raw_count(&raw, "picker.changed") == 1);
	g_assert_nonnull(strstr(raw.seen->str, "\"pick-1\""));
	g_assert_null(strstr(raw.seen->str, "Tab one"));
	g_assert_true(lattice_plugin_manager_run_command(manager, ROOM, "/pick tab", NULL, &error));
	TH_WAIT_UNTIL(raw_count(&raw, "picker.changed") == 2);
	g_assert_nonnull(strstr(raw.seen->str, "Tab one"));
	g_assert_null(strstr(raw.seen->str, "\"closed\":true"));

	/* a second one closes the first: said, and the first is no more */
	g_assert_true(lattice_plugin_manager_run_command(manager, ROOM, "/pick", NULL, &error));
	TH_WAIT_UNTIL(raw_count(&raw, "picker.changed") == 4);
	g_assert_cmpuint(raw_count(&raw, "\"closed\":true"), ==, 1);
	raw_refuses(&raw, &id, "picker.more", "{\"id\":\"pick-1\"}", "this picker is closed");
	raw_refuses(&raw, &id, "picker.preview", "{\"id\":\"pick-2\",\"group\":\"x\"}", "no such picture");
	/* a card: what it says, one thing to do by its name, and how it went */
	g_assert_true(lattice_plugin_manager_run_command(manager, ROOM, "/pick card", NULL, &error));
	TH_WAIT_UNTIL(raw_count(&raw, "\"card\":true") > 0);
	g_assert_nonnull(strstr(raw.seen->str, "\"actions\":[\"Request\"]"));
	g_assert_nonnull(strstr(raw.seen->str, "\"detail\":\"Sand.\""));
	raw_refuses(&raw, &id, "picker.act", "{\"id\":\"pick-2\",\"group\":\"Films\",\"name\":\"Other\"}", "cannot be done");
	raw_says(&raw, &id, "picker.act", "{\"id\":\"pick-2\",\"group\":\"Films\",\"name\":\"Request\"}", NULL);
	TH_WAIT_UNTIL(strstr(raw.seen->str, "Request: done") != NULL);
	raw_refuses(&raw, &id, "picker.act", "{\"id\":\"pick-2\",\"group\":\"Films\",\"name\":\"Request\"}", "cannot be done");
	told = raw_count(&raw, "picker.changed");
	/* the client closes it: no word of what it knows */
	raw_says(&raw, &id, "picker.close", "{\"id\":\"pick-2\"}", NULL);
	raw_refuses(&raw, &id, "picker.close", "{\"id\":\"pick-2\"}", "this picker is closed");
	g_assert_cmpuint(raw_count(&raw, "picker.changed"), ==, told);

	raw_close(&raw);
	th_spin(20);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

static void
test_host_settings(void)
{
	static const gchar manifest[] =
		"id: host-test\nname: Host\nversion: \"1.0.0\"\ndescription: For the test\nruntime: lua\nentry: main.lua\n"
		"capabilities:\n  - notify\n  - network\nsettings:\n  - key: word\n    type: text\n    label: Word\n    default: hello\n"
		"  - key: site\n    type: text\n    label: Site\n    default: https://host.test\n    origin: true\n"
		"  - key: token\n    type: secret\n    label: Token\n    for: site\n    as: query:key\n";
	static const gchar script[] = "-- nothing\n";
	Side side;
	Raw raw;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	g_autofree gchar *plugins = th_fresh_dir();
	g_autofree gchar *dir = g_build_filename(plugins, "host-test", NULL);
	g_autofree gchar *yaml = g_build_filename(dir, "plugin.yaml", NULL);
	g_autofree gchar *lua = g_build_filename(dir, "main.lua", NULL);
	const gchar *const path[] = { plugins, NULL };
	LatticePluginManager *manager;
	guint id = 1;

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(yaml, manifest, -1, NULL));
	g_assert_true(g_file_set_contents(lua, script, -1, NULL));
	side_init(&side, th);
	real = side_alice(&side);
	manager = lattice_app_get_plugins(side.app);
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_reload(manager);
	{
		g_auto(GStrv) warnings = lattice_plugin_manager_get_warnings(manager);
		guint i;

		for (i = 0; warnings != NULL && warnings[i] != NULL; i++)
			g_test_message("plugin: %s", warnings[i]);
		g_assert_nonnull(lattice_plugin_manager_lookup(manager, "host-test"));
	}
	raw_open(&raw, &side);
	raw_says(&raw, &id, "hello", "{\"protocol\":1,\"name\":\"raw\"}", NULL);

	/* the options: read, checked, and a protection is not lowered unasked */
	raw_says(&raw, &id, "config.list", "{}", "\"notifications.show_content\"");
	{
		/* those only another system reads are not in it */
		g_autofree gchar *listed = raw_ask(&raw, ++id, "config.list", "{}");

		g_assert_cmpint(strstr(listed, "\"media.macos.animate_encrypted\"") != NULL, ==,
		                lattice_config_option_is_for_this_system(
		                	lattice_config_schema_lookup("media.macos.animate_encrypted")));
	}
	raw_refuses(&raw, &id, "config.set", "{\"key\":\"no.such\",\"value\":\"1\"}", "no such option");
	raw_refuses(&raw, &id, "config.set", "{\"key\":\"notifications.sound\",\"value\":\"perhaps\"}", NULL);
	raw_says(&raw, &id, "config.set", "{\"key\":\"notifications.sound\",\"value\":\"false\"}", NULL);
	g_assert_false(lattice_config_get_boolean(side.config, "notifications.sound"));
	{
		gboolean asked = FALSE;
		guint i;

		for (i = 0; i < lattice_config_schema_get_n_options() && !asked; i++)
		{
			const LatticeConfigOption *option = lattice_config_schema_get_option(i);
			const gchar *other;
			g_autofree gchar *params = NULL;

			if (option->type != LATTICE_CONFIG_TYPE_BOOLEAN || !(option->flags & LATTICE_CONFIG_FLAG_SECURITY))
				continue;
			other = lattice_config_get_boolean(side.config, option->key) ? "false" : "true";
			if (!lattice_config_needs_confirmation(side.config, option->key, other))
				continue;
			params = g_strdup_printf("{\"key\":\"%s\",\"value\":\"%s\"}", option->key, other);
			raw_refuses(&raw, &id, "config.set", params, "lowers a protection");
			g_clear_pointer(&params, g_free);
			params = g_strdup_printf("{\"key\":\"%s\",\"value\":\"%s\",\"confirmed\":true}", option->key, other);
			raw_says(&raw, &id, "config.set", params, NULL);
			g_assert_cmpint(lattice_config_get_boolean(side.config, option->key), ==, g_str_equal(other, "true"));
			asked = TRUE;
		}
		g_assert_true(asked);
	}

	/* encrypted messages to a remote model: every question by itself */
	raw_says(&raw, &id, "config.set", "{\"key\":\"ai.enabled\",\"value\":\"true\"}", NULL);
	raw_refuses(&raw, &id, "config.set",
	            "{\"key\":\"ai.features.summarize.encrypted\",\"value\":\"true\",\"confirmed\":true}",
	            "encrypted rooms");
	raw_says(&raw, &id, "config.set",
	         "{\"key\":\"ai.features.summarize.encrypted\",\"value\":\"true\",\"confirmed\":true,\"agreed\":1}",
	         NULL);
	raw_refuses(&raw, &id, "config.set",
	            "{\"key\":\"ai.encrypted.provider\",\"value\":\"claude\",\"confirmed\":true}", NULL);
	raw_refuses(&raw, &id, "config.set",
	            "{\"key\":\"ai.encrypted.provider\",\"value\":\"claude\",\"confirmed\":true,\"agreed\":1}", NULL);
	{
		g_autofree gchar *before = lattice_config_get_string(side.config, "ai.encrypted.provider");
		g_autofree gchar *after = NULL;

		g_assert_cmpstr(before, ==, "ollama");
		raw_says(&raw, &id, "config.set",
		         "{\"key\":\"ai.encrypted.provider\",\"value\":\"claude\",\"confirmed\":true,\"agreed\":2}", NULL);
		after = lattice_config_get_string(side.config, "ai.encrypted.provider");
		g_assert_cmpstr(after, ==, "claude");
	}

	/* a plugin: what it wants is asked for, a secret is never shown */
	raw_says(&raw, &id, "plugins.open", "{}", "host-test");
	raw_refuses(&raw, &id, "plugins.grant",
	            "{\"id\":\"host-test\",\"capability\":\"notify\",\"on\":true}", "Allow");
	g_assert_false(lattice_plugin_manager_is_granted(manager, "host-test", "notify"));
	raw_says(&raw, &id, "plugins.grant",
	         "{\"id\":\"host-test\",\"capability\":\"notify\",\"on\":true,\"confirmed\":true}", NULL);
	g_assert_true(lattice_plugin_manager_is_granted(manager, "host-test", "notify"));
	raw_says(&raw, &id, "plugins.set", "{\"id\":\"host-test\",\"key\":\"word\",\"value\":\"bye\"}", NULL);
	raw_says(&raw, &id, "plugins.set", "{\"id\":\"host-test\",\"key\":\"token\",\"value\":\"hush-1234\"}", NULL);
	raw_says(&raw, &id, "plugins.open", "{}", "\"bye\"");
	g_assert_null(strstr(raw.seen->str, "hush-1234"));
	raw_refuses(&raw, &id, "plugins.set", "{\"id\":\"host-test\",\"key\":\"none\",\"value\":\"x\"}", NULL);
	raw_refuses(&raw, &id, "plugins.enable", "{\"id\":\"org.none\",\"on\":true}", "no such plugin");
	raw_refuses(&raw, &id, "picker.more", "{\"id\":\"none\"}", "closed");

	/* a reaction that cannot be: the reason, not only that */
	raw_refuses(&raw, &id, "chat.react", "{\"room\":\"" ROOM "\",\"event_id\":\"$none\",\"key\":\"x\"}", "cannot react to that");

	/* loaded again, off the daemon's main loop: two at once are both
	 * answered, and in between the daemon answers others */
	{
		gchar *line = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"plugins.reload\",\"params\":{}}\n",
		                              ++id);

		raw_write(&raw, line);
		g_free(line);
		raw_says(&raw, &id, "plugins.reload", "{}", NULL);
		line = g_strdup_printf("\"id\":%u,\"result\"", id - 1);
		/* the replaced one is answered too, in either order */
		TH_WAIT_UNTIL(strstr(raw.seen->str, line) != NULL);
		g_free(line);
		g_assert_nonnull(lattice_plugin_manager_lookup(manager, "host-test"));
	}

	/* texts; without libqrencode (QRENCODE=0) the QR code is refused */
	if (lattice_qr_is_supported())
	{
		raw_says(&raw, &id, "text.qr", "{\"text\":\"https://matrix.to/#/x\"}", "\"modules\"");
		raw_says(&raw, &id, "text.qr", "{\"payload\":\"TUFUUklYAgD/\"}", "\"modules\"");
	}
	else
	{
		raw_refuses(&raw, &id, "text.qr", "{\"text\":\"https://matrix.to/#/x\"}", "without libqrencode");
		raw_refuses(&raw, &id, "text.qr", "{\"payload\":\"TUFUUklYAgD/\"}", "without libqrencode");
	}
	raw_refuses(&raw, &id, "text.scan", "{\"data\":\"bm90IGEgcGljdHVyZQ==\"}", NULL);
	raw_says(&raw, &id, "text.copy", "{\"text\":\"a b\",\"html\":\"a <strong>b</strong>\",\"format\":\"markdown\"}",
	         "a **b**");
	raw_says(&raw, &id, "text.copy", "{\"text\":\"a b\",\"html\":\"a <strong>b</strong>\",\"format\":\"org\"}",
	         "a *b*");

	/* which ways of signing in the server has */
	{
		g_autofree gchar *params = g_strdup_printf("{\"homeserver\":\"%s\"}", th_url(th));

		raw_says(&raw, &id, "account.probe", params, "\"password\":true");
	}
	raw_close(&raw);
	th_spin(20);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/*
 * The daemon ends while it still works on something a client asked: the
 * answer comes late, to a connection that is closed, and must not look for
 * the daemon.  The daemon goes a little later in every round, so that some
 * of them hit the time between the question and its answer.
 */
static void
test_gone_while_asked(void)
{
	Side side;
	Client c;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	guint round;
	guint i;

	side_init(&side, th);
	real = side_alice(&side);
	g_clear_object(&real);
	client_init(&c, &side, "test");
	for (round = 0; round < 5; round++)
	{
		GAsyncResult *result = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeQueryResult) found = NULL;

		TH_WAIT_UNTIL(lattice_daemon_client_get_connected(c.client));
		lattice_query_engine_run_async(lattice_app_get_query_engine(c.app), "rooms | sort name", NULL, mock_store_result, &result);
		for (i = 0; i < round; i++)
			g_main_context_iteration(NULL, FALSE);
		side_stop(&side);
		/* who asked hears something, in any case */
		mock_await(&result);
		found = lattice_query_engine_run_finish(lattice_app_get_query_engine(c.app), result, &error);
		g_assert_true((found != NULL) != (error != NULL));
		g_clear_object(&result);
		th_spin(20);
		side_start(&side);
	}
	client_clear(&c);
	side_clear(&side);
	th_server_free(th);
}

/* ── what the clients are told, and when ─────────────────────────────── */

static guint
rooms_of(
	Client *c
){
	LatticeRoomListModel *rooms = lattice_app_get_rooms(c->app);

	return rooms != NULL ? lattice_room_list_model_get_n_rooms(rooms) : 0;
}

/* The passphrase store with alice in it, signed in through @c, whose user
 * answers @prompt. */
static void
passphrase_side_alice(
	Side       *side,
	Client     *c,
	TestPrompt *prompt
){
	g_autofree gchar *sync = fixture_text("bridge-sync-initial.json");
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	side->secrets = G_OBJECT(matrix_secret_store_memory_new());
	side->dir = th_fresh_dir();
	passphrase_side_start(side);
	client_start(c, side, "stays");
	lattice_account_manager_set_secret_prompt(manager_of(c->app), LATTICE_SECRET_PROMPT(prompt));
	client_load(c);
	account = lattice_account_manager_new_account(manager_of(c->app), th_url(side->th), &error);
	lattice_account_login_password_async(account, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(account, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	th_push_sync(side->th, TH_ALICE_TOKEN, sync);
	/* every room of the fixture: they can come a few at a time */
	TH_WAIT_UNTIL(rooms_of(c) == FIXTURE_ROOMS &&
	              lattice_room_list_model_lookup(lattice_app_get_rooms(c->app), ROOM) != NULL);
}

/* The daemon starts again and its store stays closed: what was on screen
 * is still there, and goes on when it opens. */
static void
test_rooms_kept(void)
{
	Side side;
	Client c;
	Client second;
	Raw raw;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(TestPrompt) prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	g_autoptr(TestPrompt) other = g_object_new(TEST_TYPE_PROMPT, NULL);
	LatticeTimelineModel *timeline;
	guint rooms;

	memset(&side, 0, sizeof side);
	side.th = th;
	prompt->answer = "open sesame";
	passphrase_side_alice(&side, &c, prompt);
	timeline = lattice_app_get_timeline(c.app, ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(G_LIST_MODEL(timeline)) > 0);
	rooms = rooms_of(&c);
	th_spin(50);

	side_stop(&side);
	TH_WAIT_UNTIL(!lattice_daemon_client_get_connected(c.client));
	g_assert_cmpuint(rooms_of(&c), ==, rooms);
	prompt->answer = NULL;
	prompt->wait = TRUE;
	prompt->asked = 0;
	passphrase_side_start(&side);
	TH_WAIT_UNTIL(lattice_daemon_client_get_connected(c.client) && prompt->asked > 0);
	/* it was greeted and asked: the rooms would have come by now */
	raw_open(&raw, &side);
	g_free(raw_ask(&raw, 1, "hello", "{\"protocol\":1,\"name\":\"raw\"}"));
	g_free(raw_ask(&raw, 2, "daemon.status", "{}"));
	th_spin(100);
	g_assert_null(strstr(raw.seen->str, "\"all\":[]"));
	g_assert_cmpuint(rooms_of(&c), ==, rooms);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(timeline)), >, 0);

	/* opened elsewhere: all of it, and the open room is open again */
	other->answer = "open sesame";
	client_start(&second, &side, "opens");
	lattice_account_manager_set_secret_prompt(manager_of(second.app), LATTICE_SECRET_PROMPT(other));
	client_load(&second);
	TH_WAIT_UNTIL(rooms_of(&second) == rooms);
	raw_hears(&raw, "rooms.changed", "\"all\":[\"!");
	raw_close(&raw);
	g_assert_cmpuint(rooms_of(&c), ==, rooms);
	TH_WAIT_UNTIL(lattice_account_get_signed_in(lattice_app_get_active_account(c.app)));
	{
		LatticeAccount *real = lattice_account_manager_get_active(manager_of(side.app));
		g_autoptr(LatticeEventData) data = lattice_event_data_new("$after", TH_BOB, G_GINT64_CONSTANT(1900000000000),
		                                                          LATTICE_TIMELINE_ITEM_KIND_TEXT);

		TH_WAIT_UNTIL(lattice_account_get_timeline(real, ROOM) != NULL &&
		              same_rows(timeline, lattice_account_get_timeline(real, ROOM)));
		lattice_event_data_set_body(data, "after the restart", NULL);
		lattice_timeline_model_append_event(lattice_account_get_timeline(real, ROOM), data);
	}
	TH_WAIT_UNTIL(find_body(timeline, "after the restart", NULL) != NULL);
	client_clear(&second);
	client_clear(&c);
	side_clear(&side);
	th_server_free(th);
}

/* Having no rooms is said when it is so: the store has none, or there is
 * no session in it any more. */
static void
test_rooms_gone(void)
{
	Side side;
	Client c;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	guint round;

	side_init(&side, th);
	real = side_alice(&side);
	g_clear_object(&real);
	client_init(&c, &side, "test");
	TH_WAIT_UNTIL(rooms_of(&c) > 1);
	for (round = 0; round < 2; round++)
	{
		/* a room the daemon knows nothing of */
		g_autoptr(LatticeRoomData) ghost = lattice_room_data_new("!ghost:mock.test", "Ghost");

		lattice_room_list_model_update_room(lattice_app_get_rooms(c.app), ghost);
		th_spin(50);
		side_stop(&side);
		TH_WAIT_UNTIL(!lattice_daemon_client_get_connected(c.client));
		g_assert_nonnull(lattice_room_list_model_lookup(lattice_app_get_rooms(c.app), "!ghost:mock.test"));
		if (round == 1)
		{
			GAsyncResult *result = NULL;

			matrix_secret_store_clear_async(MATRIX_SECRET_STORE(side.secrets), TH_ALICE, MATRIX_CLIENT_SESSION_SECRET,
			                                NULL, mock_store_result, &result);
			mock_await(&result);
			g_assert_true(matrix_secret_store_clear_finish(MATRIX_SECRET_STORE(side.secrets), result, NULL));
			g_clear_object(&result);
		}
		side_start(&side);
		TH_WAIT_UNTIL(lattice_daemon_client_get_connected(c.client));
		TH_WAIT_UNTIL(lattice_room_list_model_lookup(lattice_app_get_rooms(c.app), "!ghost:mock.test") == NULL);
		if (round == 0)
			TH_WAIT_UNTIL(lattice_room_list_model_lookup(lattice_app_get_rooms(c.app), ROOM) != NULL);
	}
	TH_WAIT_UNTIL(rooms_of(&c) == 0);
	g_assert_false(lattice_account_get_signed_in(lattice_app_get_active_account(c.app)));
	client_clear(&c);
	side_clear(&side);
	th_server_free(th);
}

static void
on_joined(
	LatticeAccount *account,
	const gchar    *room_id,
	gpointer        user_data
){
	(void)account;
	g_assert_cmpstr(room_id, ==, "!created:mock.test");
	(*(guint *)user_data)++;
}

/* A room somebody makes opens where they made it, and nowhere else. */
static void
test_room_joined(void)
{
	Side side;
	Client a;
	Client b;
	Raw raw;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	g_autoptr(GError) error = NULL;
	guint one = 0;
	guint two = 0;
	guint id = 0;

	side_init(&side, th);
	real = side_alice(&side);
	client_init(&a, &side, "one");
	client_init(&b, &side, "two");
	TH_WAIT_UNTIL(lattice_app_get_timeline(a.app, ROOM) != NULL && lattice_app_get_timeline(b.app, ROOM) != NULL);
	g_signal_connect(lattice_app_get_active_account(a.app), "room-joined", G_CALLBACK(on_joined), &one);
	g_signal_connect(lattice_app_get_active_account(b.app), "room-joined", G_CALLBACK(on_joined), &two);
	raw_open(&raw, &side);
	raw_says(&raw, &id, "hello", "{\"protocol\":1,\"name\":\"raw\"}", NULL);

	g_assert_true(lattice_chat_controller_send_text(lattice_app_get_chat_controller(a.app, ROOM), "/createroom Shed", NULL,
	                                                &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(one == 1);
	th_spin(100);
	g_assert_cmpuint(two, ==, 0);
	g_assert_null(strstr(raw.seen->str, "account.room_joined"));

	/* the same for a client that sends what was typed */
	raw_says(&raw, &id, "chat.text", "{\"room\":\"" ROOM "\",\"text\":\"/createroom Shed\"}", NULL);
	raw_hears(&raw, "account.room_joined", "!created:mock.test");
	th_spin(100);
	g_assert_cmpuint(one, ==, 1);
	g_assert_cmpuint(two, ==, 0);
	raw_close(&raw);
	client_clear(&a);
	client_clear(&b);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/* "There is older history" holds while a page of it is on its way, and
 * ends for everybody with a page that brought nothing. */
static void
test_older(void)
{
	Side side;
	Client a;
	Client b;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	LatticeTimelineModel *model;
	guint tries;

	side_init(&side, th);
	real = side_alice(&side);
	client_init(&a, &side, "one");
	client_init(&b, &side, "two");
	TH_WAIT_UNTIL(lattice_app_get_timeline(a.app, ROOM) != NULL && lattice_app_get_timeline(b.app, ROOM) != NULL);
	TH_WAIT_UNTIL(lattice_app_can_load_older(a.app, ROOM) && lattice_app_can_load_older(b.app, ROOM));
	model = lattice_account_get_timeline(real, ROOM);

	/* the room's beginning, which has nothing in it; what the store has
	 * comes first */
	th->history = g_ptr_array_new_with_free_func(g_free);
	th->hold_messages = TRUE;
	for (tries = 0; tries < 10 && th->held_messages == NULL; tries++)
	{
		lattice_app_load_older(a.app, ROOM);
		TH_WAIT_UNTIL(th->held_messages != NULL || lattice_app_can_load_older(a.app, ROOM));
	}
	g_assert_nonnull(th->held_messages);
	g_assert_false(lattice_app_can_load_older(a.app, ROOM));
	/* told of something else meanwhile */
	lattice_timeline_model_set_receipt(model, TH_BOB, "$e1");
	{
		g_autoptr(LatticeEventData) data = lattice_event_data_new("$now", TH_BOB, G_GINT64_CONSTANT(1900000000000),
		                                                          LATTICE_TIMELINE_ITEM_KIND_TEXT);

		lattice_event_data_set_body(data, "meanwhile", NULL);
		lattice_timeline_model_append_event(model, data);
	}
	TH_WAIT_UNTIL(find_body(lattice_app_get_timeline(b.app, ROOM), "meanwhile", NULL) != NULL);
	g_assert_true(lattice_app_can_load_older(b.app, ROOM));

	th_release_messages(th);
	TH_WAIT_UNTIL(!lattice_app_can_load_older(b.app, ROOM));
	th_spin(50);
	g_assert_false(lattice_app_can_load_older(a.app, ROOM));
	client_clear(&a);
	client_clear(&b);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/* The same of a thread: one page, asked for once, and it was the last. */
static void
test_older_replies(void)
{
	Side side;
	Client a;
	Client b;
	ThServer *th = th_server_new(FALSE);
	g_autoptr(LatticeAccount) real = NULL;
	guint asked;

	side_init(&side, th);
	real = side_alice(&side);
	th_push_sync(th, TH_ALICE_TOKEN,
		"{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$root\",\"origin_server_ts\":4000,"
		"\"content\":{\"msgtype\":\"m.text\",\"body\":\"root\"}},"
		"{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$reply\",\"origin_server_ts\":5000,"
		"\"content\":{\"msgtype\":\"m.text\",\"body\":\"a reply\",\"m.relates_to\":{\"rel_type\":\"m.thread\","
		"\"event_id\":\"$root\"}}}],\"limited\":false}}}}}");
	TH_WAIT_UNTIL(lattice_account_get_thread(real, ROOM, "$root") != NULL);
	client_init(&a, &side, "one");
	client_init(&b, &side, "two");
	TH_WAIT_UNTIL(lattice_app_get_thread_timeline(a.app, ROOM, "$root") != NULL &&
	              lattice_app_get_thread_timeline(b.app, ROOM, "$root") != NULL);
	TH_WAIT_UNTIL(lattice_app_can_load_older_thread(a.app, ROOM, "$root") &&
	              lattice_app_can_load_older_thread(b.app, ROOM, "$root"));
	mock_homeserver_add_response(th->mock, "GET", "/_matrix/client/v1/rooms/" ROOM "/relations/$root/m.thread", 200,
	                             "{\"chunk\":[]}", NULL, NULL);
	asked = th_count_prefix(th, "GET", "/_matrix/client/v1/rooms/" ROOM "/relations/");
	lattice_app_load_older_thread(a.app, ROOM, "$root");
	g_assert_false(lattice_app_can_load_older_thread(a.app, ROOM, "$root"));
	TH_WAIT_UNTIL(!lattice_app_can_load_older_thread(b.app, ROOM, "$root"));
	th_spin(50);
	g_assert_false(lattice_app_can_load_older_thread(a.app, ROOM, "$root"));
	g_assert_cmpuint(th_count_prefix(th, "GET", "/_matrix/client/v1/rooms/" ROOM "/relations/"), ==, asked + 1);
	client_clear(&a);
	client_clear(&b);
	g_clear_object(&real);
	side_clear(&side);
	th_server_free(th);
}

/* Two clients and the daemon on one settings file: what one saves is in
 * force in the others, and nothing one of them wants is lost. */
static void
test_settings_shared(void)
{
	Side side;
	Client a;
	Client b;
	ThServer *th = th_server_new(FALSE);
	g_autofree gchar *text = NULL;
	g_autofree gchar *theme = NULL;
	g_autoptr(GError) error = NULL;

	side_init(&side, th);
	/* one file for all of them, as for the programs: the user's own */
	client_init(&a, &side, "one");
	client_init(&b, &side, "two");
	g_assert_true(lattice_config_set_int(a.config, "ui.zoom", 150, &error));
	lattice_config_save_in_background(a.config);
	/* before anybody can have read it */
	g_assert_true(lattice_app_set_theme(b.app, "nord", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_config_get_int(b.config, "ui.zoom") == 150);
	TH_WAIT_UNTIL(g_strcmp0(lattice_theme_get_nick(lattice_app_get_theme(a.app)), "nord") == 0);
	TH_WAIT_UNTIL(lattice_config_get_int(side.config, "ui.zoom") == 150);
	theme = lattice_config_get_string(a.config, "ui.theme");
	g_assert_cmpstr(theme, ==, "nord");
	g_assert_true(g_file_get_contents(lattice_config_get_save_path(a.config), &text, NULL, &error));
	g_assert_no_error(error);
	g_assert_nonnull(strstr(text, "zoom: 150"));
	g_assert_nonnull(strstr(text, "theme: nord"));
	client_clear(&a);
	client_clear(&b);
	side_clear(&side);
	th_server_free(th);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/daemon/snapshot-equals-live", test_snapshot_equals_live);
	g_test_add_func("/daemon/settings-followed", test_settings_followed);
	g_test_add_func("/daemon/passphrase", test_passphrase);
	g_test_add_func("/daemon/rooms-kept", test_rooms_kept);
	g_test_add_func("/daemon/rooms-gone", test_rooms_gone);
	g_test_add_func("/daemon/room-joined", test_room_joined);
	g_test_add_func("/daemon/older", test_older);
	g_test_add_func("/daemon/older-replies", test_older_replies);
	g_test_add_func("/daemon/settings-shared", test_settings_shared);
	g_test_add_func("/daemon/mirror", test_mirror);
	g_test_add_func("/daemon/send", test_send);
	g_test_add_func("/daemon/login", test_login);
	g_test_add_func("/daemon/reconnect", test_reconnect);
	g_test_add_func("/daemon/gone-while-asked", test_gone_while_asked);
	g_test_add_func("/daemon/trust-gate", test_trust_gate);
	g_test_add_func("/daemon/synced-without-index", test_synced_without_index);
	g_test_add_func("/daemon/security", test_security);
	g_test_add_func("/daemon/socket", test_socket);
	g_test_add_func("/daemon/attach-refused", test_attach_refused);
	g_test_add_func("/daemon/present", test_present);
	g_test_add_func("/daemon/plugin-text", test_plugin_text);
	g_test_add_func("/daemon/host/games", test_host_games);
	g_test_add_func("/daemon/host/board", test_host_board);
	g_test_add_func("/daemon/host/settings", test_host_settings);
	g_test_add_func("/daemon/host/picker", test_host_picker);
	return g_test_run();
}
