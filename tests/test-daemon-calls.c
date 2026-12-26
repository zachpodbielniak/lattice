/* test-daemon-calls.c - a call's pictures on their way from the daemon to its clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Linked with liblattice's objects, not its library: a picture is put into
 * the daemon's call where GStreamer would, and has to come out of a
 * client's, whole.  Also: a client that sees nothing gets none, a slow one
 * misses some and gets the last, and the daemon hangs up when the last
 * client that shows the call goes.  A recording's file goes to the client
 * that recorded, not to one whose request was refused before.
 */

#include "lattice-test-homeserver.h"

#include "account/lattice-account-private.h"
#include "call/lattice-call-private.h"
#include "ipc/lattice-ipc-private.h"
#include "ipc/lattice-remote-private.h"

#ifdef LATTICE_HAVE_CALLS
#include <gst/gst.h>
#endif

#define ROOM "!main:mock.test"

typedef struct
{
	ThServer              *th;
	LatticeConfig         *config;
	LatticeAccountManager *first;
	LatticeAccountManager *second;
	LatticeDaemonClient   *looking;   /* @second's connection */
	LatticeAccount        *account;   /* of @first */
	LatticeCall           *real;      /* the daemon's */
	LatticeCall           *shown;     /* @first's */
	gchar                 *dir;
} Fixture;

static LatticeCallParticipant *
participant(
	LatticeCall *call,
	guint        position
){
	GListModel *list = lattice_call_get_participants(call);
	LatticeCallParticipant *p = g_list_model_get_item(list, position);

	if (p != NULL)
		g_object_unref(p);   /* the list keeps it */
	return p;
}

static void
fixture_init(
	Fixture *f
){
	g_autofree gchar *path = g_build_filename(LATTICE_TEST_FIXTURES, "bridge-sync-initial.json", NULL);
	g_autofree gchar *body = NULL;
	ThDaemon *d;

	memset(f, 0, sizeof *f);
	g_setenv("LATTICE_TEST_DAEMON", "1", TRUE);
	f->th = th_server_new(FALSE);
	f->config = th_config_new();
	f->dir = th_fresh_dir();
	f->first = lattice_account_manager_new(f->config);
	lattice_account_manager_set_data_dir(f->first, f->dir);
	lattice_account_manager_use_memory_secrets(f->first);
	f->account = th_login(f->th, f->first, "alice", "correct horse", TH_ALICE_TOKEN);
	g_assert_true(g_file_get_contents(path, &body, NULL, NULL));
	th_push_sync(f->th, TH_ALICE_TOKEN, body);
	TH_WAIT_UNTIL(lattice_room_list_model_lookup(lattice_account_get_rooms(f->account), ROOM) != NULL);
	d = f->th->daemons->pdata[0];
	f->real = lattice_account_get_call(lattice_account_manager_get_active(lattice_app_get_accounts(d->app)), ROOM);
	f->shown = lattice_account_get_call(f->account, ROOM);
	g_assert_true(f->real != f->shown);
	th_spin(50);
}

static void
fixture_clear(
	Fixture *f
){
	g_clear_object(&f->account);
	g_clear_object(&f->second);
	g_clear_object(&f->looking);
	g_clear_object(&f->first);
	g_clear_object(&f->config);
	th_server_free(f->th);
	g_free(f->dir);
}

/* A picture of one colour. */
static GBytes *
picture(
	guint  width,
	guint  height,
	guint8 value
){
	gsize length = (gsize)width * height * 4;
	guint8 *data = g_malloc(length);

	memset(data, value, length);
	return g_bytes_new_take(data, length);
}

/* The colour a client's tile shows, or -1; torn is -2. */
static gint
colour(
	LatticeCallParticipant *p,
	gboolean                screen,
	guint                  *width
){
	guint w = 0;
	guint h = 0;
	guint stride = 0;
	g_autoptr(GBytes) bytes = screen ? lattice_call_participant_get_screen_frame(p, &w, &h, &stride)
	                                 : lattice_call_participant_get_frame(p, &w, &h, &stride);
	const guint8 *data;
	gsize length;
	gsize i;

	if (width != NULL)
		*width = w;
	if (bytes == NULL)
		return -1;
	data = g_bytes_get_data(bytes, &length);
	g_assert_cmpuint(length, ==, (gsize)stride * h);
	for (i = 1; i < length; i++)
		if (data[i] != data[0])
			return -2;
	return data[0];
}

static void
test_frames(void)
{
	Fixture f;
	LatticeCallParticipant *bob;
	LatticeCallParticipant *tile;
	guint width = 0;
	guint i;

	fixture_init(&f);
	bob = lattice_call_participant_new_internal("bob:DEV", TH_BOB, "DEV", FALSE);
	lattice_call_participant_set_media_internal(bob, TRUE, TRUE, FALSE, FALSE, TRUE);
	g_list_store_append(f.real->participants, bob);
	TH_WAIT_UNTIL(participant(f.shown, 0) != NULL);
	tile = participant(f.shown, 0);
	g_assert_cmpstr(lattice_call_participant_get_user_id(tile), ==, TH_BOB);
	g_assert_true(lattice_call_participant_get_has_video(tile));
	g_assert_cmpint(colour(tile, FALSE, NULL), ==, -1);

	/* one picture, whole */
	{
		g_autoptr(GBytes) one = picture(320, 240, 11);

		g_assert_true(lattice_call_participant_push_frame_internal(bob, one, 320, 240, 320 * 4));
	}
	TH_WAIT_UNTIL(colour(tile, FALSE, &width) == 11);
	g_assert_cmpuint(width, ==, 320);

	/* many, faster than anyone looks, of two sizes: never a torn one, and
	 * the last arrives */
	for (i = 0; i < 200; i++)
	{
		guint size = i % 2 == 0 ? 640 : 160;
		g_autoptr(GBytes) next = picture(size, 120, (guint8)(i + 20));

		g_assert_true(lattice_call_participant_push_frame_internal(bob, next, size, 120, size * 4));
		g_main_context_iteration(NULL, FALSE);
		g_assert_cmpint(colour(tile, FALSE, NULL), !=, -2);
	}
	TH_WAIT_UNTIL(colour(tile, FALSE, NULL) == (guint8)(199 + 20));

	/* a shared screen beside it, and gone again */
	lattice_call_participant_set_screen_share_internal(bob, TRUE);
	TH_WAIT_UNTIL(lattice_call_participant_get_has_screen_share(tile));
	{
		g_autoptr(GBytes) desk = picture(64, 64, 77);

		g_assert_true(lattice_call_participant_push_screen_frame_internal(bob, desk, 64, 64, 64 * 4));
	}
	TH_WAIT_UNTIL(colour(tile, TRUE, NULL) == 77);
	g_assert_cmpint(colour(tile, FALSE, NULL), ==, (guint8)(199 + 20));
	lattice_call_participant_clear_frame_internal(bob);
	TH_WAIT_UNTIL(colour(tile, FALSE, NULL) == -1);

	/* the same tile through all of it; gone when they leave */
	g_assert_true(participant(f.shown, 0) == tile);
	g_list_store_remove_all(f.real->participants);
	TH_WAIT_UNTIL(participant(f.shown, 0) == NULL);
	g_object_unref(bob);
	fixture_clear(&f);
}

/* What a client is told to read has to be a picture of the daemon's. */
static void
test_frame_paths(void)
{
	static const gchar *const paths[] = { "/etc/passwd", "../x", "", NULL };
	Fixture f;
	LatticeCallParticipant *bob;
	guint i;

	fixture_init(&f);
	bob = lattice_call_participant_new_internal("bob:DEV", TH_BOB, "DEV", FALSE);
	g_list_store_append(f.shown->participants, bob);
	lattice_call_participant_set_media_internal(bob, TRUE, TRUE, FALSE, FALSE, TRUE);
	for (i = 0; paths[i] != NULL; i++)
	{
		g_autoptr(JsonObject) params = json_object_new();

		json_object_set_string_member(params, "key", "bob:DEV");
		json_object_set_string_member(params, "path", paths[i]);
		json_object_set_int_member(params, "width", 4);
		json_object_set_int_member(params, "height", 4);
		json_object_set_int_member(params, "stride", 16);
		lattice_call_remote_frame_internal(f.shown, params);
		g_assert_cmpint(colour(bob, FALSE, NULL), ==, -1);
	}
	/* a file that is there, and shorter than it says */
	{
		g_autofree gchar *path = g_build_filename(g_get_user_runtime_dir(), "lattice", "short.frame-x", NULL);
		g_autoptr(JsonObject) params = json_object_new();

		g_assert_true(g_file_set_contents(path, "short", -1, NULL));
		json_object_set_string_member(params, "key", "bob:DEV");
		json_object_set_string_member(params, "path", path);
		json_object_set_int_member(params, "width", 400);
		json_object_set_int_member(params, "height", 400);
		json_object_set_int_member(params, "stride", 1600);
		lattice_call_remote_frame_internal(f.shown, params);
		g_assert_cmpint(colour(bob, FALSE, NULL), ==, -1);
	}
	g_object_unref(bob);
	fixture_clear(&f);
}

/* Nobody is in a call no client shows. */
static void
test_hang_up(void)
{
	Fixture f;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	fixture_init(&f);
	f.second = lattice_account_manager_new(f.config);
	lattice_account_manager_set_data_dir(f.second, f.dir);
	f.looking = lattice_daemon_client_attach_accounts(f.second, "second", LATTICE_DAEMON_CLIENT_NONE, NULL, &error);
	g_assert_no_error(error);
	lattice_account_manager_load_async(f.second, NULL, mock_store_result, &result);
	mock_await(&result);
	g_clear_object(&result);
	TH_WAIT_UNTIL(lattice_account_get_call(lattice_account_manager_get_active(f.second), ROOM) != NULL);
	th_spin(50);

	lattice_call_set_state_internal(f.real, LATTICE_CALL_STATE_CONNECTED, NULL);
	TH_WAIT_UNTIL(lattice_call_get_joined(f.shown));
	TH_WAIT_UNTIL(lattice_call_get_joined(lattice_account_get_call(lattice_account_manager_get_active(f.second), ROOM)));

	/* one of two goes: still in it */
	g_clear_object(&f.second);
	g_clear_object(&f.looking);
	th_spin(100);
	g_assert_true(lattice_call_get_joined(f.real));

	/* the last one goes */
	{
		ThDaemon *d = f.th->daemons->pdata[0];

		g_clear_object(&f.account);
		g_clear_object(&f.first);
		g_clear_object(&d->client);
	}
	TH_WAIT_UNTIL(!lattice_call_get_joined(f.real));
	fixture_clear(&f);
}

/* A window of the daemon's that closes leaves the call to the others, and
 * a lattice that has the account itself hangs up. */
static void
test_leave_calls(void)
{
	Fixture f;
	LatticeApp *app;
	LatticeDaemonClient *link;
	LatticeCall *shown;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	fixture_init(&f);
	app = lattice_app_new(f.config);
	lattice_account_manager_set_data_dir(lattice_app_get_accounts(app), f.dir);
	link = lattice_daemon_client_attach(app, "closing", LATTICE_DAEMON_CLIENT_NONE, NULL, &error);
	g_assert_no_error(error);
	lattice_account_manager_load_async(lattice_app_get_accounts(app), NULL, mock_store_result, &result);
	mock_await(&result);
	g_clear_object(&result);
	TH_WAIT_UNTIL((shown = lattice_app_get_call(app, ROOM)) != NULL);
	th_spin(50);
	lattice_call_set_state_internal(f.real, LATTICE_CALL_STATE_CONNECTED, NULL);
	TH_WAIT_UNTIL(lattice_call_get_joined(shown) && lattice_call_get_joined(f.shown));
	g_assert_nonnull(lattice_app_get_active_call(app));

	/* as GTK and the terminal do at the end */
	lattice_app_leave_calls(app);
	th_spin(100);
	g_assert_true(lattice_call_get_joined(f.real));
	g_clear_object(&app);
	g_clear_object(&link);
	th_spin(100);
	g_assert_true(lattice_call_get_joined(f.real));
	g_assert_true(lattice_call_get_joined(f.shown));

	/* the daemon's own app has no daemon: its call ends with it */
	{
		ThDaemon *d = f.th->daemons->pdata[0];

		g_assert_null(lattice_app_get_daemon_client(d->app));
		lattice_app_leave_calls(d->app);
	}
	TH_WAIT_UNTIL(!lattice_call_get_joined(f.real));
	fixture_clear(&f);
}

static void
on_recording(
	LatticeCall *call,
	const gchar *path,
	const gchar *message,
	gpointer     user_data
){
	gchar **out = user_data;

	(void)call;
	g_assert_null(*out);
	*out = g_strdup(path != NULL ? path : message);
}

/* A client whose recording was refused is not the recorder: another's
 * file goes to that other one, and outlives the first. */
static void
test_recorder(void)
{
	Fixture f;
	LatticeCall *other;
	g_autofree gchar *to_first = NULL;
	g_autofree gchar *to_second = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=1)");
		return;
	}
	fixture_init(&f);
	f.second = lattice_account_manager_new(f.config);
	lattice_account_manager_set_data_dir(f.second, f.dir);
	f.looking = lattice_daemon_client_attach_accounts(f.second, "second", LATTICE_DAEMON_CLIENT_NONE, NULL, &error);
	g_assert_no_error(error);
	lattice_account_manager_load_async(f.second, NULL, mock_store_result, &result);
	mock_await(&result);
	g_clear_object(&result);
	TH_WAIT_UNTIL((other = lattice_account_get_call(lattice_account_manager_get_active(f.second), ROOM)) != NULL);
	th_spin(50);
	g_signal_connect(f.shown, "recording-finished", G_CALLBACK(on_recording), &to_first);
	g_signal_connect(other, "recording-finished", G_CALLBACK(on_recording), &to_second);

	/* nobody is in the call: refused */
	lattice_call_start_recording_async(f.shown, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_start_recording_finish(f.shown, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_clear_object(&result);

#ifdef LATTICE_HAVE_CALLS
	/* as joining does */
	g_assert_true(gst_init_check(NULL, NULL, NULL));
#endif
	/* a test tone: no microphone is opened */
	g_setenv("LATTICE_CALL_TEST_SOURCES", "1", TRUE);
	f.real->media_enabled = TRUE;
	lattice_call_set_state_internal(f.real, LATTICE_CALL_STATE_CONNECTED, NULL);
	TH_WAIT_UNTIL(lattice_call_get_joined(other));
	lattice_call_start_recording_async(other, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_start_recording_finish(other, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	TH_WAIT_UNTIL(lattice_call_get_recording(other));
	th_spin(200);
	lattice_call_stop_recording(other);
	TH_WAIT_UNTIL(to_second != NULL || to_first != NULL);
	th_spin(50);
	g_assert_null(to_first);
	g_assert_nonnull(to_second);
	if (!g_path_is_absolute(to_second))
		g_error("the recording failed: %s", to_second);

	g_unsetenv("LATTICE_CALL_TEST_SOURCES");
	fixture_clear(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/daemon-calls/frames", test_frames);
	g_test_add_func("/daemon-calls/frame-paths", test_frame_paths);
	g_test_add_func("/daemon-calls/hang-up", test_hang_up);
	g_test_add_func("/daemon-calls/leave-calls", test_leave_calls);
	g_test_add_func("/daemon-calls/recorder", test_recorder);
	return g_test_run();
}
