/* test-lrgui-live.c - the libregnum frontend on an account
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The real client, laid out without a window, signed in to the scripted
 * homeserver through its own sign-in page.  With LATTICE_TEST_DAEMON
 * (`make test-through-daemon`) a lattice daemon has the account and the
 * client is one of its clients, as `lattice --lrg` is; without, it has the
 * account itself, as with --standalone.  The same assertions hold in both,
 * but for the cases about the daemon, which are skipped without one.
 */

#include "lattice-test-e2ee.h"
#include "lattice-test-lrg.h"

#define ROOM  "!secret:mock.test"
#define OTHER "!other:mock.test"

/* ── a desktop that counts notifications ─────────────────────────────── */

/* On a private D-Bus (GTestDBus), never the real session's.  Whoever has
 * the account notifies: the daemon, or the client that runs alone. */
static GTestDBus *test_bus;
static guint      shown;
static gchar     *shown_summary;
static gchar     *shown_body;
static guint8     shown_urgency;
static guint      shown_replaces;

static void
on_notify(
	GDBusConnection       *connection,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *interface,
	const gchar           *method,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	(void)user_data;
	if (g_strcmp0(method, "Notify") == 0)
	{
		g_free(shown_summary);
		g_free(shown_body);
		g_variant_get_child(parameters, 1, "u", &shown_replaces);
		g_variant_get_child(parameters, 3, "s", &shown_summary);
		g_variant_get_child(parameters, 4, "s", &shown_body);
		{
			g_autoptr(GVariant) hints = g_variant_get_child_value(parameters, 6);

			/* said, and never critical: that is shown through Do Not Disturb */
			g_assert_true(g_variant_lookup(hints, "urgency", "y", &shown_urgency));
			g_assert_cmpuint(shown_urgency, <, 2);
		}
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", ++shown));
	}
	else
		g_dbus_method_invocation_return_value(invocation, NULL);
}

static void
desktop_up(void)
{
	static const GDBusInterfaceVTable vtable = { on_notify, NULL, NULL, { NULL } };
	static const gchar xml[] =
		"<node><interface name='org.freedesktop.Notifications'>"
		"<method name='Notify'><arg type='s' direction='in'/><arg type='u' direction='in'/>"
		"<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
		"<arg type='as' direction='in'/><arg type='a{sv}' direction='in'/><arg type='i' direction='in'/>"
		"<arg type='u' direction='out'/></method>"
		"<method name='CloseNotification'><arg type='u' direction='in'/></method>"
		"</interface></node>";
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(xml, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = NULL;
	GDBusConnection *service;
	g_autoptr(GDBusConnection) shared = NULL;

	test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(test_bus);
	/* the end of the bus is not the end of the test */
	shared = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
	g_assert_no_error(error);
	g_dbus_connection_set_exit_on_close(shared, FALSE);
	/* kept for the life of the program */
	service = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(test_bus),
	                                                 G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
	                                                 G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
	g_assert_no_error(error);
	g_dbus_connection_register_object(service, "/org/freedesktop/Notifications", info->interfaces[0], &vtable, NULL,
	                                  NULL, &error);
	g_assert_no_error(error);
	reply = g_dbus_connection_call_sync(service, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
	                                    "RequestName", g_variant_new("(su)", "org.freedesktop.Notifications", 4), NULL,
	                                    G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);
	g_assert_no_error(error);
}

/* ── the two ends ────────────────────────────────────────────────────── */

typedef struct
{
	E2Server            *server;
	Client               c;
	gchar               *dir;
	GObject             *secrets;
	gboolean             passphrase;  /* the store asks for one */
	gboolean             proxy;       /* the client has matrix.proxy, the mock server itself */

	/* the daemon's side; NULL when the client has the account itself */
	LatticeApp          *app;
	LatticeDaemon       *daemon;
	LatticeDaemonClient *link;
} Live;

static gboolean
no_daemon(void)
{
	if (g_getenv("LATTICE_TEST_DAEMON") != NULL)
		return FALSE;
	g_test_skip("only through a daemon: make test-through-daemon");
	return TRUE;
}

static void
daemon_up(
	Live *l
){
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(GError) error = NULL;

	if (l->passphrase)
		g_assert_true(lattice_config_set_string(config, "security.secret_backend", "passphrase", NULL));
	l->app = lattice_app_new(config);
	lattice_account_manager_set_data_dir(lattice_app_get_accounts(l->app), l->dir);
	if (!l->passphrase)
		g_assert_true(lattice_account_manager_set_secret_store(lattice_app_get_accounts(l->app), l->secrets, &error));
	l->daemon = lattice_daemon_new(l->app);
	g_assert_true(lattice_daemon_start(l->daemon, &error));
	g_assert_no_error(error);
}

static void
daemon_down(
	Live *l
){
	gpointer app = l->app;

	lattice_daemon_shutdown(l->daemon);
	g_object_add_weak_pointer(app, &app);
	g_clear_object(&l->daemon);
	g_clear_object(&l->app);
	/* its account is a device: the next one must not meet it */
	TH_WAIT_UNTIL(app == NULL);
}

/* An event of @sender in @room, given to every device that is waiting. */
static void
post_state(
	Live        *l,
	const gchar *room,
	const gchar *type,
	const gchar *state_key,
	const gchar *sender,
	const gchar *content
){
	JsonObject *event = json_object_new();
	g_autofree gchar *id = g_strdup_printf("$live%u", ++l->server->next_event);

	json_object_set_string_member(event, "type", type);
	json_object_set_string_member(event, "event_id", id);
	json_object_set_string_member(event, "sender", sender);
	json_object_set_int_member(event, "origin_server_ts", g_get_real_time() / 1000);
	if (state_key != NULL)
		json_object_set_string_member(event, "state_key", state_key);
	json_object_set_object_member(event, "content", e2_parse(content));
	json_array_add_object_element(e2_array(json_object_get_object_member(l->server->rooms, room), "events"), event);
	e2_kick(l->server);
}

static void
post(
	Live        *l,
	const gchar *room,
	const gchar *type,
	const gchar *sender,
	const gchar *content
){
	/* the room's state, as against what is said in it */
	gboolean state = g_str_has_prefix(type, "m.room.") && strcmp(type, "m.room.message") != 0 && strcmp(type, "m.room.redaction") != 0 &&
	                 strcmp(type, "m.room.encrypted") != 0;

	post_state(l, room, type, state ? "" : NULL, sender, content);
}

static void
say(
	Live        *l,
	const gchar *room,
	const gchar *text
){
	g_autofree gchar *content = g_strdup_printf("{\"msgtype\":\"m.text\",\"body\":\"%s\"}", text);

	post(l, room, "m.room.message", TH_BOB, content);
}

static void client_start(Live *l);

/* The client with its sign-in page, and what is behind it. */
static void
live_init_store(
	Live     *l,
	gboolean  passphrase
){
	static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };
	gboolean proxy = l->proxy;

	memset(l, 0, sizeof(*l));
	l->proxy = proxy;
	l->passphrase = passphrase;
	l->server = e2_server_new();
	e2_create_room(l->server, ROOM, both);
	post(l, ROOM, "m.room.name", TH_BOB, "{\"name\":\"Kitchen\"}");
	say(l, ROOM, "soup is on");
	e2_create_room(l->server, OTHER, both);
	post(l, OTHER, "m.room.name", TH_BOB, "{\"name\":\"Garden\"}");
	/* a call service of our own server's; nobody is there */
	mock_homeserver_add_response(l->server->th->mock, "GET", "/_matrix/client/v1/rtc/transports", 200,
	                             "{\"transports\":[{\"type\":\"livekit\",\"livekit_service_url\":\"https://calls.mock.test/jwt\"}]}", NULL, NULL);
	l->dir = th_fresh_dir();
	l->secrets = G_OBJECT(matrix_secret_store_memory_new());
	if (g_getenv("LATTICE_TEST_DAEMON") != NULL)
		daemon_up(l);
	client_start(l);
	until_page(&l->c, LRG_PAGE_LOGIN, 1);
}

/* The client itself, over what is in the store already. */
static void
client_start(
	Live *l
){
	g_autoptr(GError) error = NULL;

	l->c.config = th_config_new();
	if (l->proxy)
		g_assert_true(lattice_config_set_string(l->c.config, "matrix.proxy", th_url(l->server->th), NULL));
	if (l->passphrase)
		g_assert_true(lattice_config_set_string(l->c.config, "security.secret_backend", "passphrase", NULL));
	l->c.app = lattice_app_new(l->c.config);
	lattice_account_manager_set_data_dir(lattice_app_get_accounts(l->c.app), l->dir);
	if (l->daemon != NULL)
	{
		lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(l->c.app));
		l->link = lattice_daemon_client_attach(l->c.app, "libregnum", LATTICE_DAEMON_CLIENT_WINDOW, NULL, &error);
		g_assert_no_error(error);
		g_assert_nonnull(l->link);
	}
	else if (!l->passphrase)
		g_assert_true(lattice_account_manager_set_secret_store(lattice_app_get_accounts(l->c.app), l->secrets, &error));
	l->c.self = g_object_new(LATTICE_TYPE_LRG_BACKEND, NULL);
	lattice_lrg_setup(l->c.self, l->c.app);
	lattice_lrg_set_focused(l->c.self, TRUE);
}

static void
live_init(
	Live *l
){
	live_init_store(l, FALSE);
}

/* What is behind a client that is gone. */
static void
live_clear_server(
	Live *l
){
	g_clear_object(&l->link);
	if (l->daemon != NULL)
		daemon_down(l);
	g_clear_object(&l->secrets);
	g_free(l->dir);
	th_spin(20);
	e2_server_free(l->server);
}

static void
live_clear(
	Live *l
){
	client_down(&l->c);
	live_clear_server(l);
}

/* Lets the main loop run until @cond, drawing on. */
#define LIVE_UNTIL(l, cond) \
	G_STMT_START { \
		gint64 until_ = g_get_monotonic_time() + 20 * G_USEC_PER_SEC; \
		while (!(cond)) \
		{ \
			if (g_get_monotonic_time() > until_) \
				g_error("timed out waiting for: %s", #cond); \
			frames(&(l)->c, 1280, 800, 1); \
			g_usleep(2000); \
		} \
	} G_STMT_END

/* From the server's address to the ways it offers. */
static void
ask_server(
	Live *l
){
	frames(&l->c, 1280, 800, 2);
	fill(&l->c, th_url(l->server->th));
	LIVE_UNTIL(l, lattice_lrg_dialog_n_choices(l->c.self) == 2);
}

/* The user's name, unless it is there from another try, and the password. */
static void
type_in(
	Live        *l,
	const gchar *password
){
	LrgWidget *field = lrg_canvas_get_focused_widget(l->c.self->canvas);

	g_assert_true(LRG_IS_TEXT_INPUT(field));
	if (!lrg_text_input_get_password_mode(LRG_TEXT_INPUT(field)))
		fill(&l->c, "alice");
	fill(&l->c, password);
}

static void
sign_in(
	Live        *l,
	const gchar *password
){
	press(&l->c, "RET");
	until_page(&l->c, LRG_PAGE_LOGIN, 2);
	frames(&l->c, 1280, 800, 2);
	type_in(l, password);
}

static LatticeTimelineItem *
find(
	Live        *l,
	const gchar *text
){
	guint n = l->c.self->pane->timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(l->c.self->pane->timeline)) : 0;
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(l->c.self->pane->timeline), i);

		if (g_strcmp0(lattice_timeline_item_get_body(item), text) == 0)
			return item;
	}
	return NULL;
}

static gboolean
is_state(
	Live             *l,
	const gchar      *text,
	LatticeSendState  state
){
	LatticeTimelineItem *item = find(l, text);

	return item != NULL && lattice_timeline_item_get_send_state(item) == state;
}

static guint
unread(
	Live        *l,
	const gchar *room
){
	LatticeRoomListItem *item = l->c.self->rooms != NULL ? lattice_room_list_model_lookup(l->c.self->rooms, room) : NULL;

	return item != NULL ? lattice_room_list_item_get_unread_count(item) : 0;
}

/* Signed in, @room open and its first message there. */
static void
live_ready_with(
	Live     *l,
	gboolean  proxy
){
	l->proxy = proxy;
	live_init(l);
	ask_server(l);
	sign_in(l, "correct horse");
	LIVE_UNTIL(l, l->c.self->page == LRG_PAGE_NONE);
	LIVE_UNTIL(l, l->c.self->rooms != NULL && lattice_room_list_model_lookup(l->c.self->rooms, ROOM) != NULL &&
	              lattice_room_list_model_lookup(l->c.self->rooms, OTHER) != NULL);
	lattice_lrg_open_room(l->c.self, ROOM);
	LIVE_UNTIL(l, find(l, "soup is on") != NULL);
}

static void
live_ready(
	Live *l
){
	live_ready_with(l, FALSE);
}

/* ── the cases ───────────────────────────────────────────────────────── */

static gboolean
password_typed(
	Live *l
){
	LrgWidget *field = lrg_canvas_get_focused_widget(l->c.self->canvas);
	const gchar *text = field != NULL && LRG_IS_TEXT_INPUT(field) ? lrg_text_input_get_text(LRG_TEXT_INPUT(field)) : NULL;

	/* an entry that was emptied has no text at all */
	return text != NULL && *text != '\0';
}

/* A wrong password stays on the page; the right one leads to the rooms, and
 * a message goes and comes. */
static void
test_sign_in(void)
{
	Live l = { 0 };

	if (no_font())
		return;
	live_init(&l);
	ask_server(&l);
	sign_in(&l, "not it");
	/* taken: the page is busy, or back already with an empty entry */
	LIVE_UNTIL(&l, lattice_lrg_dialog_n_fields(l.c.self) == 0 || !password_typed(&l));
	until_page(&l.c, LRG_PAGE_LOGIN, 2);
	frames(&l.c, 1280, 800, 2);
	/* only the password is asked for again, the name stays */
	g_assert_true(lrg_text_input_get_password_mode(LRG_TEXT_INPUT(lrg_canvas_get_focused_widget(l.c.self->canvas))));
	fill(&l.c, "correct horse");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	LIVE_UNTIL(&l, lattice_room_list_model_lookup(l.c.self->rooms, ROOM) != NULL);
	lattice_lrg_open_room(l.c.self, ROOM);
	LIVE_UNTIL(&l, find(&l, "soup is on") != NULL);
	lrg_text_area_set_text(l.c.self->pane->entry, "coming");
	lattice_lrg_composer_send(l.c.self->pane);
	LIVE_UNTIL(&l, is_state(&l, "coming", LATTICE_SEND_STATE_SENT));
	g_assert_cmpstr(lrg_text_area_get_text(l.c.self->pane->entry), ==, "");
	say(&l, ROOM, "bring bread");
	LIVE_UNTIL(&l, find(&l, "bring bread") != NULL);
	live_clear(&l);
}

/*
 * A daemon with a passphrase store asks in the middle of signing in.  The
 * sign-in page waits under the question: a wrong password is said there.
 */
static void
test_sign_in_store(void)
{
	Live l = { 0 };
	guint i;

	if (no_font() || no_daemon())
		return;
	live_init_store(&l, TRUE);
	ask_server(&l);
	sign_in(&l, "not it");
	until_page(&l.c, LRG_PAGE_PASSPHRASE, 2);
	frames(&l.c, 1280, 800, 2);
	fill(&l.c, "open sesame");
	fill(&l.c, "open sesame");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_LOGIN && lattice_lrg_dialog_n_fields(l.c.self) == 2);
	for (i = 0; i < 10; i++)
		frames(&l.c, 1280, 800, 1);
	g_assert_true(drew(&l.c, "Invalid username or password"));
	type_in(&l, "correct horse");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	LIVE_UNTIL(&l, lattice_room_list_model_lookup(l.c.self->rooms, ROOM) != NULL);
	live_clear(&l);
}

static void
pin(
	Live *l
){
	gboolean set = FALSE;

	lattice_app_lock_set_secret_async(lattice_app_get_app_lock(l->c.app), "1234-secret", NULL, on_secret_set, &set);
	LIVE_UNTIL(l, set);
}

/* The lock over the sign-in page: it goes on where it was, a sign-in that
 * fails meanwhile says so afterwards, and one that succeeds is done. */
static void
test_sign_in_locked(void)
{
	Live l = { 0 };
	LatticeAppLock *lock;
	guint i;

	if (no_font())
		return;
	live_init(&l);
	pin(&l);
	lock = lattice_app_get_app_lock(l.c.app);

	/* while the server is asked how to sign in */
	frames(&l.c, 1280, 800, 2);
	fill(&l.c, th_url(l.server->th));
	g_main_context_iteration(NULL, FALSE);
	g_assert_true(lattice_app_lock_lock(lock, NULL));
	until_page(&l.c, LRG_PAGE_LOCK, 1);
	for (i = 0; i < 50; i++)
	{
		frames(&l.c, 1280, 800, 1);
		g_usleep(2000);
	}
	fill(&l.c, "1234-secret");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_LOGIN && lattice_lrg_dialog_n_choices(l.c.self) == 2);

	/* while it refuses the password */
	sign_in(&l, "not it");
	g_main_context_iteration(NULL, FALSE);
	g_assert_true(lattice_app_lock_lock(lock, NULL));
	until_page(&l.c, LRG_PAGE_LOCK, 1);
	for (i = 0; i < 100; i++)
	{
		frames(&l.c, 1280, 800, 1);
		g_usleep(2000);
	}
	g_assert_false(drew(&l.c, "Invalid username or password"));
	fill(&l.c, "1234-secret");
	until_page(&l.c, LRG_PAGE_LOGIN, 2);
	frames(&l.c, 1280, 800, 3);
	g_assert_true(drew(&l.c, "Invalid username or password"));

	/* while it takes it */
	type_in(&l, "correct horse");
	g_main_context_iteration(NULL, FALSE);
	g_assert_true(lattice_app_lock_lock(lock, NULL));
	until_page(&l.c, LRG_PAGE_LOCK, 1);
	LIVE_UNTIL(&l, l.c.self->account != NULL && lattice_account_get_signed_in(l.c.self->account));
	fill(&l.c, "1234-secret");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	LIVE_UNTIL(&l, lattice_room_list_model_lookup(l.c.self->rooms, ROOM) != NULL);
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_NONE);
	live_clear(&l);
}

/* Back while the browser has the sign-in: to the server's name, and what
 * the cancelled sign-in says later changes nothing. */
static void
test_browser_back(void)
{
	Live l = { 0 };
	guint i;

	if (no_font())
		return;
	live_init(&l);
	ask_server(&l);
	press(&l.c, "2");
	frames(&l.c, 1280, 800, 3);
	g_assert_true(drew(&l.c, "Continue in your browser"));
	lattice_lrg_dialog_back(l.c.self);
	for (i = 0; i < 100; i++)
	{
		frames(&l.c, 1280, 800, 1);
		g_usleep(2000);
	}
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_LOGIN);
	g_assert_cmpuint(lattice_lrg_dialog_n_fields(l.c.self), ==, 1);
	live_clear(&l);
}

/* What arrives is read while somebody looks at the room, and only then; of
 * everything else there is a notification. */
static void
test_looking(void)
{
	Live l = { 0 };

	if (no_font())
		return;
	live_ready(&l);
	if (test_bus == NULL)
		g_test_message("no dbus-daemon: only the reading marks are checked");
	th_spin(100);
	shown = 0;
	say(&l, ROOM, "seen");
	LIVE_UNTIL(&l, find(&l, "seen") != NULL && unread(&l, ROOM) == 0);
	g_assert_true(lattice_lrg_shows_room(l.c.self->pane, ROOM));
	g_assert_false(lattice_lrg_shows_room(l.c.self->pane, OTHER));
	th_spin(100);
	g_assert_cmpuint(shown, ==, 0);

	/* the window behind another one */
	lattice_lrg_set_focused(l.c.self, FALSE);
	g_assert_false(lattice_lrg_shows_room(l.c.self->pane, ROOM));
	th_spin(50);
	say(&l, ROOM, "behind");
	LIVE_UNTIL(&l, find(&l, "behind") != NULL && unread(&l, ROOM) > 0);
	if (test_bus != NULL)
	{
		LIVE_UNTIL(&l, shown == 1);
		g_assert_nonnull(strstr(shown_summary, "Kitchen"));
	}
	lattice_lrg_set_focused(l.c.self, TRUE);
	LIVE_UNTIL(&l, unread(&l, ROOM) == 0);
	th_spin(50);

	/* beside another one it is on the screen, not read: it counts, and is told of */
	lattice_lrg_open_beside(l.c.self, OTHER, NULL);
	g_assert_cmpuint(l.c.self->panes->len, ==, 2);
	th_spin(50);
	say(&l, ROOM, "beside");
	LIVE_UNTIL(&l, unread(&l, ROOM) > 0);
	if (test_bus != NULL)
		LIVE_UNTIL(&l, shown == 2);
	/* looked at, it is read, and the other one is the one that is told of */
	lattice_lrg_panes_step(l.c.self, 1);
	LIVE_UNTIL(&l, unread(&l, ROOM) == 0);
	th_spin(50);
	say(&l, ROOM, "looked at");
	LIVE_UNTIL(&l, find(&l, "looked at") != NULL && unread(&l, ROOM) == 0);
	th_spin(100);
	if (test_bus != NULL)
		g_assert_cmpuint(shown, ==, 2);
	/* it comes to the front while nobody looks (the other one was left elsewhere): read when somebody does */
	lattice_lrg_set_focused(l.c.self, FALSE);
	th_spin(50);
	say(&l, OTHER, "nobody looks");
	LIVE_UNTIL(&l, unread(&l, OTHER) > 0);
	if (test_bus != NULL)
		LIVE_UNTIL(&l, shown == 3);
	lattice_lrg_panes_step(l.c.self, 1);
	g_assert_cmpstr(l.c.self->pane->room_id, ==, OTHER);
	th_spin(200);
	g_assert_cmpuint(unread(&l, OTHER), >, 0);
	lattice_lrg_set_focused(l.c.self, TRUE);
	LIVE_UNTIL(&l, unread(&l, OTHER) == 0);
	lattice_lrg_panes_close_others(l.c.self);

	/* the room closed: it is on nobody's screen any more */
	lattice_lrg_open_room(l.c.self, NULL);
	th_spin(50);
	say(&l, ROOM, "closed");
	if (test_bus != NULL)
		LIVE_UNTIL(&l, shown == 4);
	/* a mention is no emergency either */
	post(&l, ROOM, "m.room.message", TH_BOB, "{\"msgtype\":\"m.text\",\"body\":\"alice: look\",\"m.mentions\":"
	     "{\"user_ids\":[\"" TH_ALICE "\"]}}");
	LIVE_UNTIL(&l, lattice_room_list_item_get_highlight_count(lattice_room_list_model_lookup(l.c.self->rooms, ROOM)) > 0);
	if (test_bus != NULL)
	{
		LIVE_UNTIL(&l, shown == 5);
		g_assert_cmpuint(shown_urgency, ==, 1);
	}
	live_clear(&l);
}

/* The library's test clock: the machine slept for @us. */
void lattice_app_lock_add_suspended_internal(LatticeAppLock *self, gint64 us);

/* The machine slept past the lock's time: what wakes it closes the lock and
 * goes nowhere, whether a key, a button or a touch. */
static void
test_lock_after_sleep(void)
{
	Live l = { 0 };
	LrgCanvasInput input;
	LatticeAppLock *lock;

	if (no_font())
		return;
	live_ready(&l);
	lock = lattice_app_get_app_lock(l.c.app);
	pin(&l);
	g_assert_true(lattice_config_set_boolean(l.c.config, "security.app_lock", TRUE, NULL));
	lattice_app_lock_report_activity(lock);
	lrg_text_area_insert(l.c.self->pane->entry, "half a thought");

	/* a short one changes nothing, and nothing of the input is lost */
	lattice_app_lock_add_suspended_internal(lock, 30 * G_USEC_PER_SEC);
	lrg_canvas_input_init(&input);
	lrg_canvas_input_add_key(&input, GRL_KEY_ENTER);
	g_assert_false(lattice_lrg_lock_gate(l.c.self, &input));
	g_assert_cmpuint(input.n_keys, ==, 1);
	g_assert_false(lattice_app_lock_get_locked(lock));

	lattice_app_lock_add_suspended_internal(lock, (gint64)(lattice_app_lock_get_timeout(lock) + 1) * 60 * G_USEC_PER_SEC);
	input.buttons_down = input.buttons_pressed = LRG_CANVAS_BUTTON_MASK(GRL_MOUSE_BUTTON_LEFT);
	input.wheel_y = 3.0f;
	input.pointer_x = 700.0f;
	g_assert_true(lattice_lrg_lock_gate(l.c.self, &input));
	g_assert_true(lattice_app_lock_get_locked(lock));
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_LOCK);
	g_assert_cmpuint(input.n_keys, ==, 0);
	g_assert_cmpuint(input.n_chars, ==, 0);
	g_assert_cmpuint(input.n_touches, ==, 0);
	g_assert_cmpuint(input.buttons_down | input.buttons_pressed, ==, 0);
	g_assert_cmpfloat(input.wheel_y, ==, 0.0f);
	/* closed already: the lock's page gets what is typed */
	lrg_canvas_input_add_key(&input, GRL_KEY_ENTER);
	g_assert_false(lattice_lrg_lock_gate(l.c.self, &input));
	g_assert_cmpuint(input.n_keys, ==, 1);
	/* and nothing of the room is laid out behind it */
	g_hash_table_remove_all(l.c.self->labels);
	frames(&l.c, 1280, 800, 3);
	g_assert_false(drew(&l.c, "Kitchen"));
	fill(&l.c, "1234-secret");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	g_assert_cmpstr(lrg_text_area_get_text(l.c.self->pane->entry), ==, "half a thought");
	live_clear(&l);
}

/* A notification takes the place of one of the same room and account, never
 * that of a call (the only sign of an open microphone) or another account's. */
static void
test_notifications_apart(void)
{
	Live l = { 0 };
	LatticeNotifier *notifier;
	guint i;
	static const gchar *const accounts[] = { NULL, TH_ALICE, TH_BOB };

	if (no_font())
		return;
	if (test_bus == NULL)
	{
		g_test_skip("no dbus-daemon");
		return;
	}
	live_ready(&l);
	lattice_lrg_open_room(l.c.self, OTHER);
	notifier = LATTICE_NOTIFIER(l.c.self->notifier);
	th_spin(50);
	shown = 0;
	/* the call's, a message of alice's and one of bob's: three beside each other */
	for (i = 0; i < G_N_ELEMENTS(accounts); i++)
	{
		g_autoptr(LatticeNotification) note = lattice_notification_new(accounts[i], ROOM, NULL, "Kitchen", "x",
		                                                               LATTICE_NOTIFICATION_REASON_MESSAGE);

		g_assert_true(lattice_notifier_show(notifier, note, NULL));
		LIVE_UNTIL(&l, shown == i + 1);
		g_assert_cmpuint(shown_replaces, ==, 0);
		th_spin(20);
	}
	/* alice's own, not the call's (1) */
	{
		g_autoptr(LatticeNotification) note = lattice_notification_new(TH_ALICE, ROOM, NULL, "Kitchen", "y",
		                                                               LATTICE_NOTIFICATION_REASON_MESSAGE);

		g_assert_true(lattice_notifier_show(notifier, note, NULL));
		LIVE_UNTIL(&l, shown == 4);
		g_assert_cmpuint(shown_replaces, ==, 2);
	}
	/* the open room of the account that is shown is seen; the same room of
	 * another account is not */
	lattice_lrg_open_room(l.c.self, ROOM);
	lattice_lrg_set_focused(l.c.self, TRUE);
	g_assert_true(lattice_lrg_shows_room(l.c.self->pane, ROOM));
	{
		g_autoptr(LatticeNotification) seen = lattice_notification_new(TH_ALICE, ROOM, NULL, "Kitchen", "z",
		                                                               LATTICE_NOTIFICATION_REASON_MESSAGE);
		g_autoptr(LatticeNotification) other = lattice_notification_new(TH_BOB, ROOM, NULL, "Kitchen", "z",
		                                                                LATTICE_NOTIFICATION_REASON_MESSAGE);

		g_assert_true(lattice_notifier_show(notifier, seen, NULL));
		th_spin(50);
		g_assert_cmpuint(shown, ==, 4);
		g_assert_true(lattice_notifier_show(notifier, other, NULL));
		LIVE_UNTIL(&l, shown == 5);
	}
	live_clear(&l);
}

/* The lock is this client's: what arrives is not read behind it, and its
 * notification says nothing about it.  A room that opens behind the lock is
 * the one on screen afterwards. */
static void
test_lock(void)
{
	Live l = { 0 };
	LatticeAppLock *lock;

	if (no_font())
		return;
	live_ready(&l);
	lock = lattice_app_get_app_lock(l.c.app);
	pin(&l);
	th_spin(50);
	shown = 0;
	g_assert_true(lattice_app_lock_lock(lock, NULL));
	until_page(&l.c, LRG_PAGE_LOCK, 1);
	g_hash_table_remove_all(l.c.self->labels);
	say(&l, ROOM, "while locked");
	LIVE_UNTIL(&l, unread(&l, ROOM) > 0);
	frames(&l.c, 1280, 800, 5);
	g_assert_false(drew(&l.c, "Kitchen"));
	g_assert_false(drew(&l.c, "while locked"));
	if (test_bus != NULL)
	{
		LIVE_UNTIL(&l, shown == 1);
		g_assert_null(strstr(shown_summary, "Kitchen"));
		g_assert_null(strstr(shown_body, "while locked"));
	}
	lattice_lrg_open_room(l.c.self, OTHER);
	fill(&l.c, "1234-secret");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	th_spin(50);
	shown = 0;
	say(&l, OTHER, "here now");
	LIVE_UNTIL(&l, find(&l, "here now") != NULL && unread(&l, OTHER) == 0);
	th_spin(100);
	g_assert_cmpuint(shown, ==, 0);
	/* and the one left is not */
	say(&l, ROOM, "over there");
	if (test_bus != NULL)
		LIVE_UNTIL(&l, shown == 1);
	live_clear(&l);
}

static guint
n_reactions(
	Live        *l,
	const gchar *text
){
	LatticeTimelineItem *item = find(l, text);

	return item != NULL ? g_list_model_get_n_items(lattice_timeline_item_get_reactions(item)) : 0;
}

/* What the messages' menu, the picker and the file row do reaches the
 * server: a reaction, a reply, an edit, a file with its caption, a poll and
 * a vote in it.  (Its homeserver knows no removals: /lrgui/remove.) */
static void
test_conversation(void)
{
	Live l = { 0 };
	g_autofree gchar *path = NULL;
	g_autoptr(LatticePollAnswer) answer = NULL;
	LatticeLrgHit vote;
	LatticeTimelineItem *item;
	guint uploads;

	if (no_font())
		return;
	live_ready(&l);

	/* the server's own reaction event comes back and is counted once */
	lattice_lrg_message_action(l.c.self, find(&l, "soup is on"), "react");
	g_assert_true(lattice_lrg_picker_is_open(l.c.self));
	press(&l.c, "RET");
	LIVE_UNTIL(&l, n_reactions(&l, "soup is on") == 1);

	lattice_lrg_message_action(l.c.self, find(&l, "soup is on"), "reply");
	lrg_text_area_set_text(l.c.self->pane->entry, "smells good");
	lattice_lrg_composer_send(l.c.self->pane);
	LIVE_UNTIL(&l, is_state(&l, "smells good", LATTICE_SEND_STATE_SENT));
	g_assert_nonnull(lattice_timeline_item_get_reply_to(find(&l, "smells good")));

	lattice_lrg_message_action(l.c.self, find(&l, "smells good"), "edit");
	g_assert_cmpstr(lrg_text_area_get_text(l.c.self->pane->entry), ==, "smells good");
	lrg_text_area_set_text(l.c.self->pane->entry, "smells great");
	lattice_lrg_composer_send(l.c.self->pane);
	LIVE_UNTIL(&l, find(&l, "smells great") != NULL && lattice_timeline_item_get_edited(find(&l, "smells great")));

	/* a file by its path, as the chooser, a drop and a paste end up */
	path = g_build_filename(l.dir, "recipe.txt", NULL);
	g_assert_true(g_file_set_contents(path, "onions, stock, patience", -1, NULL));
	uploads = l.server->th->uploads;
	lattice_lrg_attach_path(l.c.self->pane, path);
	LIVE_UNTIL(&l, lattice_lrg_attach_count(l.c.self->pane) == 1);
	lrg_text_area_set_text(l.c.self->pane->entry, "how it is made");
	lattice_lrg_composer_send(l.c.self->pane);
	LIVE_UNTIL(&l, lattice_lrg_attach_count(l.c.self->pane) == 0);
	LIVE_UNTIL(&l, is_state(&l, "how it is made", LATTICE_SEND_STATE_SENT));
	g_assert_cmpuint(l.server->th->uploads, ==, uploads + 1);
	g_assert_cmpstr(lattice_timeline_item_get_media_filename(find(&l, "how it is made")), ==, "recipe.txt");

	/* a poll, and a click on its second answer */
	lrg_text_area_set_text(l.c.self->pane->entry, "/poll Seconds? | Yes | No");
	lattice_lrg_composer_send(l.c.self->pane);
	LIVE_UNTIL(&l, find(&l, "Seconds?") != NULL && lattice_timeline_item_get_poll(find(&l, "Seconds?")) != NULL &&
	               lattice_poll_can_vote(lattice_timeline_item_get_poll(find(&l, "Seconds?"))));
	item = find(&l, "Seconds?");
	answer = g_list_model_get_item(lattice_poll_get_answers(lattice_timeline_item_get_poll(item)), 1);
	memset(&vote, 0, sizeof(vote));
	vote.id = LATTICE_LRG_HIT_VOTE;
	vote.data = g_strdup(lattice_poll_answer_get_id(answer));
	g_assert_true(lattice_lrg_card_clicked(l.c.self->pane, item, &vote));
	LIVE_UNTIL(&l, lattice_poll_get_n_voters(lattice_timeline_item_get_poll(find(&l, "Seconds?"))) == 1);
	g_free(vote.data);
	live_clear(&l);
}

/* The row @id of the form on top, given @text through its entry. */
static void
form_give(
	Live        *l,
	const gchar *id,
	const gchar *text
){
	LatticeLrgForm *form = lattice_lrg_form_top(l->c.self);

	g_assert_nonnull(lattice_lrg_form_find(form->rows, id));
	g_free(form->selected);
	form->selected = g_strdup(id);
	press(&l->c, "RET");
	g_assert_true(lrg_canvas_get_focused_widget(l->c.self->canvas) == LRG_WIDGET(l->c.self->form_editor));
	fill(&l->c, text);
	frames(&l->c, 1280, 800, 2);
}

/* Profile, a refused deactivation, two passwords that differ, another
 * account begun and left, and signing out: on an account, both ways. */
static void
test_accounts(void)
{
	Live l = { 0 };
	LatticeLrgForm *form;

	if (no_font())
		return;
	live_ready(&l);
	g_assert_true(lattice_commands_run(l.c.self->commands, "accounts"));
	form = lattice_lrg_form_top(l.c.self);
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "account:" TH_ALICE));

	form_give(&l, "deactivate", "yes please");
	g_assert_nonnull(strstr(form->note, "nothing was done"));
	form_give(&l, "password", "one new password");
	form_give(&l, "password-again", "another one");
	g_assert_nonnull(strstr(form->note, "not the same"));
	g_assert_false(lattice_lrg_form_find(form->rows, "password-again")->enabled);

	/* the sign-in page can be left while somebody is signed in */
	g_free(form->selected);
	form->selected = g_strdup("add");
	press(&l.c, "RET");
	until_page(&l.c, LRG_PAGE_LOGIN, 1);
	lattice_lrg_dialog_back(l.c.self);
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	g_assert_cmpstr(l.c.self->pane->room_id, ==, ROOM);

	/* signed out: the room is gone, and the page is there without a way out */
	lattice_lrg_open_accounts(l.c.self);
	form = lattice_lrg_form_top(l.c.self);
	g_free(form->selected);
	form->selected = g_strdup("sign-out");
	press(&l.c, "RET");
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&l.c, "y");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_LOGIN);
	g_assert_null(l.c.self->pane->room_id);
	live_clear(&l);
}

/* The daemon gone while a file waits: it stays, says so, and goes later. */
static void
test_file_waits_for_daemon(void)
{
	Live l = { 0 };
	g_autofree gchar *path = NULL;
	g_autofree gchar *txn_id = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	guint uploads;

	if (no_font() || no_daemon())
		return;
	live_ready(&l);
	path = g_build_filename(l.dir, "recipe.txt", NULL);
	g_assert_true(g_file_set_contents(path, "onions", -1, NULL));
	lattice_lrg_open_picker(l.c.self, LATTICE_LRG_PICK_STICKER, NULL);
	lattice_lrg_close_picker(l.c.self);
	daemon_down(&l);
	LIVE_UNTIL(&l, !lattice_daemon_client_get_connected(l.link));
	lattice_lrg_attach_path(l.c.self->pane, path);
	LIVE_UNTIL(&l, lattice_lrg_attach_count(l.c.self->pane) == 1);
	lattice_lrg_composer_send(l.c.self->pane);
	/* a message marked "Not sent", with the file kept for later */
	LIVE_UNTIL(&l, is_state(&l, "recipe.txt", LATTICE_SEND_STATE_FAILED));
	daemon_up(&l);
	lattice_account_manager_load_async(lattice_app_get_accounts(l.app), NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(lattice_app_get_accounts(l.app), result, &error));
	g_clear_object(&result);
	LIVE_UNTIL(&l, lattice_daemon_client_get_connected(l.link));
	LIVE_UNTIL(&l, lattice_app_get_sync_state(l.c.app) == LATTICE_SYNC_STATE_ONLINE);
	LIVE_UNTIL(&l, is_state(&l, "recipe.txt", LATTICE_SEND_STATE_FAILED));
	uploads = l.server->th->uploads;
	txn_id = g_strdup(lattice_timeline_item_get_txn_id(find(&l, "recipe.txt")));
	g_assert_true(lattice_chat_controller_retry(l.c.self->pane->controller, txn_id, &error));
	g_assert_no_error(error);
	LIVE_UNTIL(&l, is_state(&l, "recipe.txt", LATTICE_SEND_STATE_SENT));
	g_assert_cmpuint(l.server->th->uploads, ==, uploads + 1);
	live_clear(&l);
}

/* The daemon goes and comes back: the room stays on screen, what is being
 * written stays, what could not be sent stays and goes out afterwards. */
static void
test_daemon_restarts(void)
{
	Live l = { 0 };
	LatticeTimelineItem *item;
	g_autofree gchar *txn_id = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	if (no_font() || no_daemon())
		return;
	live_ready(&l);
	daemon_down(&l);
	LIVE_UNTIL(&l, !lattice_daemon_client_get_connected(l.link));
	LIVE_UNTIL(&l, drew(&l.c, "The lattice daemon is not running"));
	g_assert_cmpstr(l.c.self->pane->room_id, ==, ROOM);
	g_assert_nonnull(find(&l, "soup is on"));
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_NONE);
	lrg_text_area_set_text(l.c.self->pane->entry, "into the void");
	lattice_lrg_composer_send(l.c.self->pane);
	LIVE_UNTIL(&l, is_state(&l, "into the void", LATTICE_SEND_STATE_FAILED));
	lrg_text_area_set_text(l.c.self->pane->entry, "half a thought");

	daemon_up(&l);
	lattice_account_manager_load_async(lattice_app_get_accounts(l.app), NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(lattice_app_get_accounts(l.app), result, &error));
	g_clear_object(&result);
	LIVE_UNTIL(&l, lattice_daemon_client_get_connected(l.link));
	LIVE_UNTIL(&l, lattice_app_get_sync_state(l.c.app) == LATTICE_SYNC_STATE_ONLINE);
	th_spin(200);
	g_assert_cmpstr(l.c.self->pane->room_id, ==, ROOM);
	g_assert_cmpstr(lrg_text_area_get_text(l.c.self->pane->entry), ==, "half a thought");
	LIVE_UNTIL(&l, find(&l, "soup is on") != NULL);
	g_assert_true(is_state(&l, "into the void", LATTICE_SEND_STATE_FAILED));
	item = find(&l, "into the void");
	txn_id = g_strdup(lattice_timeline_item_get_txn_id(item));
	g_assert_true(lattice_chat_controller_retry(l.c.self->pane->controller, txn_id, &error));
	g_assert_no_error(error);
	LIVE_UNTIL(&l, is_state(&l, "into the void", LATTICE_SEND_STATE_SENT));

	/* the new daemon knows what is on this screen */
	shown = 0;
	say(&l, ROOM, "welcome back");
	LIVE_UNTIL(&l, find(&l, "welcome back") != NULL && unread(&l, ROOM) == 0);
	th_spin(100);
	g_assert_cmpuint(shown, ==, 0);
	live_clear(&l);
}

/* Another program signs in while this one asks who to be. */
static void
test_signed_in_elsewhere(void)
{
	Live l = { 0 };
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	if (no_font() || no_daemon())
		return;
	live_init(&l);
	/* the page is under the lock meanwhile */
	pin(&l);
	g_assert_true(lattice_app_lock_lock(lattice_app_get_app_lock(l.c.app), NULL));
	until_page(&l.c, LRG_PAGE_LOCK, 1);
	frames(&l.c, 1280, 800, 2);
	account = lattice_account_manager_new_account(lattice_app_get_accounts(l.app), th_url(l.server->th), &error);
	g_assert_no_error(error);
	lattice_account_login_password_async(account, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(account, result, &error));
	g_clear_object(&result);
	/* unlocked, there is nobody left to ask for */
	th_spin(100);
	fill(&l.c, "1234-secret");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	/* its icon was clicked for a room */
	LIVE_UNTIL(&l, lattice_room_list_model_lookup(l.c.self->rooms, OTHER) != NULL);
	lattice_daemon_present(l.daemon, TH_ALICE, OTHER, NULL);
	LIVE_UNTIL(&l, g_strcmp0(l.c.self->pane->room_id, OTHER) == 0);
	g_clear_object(&account);
	live_clear(&l);
}

/* The passphrase answered in another client: the question goes here too. */
static void
on_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *answer = g_task_propagate_pointer(G_TASK(result), &error);

	(void)source;
	g_assert_null(answer);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	(*(guint *)user_data)++;
}

static void
test_question_withdrawn(void)
{
	Live l = { 0 };
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	GTask *task;
	guint answers = 0;

	if (no_font())
		return;
	live_ready(&l);
	task = g_task_new(NULL, cancellable, on_answered, &answers);
	lattice_lrg_ask_passphrase(l.c.self, "Unlock", "The store needs its passphrase", FALSE, task);
	g_object_unref(task);
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_PASSPHRASE);
	frames(&l.c, 1280, 800, 2);
	g_cancellable_cancel(cancellable);
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE && answers == 1);
	th_spin(50);
	g_assert_cmpuint(answers, ==, 1);
	g_assert_cmpstr(l.c.self->pane->room_id, ==, ROOM);
	live_clear(&l);
}

/* Chooses a row of the page in front, in whichever section it is. */
static LatticeLrgFormRow *
choose_row(
	Live        *l,
	const gchar *id
){
	LatticeLrgForm *form = lattice_lrg_form_top(l->c.self);
	LatticeLrgFormRow *row = lattice_lrg_form_find(form->rows, id);

	if (row == NULL)
		g_error("no row %s in %s", id, form->funcs->name);
	g_free(form->section);
	form->section = g_strdup(row->section);
	lattice_lrg_form_update(form);
	g_free(form->selected);
	form->selected = g_strdup(id);
	frames(&l->c, 1280, 800, 2);
	return lattice_lrg_form_find(form->rows, id);
}

/* The body of the newest request to @path of the room, or NULL. */
static const gchar *
sent_to_room(
	Live        *l,
	const gchar *method,
	const gchar *what
){
	g_autofree gchar *path = g_strconcat("/_matrix/client/v3/rooms/" ROOM "/", what, NULL);
	const MockRequest *request = th_last_prefix(l->server->th, method, path);

	return request != NULL ? request->body : NULL;
}

/* The row of @id shows @value by now (the rows are made anew all the time). */
static gboolean
row_shows(
	Live        *l,
	const gchar *id,
	const gchar *value
){
	LatticeLrgForm *form = lattice_lrg_form_top(l->c.self);
	LatticeLrgFormRow *row = form != NULL ? lattice_lrg_form_find(form->rows, id) : NULL;

	return row != NULL && g_strcmp0(row->value, value) == 0;
}

/*
 * The room's pages: what may not be changed takes nothing, what cannot be
 * taken back is asked about, and what is shown is what the room has.
 */
static void
test_room_page(void)
{
	Live l = { 0 };
	LatticeLrgForm *form;
	LatticeRoom *room;

	if (no_font())
		return;
	live_ready(&l);
	room = lattice_app_get_room(l.c.app, ROOM);
	g_assert_true(lattice_commands_run(l.c.self->commands, "room-settings"));
	form = lattice_lrg_form_top(l.c.self);
	g_assert_cmpstr(form->funcs->name, ==, "room");
	g_assert_cmpstr(form->section, ==, "settings");
	LIVE_UNTIL(&l, lattice_room_get_ready(room) && row_shows(&l, "name", "Kitchen"));
	post(&l, ROOM, "m.room.power_levels", TH_BOB, "{\"users\":{\"" TH_BOB "\":100},\"state_default\":50}");
	LIVE_UNTIL(&l, !lattice_lrg_form_find(form->rows, "name")->enabled);
	(void)choose_row(&l, "name");
	press(&l.c, "RET");
	g_assert_false(form->editing);

	/* now the user is an admin, and the open page says so by itself */
	post(&l, ROOM, "m.room.power_levels", TH_BOB,
	     "{\"users\":{\"" TH_ALICE "\":100,\"" TH_BOB "\":50},\"state_default\":50}");
	LIVE_UNTIL(&l, lattice_lrg_form_find(form->rows, "name") != NULL && lattice_lrg_form_find(form->rows, "name")->enabled);
	(void)choose_row(&l, "name");
	form_give(&l, "name", "Pantry");
	LIVE_UNTIL(&l, sent_to_room(&l, "PUT", "state/m.room.name") != NULL);
	g_assert_nonnull(strstr(sent_to_room(&l, "PUT", "state/m.room.name"), "Pantry"));
	/* the room is still called what the server says */
	g_assert_true(row_shows(&l, "name", "Kitchen"));
	post(&l, ROOM, "m.room.name", TH_BOB, "{\"name\":\"Larder\"}");
	LIVE_UNTIL(&l, row_shows(&l, "name", "Larder"));

	/* server access: a bad name is refused here, a good one is asked about */
	(void)choose_row(&l, "acl-deny");
	form_give(&l, "acl-deny", "evil.example, not a server!");
	(void)choose_row(&l, "acl-allow");
	form_give(&l, "acl-allow", "*");
	(void)choose_row(&l, "acl-apply");
	press(&l.c, "RET");
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&l.c, "y");
	LIVE_UNTIL(&l, form->note != NULL && l.c.self->page == LRG_PAGE_NONE);
	g_assert_null(sent_to_room(&l, "PUT", "state/m.room.server_acl"));
	/* a sync in between does not take away what was typed */
	post(&l, ROOM, "m.room.topic", TH_BOB, "{\"topic\":\"jars\"}");
	LIVE_UNTIL(&l, row_shows(&l, "topic", "jars"));
	g_assert_true(row_shows(&l, "acl-deny", "evil.example, not a server!"));
	(void)choose_row(&l, "spaces");
	form_give(&l, "spaces", "!club:mock.test");
	(void)choose_row(&l, "acl-deny");
	form_give(&l, "acl-deny", "evil.example");
	(void)choose_row(&l, "acl-apply");
	press(&l.c, "RET");
	press(&l.c, "y");
	LIVE_UNTIL(&l, sent_to_room(&l, "PUT", "state/m.room.server_acl") != NULL);
	g_assert_nonnull(strstr(sent_to_room(&l, "PUT", "state/m.room.server_acl"), "evil.example"));

	/* that was about servers: what was typed about spaces waits on */
	LIVE_UNTIL(&l, g_strcmp0(form->note, "Done") == 0);
	g_assert_true(row_shows(&l, "spaces", "!club:mock.test"));

	/* the row at the top is the room's link */
	(void)choose_row(&l, "who");
	press(&l.c, "RET");
	g_assert_nonnull(strstr(form->note, "copied"));

	/* one member: never without a question; the reason goes along */
	(void)choose_row(&l, "member:" TH_BOB);
	press(&l.c, "RET");
	form = lattice_lrg_form_top(l.c.self);
	g_assert_cmpstr(form->funcs->name, ==, "member");
	g_assert_true(row_shows(&l, "role", "50"));
	/* an equal cannot be demoted again: asked about */
	form->funcs->set(form, "role", "100");
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&l.c, "ESC");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	g_assert_null(sent_to_room(&l, "PUT", "state/m.room.power_levels"));
	(void)choose_row(&l, "reason");
	form_give(&l, "reason", "ate the soup");
	(void)choose_row(&l, "kick");
	press(&l.c, "RET");
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&l.c, "ESC");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	g_assert_null(sent_to_room(&l, "POST", "kick"));
	(void)choose_row(&l, "kick");
	press(&l.c, "RET");
	press(&l.c, "y");
	LIVE_UNTIL(&l, sent_to_room(&l, "POST", "kick") != NULL);
	g_assert_nonnull(strstr(sent_to_room(&l, "POST", "kick"), "ate the soup"));

	/* oneself: nothing to do to */
	press(&l.c, "ESC");
	(void)choose_row(&l, "member:" TH_ALICE);
	press(&l.c, "RET");
	form = lattice_lrg_form_top(l.c.self);
	g_assert_null(lattice_lrg_form_find(form->rows, "kick"));
	g_assert_null(lattice_lrg_form_find(form->rows, "ban"));
	g_assert_null(lattice_lrg_form_find(form->rows, "report"));

	/* somebody met in another room is asked there, not in the one that is open */
	lattice_lrg_close_forms(l.c.self);
	{
		guint here = th_count_prefix(l.server->th, "PUT", "/_matrix/client/v3/rooms/" ROOM "/send/");
		guint there = th_count_prefix(l.server->th, "PUT", "/_matrix/client/v3/rooms/" OTHER "/send/");

		lattice_lrg_open_devices_of(l.c.self, OTHER, TH_BOB);
		(void)choose_row(&l, "verify");
		press(&l.c, "RET");
		LIVE_UNTIL(&l, th_count_prefix(l.server->th, "PUT", "/_matrix/client/v3/rooms/" OTHER "/send/") > there);
		g_assert_cmpuint(th_count_prefix(l.server->th, "PUT", "/_matrix/client/v3/rooms/" ROOM "/send/"), ==, here);
	}

	/* closed with a change still on its way */
	lattice_lrg_close_forms(l.c.self);
	post(&l, ROOM, "m.room.name", TH_BOB, "{\"name\":\"Cellar\"}");
	LIVE_UNTIL(&l, g_strcmp0(lattice_room_get_name(room), "Cellar") == 0);
	live_clear(&l);
}

/* The directory, a preview, a new room: what the server is asked for, and what comes back. */
static void
test_find(void)
{
	Live l = { 0 };
	LatticeLrgForm *form;
	const MockRequest *request;

	if (no_font())
		return;
	live_ready(&l);
	lattice_lrg_open_directory(l.c.self, "square");
	form = lattice_lrg_form_top(l.c.self);
	LIVE_UNTIL(&l, lattice_lrg_form_find(form->rows, "room:0") != NULL);
	/* the entry without a room id is dropped, the control character too, and no picture from the web is kept */
	g_assert_null(lattice_lrg_form_find(form->rows, "room:1"));
	g_assert_null(strchr(lattice_lrg_form_find(form->rows, "room:0")->title, '\a'));
	g_assert_cmpstr(lattice_lrg_form_find(form->rows, "room:0")->mxc, ==, "");
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "more"));
	request = th_last_prefix(l.server->th, "POST", "/_matrix/client/v3/publicRooms");
	g_assert_nonnull(strstr(request->body, "square"));

	/* the server has no preview: that is said, and joining may still be tried */
	(void)choose_row(&l, "room:0");
	press(&l.c, "RET");
	LIVE_UNTIL(&l, lattice_lrg_form_find(lattice_lrg_form_top(l.c.self)->rows, "join") != NULL);
	(void)choose_row(&l, "join");
	press(&l.c, "RET");
	LIVE_UNTIL(&l, th_last_prefix(l.server->th, "POST", "/_matrix/client/v3/join/") != NULL);
	/* it opens once it is in the room list, not before */
	LIVE_UNTIL(&l, !lattice_lrg_form_is_open(l.c.self));
	g_assert_cmpstr(l.c.self->pane->room_id, ==, ROOM);
	{
		const gchar *both[] = { TH_ALICE, TH_BOB, NULL };

		e2_create_room(l.server, "!joined:mock.test", both);
	}
	LIVE_UNTIL(&l, g_strcmp0(l.c.self->pane->room_id, "!joined:mock.test") == 0);

	/* a new room, encrypted because nothing else was said */
	lattice_lrg_open_new(l.c.self, LATTICE_LRG_NEW_ROOM);
	form_give(&l, "name", "Cellar");
	form_give(&l, "people", TH_BOB);
	(void)choose_row(&l, "make");
	press(&l.c, "RET");
	LIVE_UNTIL(&l, th_last_prefix(l.server->th, "POST", "/_matrix/client/v3/createRoom") != NULL);
	request = th_last_prefix(l.server->th, "POST", "/_matrix/client/v3/createRoom");
	g_assert_nonnull(strstr(request->body, "Cellar"));
	g_assert_nonnull(strstr(request->body, "m.room.encryption"));
	g_assert_nonnull(strstr(request->body, TH_BOB));
	LIVE_UNTIL(&l, !lattice_lrg_form_is_open(l.c.self));
	live_clear(&l);
}

/*
 * A call whose people use another server's call service: the question names
 * it, and until it is answered nothing is sent to anybody.
 */
static void
test_call_server(void)
{
	Live l = { 0 };
	LatticeCall *call;
	LatticeLrgForm *form;
	gint64 now = g_get_real_time() / 1000;
	g_autofree gchar *content = g_strdup_printf(
		"{\"application\":\"m.call\",\"call_id\":\"\",\"scope\":\"m.room\",\"device_id\":\"BOBDEVICE\",\"created_ts\":%" G_GINT64_FORMAT ","
		"\"expires\":14400000,\"focus_active\":{\"type\":\"livekit\",\"focus_selection\":\"oldest_membership\"},"
		"\"foci_preferred\":[{\"type\":\"livekit\",\"livekit_service_url\":\"https://calls.elsewhere.example/livekit/jwt\","
		"\"livekit_alias\":\"" OTHER "\"}]}", now - 60000);

	if (no_font())
		return;
	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	live_ready(&l);
	lattice_lrg_open_room(l.c.self, OTHER);
	call = l.c.self->pane->call;
	g_assert_nonnull(call);
	post_state(&l, OTHER, "org.matrix.msc3401.call.member", "_" TH_BOB "_BOBDEVICE_m.call", TH_BOB, content);
	LIVE_UNTIL(&l, lattice_call_get_ongoing(call));
	g_assert_true(lattice_commands_run(l.c.self->commands, "voice-call"));
	LIVE_UNTIL(&l, lattice_lrg_form_is_open(l.c.self));
	form = lattice_lrg_form_top(l.c.self);
	g_assert_cmpstr(form->funcs->name, ==, "call-server");
	g_assert_nonnull(strstr(((LatticeLrgFormRow *)g_ptr_array_index(form->rows, 0))->title, "calls.elsewhere.example"));
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_IDLE);
	/* waved away: not joined, nobody told */
	lattice_lrg_close_forms(l.c.self);
	frames(&l.c, 1280, 800, 5);
	g_assert_false(lattice_call_get_joined(call));
	g_assert_cmpuint(mock_homeserver_count(l.server->th->mock, "/_matrix/client/v3/user/" TH_ALICE "/openid/request_token"), ==, 0);
	/* the lock takes the question with it */
	g_assert_true(lattice_commands_run(l.c.self->commands, "voice-call"));
	LIVE_UNTIL(&l, lattice_lrg_form_is_open(l.c.self));
	pin(&l);
	g_assert_true(lattice_app_lock_lock(lattice_app_get_app_lock(l.c.app), NULL));
	until_page(&l.c, LRG_PAGE_LOCK, 1);
	g_assert_false(lattice_lrg_form_is_open(l.c.self));
	g_assert_false(lattice_call_get_joined(call));
	live_clear(&l);
}

/* With matrix.proxy set, a call asks before it connects around it; "no" is
 * no call, and only "yes" goes on. */
static void
test_call_around_proxy(void)
{
	Live l = { 0 };
	LatticeCall *call;

	if (no_font())
		return;
	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	if (g_getenv("LATTICE_TEST_DAEMON") != NULL)
	{
		g_test_skip("the proxy is the daemon's setting");
		return;
	}
	live_ready_with(&l, TRUE);
	lattice_lrg_open_room(l.c.self, OTHER);
	call = l.c.self->pane->call;
	g_assert_nonnull(call);
	g_assert_true(lattice_commands_run(l.c.self->commands, "voice-call"));
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_CONFIRM);
	frames(&l.c, 1280, 800, 3);
	g_assert_true(drew(&l.c, "Connect without your proxy?"));
	g_assert_true(lattice_call_get_asks_direct_media(call));
	press(&l.c, "ESC");
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_NONE);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_IDLE);
	g_assert_true(lattice_call_get_asks_direct_media(call));

	g_assert_true(lattice_commands_run(l.c.self->commands, "voice-call"));
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_CONFIRM);
	press(&l.c, "y");
	g_assert_false(lattice_call_get_asks_direct_media(call));
	live_clear(&l);
}

/* What an earlier run did not send: the line over the conversation, the page,
 * and Send and Discard; a room with unverified sessions is asked about. */
static void
test_held(void)
{
	Live l = { 0 };
	LatticeAccount *account;
	LatticeLrgForm *form;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *hint = NULL;
	guint i;
	static const gchar *const texts[] = { "tried once", "never tried" };

	if (no_font())
		return;
	if (g_getenv("LATTICE_TEST_DAEMON") != NULL)
	{
		g_test_skip("the daemon outlives the client: nothing is held");
		return;
	}
	live_ready(&l);
	g_assert_null(lattice_lrg_held_hint(l.c.self));
	l.server->sends_down = TRUE;
	lattice_chat_controller_accept_unverified(l.c.self->pane->controller);
	for (i = 0; i < G_N_ELEMENTS(texts); i++)
	{
		g_assert_true(lattice_chat_controller_send_text(l.c.self->pane->controller, texts[i], NULL, &error));
		g_assert_no_error(error);
	}
	LIVE_UNTIL(&l, l.server->sends_tried > 0);
	client_down(&l.c);
	th_spin(50);
	l.server->sends_down = FALSE;

	/* the next run */
	client_start(&l);
	LIVE_UNTIL(&l, (hint = lattice_lrg_held_hint(l.c.self)) != NULL);
	g_assert_true(g_str_has_prefix(hint, "2 messages were not sent"));
	lattice_lrg_open_room(l.c.self, ROOM);
	LIVE_UNTIL(&l, find(&l, texts[1]) != NULL && find(&l, texts[0]) != NULL);
	LIVE_UNTIL(&l, lattice_timeline_item_get_held(find(&l, texts[0])) == LATTICE_HELD_STATE_MAYBE_SENT);
	frames(&l.c, 1280, 800, 3);
	g_assert_true(drew(&l.c, "2 messages were not sent"));
	g_assert_true(drew(&l.c, "May have been sent already"));
	g_assert_true(drew(&l.c, "Not sent before lattice closed"));

	/* one of them may be there already: asked, and no is no */
	account = lattice_app_get_active_account(l.c.app);
	g_assert_true(lattice_commands_run(l.c.self->commands, "held-messages"));
	form = lattice_lrg_form_top(l.c.self);
	g_assert_cmpstr(form->funcs->name, ==, "held");
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "send:0"));
	form->funcs->act(form, "send:0");
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&l.c, "ESC");
	th_spin(50);
	g_assert_true(is_state(&l, texts[0], LATTICE_SEND_STATE_FAILED));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_get_held_rooms(account)), ==, 1);

	/* yes; bob's sessions are not verified, which is the next question */
	form->funcs->act(form, "send:0");
	press(&l.c, "y");
	if (l.c.self->page == LRG_PAGE_CONFIRM)
	{
		g_assert_cmpstr(l.c.self->pane->room_id, ==, ROOM);
		g_assert_true(is_state(&l, texts[1], LATTICE_SEND_STATE_FAILED));
		press(&l.c, "y");
	}
	LIVE_UNTIL(&l, g_list_model_get_n_items(lattice_account_get_held_rooms(account)) == 0);
	LIVE_UNTIL(&l, is_state(&l, texts[1], LATTICE_SEND_STATE_SENT));
	g_assert_null(lattice_lrg_held_hint(l.c.self));

	/* and discarding */
	l.server->sends_down = TRUE;
	lattice_chat_controller_accept_unverified(l.c.self->pane->controller);
	g_assert_true(lattice_chat_controller_send_text(l.c.self->pane->controller, "never mind", NULL, &error));
	th_spin(50);
	client_down(&l.c);
	th_spin(50);
	client_start(&l);
	g_clear_pointer(&hint, g_free);
	LIVE_UNTIL(&l, (hint = lattice_lrg_held_hint(l.c.self)) != NULL);
	g_assert_true(g_str_has_prefix(hint, "1 message was not sent"));
	lattice_lrg_open_held(l.c.self);
	form = lattice_lrg_form_top(l.c.self);
	form->funcs->act(form, "discard:0");
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&l.c, "y");
	account = lattice_app_get_active_account(l.c.app);
	LIVE_UNTIL(&l, g_list_model_get_n_items(lattice_account_get_held_rooms(account)) == 0);
	l.server->sends_down = FALSE;
	live_clear(&l);
}

/* ESC while the server is asked, and while it signs in: back to its name,
 * and what was begun neither comes back nor stays half done. */
static void
test_escape_sign_in(void)
{
	Live l = { 0 };
	guint i;

	if (no_font())
		return;
	live_init(&l);
	frames(&l.c, 1280, 800, 2);
	fill(&l.c, th_url(l.server->th));
	while (lattice_lrg_dialog_n_fields(l.c.self) == 1)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(lattice_lrg_keys_feed(l.c.self, "ESC"));
	until_page(&l.c, LRG_PAGE_LOGIN, 1);
	/* asked again at once: the answer that was given up does not end this one */
	frames(&l.c, 1280, 800, 1);
	press_enter(&l.c);
	LIVE_UNTIL(&l, lattice_lrg_dialog_n_choices(l.c.self) == 2);

	press(&l.c, "RET");
	until_page(&l.c, LRG_PAGE_LOGIN, 2);
	frames(&l.c, 1280, 800, 2);
	type_in(&l, "correct horse");
	while (lattice_lrg_dialog_n_fields(l.c.self) == 2)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(lattice_lrg_keys_feed(l.c.self, "ESC"));
	for (i = 0; i < 200; i++)
	{
		frames(&l.c, 1280, 800, 1);
		g_usleep(2000);
	}
	/* stopped, or done: never a page to sign in with somebody signed in behind it */
	if (lattice_lrg_accounts_signed_in(l.c.self) == NULL)
	{
		g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_LOGIN);
		g_assert_cmpuint(lattice_lrg_dialog_n_fields(l.c.self), ==, 1);
		g_assert_true(drew(&l.c, "Demo"));
		press_enter(&l.c);
		LIVE_UNTIL(&l, lattice_lrg_dialog_n_choices(l.c.self) == 2);
		sign_in(&l, "correct horse");
	}
	else if (l.c.self->page == LRG_PAGE_LOGIN)
		(void)lattice_lrg_keys_feed(l.c.self, "ESC");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	LIVE_UNTIL(&l, lattice_room_list_model_lookup(l.c.self->rooms, ROOM) != NULL);
	live_clear(&l);
}

/* Somebody else's sessions come after the page is open, and what is blocked
 * there shows, and can be taken back. */
static void
test_sessions_of(void)
{
	Live l = { 0 };
	g_autoptr(LatticeConfig) config = th_config_new();
	g_autoptr(MatrixSecretStoreMemory) secrets = matrix_secret_store_memory_new();
	g_autofree gchar *dir = th_fresh_dir();
	g_autoptr(LatticeAccountManager) manager = lattice_account_manager_new(config);
	g_autoptr(LatticeAccount) bob = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	GAsyncResult *result = NULL;
	LatticeLrgForm *form;

	if (no_font())
		return;
	live_ready(&l);
	lattice_account_manager_set_data_dir(manager, dir);
	lattice_account_manager_set_secret_store(manager, G_OBJECT(secrets), NULL);
	bob = lattice_account_manager_new_account(manager, th_url(l.server->th), &error);
	g_assert_no_error(error);
	lattice_account_login_password_async(bob, "bob", "battery staple", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(bob, result, &error));
	g_clear_object(&result);
	LIVE_UNTIL(&l, lattice_security_center_get_device_id(lattice_account_get_security(bob)) != NULL);
	id = g_strconcat("device:", lattice_security_center_get_device_id(lattice_account_get_security(bob)), NULL);

	/* the page is never filled by hand here: only what it hears of makes its rows */
	lattice_lrg_open_devices_of(l.c.self, ROOM, TH_BOB);
	form = lattice_lrg_form_top(l.c.self);
	g_assert_cmpstr(form->funcs->name, ==, "person");
	LIVE_UNTIL(&l, lattice_lrg_form_find(form->rows, id) != NULL);
	g_assert_true(row_shows(&l, id, "not verified"));
	(void)choose_row(&l, id);
	press(&l.c, "RET");
	g_assert_cmpstr(lattice_lrg_form_top(l.c.self)->funcs->name, ==, "device");
	g_free(lattice_lrg_form_top(l.c.self)->selected);
	lattice_lrg_form_top(l.c.self)->selected = g_strdup("block");
	press(&l.c, "RET");
	LIVE_UNTIL(&l, row_shows(&l, "block", "true"));
	press(&l.c, "RET");
	LIVE_UNTIL(&l, row_shows(&l, "block", "false"));
	press(&l.c, "RET");
	LIVE_UNTIL(&l, row_shows(&l, "block", "true"));
	/* and it says so in the list below */
	press(&l.c, "ESC");
	g_assert_true(lattice_lrg_form_top(l.c.self) == form);
	g_assert_true(row_shows(&l, id, "blocked"));
	/* nothing listens once they are closed */
	lattice_lrg_close_forms(l.c.self);
	g_assert_true(lattice_security_center_block_device(l.c.self->security, TH_BOB, id + 7, FALSE, &error));
	th_spin(100);
	g_clear_object(&bob);
	live_clear(&l);
}

/* The account shown last lost its session, another one has not: no page
 * keeps the user from that one. */
static void
test_other_account(void)
{
	Live l = { 0 };
	LatticeAccount *alice;
	GHashTableIter iter;
	gpointer who;
	gpointer token;

	if (no_font())
		return;
	live_ready(&l);
	lattice_lrg_open_page(l.c.self, LRG_PAGE_LOGIN);
	ask_server(&l);
	press(&l.c, "RET");
	until_page(&l.c, LRG_PAGE_LOGIN, 2);
	frames(&l.c, 1280, 800, 2);
	fill(&l.c, "bob");
	fill(&l.c, "battery staple");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);
	LIVE_UNTIL(&l, lattice_account_manager_lookup(lattice_app_get_accounts(l.c.app), TH_BOB) != NULL &&
	               lattice_account_get_signed_in(lattice_account_manager_lookup(lattice_app_get_accounts(l.c.app), TH_BOB)));
	g_assert_true(lattice_account_manager_set_active(lattice_app_get_accounts(l.c.app), TH_ALICE, NULL));
	LIVE_UNTIL(&l, g_strcmp0(lattice_account_get_user_id(l.c.self->account), TH_ALICE) == 0);
	th_spin(50);

	/* the server forgets alice's session */
	alice = lattice_account_manager_lookup(lattice_app_get_accounts(l.c.app), TH_ALICE);
	g_hash_table_iter_init(&iter, l.server->tokens);
	while (g_hash_table_iter_next(&iter, &token, &who))
		if (g_str_has_prefix(who, TH_ALICE))
			g_hash_table_iter_remove(&iter);
	e2_kick(l.server);
	LIVE_UNTIL(&l, !lattice_account_get_signed_in(alice));
	/* as at a start, or when the lock opens */
	l.c.self->accounts_loaded = TRUE;
	lattice_lrg_accounts_check(l.c.self);
	LIVE_UNTIL(&l, g_strcmp0(lattice_account_get_user_id(l.c.self->account), TH_BOB) == 0);
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_NONE);
	g_assert_nonnull(strstr(l.c.self->status, TH_ALICE));

	/* the page can be left although the account shown is signed out */
	g_assert_true(lattice_account_manager_set_active(lattice_app_get_accounts(l.c.app), TH_ALICE, NULL));
	LIVE_UNTIL(&l, l.c.self->account == alice);
	lattice_lrg_open_page(l.c.self, LRG_PAGE_LOGIN);
	until_page(&l.c, LRG_PAGE_LOGIN, 1);
	g_hash_table_remove_all(l.c.self->labels);
	frames(&l.c, 1280, 800, 2);
	g_assert_true(drew(&l.c, "Cancel"));
	g_assert_false(drew(&l.c, "Demo"));
	(void)lattice_lrg_keys_feed(l.c.self, "ESC");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE);

	/* nobody left: the page comes by itself, without the demo */
	g_hash_table_remove_all(l.server->tokens);
	e2_kick(l.server);
	LIVE_UNTIL(&l, lattice_lrg_accounts_signed_in(l.c.self) == NULL);
	lattice_lrg_accounts_check(l.c.self);
	until_page(&l.c, LRG_PAGE_LOGIN, 1);
	g_hash_table_remove_all(l.c.self->labels);
	frames(&l.c, 1280, 800, 2);
	g_assert_false(drew(&l.c, "Demo"));
	(void)lattice_lrg_keys_feed(l.c.self, "ESC");
	frames(&l.c, 1280, 800, 3);
	g_assert_cmpint(l.c.self->page, ==, LRG_PAGE_LOGIN);
	live_clear(&l);
}

/* A room that is waited for opens when it comes, unless the user went on. */
static void
test_waited_room(void)
{
	static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };
	Live l = { 0 };

	if (no_font())
		return;
	live_ready(&l);
	/* another room was opened since */
	lattice_lrg_wait_for_room(l.c.self, "!first:mock.test", NULL);
	lattice_lrg_open_room(l.c.self, OTHER);
	g_assert_null(l.c.self->pending_room);
	e2_create_room(l.server, "!first:mock.test", both);
	LIVE_UNTIL(&l, lattice_room_list_model_lookup(l.c.self->rooms, "!first:mock.test") != NULL);
	g_assert_cmpstr(l.c.self->pane->room_id, ==, OTHER);
	/* it took too long */
	lattice_lrg_wait_for_room(l.c.self, "!second:mock.test", NULL);
	l.c.self->pending_since -= 10 * 60 * G_USEC_PER_SEC;
	e2_create_room(l.server, "!second:mock.test", both);
	LIVE_UNTIL(&l, lattice_room_list_model_lookup(l.c.self->rooms, "!second:mock.test") != NULL);
	g_assert_cmpstr(l.c.self->pane->room_id, ==, OTHER);
	g_assert_null(l.c.self->pending_room);
	/* in time, and nothing in between */
	lattice_lrg_wait_for_room(l.c.self, "!third:mock.test", NULL);
	g_assert_cmpstr(l.c.self->pending_account, ==, TH_ALICE);
	e2_create_room(l.server, "!third:mock.test", both);
	LIVE_UNTIL(&l, g_strcmp0(l.c.self->pane->room_id, "!third:mock.test") == 0);
	/* another account: its rooms are not these */
	lattice_lrg_wait_for_room(l.c.self, "!fourth:mock.test", "@carol:mock.test");
	g_signal_emit_by_name(l.c.app, "rooms-changed");
	g_assert_null(l.c.self->pending_room);
	live_clear(&l);
}

/* After a night offline a room has its newest messages only: too few to
 * scroll, so the client asks for what came before by itself. */
static void
test_short_room_fills(void)
{
	static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };
	Live l = { 0 };
	JsonArray *events;
	guint i;

	if (no_font())
		return;
	live_init(&l);
	e2_create_room(l.server, "!night:mock.test", both);
	events = e2_array(e2_child(l.server->rooms, "!night:mock.test"), "events");
	for (i = 0; i < 60; i++)
	{
		g_autofree gchar *json = g_strdup_printf("{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$night%u\","
		                                         "\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":{\"msgtype\":\"m.text\","
		                                         "\"body\":\"line %u\"}}", i,
		                                         g_get_real_time() / 1000 - (gint64)(60 - i) * 1000, i);

		json_array_add_object_element(events, e2_parse(json));
	}
	l.server->timeline_limit = 2;
	ask_server(&l);
	sign_in(&l, "correct horse");
	LIVE_UNTIL(&l, l.c.self->page == LRG_PAGE_NONE && l.c.self->rooms != NULL &&
	               lattice_room_list_model_lookup(l.c.self->rooms, "!night:mock.test") != NULL);
	lattice_lrg_open_room(l.c.self, "!night:mock.test");
	LIVE_UNTIL(&l, find(&l, "line 59") != NULL);
	/* nobody scrolls */
	LIVE_UNTIL(&l, find(&l, "line 40") != NULL);
	live_clear(&l);
}

/* liblattice's own (this is linked with its objects): a call as GStreamer would have it */
void
lattice_call_set_state_internal(
	LatticeCall      *self,
	LatticeCallState  state,
	const gchar      *error_message
);

/* A window that closes does not end the daemon's call: another one may show
 * it.  The daemon hangs up when nobody does. */
static void
test_call_outlives_window(void)
{
	Live l = { 0 };
	LatticeCall *real;

	if (no_font() || no_daemon())
		return;
	live_ready(&l);
	lattice_lrg_open_room(l.c.self, OTHER);
	g_assert_nonnull(l.c.self->pane->call);
	frames(&l.c, 1280, 800, 5);
	real = g_object_ref(lattice_app_get_call(l.app, OTHER));
	g_assert_true(real != l.c.self->pane->call);
	lattice_call_set_state_internal(real, LATTICE_CALL_STATE_CONNECTED, NULL);
	LIVE_UNTIL(&l, lattice_app_get_active_call(l.c.app) == l.c.self->pane->call);
	lattice_lrg_teardown(l.c.self);
	/* nothing to wait for either: this process is in no call */
	g_assert_cmpuint(l.c.self->leaving, ==, 0);
	lattice_lrg_finish(l.c.self);
	th_spin(300);
	g_assert_true(lattice_call_get_joined(real));
	g_clear_object(&l.c.self);
	g_clear_object(&l.c.app);
	g_clear_object(&l.c.config);
	g_clear_object(&l.link);
	TH_WAIT_UNTIL(!lattice_call_get_joined(real));
	g_object_unref(real);
	live_clear_server(&l);
}

int
main(
	int   argc,
	char *argv[]
){
	gint status;

	/* with a session bus GIO would load gvfs, for files that are all here */
	g_setenv("GIO_USE_VFS", "local", TRUE);
	g_test_init(&argc, &argv, NULL);
	{
		g_autofree gchar *program = g_find_program_in_path("dbus-daemon");

		if (program != NULL)
			desktop_up();
	}
	g_test_add_func("/lrgui-live/sign-in", test_sign_in);
	g_test_add_func("/lrgui-live/sign-in-store", test_sign_in_store);
	g_test_add_func("/lrgui-live/sign-in-locked", test_sign_in_locked);
	g_test_add_func("/lrgui-live/browser-back", test_browser_back);
	g_test_add_func("/lrgui-live/looking", test_looking);
	g_test_add_func("/lrgui-live/call-server", test_call_server);
	g_test_add_func("/lrgui-live/call-around-proxy", test_call_around_proxy);
	g_test_add_func("/lrgui-live/held", test_held);
	g_test_add_func("/lrgui-live/lock-after-sleep", test_lock_after_sleep);
	g_test_add_func("/lrgui-live/notifications-apart", test_notifications_apart);
	g_test_add_func("/lrgui-live/call-outlives-window", test_call_outlives_window);
	g_test_add_func("/lrgui-live/lock", test_lock);
	g_test_add_func("/lrgui-live/question-withdrawn", test_question_withdrawn);
	g_test_add_func("/lrgui-live/conversation", test_conversation);
	g_test_add_func("/lrgui-live/accounts", test_accounts);
	g_test_add_func("/lrgui-live/room-page", test_room_page);
	g_test_add_func("/lrgui-live/find", test_find);
	g_test_add_func("/lrgui-live/file-waits-for-daemon", test_file_waits_for_daemon);
	g_test_add_func("/lrgui-live/daemon-restarts", test_daemon_restarts);
	g_test_add_func("/lrgui-live/signed-in-elsewhere", test_signed_in_elsewhere);
	g_test_add_func("/lrgui-live/escape-sign-in", test_escape_sign_in);
	g_test_add_func("/lrgui-live/sessions-of", test_sessions_of);
	g_test_add_func("/lrgui-live/other-account", test_other_account);
	g_test_add_func("/lrgui-live/waited-room", test_waited_room);
	g_test_add_func("/lrgui-live/short-room-fills", test_short_room_fills);
	status = g_test_run();
	if (test_bus != NULL)
		g_test_dbus_down(test_bus);
	return status;
}
