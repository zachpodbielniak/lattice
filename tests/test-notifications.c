/* test-notifications.c - push-rule notifications, local unread counts and the settings API
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Notifications are decided by matrix-glib's push-rule evaluator on the
 * plaintext of each live message (docs/accounts/index.org,
 * "Notifications").  These tests sign a real LatticeAccount in to the
 * in-process mock homeserver (lattice-test-homeserver.h) and, for
 * end-to-end encryption, to the multi-device E2EE homeserver
 * (lattice-test-e2ee.h):
 *
 *   - /notifications/decisions: keyword, room mentions-only, room mute,
 *     display-name mention, sound tweaks and notifications.sound, the
 *     server's m.push_rules replacing the defaults;
 *   - /notifications/encrypted-after-decryption: a message whose key
 *     arrives late is judged on its plaintext (a keyword matches),
 *     notifies exactly once, and the room's unread counts are computed
 *     locally;
 *   - /notifications/settings-requests: what each settings call sends
 *     (method, path, body), what it refuses without sending, /notify;
 *   - /notifications/settings-reflect: the switches, keywords and room
 *     levels follow a pushed m.push_rules (::changed);
 *   - /notifications/levels-parse and /notifications/local: the level
 *     parser and the in-memory settings the demo uses.
 */

#define _GNU_SOURCE
#include "lattice-test-e2ee.h"

#define MAIN_ROOM "!main:mock.test"
#define DM_ROOM   "!dm:mock.test"
#define ENC_ROOM  "!enc:mock.test"

/* A little longer than the bridge waits for a late room key
 * (LATTICE_BRIDGE_DECRYPT_WAIT_MS, internal to liblattice). */
#define LATTICE_BRIDGE_DECRYPT_WAIT_MS_FOR_TESTS (2300)

/* ── a notifier that records ─────────────────────────────────────────── */

#define TEST_TYPE_NOTIFIER (test_notifier_get_type())
G_DECLARE_FINAL_TYPE(TestNotifier, test_notifier, TEST, NOTIFIER, GObject)

struct _TestNotifier
{
	GObject    parent_instance;
	GPtrArray *shown;      /* LatticeNotification refs */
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

/* The notification for @event_id, or NULL. */
static LatticeNotification *
shown_event(
	TestNotifier *notifier,
	const gchar  *event_id
){
	guint i;

	for (i = 0; i < notifier->shown->len; i++)
	{
		LatticeNotification *n = notifier->shown->pdata[i];

		if (g_strcmp0(lattice_notification_get_event_id(n), event_id) == 0)
			return n;
	}
	return NULL;
}

/* ── the mock-homeserver fixture ─────────────────────────────────────── */

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	TestNotifier   *notifier;
	gchar          *dir;
} Fixture;

static void
push_and_wait(
	Fixture     *f,
	const gchar *body
){
	th_push_sync(f->th, TH_ALICE_TOKEN, body);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	th_spin(20);
}

static void
fixture_init(
	Fixture *f
){
	LatticeAccountManager *manager;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;

	f->th = th_server_new(FALSE);
	mock_homeserver_add_response(f->th->mock, "PUT", "/_matrix/client/v3/pushrules/global/*", 200, "{}", NULL, NULL);
	mock_homeserver_add_response(f->th->mock, "DELETE", "/_matrix/client/v3/pushrules/global/*", 200, "{}", NULL,
	                             NULL);
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	f->notifier = g_object_new(TEST_TYPE_NOTIFIER, NULL);
	lattice_app_set_notifier(f->app, LATTICE_NOTIFIER(f->notifier));
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	path = g_build_filename(LATTICE_TEST_FIXTURES, "bridge-sync-initial.json", NULL);
	g_assert_true(g_file_get_contents(path, &body, NULL, NULL));
	push_and_wait(f, body);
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

/*
 * The server's m.push_rules for the decision tests: the defaults a
 * message test needs, a keyword ("deploy"), the main room at "mentions
 * and keywords" (a room rule without actions) and the DM muted (an
 * override rule without actions).
 */
#define RULE_SOUND "{\"set_tweak\":\"sound\",\"value\":\"default\"}"
#define RULE_HIGHLIGHT "{\"set_tweak\":\"highlight\"}"
#define PUSH_RULES_BATCH(batch) \
	"{\"next_batch\":\"" batch "\",\"account_data\":{\"events\":[{\"type\":\"m.push_rules\",\"content\":{\"global\":{" \
	"\"override\":[" \
	"{\"rule_id\":\"" DM_ROOM "\",\"default\":false,\"enabled\":true,\"conditions\":[{\"kind\":\"event_match\"," \
	"\"key\":\"room_id\",\"pattern\":\"" DM_ROOM "\"}],\"actions\":[]}," \
	"{\"rule_id\":\".m.rule.contains_display_name\",\"default\":true,\"enabled\":true,\"conditions\":[" \
	"{\"kind\":\"contains_display_name\"}],\"actions\":[\"notify\"," RULE_SOUND "," RULE_HIGHLIGHT "]}]," \
	"\"content\":[{\"rule_id\":\"deploy\",\"default\":false,\"enabled\":true,\"pattern\":\"deploy\"," \
	"\"actions\":[\"notify\"," RULE_SOUND "," RULE_HIGHLIGHT "]}]," \
	"\"room\":[{\"rule_id\":\"" MAIN_ROOM "\",\"default\":false,\"enabled\":true,\"actions\":[]}]," \
	"\"sender\":[]," \
	"\"underride\":[" \
	"{\"rule_id\":\".m.rule.room_one_to_one\",\"default\":true,\"enabled\":true,\"conditions\":[" \
	"{\"kind\":\"room_member_count\",\"is\":\"2\"},{\"kind\":\"event_match\",\"key\":\"type\"," \
	"\"pattern\":\"m.room.message\"}],\"actions\":[\"notify\"," RULE_SOUND "]}," \
	"{\"rule_id\":\".m.rule.message\",\"default\":true,\"enabled\":true,\"conditions\":[{\"kind\":\"event_match\"," \
	"\"key\":\"type\",\"pattern\":\"m.room.message\"}],\"actions\":[\"notify\"]}," \
	"{\"rule_id\":\".m.rule.encrypted\",\"default\":true,\"enabled\":true,\"conditions\":[{\"kind\":\"event_match\"," \
	"\"key\":\"type\",\"pattern\":\"m.room.encrypted\"}],\"actions\":[\"notify\"]}]" \
	"}}}]}}"

#define MSG(room, id, ts, body) \
	"\"" room "\":{\"timeline\":{\"events\":[{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\"," \
	"\"event_id\":\"" id "\",\"origin_server_ts\":" ts ",\"content\":{\"msgtype\":\"m.text\",\"body\":\"" body "\"}}]}}"

/* ── decisions ───────────────────────────────────────────────────────── */

static void
test_decisions(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeNotificationSettings *settings;
	LatticeNotification *n;

	fixture_init(&f);
	settings = lattice_account_get_notification_settings(f.account);
	g_assert_nonnull(settings);
	g_assert_true(lattice_notification_settings_get_server_default(settings));
	push_and_wait(&f, PUSH_RULES_BATCH("r1"));
	TH_WAIT_UNTIL(!lattice_notification_settings_get_server_default(settings));

	/* the main room is mentions-and-keywords: chatter stays quiet, a
	 * keyword and the user's display name notify, the DM is muted */
	push_and_wait(&f, "{\"next_batch\":\"m1\",\"rooms\":{\"join\":{"
	                  MSG(MAIN_ROOM, "$chatter", "9000", "just chatting") ","
	                  MSG(DM_ROOM, "$muted", "9001", "ping") "}}}");
	g_assert_cmpuint(f.notifier->shown->len, ==, 0);

	push_and_wait(&f, "{\"next_batch\":\"m2\",\"rooms\":{\"join\":{"
	                  MSG(MAIN_ROOM, "$kw", "9100", "the Deploy is done") "}}}");
	n = shown_event(f.notifier, "$kw");
	g_assert_nonnull(n);
	g_assert_cmpint(lattice_notification_get_reason(n), ==, LATTICE_NOTIFICATION_REASON_HIGHLIGHT);
	g_assert_true(lattice_notification_get_sound(n));
	g_assert_null(lattice_notification_get_body(n));

	/* a mention; with notifications.sound off no sound, whatever the rule */
	g_assert_true(lattice_config_set_boolean(f.config, "notifications.sound", FALSE, &error));
	g_assert_no_error(error);
	push_and_wait(&f, "{\"next_batch\":\"m3\",\"rooms\":{\"join\":{"
	                  MSG(MAIN_ROOM, "$mention", "9200", "hey alice liddell, look") "}}}");
	n = shown_event(f.notifier, "$mention");
	g_assert_nonnull(n);
	g_assert_cmpint(lattice_notification_get_reason(n), ==, LATTICE_NOTIFICATION_REASON_MENTION);
	g_assert_false(lattice_notification_get_sound(n));
	g_assert_cmpuint(f.notifier->shown->len, ==, 2);

	/* the encrypted room has no room rule: .m.rule.encrypted (no sound),
	 * once its key wait is over; a MESSAGE, never with text */
	g_assert_true(lattice_config_set_boolean(f.config, "notifications.sound", TRUE, &error));
	g_assert_true(lattice_config_set_boolean(f.config, "notifications.show_content", TRUE, &error));
	push_and_wait(&f, "{\"next_batch\":\"m4\",\"rooms\":{\"join\":{\"" ENC_ROOM "\":{\"timeline\":{\"events\":["
	                  "{\"type\":\"m.room.encrypted\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$cipher\","
	                  "\"origin_server_ts\":9300,\"content\":{\"algorithm\":\"m.megolm.v1.aes-sha2\","
	                  "\"sender_key\":\"a2V5\",\"device_id\":\"BOBDEV\",\"session_id\":\"c2Vz\","
	                  "\"ciphertext\":\"bm9wZQ\"}}]}}}}}");
	g_assert_null(shown_event(f.notifier, "$cipher"));
	TH_WAIT_UNTIL(shown_event(f.notifier, "$cipher") != NULL);
	n = shown_event(f.notifier, "$cipher");
	g_assert_cmpint(lattice_notification_get_reason(n), ==, LATTICE_NOTIFICATION_REASON_MESSAGE);
	g_assert_false(lattice_notification_get_sound(n));
	g_assert_null(lattice_notification_get_body(n));

	/* mentions_only drops plain messages but keeps keywords */
	g_assert_true(lattice_config_set_boolean(f.config, "notifications.mentions_only", TRUE, &error));
	push_and_wait(&f, "{\"next_batch\":\"m5\",\"rooms\":{\"join\":{\"" ENC_ROOM "\":{\"timeline\":{\"events\":["
	                  "{\"type\":\"m.room.encrypted\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$cipher2\","
	                  "\"origin_server_ts\":9400,\"content\":{\"algorithm\":\"m.megolm.v1.aes-sha2\","
	                  "\"sender_key\":\"a2V5\",\"device_id\":\"BOBDEV\",\"session_id\":\"c2Vz\","
	                  "\"ciphertext\":\"bm9wZTI\"}}]}}}}}");
	th_spin(LATTICE_BRIDGE_DECRYPT_WAIT_MS_FOR_TESTS);
	g_assert_null(shown_event(f.notifier, "$cipher2"));
	push_and_wait(&f, "{\"next_batch\":\"m6\",\"rooms\":{\"join\":{"
	                  MSG(MAIN_ROOM, "$kw2", "9500", "deploy again") "}}}");
	n = shown_event(f.notifier, "$kw2");
	g_assert_nonnull(n);
	g_assert_cmpstr(lattice_notification_get_body(n), ==, "deploy again");
	/* the text AI triage would read */
	g_assert_cmpstr(lattice_notification_get_triage_text(n), ==, "deploy again");

	/* the app lock closed: no sender, room or text, whatever show_content says */
	{
		LatticeAppLock *lock = lattice_app_get_app_lock(f.app);
		GAsyncResult *result = NULL;

		lattice_app_lock_set_secret_async(lock, "2468", NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_true(lattice_app_lock_set_secret_finish(lock, result, &error));
		g_assert_no_error(error);
		g_clear_object(&result);
		g_assert_true(lattice_app_lock_lock(lock, &error));
		push_and_wait(&f, "{\"next_batch\":\"m7\",\"rooms\":{\"join\":{"
		                  MSG(MAIN_ROOM, "$kw3", "9600", "deploy while locked") "}}}");
		n = shown_event(f.notifier, "$kw3");
		g_assert_nonnull(n);
		g_assert_cmpstr(lattice_notification_get_title(n), ==, "New message");
		g_assert_null(lattice_notification_get_body(n));
		/* nor anything for AI triage to read: this is what keeps triage
		 * from asking a model while locked (it decides only on this text) */
		g_assert_null(lattice_notification_get_triage_text(n));
	}
	fixture_clear(&f);
}

#define MENTION(batch, room, id, ts) \
	"{\"next_batch\":\"" batch "\",\"rooms\":{\"join\":{" MSG(room, id, ts, "hey alice liddell, look") "}}}"

/* notifications.muted_rooms: a mention and a direct chat stay quiet in a
 * muted room, the others notify, and so does it once unmuted. */
static void
test_muted_room(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) list = NULL;

	fixture_init(&f);
	g_assert_false(lattice_app_get_room_muted(f.app, MAIN_ROOM));
	g_assert_true(lattice_app_set_room_muted(f.app, MAIN_ROOM, TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_app_get_room_muted(f.app, MAIN_ROOM));
	/* a room is not a space */
	g_assert_false(lattice_app_get_space_muted(f.app, MAIN_ROOM));
	push_and_wait(&f, MENTION("s1", MAIN_ROOM, "$quiet", "9000"));
	g_assert_null(shown_event(f.notifier, "$quiet"));
	push_and_wait(&f, MENTION("s2", DM_ROOM, "$other", "9100"));
	g_assert_nonnull(shown_event(f.notifier, "$other"));

	/* a second one joins the list; muting twice is once */
	g_assert_true(lattice_app_set_room_muted(f.app, DM_ROOM, TRUE, &error));
	g_assert_true(lattice_app_set_room_muted(f.app, DM_ROOM, TRUE, &error));
	list = lattice_config_get_string_list(f.config, "notifications.muted_rooms");
	g_assert_cmpuint(g_strv_length(list), ==, 2);
	push_and_wait(&f, MENTION("s3", DM_ROOM, "$direct", "9200"));
	g_assert_null(shown_event(f.notifier, "$direct"));

	/* unmuting one leaves the other */
	g_assert_true(lattice_app_set_room_muted(f.app, MAIN_ROOM, FALSE, &error));
	g_assert_true(lattice_app_get_room_muted(f.app, DM_ROOM));
	push_and_wait(&f, MENTION("s4", MAIN_ROOM, "$again", "9300"));
	g_assert_nonnull(shown_event(f.notifier, "$again"));
	/* the other too: the list is saved, and the next test reads the file */
	g_assert_true(lattice_app_set_room_muted(f.app, DM_ROOM, FALSE, &error));
	push_and_wait(&f, MENTION("s5", DM_ROOM, "$both", "9400"));
	g_assert_nonnull(shown_event(f.notifier, "$both"));

	/* only a room id is a room */
	g_assert_false(lattice_app_set_room_muted(f.app, "Our Room", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	fixture_clear(&f);
}

/*
 * test_muted_space:
 *
 * notifications.muted_spaces: a mention, the strongest reason there is,
 * stays quiet in a room of the space, also when the space is only inside
 * a muted one and when two spaces contain each other; other rooms notify,
 * and so does the space's once it is taken off the list.
 */
#define SPACE_ROOM "!space:mock.test"
#define OUTER_ROOM "!outer:mock.test"

static void
test_muted_space(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) list = NULL;

	fixture_init(&f);
	push_and_wait(&f, MENTION("s1", MAIN_ROOM, "$before", "9000"));
	g_assert_nonnull(shown_event(f.notifier, "$before"));

	/* the room's own space */
	g_assert_false(lattice_app_get_space_muted(f.app, SPACE_ROOM));
	g_assert_true(lattice_app_set_space_muted(f.app, SPACE_ROOM, TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_app_get_space_muted(f.app, SPACE_ROOM));
	push_and_wait(&f, MENTION("s2", MAIN_ROOM, "$quiet", "9100"));
	g_assert_null(shown_event(f.notifier, "$quiet"));
	/* a room outside it */
	push_and_wait(&f, MENTION("s3", DM_ROOM, "$other", "9200"));
	g_assert_nonnull(shown_event(f.notifier, "$other"));

	/* twice is once, and unmuting takes it off the list */
	g_assert_true(lattice_app_set_space_muted(f.app, SPACE_ROOM, TRUE, &error));
	list = lattice_config_get_string_list(f.config, "notifications.muted_spaces");
	g_assert_cmpuint(g_strv_length(list), ==, 1);
	g_assert_true(lattice_app_set_space_muted(f.app, SPACE_ROOM, FALSE, &error));
	push_and_wait(&f, MENTION("s4", MAIN_ROOM, "$again", "9300"));
	g_assert_nonnull(shown_event(f.notifier, "$again"));

	/* a space around the space, each claiming to contain the other */
	push_and_wait(&f, "{\"next_batch\":\"s5\",\"rooms\":{\"join\":{\"" OUTER_ROOM "\":{\"state\":{\"events\":["
	                  "{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"@alice:mock.test\",\"event_id\":\"$o0\","
	                  "\"origin_server_ts\":500,\"content\":{\"creator\":\"@alice:mock.test\",\"room_version\":\"11\","
	                  "\"type\":\"m.space\"}},"
	                  "{\"type\":\"m.room.member\",\"state_key\":\"@alice:mock.test\",\"sender\":\"@alice:mock.test\","
	                  "\"event_id\":\"$o1\",\"origin_server_ts\":501,\"content\":{\"membership\":\"join\"}},"
	                  "{\"type\":\"m.space.child\",\"state_key\":\"" SPACE_ROOM "\",\"sender\":\"@alice:mock.test\","
	                  "\"event_id\":\"$o2\",\"origin_server_ts\":502,\"content\":{\"via\":[\"mock.test\"]}}]},"
	                  "\"timeline\":{\"events\":[]}},"
	                  "\"" SPACE_ROOM "\":{\"timeline\":{\"events\":[{\"type\":\"m.space.child\",\"state_key\":\"" OUTER_ROOM
	                  "\",\"sender\":\"@alice:mock.test\",\"event_id\":\"$o3\",\"origin_server_ts\":503,"
	                  "\"content\":{\"via\":[\"mock.test\"]}}]}}}}}");
	g_assert_true(lattice_app_set_space_muted(f.app, OUTER_ROOM, TRUE, &error));
	push_and_wait(&f, MENTION("s6", MAIN_ROOM, "$nested", "9400"));
	g_assert_null(shown_event(f.notifier, "$nested"));
	/* the ring of spaces ends, for a list that names neither */
	g_assert_true(lattice_app_set_space_muted(f.app, OUTER_ROOM, FALSE, &error));
	g_assert_true(lattice_app_set_space_muted(f.app, "!elsewhere:mock.test", TRUE, &error));
	push_and_wait(&f, MENTION("s7", MAIN_ROOM, "$ring", "9500"));
	g_assert_nonnull(shown_event(f.notifier, "$ring"));

	/* only a room id is a space */
	g_assert_false(lattice_app_set_space_muted(f.app, "Our Space", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	fixture_clear(&f);
}

/* ── settings: requests ──────────────────────────────────────────────── */

static gboolean
run_edit(
	LatticeNotificationSettings  *settings,
	GAsyncResult                **slot,
	GError                      **error
){
	gboolean ok;

	mock_await(slot);
	ok = lattice_notification_settings_finish(settings, *slot, error);
	g_clear_object(slot);
	return ok;
}

#define PUSHRULES "/_matrix/client/v3/pushrules/global/"

/* The body of the last request to exactly @path, parsed. */
static JsonObject *
last_body(
	Fixture     *f,
	const gchar *method,
	const gchar *path
){
	const MockRequest *request;
	g_autoptr(JsonParser) parser = json_parser_new();

	request = th_last_prefix(f->th, method, path);
	g_assert_nonnull(request);
	g_assert_cmpstr(request->path, ==, path);
	g_assert_true(json_parser_load_from_data(parser, request->body, -1, NULL));
	return json_object_ref(json_node_get_object(json_parser_get_root(parser)));
}

static void
test_settings_requests(void)
{
	Fixture f = { 0 };
	LatticeNotificationSettings *settings;
	GAsyncResult *result;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	JsonArray *actions;
	guint before;

	fixture_init(&f);
	settings = lattice_account_get_notification_settings(f.account);
	g_assert_true(lattice_notification_settings_get_enabled(settings, LATTICE_NOTIFICATION_TOGGLE_DIRECT));
	g_assert_true(lattice_notification_settings_get_enabled(settings, LATTICE_NOTIFICATION_TOGGLE_KEYWORDS));

	/* direct chats off: both one-to-one underrides get empty actions */
	result = NULL;
	lattice_notification_settings_set_enabled_async(settings, LATTICE_NOTIFICATION_TOGGLE_DIRECT, FALSE, NULL,
	                                                mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", PUSHRULES "underride/.m.rule.room_one_to_one/actions"), ==, 1);
	body = last_body(&f, "PUT", PUSHRULES "underride/.m.rule.encrypted_room_one_to_one/actions");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(body, "actions")), ==, 0);
	g_clear_pointer(&body, json_object_unref);

	/* calls on: notify with the ring sound */
	lattice_notification_settings_set_enabled_async(settings, LATTICE_NOTIFICATION_TOGGLE_CALLS, TRUE, NULL,
	                                                mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	body = last_body(&f, "PUT", PUSHRULES "underride/.m.rule.call/actions");
	actions = json_object_get_array_member(body, "actions");
	g_assert_cmpstr(json_array_get_string_element(actions, 0), ==, "notify");
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(actions, 1), "value"), ==, "ring");
	g_clear_pointer(&body, json_object_unref);

	/* mentions on: five rules, each highlighting */
	before = th_count_prefix(f.th, "PUT", PUSHRULES);
	lattice_notification_settings_set_enabled_async(settings, LATTICE_NOTIFICATION_TOGGLE_MENTIONS, TRUE, NULL,
	                                                mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", PUSHRULES) - before, ==, 5);
	body = last_body(&f, "PUT", PUSHRULES "content/.m.rule.contains_user_name/actions");
	g_assert_true(strstr(th_last_prefix(f.th, "PUT", PUSHRULES)->body, "highlight") != NULL);
	g_clear_pointer(&body, json_object_unref);

	/* mentions off: the rules are disabled, not made silent, so a mention
	 * still notifies where every message does */
	before = th_count_prefix(f.th, "PUT", PUSHRULES);
	lattice_notification_settings_set_enabled_async(settings, LATTICE_NOTIFICATION_TOGGLE_MENTIONS, FALSE, NULL,
	                                                mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", PUSHRULES) - before, ==, 5);
	body = last_body(&f, "PUT", PUSHRULES "override/.m.rule.is_user_mention/enabled");
	g_assert_false(json_object_get_boolean_member(body, "enabled"));
	g_clear_pointer(&body, json_object_unref);

	/* a room of version 12: its id has no server */
	lattice_notification_settings_set_room_level_async(settings, "!Zm9vYmFy", LATTICE_ROOM_NOTIFICATION_MUTE, NULL,
	                                                   mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_no_error(error);
	body = last_body(&f, "PUT", PUSHRULES "override/!Zm9vYmFy");
	g_clear_pointer(&body, json_object_unref);

	/* a keyword, trimmed: a content rule with that pattern */
	lattice_notification_settings_add_keyword_async(settings, "  lattice  ", NULL, mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	body = last_body(&f, "PUT", PUSHRULES "content/lattice");
	g_assert_cmpstr(json_object_get_string_member(body, "pattern"), ==, "lattice");
	g_clear_pointer(&body, json_object_unref);

	/* refused before any request: reserved, globs, empty, control, unknown */
	before = f.th->mock->requests->len;
	lattice_notification_settings_add_keyword_async(settings, ".m.rule.master", NULL, mock_store_result, &result);
	g_assert_false(run_edit(settings, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	lattice_notification_settings_add_keyword_async(settings, "a*b", NULL, mock_store_result, &result);
	g_assert_false(run_edit(settings, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	lattice_notification_settings_add_keyword_async(settings, "   ", NULL, mock_store_result, &result);
	g_assert_false(run_edit(settings, &result, &error));
	g_clear_error(&error);
	lattice_notification_settings_add_keyword_async(settings, "bad\x01word", NULL, mock_store_result, &result);
	g_assert_false(run_edit(settings, &result, &error));
	g_clear_error(&error);
	lattice_notification_settings_add_keyword_async(settings, "bad\xff", NULL, mock_store_result, &result);
	g_assert_false(run_edit(settings, &result, &error));
	g_clear_error(&error);
	lattice_notification_settings_remove_keyword_async(settings, "never-added", NULL, mock_store_result, &result);
	g_assert_false(run_edit(settings, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	lattice_notification_settings_set_room_level_async(settings, "not-a-room", LATTICE_ROOM_NOTIFICATION_MUTE, NULL,
	                                                   mock_store_result, &result);
	g_assert_false(run_edit(settings, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(f.th->mock->requests->len, ==, before);

	/* room levels: mentions-only is a room rule without actions */
	lattice_notification_settings_set_room_level_async(settings, MAIN_ROOM, LATTICE_ROOM_NOTIFICATION_MENTIONS, NULL,
	                                                   mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	body = last_body(&f, "PUT", PUSHRULES "room/" MAIN_ROOM);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(body, "actions")), ==, 0);
	g_clear_pointer(&body, json_object_unref);
	/* all messages: notify with sound */
	lattice_notification_settings_set_room_level_async(settings, MAIN_ROOM, LATTICE_ROOM_NOTIFICATION_ALL, NULL,
	                                                   mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	body = last_body(&f, "PUT", PUSHRULES "room/" MAIN_ROOM);
	g_assert_cmpstr(json_array_get_string_element(json_object_get_array_member(body, "actions"), 0), ==, "notify");
	g_clear_pointer(&body, json_object_unref);
	/* mute: an override rule matching the room id */
	lattice_notification_settings_set_room_level_async(settings, DM_ROOM, LATTICE_ROOM_NOTIFICATION_MUTE, NULL,
	                                                   mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	body = last_body(&f, "PUT", PUSHRULES "override/" DM_ROOM);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(body, "actions")), ==, 0);
	g_assert_true(strstr(th_last_prefix(f.th, "PUT", PUSHRULES "override/")->body, DM_ROOM) != NULL);
	g_clear_pointer(&body, json_object_unref);

	/* /notify through the composer: the same request */
	controller = lattice_chat_controller_new(MAIN_ROOM, lattice_account_get_timeline(f.account, MAIN_ROOM), NULL,
	                                         NULL);
	lattice_account_attach_controller(f.account, controller);
	before = th_count_prefix(f.th, "PUT", PUSHRULES "override/" MAIN_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "/notify mute", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", PUSHRULES "override/" MAIN_ROOM) == before + 1);
	/* an unknown level sends nothing */
	before = th_count_prefix(f.th, NULL, PUSHRULES);
	g_assert_true(lattice_chat_controller_send_text(controller, "/notify loudly", NULL, &error));
	th_spin(50);
	g_assert_cmpuint(th_count_prefix(f.th, NULL, PUSHRULES), ==, before);
	fixture_clear(&f);
}

/* ── settings: following the server ──────────────────────────────────── */

static void
on_changed(
	LatticeNotificationSettings *settings,
	gpointer                     user_data
){
	(void)settings;
	(*(guint *)user_data)++;
}

static void
test_settings_reflect(void)
{
	Fixture f = { 0 };
	LatticeNotificationSettings *settings;
	g_auto(GStrv) keywords = NULL;
	guint changed;
	GAsyncResult *result;
	g_autoptr(GError) error = NULL;

	fixture_init(&f);
	settings = lattice_account_get_notification_settings(f.account);
	changed = 0;
	g_signal_connect(settings, "changed", G_CALLBACK(on_changed), &changed);
	push_and_wait(&f, PUSH_RULES_BATCH("r1"));
	TH_WAIT_UNTIL(changed > 0);

	keywords = lattice_notification_settings_get_keywords(settings);
	g_assert_cmpuint(g_strv_length(keywords), ==, 1);
	g_assert_cmpstr(keywords[0], ==, "deploy");
	g_assert_cmpint(lattice_notification_settings_get_room_level(settings, MAIN_ROOM), ==,
	                LATTICE_ROOM_NOTIFICATION_MENTIONS);
	g_assert_cmpint(lattice_notification_settings_get_room_level(settings, DM_ROOM), ==,
	                LATTICE_ROOM_NOTIFICATION_MUTE);
	g_assert_cmpint(lattice_notification_settings_get_room_level(settings, ENC_ROOM), ==,
	                LATTICE_ROOM_NOTIFICATION_DEFAULT);
	g_assert_true(lattice_notification_settings_get_enabled(settings, LATTICE_NOTIFICATION_TOGGLE_GROUP));
	g_assert_true(lattice_notification_settings_get_enabled(settings, LATTICE_NOTIFICATION_TOGGLE_KEYWORDS));
	/* the pushed rules have no invite or call rule: those read as off */
	g_assert_false(lattice_notification_settings_get_enabled(settings, LATTICE_NOTIFICATION_TOGGLE_INVITES));
	g_assert_false(lattice_notification_settings_get_enabled(settings, LATTICE_NOTIFICATION_TOGGLE_CALLS));

	/* a duplicate keyword is refused locally */
	result = NULL;
	lattice_notification_settings_add_keyword_async(settings, "deploy", NULL, mock_store_result, &result);
	g_assert_false(run_edit(settings, &result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* removing a set keyword deletes its content rule */
	lattice_notification_settings_remove_keyword_async(settings, "deploy", NULL, mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_nonnull(th_last_prefix(f.th, "DELETE", PUSHRULES "content/deploy"));
	/* leaving the mute unmutes (DELETE the override) and adds nothing for DEFAULT */
	lattice_notification_settings_set_room_level_async(settings, DM_ROOM, LATTICE_ROOM_NOTIFICATION_DEFAULT, NULL,
	                                                   mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_nonnull(th_last_prefix(f.th, "DELETE", PUSHRULES "override/" DM_ROOM));
	/* back to the default level from mentions-only deletes the room rule */
	lattice_notification_settings_set_room_level_async(settings, MAIN_ROOM, LATTICE_ROOM_NOTIFICATION_DEFAULT, NULL,
	                                                   mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_nonnull(th_last_prefix(f.th, "DELETE", PUSHRULES "room/" MAIN_ROOM));
	fixture_clear(&f);
}

/* ── end-to-end encryption: judged on the plaintext ──────────────────── */

typedef struct
{
	LatticeAccountManager *manager;
	LatticeAccount        *account;
	GObject               *secrets;
	gchar                 *dir;
} Party;

static Party *
party_login(
	E2Server        *server,
	LatticeConfig   *config,
	const gchar     *user,
	const gchar     *password,
	LatticeNotifier *notifier
){
	Party *p;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;

	p = g_new0(Party, 1);
	p->manager = lattice_account_manager_new(config);
	p->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(p->manager, p->dir);
	p->secrets = G_OBJECT(matrix_secret_store_memory_new());
	g_assert_true(lattice_account_manager_set_secret_store(p->manager, p->secrets, &error));
	if (notifier != NULL)
		lattice_account_manager_set_notifier(p->manager, notifier);
	p->account = lattice_account_manager_new_account(p->manager, th_url(server->th), &error);
	g_assert_no_error(error);
	result = NULL;
	lattice_account_login_password_async(p->account, user, password, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(p->account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	TH_WAIT_UNTIL(lattice_security_center_get_crypto_state(lattice_account_get_security(p->account)) ==
	              LATTICE_CRYPTO_STATE_READY);
	TH_WAIT_UNTIL(lattice_account_get_room(p->account, E2_ROOM) != NULL);
	return p;
}

static void
party_free(
	Party *p
){
	lattice_account_manager_stop_all(p->manager);
	g_clear_object(&p->account);
	g_clear_object(&p->manager);
	g_clear_object(&p->secrets);
	g_free(p->dir);
	g_free(p);
}

/* Hands @user's sessions an m.push_rules through sync. */
static void
e2_set_push_rules(
	E2Server    *server,
	const gchar *user,
	const gchar *content_json
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *prefix = g_strconcat(user, "|", NULL);
	GHashTableIter iter;
	gpointer value;

	g_assert_true(json_parser_load_from_data(parser, content_json, -1, NULL));
	json_object_set_object_member(e2_child(server->account_data, user), "m.push_rules",
	                              json_object_ref(json_node_get_object(json_parser_get_root(parser))));
	g_hash_table_iter_init(&iter, server->tokens);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (g_str_has_prefix(value, prefix))
			json_object_set_boolean_member(e2_child(server->ad_pending, value), "m.push_rules", TRUE);
	e2_kick(server);
}

/* The newest row of @room_id whose body is @body. */
static LatticeTimelineItem *
find_body(
	Party       *p,
	const gchar *body
){
	GListModel *model;
	guint i;

	model = G_LIST_MODEL(lattice_account_get_timeline(p->account, E2_ROOM));
	for (i = g_list_model_get_n_items(model); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(model, i - 1);

		if (g_strcmp0(lattice_timeline_item_get_body(item), body) == 0)
			return item;
	}
	return NULL;
}

static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };

static void
test_encrypted_after_decryption(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(TestNotifier) notifier = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *event_id = NULL;
	LatticeTimelineItem *item;
	LatticeRoomListItem *row;
	LatticeNotification *n;
	Party *alice;
	Party *bob;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = th_config_new();
	g_assert_true(lattice_config_set_string(config, "security.share_keys_with", "all", &error));
	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", FALSE, &error));
	g_assert_true(lattice_config_set_boolean(config, "notifications.show_content", TRUE, &error));
	notifier = g_object_new(TEST_TYPE_NOTIFIER, NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", LATTICE_NOTIFIER(notifier));
	TH_WAIT_UNTIL(g_list_model_get_n_items(
		lattice_security_center_get_devices(lattice_account_get_security(alice->account), TH_BOB)) == 1);

	/* bob: the room at mentions-and-keywords, keyword "pineapple" */
	e2_set_push_rules(server, TH_BOB,
	                  "{\"global\":{\"override\":[],\"content\":[{\"rule_id\":\"pineapple\",\"default\":false,"
	                  "\"enabled\":true,\"pattern\":\"pineapple\",\"actions\":[\"notify\"," RULE_SOUND ","
	                  RULE_HIGHLIGHT "]}],\"room\":[{\"rule_id\":\"" E2_ROOM "\",\"default\":false,"
	                  "\"enabled\":true,\"actions\":[]}],\"sender\":[],\"underride\":["
	                  "{\"rule_id\":\".m.rule.encrypted\",\"default\":true,\"enabled\":true,\"conditions\":["
	                  "{\"kind\":\"event_match\",\"key\":\"type\",\"pattern\":\"m.room.encrypted\"}],"
	                  "\"actions\":[\"notify\"]}]}}");
	TH_WAIT_UNTIL(!lattice_notification_settings_get_server_default(
		lattice_account_get_notification_settings(bob->account)));

	controller = lattice_chat_controller_new(E2_ROOM, lattice_account_get_timeline(alice->account, E2_ROOM), NULL,
	                                         NULL);
	lattice_account_attach_controller(alice->account, controller);

	/* the keyword, with its key held back: it arrives undecryptable */
	server->hold_to_device = TRUE;
	g_assert_true(lattice_chat_controller_send_text(controller, "pineapple pizza tonight", NULL, &error));
	TH_WAIT_UNTIL((item = find_body(bob, "Unable to decrypt this message")) != NULL);
	event_id = g_strdup(lattice_timeline_item_get_event_id(item));
	th_spin(100);
	/* still waiting for its key: the server's view would have notified */
	g_assert_null(shown_event(notifier, event_id));

	/* the key arrives: judged on the plaintext, the keyword matches */
	e2_release_to_device(server);
	TH_WAIT_UNTIL(shown_event(notifier, event_id) != NULL);
	n = shown_event(notifier, event_id);
	g_assert_cmpint(lattice_notification_get_reason(n), ==, LATTICE_NOTIFICATION_REASON_HIGHLIGHT);
	g_assert_cmpstr(lattice_notification_get_body(n), ==, "pineapple pizza tonight");
	g_assert_true(lattice_notification_get_sound(n));
	/* exactly once, also after the wait would have run out */
	th_spin(LATTICE_BRIDGE_DECRYPT_WAIT_MS_FOR_TESTS);
	g_assert_cmpuint(notifier->shown->len, ==, 1);

	/* a plain message, decrypted at once: the room rule keeps it quiet */
	g_assert_true(lattice_chat_controller_send_text(controller, "nothing to see", NULL, &error));
	TH_WAIT_UNTIL(find_body(bob, "nothing to see") != NULL);
	th_spin(200);
	g_assert_cmpuint(notifier->shown->len, ==, 1);

	/* local unread counts: the server sent none; the rules say one
	 * highlighting message (the quiet one does not count) */
	row = lattice_room_list_model_lookup(lattice_account_get_rooms(bob->account), E2_ROOM);
	g_assert_nonnull(row);
	TH_WAIT_UNTIL(lattice_room_list_item_get_highlight_count(row) == 1);
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(row), ==, 1);

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* ── parsing and local settings ──────────────────────────────────────── */

static void
test_levels_parse(void)
{
	LatticeRoomNotificationLevel level;
	g_autoptr(GError) error = NULL;
	static const gchar *const bad[] = { "", "loud", "all mentions", "\xff", NULL };
	guint i;

	g_assert_true(lattice_room_notification_level_from_string(" ALL ", &level, &error));
	g_assert_cmpint(level, ==, LATTICE_ROOM_NOTIFICATION_ALL);
	g_assert_true(lattice_room_notification_level_from_string("keywords", &level, &error));
	g_assert_cmpint(level, ==, LATTICE_ROOM_NOTIFICATION_MENTIONS);
	g_assert_true(lattice_room_notification_level_from_string("off", &level, &error));
	g_assert_cmpint(level, ==, LATTICE_ROOM_NOTIFICATION_MUTE);
	g_assert_true(lattice_room_notification_level_from_string("default", &level, &error));
	g_assert_cmpint(level, ==, LATTICE_ROOM_NOTIFICATION_DEFAULT);
	for (i = 0; bad[i] != NULL; i++)
	{
		g_assert_false(lattice_room_notification_level_from_string(bad[i], &level, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	g_assert_false(lattice_room_notification_level_from_string(NULL, &level, &error));
	g_clear_error(&error);
	for (i = 0; i <= LATTICE_ROOM_NOTIFICATION_MUTE; i++)
	{
		g_assert_true(lattice_room_notification_level_from_string(
			lattice_room_notification_level_to_string((LatticeRoomNotificationLevel)i), &level, NULL));
		g_assert_cmpint(level, ==, i);
		g_assert_cmpstr(lattice_room_notification_level_get_label((LatticeRoomNotificationLevel)i), !=, "");
	}
	for (i = 0; i < LATTICE_NOTIFICATION_N_TOGGLES; i++)
	{
		g_assert_cmpstr(lattice_notification_toggle_get_label((LatticeNotificationToggle)i), !=, "");
		g_assert_cmpstr(lattice_notification_toggle_get_description((LatticeNotificationToggle)i), !=, "");
	}
}

static void
test_local(void)
{
	g_autoptr(LatticeNotificationSettings) settings = NULL;
	g_auto(GStrv) keywords = NULL;
	GAsyncResult *result;
	g_autoptr(GError) error = NULL;
	guint changed;

	settings = lattice_notification_settings_new_local();
	changed = 0;
	g_signal_connect(settings, "changed", G_CALLBACK(on_changed), &changed);
	g_assert_false(lattice_notification_settings_get_server_default(settings));
	g_assert_true(lattice_notification_settings_get_enabled(settings, LATTICE_NOTIFICATION_TOGGLE_GROUP));
	result = NULL;
	lattice_notification_settings_set_enabled_async(settings, LATTICE_NOTIFICATION_TOGGLE_GROUP, FALSE, NULL,
	                                                mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_false(lattice_notification_settings_get_enabled(settings, LATTICE_NOTIFICATION_TOGGLE_GROUP));
	lattice_notification_settings_add_keyword_async(settings, "release", NULL, mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	keywords = lattice_notification_settings_get_keywords(settings);
	g_assert_cmpstr(keywords[0], ==, "release");
	lattice_notification_settings_remove_keyword_async(settings, "release", NULL, mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	lattice_notification_settings_set_room_level_async(settings, "!a:b.c", LATTICE_ROOM_NOTIFICATION_MUTE, NULL,
	                                                   mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_cmpint(lattice_notification_settings_get_room_level(settings, "!a:b.c"), ==,
	                LATTICE_ROOM_NOTIFICATION_MUTE);
	lattice_notification_settings_set_room_level_async(settings, "!a:b.c", LATTICE_ROOM_NOTIFICATION_DEFAULT, NULL,
	                                                   mock_store_result, &result);
	g_assert_true(run_edit(settings, &result, &error));
	g_assert_cmpint(lattice_notification_settings_get_room_level(settings, "!a:b.c"), ==,
	                LATTICE_ROOM_NOTIFICATION_DEFAULT);
	g_assert_cmpuint(changed, ==, 5);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/notifications/levels-parse", test_levels_parse);
	g_test_add_func("/notifications/local", test_local);
	g_test_add_func("/notifications/decisions", test_decisions);
	g_test_add_func("/notifications/muted-room", test_muted_room);
	g_test_add_func("/notifications/muted-space", test_muted_space);
	g_test_add_func("/notifications/settings-requests", test_settings_requests);
	g_test_add_func("/notifications/settings-reflect", test_settings_reflect);
	g_test_add_func("/notifications/encrypted-after-decryption", test_encrypted_after_decryption);
	return g_test_run();
}
