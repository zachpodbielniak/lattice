/* test-calls.c - LatticeCall: decisions, the demo, and MatrixRTC against mocks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The call options and their secure defaults; the commands; the offline
 * demo's call (participants before and after joining, the local tile,
 * mute, the one-call rule, test-pattern frames when GStreamer is built
 * in, ringing, declining, accepting without the camera, the ring
 * timeout); and, in a CALLS=1 build, a real MatrixClient joining with
 * media OFF against matrix-glib's in-process mock homeserver, a mock
 * LiveKit JWT service and a mock SFU (a libsoup WebSocket server on
 * 127.0.0.1 speaking hand-encoded protobuf): the state machine,
 * participant mapping from room members, speaking indicators, leaving,
 * a call in progress (room list icon, banner), an incoming ring
 * (LatticeApp::incoming-call, declining), the outgoing ring of a direct
 * chat, call rows in the timeline, and the refusal of an unencrypted call
 * in an encrypted room unless calls.allow_unencrypted is on and the user
 * confirmed, and the question before an older-style call whose first
 * member names another server's call service (no request goes there
 * before the user agrees; "use my server" stays on ours; the answer is
 * forgotten when the call ends).  Screen sharing: the demo (Carol Diaz presents a test
 * pattern; sharing our own screen shares one too, no portal), and with
 * MatrixRTC a remote screen share told apart from the camera and the
 * refusal to share without media.  No device, screen or portal is
 * opened, nothing leaves 127.0.0.1: the call-server test installs a
 * resolver that refuses every name (and counts the other server's), so
 * a request to it fails at the lookup.
 *
 * The media path (webrtcbin, frame encryption) is matrix-glib's and is
 * tested there (test-rtc-frame's webrtcbin loopback); MatrixRtcCall has
 * no loopback mode a lattice test could drive end to end.  What lattice
 * does with the pictures is tested with test patterns: a remote track's
 * sink handed over as the media connection would, before its device is a
 * member of the call, and the preview of a camera with an absurd pixel
 * shape.  For these the test is linked with liblattice's objects, not its
 * library.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#include <glib/gstdio.h>
#include <string.h>

#include "call/lattice-call-private.h"

#ifdef LATTICE_HAVE_CALLS
#include <gst/app/gstappsink.h>
#include <gst/base/gstpushsrc.h>
#include <gst/video/video.h>
#include <matrix-glib-rtc.h>
#endif

#define DM_ROOM    "!dm:mock.test"
#define GROUP_ROOM "!group:mock.test"
#define ENC_ROOM   "!enc:mock.test"
#define BOB_DEVICE "BOBDEV"

/* ── helpers ─────────────────────────────────────────────────────────── */

static gboolean
call_in_state(
	LatticeCall      *call,
	LatticeCallState  state
){
	return lattice_call_get_state(call) == state;
}

static LatticeCallParticipant *
nth_participant(
	LatticeCall *call,
	guint        i
){
	LatticeCallParticipant *p;

	p = g_list_model_get_item(lattice_call_get_participants(call), i);
	g_assert_nonnull(p);
	g_object_unref(p);   /* the store keeps it */
	return p;
}

static void
on_incoming(
	LatticeApp  *app,
	LatticeCall *call,
	gpointer     user_data
){
	(void)app;
	*(LatticeCall **)user_data = call;
}

static void
store_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/* ── the options ─────────────────────────────────────────────────────── */

static void
test_config(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	const LatticeConfigOption *o;
	g_autofree gchar *audio = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_config_get_boolean(config, "calls.enabled"));
	g_assert_false(lattice_config_get_boolean(config, "calls.default_camera_on"));
	g_assert_false(lattice_config_get_boolean(config, "calls.allow_unencrypted"));
	g_assert_cmpint(lattice_config_get_int(config, "calls.ring_timeout"), ==, 60);
	audio = lattice_config_get_string(config, "calls.audio_device");
	g_assert_cmpstr(audio, ==, "");
	/* weakening encryption is a SECURITY option; devices are commented */
	o = lattice_config_schema_lookup("calls.allow_unencrypted");
	g_assert_nonnull(o);
	g_assert_true((o->flags & LATTICE_CONFIG_FLAG_SECURITY) != 0);
	o = lattice_config_schema_lookup("calls.video_device");
	g_assert_true((o->flags & LATTICE_CONFIG_FLAG_COMMENTED) != 0);
	/* out of range is refused */
	g_assert_false(lattice_config_set_int(config, "calls.ring_timeout", 5000, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_assert_true(lattice_call_is_command("videocall"));
	g_assert_true(lattice_call_is_command("screenshare"));
	g_assert_false(lattice_call_is_command("leave"));
}

/* ── the demo ────────────────────────────────────────────────────────── */

static gboolean
has_frame(
	LatticeCallParticipant *p
){
	return lattice_call_participant_get_has_frame(p);
}

static void
test_demo_call(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *line = NULL;
	LatticeCall *call;
	LatticeCall *other;
	LatticeCallParticipant *local;
	LatticeCallParticipant *alice;
	LatticeRoomListItem *item;
	GAsyncResult *result;

	lattice_app_activate_demo(app);
	call = lattice_app_get_call(app, LATTICE_DEMO_CALL_ROOM_ID);
	g_assert_nonnull(call);
	g_assert_true(call == lattice_app_get_call(app, LATTICE_DEMO_CALL_ROOM_ID));
	g_assert_null(lattice_app_get_call(app, "!gtk:lattice.demo"));   /* an invitation */
	g_assert_true(lattice_call_get_available(call));
	g_assert_true(lattice_call_get_ongoing(call));
	g_assert_true(lattice_call_get_encrypted(call));
	g_assert_cmpstr(lattice_call_get_encryption_label(call), ==, "End-to-end encrypted");
	item = lattice_room_list_model_lookup(lattice_app_get_rooms(app), LATTICE_DEMO_CALL_ROOM_ID);
	g_assert_true((lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_CALL) != 0);

	/* before joining: who is in it, no media */
	g_assert_cmpuint(g_list_model_get_n_items(lattice_call_get_participants(call)), ==, 3);
	g_assert_null(lattice_call_get_local_participant(call));
	summary = lattice_call_dup_summary(call);
	g_assert_cmpstr(summary, ==, "Alice Chen, Eve Novak and Carol Diaz are in the call");

	/* the camera never starts by itself; /camera needs a video call */
	g_assert_false(lattice_call_run_command(call, "camera", "on", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	/* a video join: connecting, then connected with the local tile first */
	/* nobody to show small before joining */
	g_assert_null(lattice_call_get_focus(call));
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_VIDEO, NULL, store_result, &result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_CONNECTING);
	g_assert_true(lattice_app_get_active_call(app) == call);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_CONNECTED);
	g_assert_true(lattice_call_get_camera_enabled(call));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_call_get_participants(call)), ==, 4);
	local = lattice_call_get_local_participant(call);
	g_assert_nonnull(local);
	g_assert_true(lattice_call_participant_get_is_local(local));
	alice = nth_participant(call, 1);
	g_assert_cmpstr(lattice_call_participant_get_display_name(alice), ==, "Alice Chen");
	g_assert_cmpstr(lattice_call_participant_get_avatar_mxc(alice), ==, "mxc://lattice.demo/avatar-alice");
	g_assert_true(lattice_call_participant_get_speaking(alice));
	g_assert_true(lattice_call_participant_get_has_video(alice));
	g_assert_true(lattice_call_participant_get_encrypted(alice));
	g_assert_cmpint(lattice_call_participant_get_trust(alice), ==, LATTICE_TRUST_LEVEL_VERIFIED);
	g_assert_true(lattice_call_participant_get_video_muted(nth_participant(call, 3)));   /* Carol: camera off */
	/* picture-in-picture shows the presenter (Carol shares her screen) */
	g_assert_true(lattice_call_get_focus(call) == lattice_call_get_presenter(call));
	g_assert_true(lattice_call_get_focus(call) == nth_participant(call, 3));

	/* test-pattern video, as RGBA, when GStreamer is built in */
	if (lattice_call_is_supported())
	{
		g_autoptr(GBytes) frame = NULL;
		guint w;
		guint h;
		guint stride;

		TH_WAIT_UNTIL(has_frame(alice));
		frame = lattice_call_participant_get_frame(alice, &w, &h, &stride);
		g_assert_nonnull(frame);
		g_assert_cmpuint(w, ==, 640);
		g_assert_cmpuint(h, ==, 360);
		g_assert_cmpuint(stride, >=, w * 4);
		g_assert_cmpuint(g_bytes_get_size(frame), >=, (gsize)stride * h);
		TH_WAIT_UNTIL(has_frame(local));
	}

	/* mute through the command; the local tile and the status line follow */
	g_assert_true(lattice_call_run_command(call, "mute", NULL, &feedback, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(feedback, ==, "Microphone muted");
	g_assert_true(lattice_call_get_microphone_muted(call));
	g_assert_true(lattice_call_participant_get_audio_muted(local));
	g_assert_false(lattice_call_run_command(call, "mute", "maybe", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	line = lattice_call_dup_status_line(call);
	g_assert_cmpstr(line, ==, "In call (video, encrypted): You [muted \xc2\xb7 camera on] \xc2\xb7 Alice Chen "
	                          "[speaking \xc2\xb7 camera on] \xc2\xb7 Eve Novak [muted \xc2\xb7 camera on] \xc2\xb7 "
	                          "Carol Diaz [sharing screen]");

	/* camera off: the local frame goes */
	lattice_call_set_camera_enabled(call, FALSE);
	g_assert_false(lattice_call_participant_get_has_frame(local));
	g_assert_true(lattice_call_participant_get_video_muted(local));

	/* one call at a time */
	other = lattice_app_get_call(app, LATTICE_DEMO_ROOM_ID);
	g_assert_false(lattice_call_check_join(other, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	g_assert_false(lattice_call_run_command(call, "call", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);

	/* hang up: back to the people in the call */
	g_assert_true(lattice_call_run_command(call, "hangup", NULL, NULL, &error));
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));
	g_assert_null(lattice_app_get_active_call(app));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_call_get_participants(call)), ==, 3);
	g_assert_true(lattice_call_get_ongoing(call));
	g_assert_false(lattice_call_run_command(call, "hangup", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* the other room's call is free now, and waits alone */
	g_assert_true(lattice_call_run_command(other, "call", NULL, NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(call_in_state(other, LATTICE_CALL_STATE_CONNECTED));
	g_clear_pointer(&summary, g_free);
	summary = lattice_call_dup_summary(other);
	g_assert_cmpstr(summary, ==, "In the call, waiting for others");
	g_assert_false(lattice_call_get_camera_enabled(other));   /* a voice call has no camera */
	lattice_call_hang_up(other);
	TH_WAIT_UNTIL(call_in_state(other, LATTICE_CALL_STATE_ENDED));
}

/* ── recording, for AI call notes ────────────────────────────────────── */

typedef struct
{
	gboolean  done;
	gchar    *path;
	gchar    *message;
	gchar    *dir;       /* taken, when take is set */
	gboolean  take;
	gboolean  existed;   /* the file was there in the handler */
	guint64   size;
} Finished;

static void
on_finished(
	LatticeCall *call,
	const gchar *path,
	const gchar *message,
	gpointer     data
){
	Finished *f = data;

	f->done = TRUE;
	f->path = g_strdup(path);
	f->message = g_strdup(message);
	if (path != NULL)
	{
		g_autoptr(GFile) file = g_file_new_for_path(path);
		g_autoptr(GFileInfo) info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_SIZE, 0, NULL, NULL);

		f->existed = info != NULL;
		f->size = info != NULL ? (guint64)g_file_info_get_size(info) : 0;
	}
	if (f->take)
		f->dir = lattice_call_take_recording_dir(call);
}

static gboolean
finished(
	gpointer data
){
	return ((Finished *)data)->done;
}

static gboolean
path_gone(
	gpointer data
){
	return !g_file_test((const gchar *)data, G_FILE_TEST_EXISTS);
}

static void
record_for(
	LatticeCall *call,
	Finished    *f,
	guint        ms
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	gint64 until;

	lattice_call_start_recording_async(call, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_start_recording_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_true(lattice_call_get_recording(call));
	/* only one at a time */
	lattice_call_start_recording_async(call, NULL, store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_start_recording_finish(call, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_clear_object(&result);
	g_signal_connect(call, "recording-finished", G_CALLBACK(on_finished), f);
	until = g_get_monotonic_time() + (gint64)ms * 1000;
	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

static void
test_demo_recording(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GError) error = NULL;
	LatticeCall *call;
	GAsyncResult *result = NULL;
	Finished kept = { FALSE, NULL, NULL, NULL, TRUE, FALSE, 0 };
	Finished dropped = { FALSE, NULL, NULL, NULL, FALSE, FALSE, 0 };
	g_autofree gchar *header = NULL;
	gsize length = 0;

	lattice_app_activate_demo(app);
	call = lattice_app_get_call(app, LATTICE_DEMO_CALL_ROOM_ID);

	/* not in the call: nothing to record */
	lattice_call_start_recording_async(call, NULL, store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_start_recording_finish(call, result, &error));
	g_assert_error(error, LATTICE_ERROR, (lattice_call_is_supported() ? LATTICE_ERROR_INVALID
	                                                                  : LATTICE_ERROR_NOT_SUPPORTED));
	g_clear_error(&error);
	g_clear_object(&result);
	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=1)");
		return;
	}

	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_clear_object(&result);

	/* a second's recording, stopped, the file taken: a WAV with sound in it */
	record_for(call, &kept, 1000);
	lattice_call_set_microphone_muted(call, TRUE);   /* followed while recording */
	lattice_call_stop_recording(call);
	g_assert_false(lattice_call_get_recording(call));
	TH_WAIT_UNTIL(finished(&kept));
	g_assert_null(kept.message);
	g_assert_nonnull(kept.path);
	g_assert_true(kept.existed);
	g_assert_true(g_path_is_absolute(kept.path));
	g_assert_nonnull(kept.dir);
	g_assert_true(g_str_has_prefix(kept.path, kept.dir));
	/* 16 kHz mono 16-bit: well over 44 header bytes for a second */
	g_assert_cmpuint(kept.size, >, 44 + 8000);
	g_assert_true(g_file_get_contents(kept.path, &header, &length, NULL));
	g_assert_cmpuint(length, >, 44);
	g_assert_true(memcmp(header, "RIFF", 4) == 0);
	g_assert_true(memcmp(header + 8, "WAVE", 4) == 0);
	/* the directory is private */
	{
		GStatBuf st;

		g_assert_cmpint(g_stat(kept.dir, &st), ==, 0);
		g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	}
	lattice_file_wipe_dir(kept.dir);
	g_assert_false(g_file_test(kept.dir, G_FILE_TEST_EXISTS));

	/* not taken: wiped once the signal returns */
	lattice_call_set_microphone_muted(call, FALSE);
	record_for(call, &dropped, 300);
	g_signal_handlers_disconnect_by_func(call, on_finished, &kept);
	/* leaving the call stops it */
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(finished(&dropped));
	g_assert_nonnull(dropped.path);
	TH_WAIT_UNTIL(path_gone(dropped.path));
	g_assert_false(lattice_call_get_recording(call));

	g_free(kept.path);
	g_free(kept.dir);
	g_free(dropped.path);
}

static void
test_demo_ring(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *summary = NULL;
	LatticeCall *incoming;
	LatticeCall *call;
	GAsyncResult *result;

	g_assert_false(lattice_app_demo_ring(app, "!dm-alice:lattice.demo"));   /* not the demo */
	lattice_app_activate_demo(app);
	incoming = NULL;
	g_signal_connect(app, "incoming-call", G_CALLBACK(on_incoming), &incoming);
	g_assert_true(lattice_app_demo_ring(app, "!dm-alice:lattice.demo"));
	call = lattice_app_get_call(app, "!dm-alice:lattice.demo");
	g_assert_true(incoming == call);
	g_assert_true(lattice_call_get_ringing(call));
	g_assert_cmpstr(lattice_call_get_caller_name(call), ==, "Alice Chen");
	g_assert_cmpint(lattice_call_get_ring_intent(call), ==, LATTICE_CALL_INTENT_VIDEO);
	summary = lattice_call_dup_summary(call);
	g_assert_cmpstr(summary, ==, "Alice Chen is calling (video)");

	/* decline: it stops; declining again has nothing to decline */
	g_assert_true(lattice_call_run_command(call, "decline", NULL, NULL, &error));
	g_assert_no_error(error);
	g_assert_false(lattice_call_get_ringing(call));
	g_assert_false(lattice_call_decline(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* ring again and answer: the video call starts with the camera OFF
	 * (calls.default_camera_on is false) */
	g_assert_true(lattice_app_demo_ring(app, "!dm-alice:lattice.demo"));
	result = NULL;
	lattice_call_accept_async(call, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_accept_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_false(lattice_call_get_ringing(call));
	g_assert_cmpint(lattice_call_get_intent(call), ==, LATTICE_CALL_INTENT_VIDEO);
	g_assert_false(lattice_call_get_camera_enabled(call));
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));

	/* with calls.default_camera_on the answer turns it on */
	g_assert_true(lattice_config_set_boolean(config, "calls.default_camera_on", TRUE, &error));
	g_assert_true(lattice_app_demo_ring(app, "!dm-alice:lattice.demo"));
	g_assert_true(lattice_call_run_command(call, "answer", NULL, NULL, &error));
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_CONNECTED));
	g_assert_true(lattice_call_get_camera_enabled(call));
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));
}

static gboolean
has_screen_frame(
	LatticeCallParticipant *p
){
	return lattice_call_participant_get_has_screen_frame(p);
}

static void
store_share_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/* The demo's screen sharing: Carol presents, we share a test pattern too
 * (no portal), the presenter and notices, stopping, leaving. */
static void
test_demo_screen_share(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;
	g_autofree gchar *feedback = NULL;
	LatticeCall *call;
	LatticeCallParticipant *local;
	LatticeCallParticipant *carol;
	GAsyncResult *result;

	lattice_app_activate_demo(app);
	call = lattice_app_get_call(app, LATTICE_DEMO_CALL_ROOM_ID);
	/* not before joining: no presenter, no sharing */
	g_assert_null(lattice_call_get_presenter(call));
	g_assert_null(lattice_call_dup_screen_share_notice(call));
	g_assert_false(lattice_call_check_screen_share(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_call_run_command(call, "screenshare", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	result = NULL;
	lattice_call_set_screen_share_enabled_async(call, TRUE, NULL, NULL, store_share_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_set_screen_share_enabled_finish(call, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_clear_object(&result);

	/* a voice join is enough to see a share */
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_clear_object(&result);
	carol = nth_participant(call, 3);
	g_assert_cmpstr(lattice_call_participant_get_display_name(carol), ==, "Carol Diaz");
	g_assert_true(lattice_call_participant_get_has_screen_share(carol));
	g_assert_false(lattice_call_participant_get_has_video(carol));   /* her camera is off */
	g_assert_false(lattice_call_participant_get_has_screen_share(nth_participant(call, 1)));
	g_assert_true(lattice_call_get_presenter(call) == carol);
	notice = lattice_call_dup_screen_share_notice(call);
	g_assert_cmpstr(notice, ==, "Carol Diaz is sharing their screen");
	g_clear_pointer(&notice, g_free);
	if (lattice_call_is_supported())
	{
		g_autoptr(GBytes) frame = NULL;
		guint w;
		guint h;
		guint stride;

		/* her screen arrives as its own frames, never as camera frames */
		TH_WAIT_UNTIL(has_screen_frame(carol));
		frame = lattice_call_participant_get_screen_frame(carol, &w, &h, &stride);
		g_assert_nonnull(frame);
		g_assert_cmpuint(w, ==, 1280);
		g_assert_cmpuint(h, ==, 720);
		g_assert_cmpuint(g_bytes_get_size(frame), >=, (gsize)stride * h);
		g_assert_false(lattice_call_participant_get_has_frame(carol));
	}

	/* we share: the property, our tile, "/screenshare" toggles */
	local = lattice_call_get_local_participant(call);
	g_assert_true(lattice_call_check_screen_share(call, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_call_run_command(call, "screenshare", "on", &feedback, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(feedback, ==, "Sharing your screen (the demo shares a test pattern)");
	g_clear_pointer(&feedback, g_free);
	TH_WAIT_UNTIL(lattice_call_get_screen_sharing(call));
	g_assert_true(lattice_call_participant_get_has_screen_share(local));
	/* another's screen comes first */
	g_assert_true(lattice_call_get_presenter(call) == carol);
	notice = lattice_call_dup_screen_share_notice(call);
	g_assert_cmpstr(notice, ==, "Carol Diaz and 1 other are sharing their screens");
	g_clear_pointer(&notice, g_free);
	{
		g_autofree gchar *status = lattice_call_participant_dup_status(local);

		g_assert_nonnull(strstr(status, "sharing screen"));
	}
	if (lattice_call_is_supported())
		TH_WAIT_UNTIL(has_screen_frame(local));

	/* stop: the flag, the tile and its picture go */
	g_assert_true(lattice_call_run_command(call, "screenshare", NULL, &feedback, &error));
	g_assert_cmpstr(feedback, ==, "Stopped sharing your screen");
	TH_WAIT_UNTIL(!lattice_call_get_screen_sharing(call));
	g_assert_false(lattice_call_participant_get_has_screen_share(local));
	g_assert_false(lattice_call_participant_get_has_screen_frame(local));
	g_assert_false(lattice_call_run_command(call, "screenshare", "sideways", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* sharing again, then leaving ends it */
	result = NULL;
	lattice_call_set_screen_share_enabled_async(call, TRUE, NULL, NULL, store_share_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_set_screen_share_enabled_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_true(lattice_call_get_screen_sharing(call));
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));
	g_assert_false(lattice_call_get_screen_sharing(call));
	g_assert_null(lattice_call_get_presenter(call));
	/* before joining again Carol shows without media: not sharing */
	g_assert_false(lattice_call_participant_get_has_screen_share(carol));
}

static gboolean
not_ringing(
	LatticeCall *call
){
	return !lattice_call_get_ringing(call);
}

/* An unanswered ring stops after calls.ring_timeout (missed). */
static void
test_ring_timeout(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GError) error = NULL;
	LatticeCall *call;
	gint64 started;

	g_assert_true(lattice_config_set_int(config, "calls.ring_timeout", 10, &error));
	lattice_app_activate_demo(app);
	g_assert_true(lattice_app_demo_ring(app, "!dm-alice:lattice.demo"));
	call = lattice_app_get_call(app, "!dm-alice:lattice.demo");
	started = g_get_monotonic_time();
	TH_WAIT_UNTIL(not_ringing(call));
	g_assert_cmpint(g_get_monotonic_time() - started, >=, 9 * G_USEC_PER_SEC);
}

/* ── MatrixRTC against mocks (CALLS=1) ───────────────────────────────── */

/* Protobuf, written by hand: just what a JoinResponse and a
 * SpeakersChanged need (varints, length-delimited fields, a float). */
static void
pb_varint(
	GByteArray *out,
	guint64     v
){
	guint8 b;

	do
	{
		b = (guint8)(v & 0x7f);
		v >>= 7;
		if (v != 0)
			b |= 0x80;
		g_byte_array_append(out, &b, 1);
	} while (v != 0);
}

static void
pb_uint(
	GByteArray *out,
	guint       field,
	guint64     v
){
	pb_varint(out, (guint64)field << 3);
	pb_varint(out, v);
}

static void
pb_bytes(
	GByteArray   *out,
	guint         field,
	const guint8 *data,
	gsize         len
){
	pb_varint(out, ((guint64)field << 3) | 2);
	pb_varint(out, len);
	g_byte_array_append(out, data, (guint)len);
}

static void
pb_string(
	GByteArray  *out,
	guint        field,
	const gchar *s
){
	pb_bytes(out, field, (const guint8 *)s, strlen(s));
}

static void
pb_message(
	GByteArray *out,
	guint       field,
	GByteArray *sub
){
	pb_bytes(out, field, sub->data, sub->len);
	g_byte_array_unref(sub);
}

/* ParticipantInfo: sid, identity, state, one microphone track. */
static GByteArray *
pb_participant(
	const gchar *sid,
	const gchar *identity,
	guint        state,
	gboolean     with_track
){
	GByteArray *p;

	p = g_byte_array_new();
	pb_string(p, 1, sid);
	pb_string(p, 2, identity);
	pb_uint(p, 3, state);
	if (with_track)
	{
		GByteArray *t = g_byte_array_new();

		pb_string(t, 1, "TR_bob_mic");
		pb_uint(t, 2, 0);    /* AUDIO */
		pb_uint(t, 9, 2);    /* MICROPHONE */
		pb_message(p, 4, t);
	}
	pb_string(p, 9, "SFU-NAME-NOT-TRUSTED");
	return p;
}

/* SignalResponse.update (5): ParticipantUpdate { participants (1) }: Bob
 * with his microphone and, if @screen, a screen share track (VIDEO,
 * source SCREEN_SHARE). */
static GByteArray *
pb_update_bob(
	gboolean screen
){
	GByteArray *bob;
	GByteArray *update;
	GByteArray *top;

	bob = pb_participant("PA_bob", TH_BOB ":" BOB_DEVICE, 2, TRUE);
	if (screen)
	{
		GByteArray *t = g_byte_array_new();

		pb_string(t, 1, "TR_bob_screen");
		pb_uint(t, 2, 1);    /* VIDEO */
		pb_string(t, 3, "screen_share");
		pb_uint(t, 9, 3);    /* SCREEN_SHARE */
		pb_message(bob, 4, t);
	}
	update = g_byte_array_new();
	pb_message(update, 1, bob);
	top = g_byte_array_new();
	pb_message(top, 5, update);
	return top;
}

#ifdef LATTICE_HAVE_CALLS
/* Bob with his microphone, his camera (off if @camera_muted) and his screen. */
static GByteArray *
pb_update_bob_video(
	gboolean camera_muted
){
	GByteArray *bob;
	GByteArray *camera;
	GByteArray *screen;
	GByteArray *update;
	GByteArray *top;

	bob = pb_participant("PA_bob", TH_BOB ":" BOB_DEVICE, 2, TRUE);
	camera = g_byte_array_new();
	pb_string(camera, 1, "TR_bob_camera");
	pb_uint(camera, 2, 1);    /* VIDEO */
	pb_uint(camera, 4, camera_muted ? 1 : 0);    /* muted */
	pb_uint(camera, 9, 1);    /* CAMERA */
	pb_message(bob, 4, camera);
	screen = g_byte_array_new();
	pb_string(screen, 1, "TR_bob_screen");
	pb_uint(screen, 2, 1);    /* VIDEO */
	pb_uint(screen, 9, 3);    /* SCREEN_SHARE */
	pb_message(bob, 4, screen);
	update = g_byte_array_new();
	pb_message(update, 1, bob);
	top = g_byte_array_new();
	pb_message(top, 5, update);
	return top;
}
#endif

typedef struct
{
	SoupServer              *server;
	gchar                   *url;
	SoupWebsocketConnection *conn;
	guint                    connections;
	gchar                   *last_token;
} MockSfu;

static void
sfu_send(
	MockSfu    *sfu,
	GByteArray *frame
){
	soup_websocket_connection_send_binary(sfu->conn, frame->data, frame->len);
	g_byte_array_unref(frame);
}

static void
sfu_on_connection(
	SoupServer              *server,
	SoupServerMessage       *msg,
	const char              *path,
	SoupWebsocketConnection *conn,
	gpointer                 user_data
){
	MockSfu *sfu;
	g_autoptr(GHashTable) params = NULL;
	GByteArray *join;
	GByteArray *room;
	GByteArray *top;

	(void)server;
	(void)path;
	sfu = user_data;
	params = g_uri_parse_params(g_uri_get_query(soup_server_message_get_uri(msg)), -1, "&", G_URI_PARAMS_NONE,
	                            NULL);
	g_free(sfu->last_token);
	sfu->last_token = g_strdup(params != NULL ? g_hash_table_lookup(params, "access_token") : NULL);
	g_clear_object(&sfu->conn);
	sfu->conn = g_object_ref(conn);
	sfu->connections++;

	/* SignalResponse { join: JoinResponse { room, participant, others } } */
	join = g_byte_array_new();
	room = g_byte_array_new();
	pb_string(room, 1, "RM_1");
	pb_message(join, 1, room);
	pb_message(join, 2, pb_participant("PA_me", TH_ALICE ":ALICEDEV", 1, FALSE));
	pb_message(join, 3, pb_participant("PA_bob", TH_BOB ":" BOB_DEVICE, 2, TRUE));
	top = g_byte_array_new();
	pb_message(top, 1, join);
	sfu_send(sfu, top);
}

static MockSfu *
mock_sfu_new(void)
{
	MockSfu *sfu;
	GSList *uris;
	g_autoptr(GError) error = NULL;

	sfu = g_new0(MockSfu, 1);
	sfu->server = soup_server_new(NULL, NULL);
	soup_server_add_websocket_handler(sfu->server, "/sfu/rtc", NULL, NULL, sfu_on_connection, sfu, NULL);
	g_assert_true(soup_server_listen_local(sfu->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(sfu->server);
	sfu->url = g_strdup_printf("ws://127.0.0.1:%d/sfu", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	return sfu;
}

static void
mock_sfu_free(
	MockSfu *sfu
){
	if (sfu->conn != NULL && soup_websocket_connection_get_state(sfu->conn) == SOUP_WEBSOCKET_STATE_OPEN)
		soup_websocket_connection_close(sfu->conn, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
	g_clear_object(&sfu->conn);
	soup_server_disconnect(sfu->server);
	g_object_unref(sfu->server);
	g_free(sfu->url);
	g_free(sfu->last_token);
	g_free(sfu);
}

typedef struct
{
	ThServer       *th;
	MockSfu        *sfu;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	gchar          *dir;
	gchar          *jwt_answer;
} Fixture;

/* Moves the route added last to the front (the first match wins). */
static void
route_first(
	ThServer *th
){
	gpointer route;

	route = g_ptr_array_steal_index(th->mock->routes, th->mock->routes->len - 1);
	g_ptr_array_insert(th->mock->routes, 0, route);
}

static void
h_sfu_get(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	(void)mock;
	(void)request;
	th_respond(msg, 200, ((Fixture *)user_data)->jwt_answer);
}

/* The rooms: a direct chat with Bob, a group room, an encrypted room. */
static gchar *
initial_sync(void)
{
	return g_strdup(
		"{\"next_batch\":\"s1\",\"account_data\":{\"events\":[{\"type\":\"m.direct\",\"content\":{\"" TH_BOB
		"\":[\"" DM_ROOM "\"]}}]},\"rooms\":{\"join\":{"
		"\"" DM_ROOM "\":{\"state\":{\"events\":["
		"{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$c1\","
		"\"origin_server_ts\":1,\"content\":{\"room_version\":\"11\"}},"
		"{\"type\":\"m.room.member\",\"state_key\":\"" TH_ALICE "\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$m1\","
		"\"origin_server_ts\":2,\"content\":{\"membership\":\"join\"}},"
		"{\"type\":\"m.room.member\",\"state_key\":\"" TH_BOB "\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$m2\","
		"\"origin_server_ts\":3,\"content\":{\"membership\":\"join\",\"displayname\":\"Bob \\u202eBuilder\","
		"\"avatar_url\":\"mxc://mock.test/bob\"}}]},\"timeline\":{\"events\":[]}},"
		"\"" GROUP_ROOM "\":{\"state\":{\"events\":["
		"{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$c2\","
		"\"origin_server_ts\":1,\"content\":{\"room_version\":\"11\"}},"
		"{\"type\":\"m.room.member\",\"state_key\":\"" TH_ALICE "\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$m3\","
		"\"origin_server_ts\":2,\"content\":{\"membership\":\"join\"}}]},\"timeline\":{\"events\":[]}},"
		"\"" ENC_ROOM "\":{\"state\":{\"events\":["
		"{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$c3\","
		"\"origin_server_ts\":1,\"content\":{\"room_version\":\"11\"}},"
		"{\"type\":\"m.room.member\",\"state_key\":\"" TH_ALICE "\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$m4\","
		"\"origin_server_ts\":2,\"content\":{\"membership\":\"join\"}},"
		"{\"type\":\"m.room.encryption\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$e3\","
		"\"origin_server_ts\":3,\"content\":{\"algorithm\":\"m.megolm.v1.aes-sha2\"}}]},"
		"\"timeline\":{\"events\":[]}}}}}");
}

static gboolean fixture_through_proxy;   /* the next fixture's account has a proxy */
static gboolean fixture_bob_calls;       /* Bob is in the direct chat's call before the next fixture starts */

/* Bob's membership of the direct chat's call, as state event @event_id. */
static gchar *
bob_call_event(
	ThServer    *th,
	const gchar *event_id,
	gint64       ts
){
	return g_strdup_printf(
		"{\"type\":\"org.matrix.msc3401.call.member\",\"state_key\":\"_" TH_BOB "_" BOB_DEVICE "_m.call\","
		"\"sender\":\"" TH_BOB "\",\"event_id\":\"%s\",\"origin_server_ts\":%" G_GINT64_FORMAT ","
		"\"content\":{\"application\":\"m.call\",\"call_id\":\"\",\"scope\":\"m.room\",\"device_id\":\"" BOB_DEVICE
		"\",\"created_ts\":%" G_GINT64_FORMAT ",\"expires\":14400000,\"m.call.intent\":\"audio\","
		"\"focus_active\":{\"type\":\"livekit\",\"focus_selection\":\"oldest_membership\"},"
		"\"foci_preferred\":[{\"type\":\"livekit\",\"livekit_service_url\":\"%s/jwt\",\"livekit_alias\":\""
		DM_ROOM "\"}]}}", event_id, ts, ts, th_url(th));
}

static void
fixture_init(
	Fixture  *f,
	gboolean  break_crypto
){
	LatticeAccountManager *manager;
	g_autofree gchar *transports = NULL;
	g_autofree gchar *sync = NULL;

	memset(f, 0, sizeof(*f));
	f->th = th_server_new(FALSE);
	f->sfu = mock_sfu_new();
	f->jwt_answer = g_strdup_printf("{\"url\":\"%s\",\"jwt\":\"sfu-jwt\"}", f->sfu->url);
	transports = g_strdup_printf("{\"transports\":[{\"type\":\"livekit\",\"livekit_service_url\":\"%s/jwt\"}]}",
	                             th_url(f->th));
	mock_homeserver_add_response(f->th->mock, "GET", "/_matrix/client/v1/rtc/transports", 200, transports, NULL,
	                             NULL);
	mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/client/v3/user/" TH_ALICE "/openid/request_token",
	                             200, "{\"access_token\":\"openid-tok\",\"token_type\":\"Bearer\","
	                             "\"matrix_server_name\":\"mock.test\",\"expires_in\":60}", NULL, NULL);
	route_first(f->th);
	mock_homeserver_add_handler(f->th->mock, "POST", "/jwt/sfu/get", h_sfu_get, f);
	if (break_crypto)
	{
		guint i;

		/* the device keys never reach the server (matrix-glib warns):
		 * end-to-end encryption never comes up, so this session cannot
		 * encrypt calls */
		for (i = 0; i < f->th->mock->routes->len; i++)
		{
			MockRoute *route = g_ptr_array_index(f->th->mock->routes, i);

			if (g_strcmp0(route->path, "/_matrix/client/v3/keys/upload") == 0)
				g_queue_clear_full(&route->responses, canned_response_free);
		}
		mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/client/v3/keys/upload", 400,
		                             "{\"errcode\":\"M_BAD_JSON\",\"error\":\"no\"}", NULL, NULL);
		g_test_expect_message("Matrix", G_LOG_LEVEL_WARNING, "E2EE: key upload failed*");
	}
	f->config = th_config_new();
	/* the mock homeserver takes requests meant for a proxy as well */
	if (fixture_through_proxy)
		g_assert_true(lattice_config_set_string(f->config, "matrix.proxy", th_url(f->th), NULL));
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	sync = initial_sync();
	if (fixture_bob_calls)
	{
		g_autofree gchar *event = bob_call_event(f->th, "$early", g_get_real_time() / 1000 - 60000);
		const gchar *before = "{\"type\":\"m.room.member\",\"state_key\":\"" TH_BOB "\"";
		g_autofree gchar *with = g_strconcat(event, ",", before, NULL);
		g_autoptr(GString) text = g_string_new(sync);

		g_assert_cmpuint(g_string_replace(text, before, with, 1), ==, 1);
		g_free(sync);
		sync = g_strdup(text->str);
	}
	th_push_sync(f->th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	th_spin(20);
	if (break_crypto)
		g_test_assert_expected_messages();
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
	th_spin(20);
	mock_sfu_free(f->sfu);
	g_free(f->dir);
	g_free(f->jwt_answer);
	th_server_free(f->th);
}

static gboolean
participant_speaking(
	LatticeCall *call
){
	return g_list_model_get_n_items(lattice_call_get_participants(call)) == 2 &&
	       lattice_call_participant_get_speaking(nth_participant(call, 1));
}

static gboolean
two_participants(
	LatticeCall *call
){
	return g_list_model_get_n_items(lattice_call_get_participants(call)) == 2;
}

/* Join, participants, speaking, mute, leave: the state machine with media off. */
static void
test_rtc_join_leave(void)
{
	Fixture f;
	LatticeCall *call;
	LatticeCallParticipant *bob;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;
	const MockRequest *last;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	g_assert_nonnull(call);
	g_assert_true(lattice_call_get_available(call));
	g_assert_false(lattice_call_get_ongoing(call));
	g_assert_false(lattice_call_get_encrypted(call));
	lattice_call_set_media_enabled(call, FALSE);

	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_CONNECTING);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_CONNECTED);
	g_assert_true(lattice_app_get_active_call(f.app) == call);
	/* the JWT service's token reached the SFU; the membership was published */
	g_assert_cmpstr(f.sfu->last_token, ==, "sfu-jwt");
	g_assert_nonnull(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" GROUP_ROOM
	                                             "/state/org.matrix.msc3401.call.member/"));
	/* a group room we started gets a call notification */
	TH_WAIT_UNTIL(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" GROUP_ROOM
	                                          "/send/org.matrix.msc4075.rtc.notification/") != NULL);

	/* participants: us first, then the one the SFU announces.  Bob has no
	 * call membership in this room, so neither the SFU's identity nor its
	 * name is believed: an unknown participant, the unverified shield */
	TH_WAIT_UNTIL(two_participants(call));
	g_assert_true(lattice_call_participant_get_is_local(nth_participant(call, 0)));
	bob = nth_participant(call, 1);
	g_assert_cmpstr(lattice_call_participant_get_user_id(bob), ==, "");
	g_assert_null(lattice_call_participant_get_device_id(bob));
	g_assert_cmpstr(lattice_call_participant_get_display_name(bob), ==, "Unknown participant (not in the call)");
	g_assert_true(lattice_call_participant_get_has_audio(bob));
	g_assert_false(lattice_call_participant_get_audio_muted(bob));
	g_assert_false(lattice_call_participant_get_encrypted(bob));
	g_assert_cmpint(lattice_call_participant_get_trust(bob), ==, LATTICE_TRUST_LEVEL_UNVERIFIED);

	/* SpeakersChanged { speakers: [{ sid: PA_bob, level: 0.9, active }] } */
	{
		GByteArray *speaker = g_byte_array_new();
		GByteArray *changed = g_byte_array_new();
		GByteArray *top = g_byte_array_new();
		gfloat level = 0.9f;
		guint32 bits;
		guint8 key = (2 << 3) | 5;

		pb_string(speaker, 1, "PA_bob");
		memcpy(&bits, &level, sizeof(bits));
		bits = GUINT32_TO_LE(bits);
		g_byte_array_append(speaker, &key, 1);
		g_byte_array_append(speaker, (const guint8 *)&bits, 4);
		pb_uint(speaker, 3, 1);
		pb_message(changed, 1, speaker);
		pb_message(top, 10, changed);
		sfu_send(f.sfu, top);
		TH_WAIT_UNTIL(participant_speaking(call));
	}

	/* mute: the local tile follows */
	lattice_call_set_microphone_muted(call, TRUE);
	g_assert_true(lattice_call_participant_get_audio_muted(nth_participant(call, 0)));

	/* leave: ENDED, the membership withdrawn ({}) */
	result = NULL;
	lattice_call_leave_async(call, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_leave_finish(call, result, &error));
	g_clear_object(&result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_ENDED);
	g_assert_null(lattice_app_get_active_call(f.app));
	last = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" GROUP_ROOM
	                                   "/state/org.matrix.msc3401.call.member/");
	g_assert_nonnull(last);
	g_assert_cmpstr(last->body, ==, "{}");
	fixture_clear(&f);
}

static gboolean
bob_sharing(
	LatticeCall *call
){
	return g_list_model_get_n_items(lattice_call_get_participants(call)) == 2 &&
	       lattice_call_participant_get_has_screen_share(nth_participant(call, 1));
}

static gboolean
bob_not_sharing(
	LatticeCall *call
){
	return g_list_model_get_n_items(lattice_call_get_participants(call)) == 2 &&
	       !lattice_call_participant_get_has_screen_share(nth_participant(call, 1));
}

/* A remote screen share (LiveKit source SCREEN_SHARE) is a share, not a
 * camera; sharing ours is refused without media, before any portal. */
static void
test_rtc_screen_share(void)
{
	Fixture f;
	LatticeCall *call;
	LatticeCallParticipant *bob;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;
	g_autofree gchar *line = NULL;
	GAsyncResult *result;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	lattice_call_set_media_enabled(call, FALSE);
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_clear_object(&result);
	TH_WAIT_UNTIL(two_participants(call));
	bob = nth_participant(call, 1);
	g_assert_false(lattice_call_participant_get_has_screen_share(bob));
	g_assert_null(lattice_call_get_presenter(call));

	/* Bob shares: has-screen-share, not has-video; he presents */
	sfu_send(f.sfu, pb_update_bob(TRUE));
	TH_WAIT_UNTIL(bob_sharing(call));
	g_assert_false(lattice_call_participant_get_has_video(bob));
	g_assert_true(lattice_call_participant_get_has_audio(bob));
	g_assert_true(lattice_call_get_presenter(call) == bob);
	notice = lattice_call_dup_screen_share_notice(call);
	g_assert_cmpstr(notice, ==, "Unknown participant (not in the call) is sharing their screen");
	line = lattice_call_dup_status_line(call);
	g_assert_nonnull(strstr(line, "Unknown participant (not in the call) ["));
	g_assert_nonnull(strstr(line, "sharing screen \xc2\xb7 unverified]"));
	/* his screen has no frames yet (media is off): nothing stale drawn */
	g_assert_false(lattice_call_participant_get_has_screen_frame(bob));

	/* he stops */
	sfu_send(f.sfu, pb_update_bob(FALSE));
	TH_WAIT_UNTIL(bob_not_sharing(call));
	g_assert_null(lattice_call_get_presenter(call));

	/* ours: refused with media off, before any portal is asked */
	g_assert_false(lattice_call_check_screen_share(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	result = NULL;
	lattice_call_set_screen_share_enabled_async(call, TRUE, "wayland:nothing", NULL, store_share_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_set_screen_share_enabled_finish(call, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_false(lattice_call_get_screen_sharing(call));
	/* stopping while not sharing is fine */
	result = NULL;
	lattice_call_set_screen_share_enabled_async(call, FALSE, NULL, NULL, store_share_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_set_screen_share_enabled_finish(call, result, &error));
	g_clear_object(&result);

	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));
	fixture_clear(&f);
}

/* ── pictures (CALLS=1) ──────────────────────────────────────────────── */

#ifdef LATTICE_HAVE_CALLS

/*
 * OddCamera: a camera that leaves its pixels' shape open, as PipeWire's
 * V4L2 cameras do.  Nobody asking for one, GStreamer settles on the
 * smallest: 1/2147483647.  With @fixed it has one shape only, 2/1.
 */
typedef struct
{
	GstPushSrc parent;
	gboolean   fixed;
} OddCamera;

typedef struct
{
	GstPushSrcClass parent_class;
} OddCameraClass;

GType odd_camera_get_type(void);
G_DEFINE_TYPE(OddCamera, odd_camera, GST_TYPE_PUSH_SRC)

#define ODD_CAPS "video/x-raw, format=(string)I420, width=(int)640, height=(int)480, framerate=(fraction)30/1, " \
                 "pixel-aspect-ratio=(fraction)"

static GstCaps *
odd_camera_get_caps(
	GstBaseSrc *src,
	GstCaps    *filter
){
	g_autoptr(GstCaps) caps = NULL;

	caps = gst_caps_from_string(((OddCamera *)src)->fixed ? ODD_CAPS "2/1" : ODD_CAPS "[ 1/2147483647, 2147483647/1 ]");
	return filter != NULL ? gst_caps_intersect_full(filter, caps, GST_CAPS_INTERSECT_FIRST) : gst_caps_ref(caps);
}

static GstFlowReturn
odd_camera_create(
	GstPushSrc  *src,
	GstBuffer  **buffer
){
	(void)src;
	*buffer = gst_buffer_new_allocate(NULL, 640 * 480 * 3 / 2, NULL);
	gst_buffer_memset(*buffer, 0, 128, 640 * 480 * 3 / 2);
	return GST_FLOW_OK;
}

static void
odd_camera_class_init(
	OddCameraClass *klass
){
	g_autoptr(GstCaps) caps = gst_caps_from_string("video/x-raw");

	gst_element_class_add_pad_template(GST_ELEMENT_CLASS(klass),
	                                   gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS, caps));
	gst_element_class_set_static_metadata(GST_ELEMENT_CLASS(klass), "Odd camera", "Source/Video",
	                                      "A camera with any pixel shape", "lattice");
	GST_BASE_SRC_CLASS(klass)->get_caps = odd_camera_get_caps;
	GST_PUSH_SRC_CLASS(klass)->create = odd_camera_create;
}

static void
odd_camera_init(
	OddCamera *self
){
	gst_base_src_set_format(GST_BASE_SRC(self), GST_FORMAT_TIME);
}

/* The preview's size, from its streaming thread. */
static gint preview_width;    /* atomic */
static gint preview_height;   /* atomic */

static GstFlowReturn
on_odd_preview(
	GstAppSink *sink,
	gpointer    user_data
){
	g_autoptr(GstSample) sample = NULL;
	GstVideoInfo info;

	(void)user_data;
	sample = gst_app_sink_pull_sample(sink);
	if (sample == NULL)
		return GST_FLOW_EOS;
	if (gst_video_info_from_caps(&info, gst_sample_get_caps(sample)))
	{
		g_atomic_int_set(&preview_width, GST_VIDEO_INFO_WIDTH(&info));
		g_atomic_int_set(&preview_height, GST_VIDEO_INFO_HEIGHT(&info));
	}
	return GST_FLOW_OK;
}

/* The height of the 480 wide preview of an OddCamera. */
static gint
odd_preview_height(
	gboolean fixed
){
	OddCamera *camera;
	GstElement *bin;
	GstElement *out;
	GstElement *pipeline;

	g_atomic_int_set(&preview_width, 0);
	g_atomic_int_set(&preview_height, 0);
	camera = g_object_new(odd_camera_get_type(), NULL);
	camera->fixed = fixed;
	bin = lattice_call_preview_bin_new_internal(GST_ELEMENT(camera), "odd", 480, on_odd_preview, NULL, NULL);
	g_assert_nonnull(bin);
	/* in the encoder's place */
	out = gst_element_factory_make("fakesink", NULL);
	g_assert_nonnull(out);
	pipeline = gst_pipeline_new(NULL);
	gst_bin_add_many(GST_BIN(pipeline), bin, out, NULL);
	g_assert_true(gst_element_link(bin, out));
	gst_element_set_state(pipeline, GST_STATE_PLAYING);
	TH_WAIT_UNTIL(g_atomic_int_get(&preview_height) != 0);
	gst_element_set_state(pipeline, GST_STATE_NULL);
	gst_object_unref(pipeline);
	g_assert_cmpint(g_atomic_int_get(&preview_width), ==, 480);
	return g_atomic_int_get(&preview_height);
}

/* @description's pipeline, playing into an appsink like matrix-glib's
 * (transfer full), which is in @sink. */
static GstElement *
pattern_pipeline(
	const gchar  *description,
	GstElement  **sink
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	GstElement *pipeline;

	line = g_strdup_printf("%s ! appsink name=sink drop=true max-buffers=2 sync=false wait-on-eos=false", description);
	pipeline = gst_parse_launch(line, &error);
	g_assert_no_error(error);
	*sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
	gst_object_unref(*sink);   /* the pipeline keeps it */
	gst_element_set_state(pipeline, GST_STATE_PLAYING);
	return pipeline;
}

/* The MatrixRtcCall behind @call: the daemon's, when the test is its client. */
static MatrixRtcCall *
joined_rtc(
	Fixture     *f,
	LatticeCall *call
){
	if (f->th->daemons != NULL && f->th->daemons->len > 0)
	{
		ThDaemon *d = g_ptr_array_index(f->th->daemons, 0);

		call = lattice_app_get_call(d->app, lattice_call_get_room_id(call));
	}
	return MATRIX_RTC_CALL(lattice_call_rtc_get_joined_internal(lattice_call_get_rtc_internal(call)));
}

/* The one device in @rtc that is not ours. */
static MatrixRtcParticipant *
remote_participant(
	MatrixRtcCall *rtc
){
	GListModel *list = matrix_rtc_call_get_participants(rtc);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(MatrixRtcParticipant) p = g_list_model_get_item(list, i);

		if (!matrix_rtc_participant_is_local(p))
			return p;   /* the call keeps it */
	}
	g_assert_not_reached();
}

static void
count_frame(
	LatticeCallParticipant *p,
	gpointer                user_data
){
	(void)p;
	(*(guint *)user_data)++;
}

static gboolean
bob_is_member(
	LatticeCall *call
){
	return two_participants(call) &&
	       g_strcmp0(lattice_call_participant_get_user_id(nth_participant(call, 1)), TH_BOB) == 0;
}

static gboolean
bob_has_video(
	LatticeCall *call
){
	return two_participants(call) && lattice_call_participant_get_has_video(nth_participant(call, 1)) &&
	       lattice_call_participant_get_has_screen_share(nth_participant(call, 1));
}

static gboolean
alone(
	LatticeCall *call
){
	return g_list_model_get_n_items(lattice_call_get_participants(call)) == 1;
}
#endif

/* A camera that would take any pixel shape is asked for square ones; one
 * that has another still gives a picture. */
static void
test_preview_pixels(void)
{
#ifdef LATTICE_HAVE_CALLS
	gst_init(NULL, NULL);
	/* 640x480: 480x360, never 480x1 */
	g_assert_cmpint(odd_preview_height(FALSE), ==, 360);
	/* pixels twice as wide as high: 1280x480 on the screen */
	g_assert_cmpint(odd_preview_height(TRUE), ==, 180);
#else
	g_test_skip("built without calls (CALLS=0)");
#endif
}

/*
 * The SFU announces Bob's device and its tracks before his membership is
 * in the room: no picture for the unknown participant, and both his
 * camera and his (still) screen on his tile once he is a member.  The
 * sinks go with the device.  With @camera_off he turned his camera off
 * in between: the picture it left is not shown.
 */
#ifdef LATTICE_HAVE_CALLS
static void
late_member_video(
	gboolean camera_off
){
	Fixture f;
	LatticeCall *call;
	LatticeCallParticipant *bob;
	MatrixRtcCall *rtc;
	MatrixRtcParticipant *device;
	GstElement *camera;
	GstElement *camera_sink;
	GstElement *screen;
	GstElement *screen_sink;
	GstMessage *eos;
	GstBus *bus;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sync = NULL;
	GAsyncResult *result;
	GByteArray *update;
	GByteArray *top;
	guint frames;
	gint64 now;

	gst_init(NULL, NULL);
	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, DM_ROOM);
	lattice_call_set_media_enabled(call, FALSE);
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	sfu_send(f.sfu, pb_update_bob_video(FALSE));
	TH_WAIT_UNTIL(bob_has_video(call));
	g_assert_false(bob_is_member(call));

	/* the tracks: a camera that runs, a screen that sent one picture and
	 * stands still */
	camera = pattern_pipeline(camera_off ? "videotestsrc num-buffers=1 ! video/x-raw,format=RGBA,width=64,height=48"
	                                     : "videotestsrc is-live=true ! "
	                                       "video/x-raw,format=RGBA,width=64,height=48,framerate=30/1",
	                          &camera_sink);
	screen = pattern_pipeline("videotestsrc num-buffers=1 ! video/x-raw,format=RGBA,width=96,height=54", &screen_sink);
	bus = gst_element_get_bus(screen);
	eos = gst_bus_timed_pop_filtered(bus, 10 * GST_SECOND, GST_MESSAGE_EOS);
	g_assert_nonnull(eos);
	gst_message_unref(eos);
	gst_object_unref(bus);
	rtc = joined_rtc(&f, call);
	device = remote_participant(rtc);
	g_signal_emit_by_name(rtc, "remote-track-added", device, MATRIX_RTC_MEDIA_KIND_VIDEO, camera_sink);
	g_signal_emit_by_name(rtc, "remote-screen-share-added", device, screen_sink);
	th_spin(200);
	bob = nth_participant(call, 1);
	g_assert_false(lattice_call_participant_get_has_frame(bob));
	g_assert_false(lattice_call_participant_get_has_screen_frame(bob));

	if (camera_off)
	{
		sfu_send(f.sfu, pb_update_bob_video(TRUE));
		TH_WAIT_UNTIL(lattice_call_participant_get_video_muted(nth_participant(call, 1)));
	}

	/* the membership comes down the sync */
	now = g_get_real_time() / 1000;
	sync = g_strdup_printf(
		"{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"org.matrix.msc3401.call.member\",\"state_key\":\"_" TH_BOB "_" BOB_DEVICE "_m.call\","
		"\"sender\":\"" TH_BOB "\",\"event_id\":\"$member\",\"origin_server_ts\":%" G_GINT64_FORMAT ","
		"\"content\":{\"application\":\"m.call\",\"call_id\":\"\",\"scope\":\"m.room\",\"device_id\":\"" BOB_DEVICE
		"\",\"created_ts\":%" G_GINT64_FORMAT ",\"expires\":14400000,\"m.call.intent\":\"video\","
		"\"focus_active\":{\"type\":\"livekit\",\"focus_selection\":\"oldest_membership\"},"
		"\"foci_preferred\":[{\"type\":\"livekit\",\"livekit_service_url\":\"%s/jwt\",\"livekit_alias\":\""
		DM_ROOM "\"}]}}],\"limited\":false}}}}}",
		now, now, th_url(f.th));
	th_push_sync(f.th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(bob_is_member(call));
	bob = nth_participant(call, 1);
	TH_WAIT_UNTIL(lattice_call_participant_get_has_screen_frame(bob));
	if (camera_off)
		g_assert_false(lattice_call_participant_get_has_frame(bob));
	else
	{
		/* the camera shows and goes on */
		TH_WAIT_UNTIL(lattice_call_participant_get_has_frame(bob));
		frames = 0;
		g_signal_connect(bob, "frame", G_CALLBACK(count_frame), &frames);
		TH_WAIT_UNTIL(frames >= 3);
		g_signal_handlers_disconnect_by_func(bob, count_frame, &frames);
	}

	/* the device leaves the SFU: its sinks are let go */
	g_object_add_weak_pointer(G_OBJECT(camera_sink), (gpointer *)&camera_sink);
	g_object_add_weak_pointer(G_OBJECT(screen_sink), (gpointer *)&screen_sink);
	update = g_byte_array_new();
	pb_message(update, 1, pb_participant("PA_bob", TH_BOB ":" BOB_DEVICE, 3 /* DISCONNECTED */, FALSE));
	top = g_byte_array_new();
	pb_message(top, 5, update);
	sfu_send(f.sfu, top);
	TH_WAIT_UNTIL(alone(call));
	gst_element_set_state(camera, GST_STATE_NULL);
	gst_element_set_state(screen, GST_STATE_NULL);
	gst_object_unref(camera);
	gst_object_unref(screen);
	TH_WAIT_UNTIL(camera_sink == NULL && screen_sink == NULL);

	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));
	fixture_clear(&f);
}
#endif

/* The fewest participants the list ever had since it was watched. */
static void
on_items_least(
	GListModel *list,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	guint *least = user_data;

	(void)position;
	(void)removed;
	(void)added;
	*least = MIN(*least, g_list_model_get_n_items(list));
}

/*
 * A call that goes on already when the account starts has one watcher.
 * Telling that it goes on makes the bridge look at the room again; a
 * second watcher made there wrote its own list (the memberships, without
 * us) over the joined call's at every change of a membership: our own tile
 * was gone and the others' had neither sound nor picture.
 */
static void
test_rtc_already_going_on(void)
{
	Fixture f;
	LatticeCall *call;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *event = NULL;
	g_autofree gchar *sync = NULL;
	GAsyncResult *result = NULL;
	guint least = G_MAXUINT;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_bob_calls = TRUE;
	fixture_init(&f, FALSE);
	fixture_bob_calls = FALSE;
	call = lattice_app_get_call(f.app, DM_ROOM);
	g_assert_nonnull(call);
	TH_WAIT_UNTIL(lattice_call_get_ongoing(call));
	lattice_call_set_media_enabled(call, FALSE);
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	TH_WAIT_UNTIL(two_participants(call) && bob_is_member(call));

	/* Bob's membership is published anew while we are in the call */
	g_signal_connect(lattice_call_get_participants(call), "items-changed", G_CALLBACK(on_items_least), &least);
	event = bob_call_event(f.th, "$again", g_get_real_time() / 1000);
	sync = g_strdup_printf("{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" DM_ROOM
	                       "\":{\"timeline\":{\"events\":[%s],\"limited\":false}}}}}", event);
	th_push_sync(f.th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	th_spin(200);
	g_assert_cmpuint(least, >=, 2);
	g_assert_true(two_participants(call));
	g_assert_true(lattice_call_participant_get_is_local(nth_participant(call, 0)));
	g_assert_true(lattice_call_participant_get_has_audio(nth_participant(call, 1)));
	g_signal_handlers_disconnect_by_data(lattice_call_get_participants(call), &least);
	fixture_clear(&f);
}

static void
test_rtc_late_member_video(void)
{
#ifdef LATTICE_HAVE_CALLS
	late_member_video(FALSE);
#else
	g_test_skip("built without calls (CALLS=0)");
#endif
}

static void
test_rtc_late_member_camera_off(void)
{
#ifdef LATTICE_HAVE_CALLS
	late_member_video(TRUE);
#else
	g_test_skip("built without calls (CALLS=0)");
#endif
}

static gboolean
call_ongoing(
	LatticeCall *call
){
	return lattice_call_get_ongoing(call);
}

static gboolean
row_with_body(
	LatticeTimelineModel *timeline,
	const gchar          *body
){
	guint i;
	guint n;

	n = g_list_model_get_n_items(G_LIST_MODEL(timeline));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_CALL &&
		    g_strcmp0(lattice_timeline_item_get_body(item), body) == 0)
			return TRUE;
	}
	return FALSE;
}

/* Bob is in the DM's call and rings us: banner, room list icon, prompt, decline. */
static void
test_rtc_incoming(void)
{
	Fixture f;
	LatticeCall *call;
	LatticeCall *incoming;
	LatticeRoomListItem *item;
	LatticeTimelineModel *timeline;
	LatticeCallParticipant *bob;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sync = NULL;
	g_autofree gchar *summary = NULL;
	const MockRequest *decline;
	gint64 now;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, DM_ROOM);
	g_assert_nonnull(call);
	timeline = lattice_app_get_timeline(f.app, DM_ROOM);
	g_assert_nonnull(timeline);
	incoming = NULL;
	g_signal_connect(f.app, "incoming-call", G_CALLBACK(on_incoming), &incoming);

	/* Bob's membership (legacy state), then his ring naming us */
	now = g_get_real_time() / 1000;
	sync = g_strdup_printf(
		"{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"org.matrix.msc3401.call.member\",\"state_key\":\"_" TH_BOB "_" BOB_DEVICE "_m.call\","
		"\"sender\":\"" TH_BOB "\",\"event_id\":\"$member\",\"origin_server_ts\":%" G_GINT64_FORMAT ","
		"\"content\":{\"application\":\"m.call\",\"call_id\":\"\",\"scope\":\"m.room\",\"device_id\":\"" BOB_DEVICE
		"\",\"created_ts\":%" G_GINT64_FORMAT ",\"expires\":14400000,\"m.call.intent\":\"video\","
		"\"focus_active\":{\"type\":\"livekit\",\"focus_selection\":\"oldest_membership\"},"
		"\"foci_preferred\":[{\"type\":\"livekit\",\"livekit_service_url\":\"%s/jwt\",\"livekit_alias\":\""
		DM_ROOM "\"}]}},"
		"{\"type\":\"org.matrix.msc4075.rtc.notification\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$ring\","
		"\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":{\"notification_type\":\"ring\",\"sender_ts\":%"
		G_GINT64_FORMAT ",\"lifetime\":90000,\"m.call.intent\":\"video\",\"m.mentions\":{\"user_ids\":[\""
		TH_ALICE "\"],\"room\":false},\"m.relates_to\":{\"rel_type\":\"m.reference\",\"event_id\":\"$member\"}}}"
		"],\"limited\":false}}}}}",
		now, now, th_url(f.th), now + 1, now + 1);
	th_push_sync(f.th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));

	/* a call in progress: the room list icon, the banner's people */
	TH_WAIT_UNTIL(call_ongoing(call));
	item = lattice_room_list_model_lookup(lattice_app_get_rooms(f.app), DM_ROOM);
	g_assert_true((lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_CALL) != 0);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_call_get_participants(call)) == 1);
	bob = nth_participant(call, 0);
	/* the member's name, cleaned (no bidi override), and avatar */
	g_assert_cmpstr(lattice_call_participant_get_display_name(bob), ==, "Bob Builder");
	g_assert_cmpstr(lattice_call_participant_get_avatar_mxc(bob), ==, "mxc://mock.test/bob");

	/* the ring: the app's signal, the prompt's text, the timeline row */
	TH_WAIT_UNTIL(incoming != NULL);
	g_assert_true(incoming == call);
	g_assert_true(lattice_call_get_ringing(call));
	g_assert_cmpstr(lattice_call_get_caller_id(call), ==, TH_BOB);
	summary = lattice_call_dup_summary(call);
	g_assert_cmpstr(summary, ==, "Bob Builder is calling (video)");
	g_assert_true(row_with_body(timeline, "Bob Builder started a video call"));
	g_assert_true(row_with_body(timeline, "Bob Builder joined the call"));

	/* decline: MSC4310 referencing the ring */
	g_assert_true(lattice_call_decline(call, &error));
	g_assert_no_error(error);
	g_assert_false(lattice_call_get_ringing(call));
	TH_WAIT_UNTIL((decline = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM
	                                                      "/send/org.matrix.msc4310.rtc.decline/")) != NULL);
	g_assert_nonnull(strstr(decline->body, "$ring"));

	/* Bob leaves: no more call in progress, the icon goes */
	g_free(sync);
	sync = g_strdup_printf(
		"{\"next_batch\":\"s3\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"org.matrix.msc3401.call.member\",\"state_key\":\"_" TH_BOB "_" BOB_DEVICE "_m.call\","
		"\"sender\":\"" TH_BOB "\",\"event_id\":\"$left\",\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":{}}"
		"],\"limited\":false}}}}}", now + 2);
	th_push_sync(f.th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(!lattice_call_get_ongoing(call));
	item = lattice_room_list_model_lookup(lattice_app_get_rooms(f.app), DM_ROOM);
	g_assert_true((lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_CALL) == 0);
	TH_WAIT_UNTIL(row_with_body(timeline, "Bob Builder left the call"));
	fixture_clear(&f);
}

/* Starting a call in a direct chat rings the other side. */
static void
test_rtc_outgoing_ring(void)
{
	Fixture f;
	LatticeCall *call;
	g_autoptr(GError) error = NULL;
	const MockRequest *ring;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, DM_ROOM);
	lattice_call_set_media_enabled(call, FALSE);
	g_assert_true(lattice_call_run_command(call, "videocall", NULL, NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_CONNECTED));
	TH_WAIT_UNTIL((ring = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM
	                                                   "/send/org.matrix.msc4075.rtc.notification/")) != NULL);
	g_assert_nonnull(strstr(ring->body, "\"notification_type\":\"ring\""));
	g_assert_nonnull(strstr(ring->body, TH_BOB));
	g_assert_nonnull(strstr(ring->body, "\"m.call.intent\":\"video\""));
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));
	fixture_clear(&f);
}

/* An encrypted room this session cannot encrypt for: refused, unless
 * calls.allow_unencrypted is on AND the user confirmed this call. */
static void
test_rtc_unencrypted_refusal(void)
{
	Fixture f;
	LatticeCall *call;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_init(&f, TRUE);
	call = lattice_app_get_call(f.app, ENC_ROOM);
	g_assert_nonnull(call);
	lattice_call_set_media_enabled(call, FALSE);
	g_assert_true(lattice_call_get_encrypted(call));

	/* secure default: refused, nothing published */
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_join_finish(call, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_IDLE);
	g_assert_null(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/state/"));

	/* the option on: it still asks, per call */
	g_assert_true(lattice_config_set_boolean(f.config, "calls.allow_unencrypted", TRUE, &error));
	g_assert_false(lattice_call_run_command(call, "call", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_assert_null(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" ENC_ROOM "/state/"));

	/* confirmed: an unencrypted call, and it says so */
	lattice_call_confirm_unencrypted(call);
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_false(lattice_call_get_encrypted(call));
	g_assert_cmpstr(lattice_call_get_encryption_label(call), ==, "Not encrypted: this session cannot encrypt calls");
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));

	/* the confirmation was for that call only */
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);

	/* a call that fails ends it as well: the next join asks again */
	lattice_call_confirm_unencrypted(call);
	g_free(f.jwt_answer);
	f.jwt_answer = g_strdup("{\"nothing\":\"useful\"}");
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	(void)lattice_call_join_finish(call, result, &error);
	g_clear_error(&error);
	g_clear_object(&result);
	TH_WAIT_UNTIL(lattice_call_get_state(call) == LATTICE_CALL_STATE_FAILED);
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	fixture_clear(&f);
}

/* ── another server's call service (legacy oldest_membership) ────────── */

#define FOREIGN_HOST    "calls.elsewhere.example"
#define FOREIGN_SERVICE "https://" FOREIGN_HOST "/livekit/jwt"
#define OPENID_PATH     "/_matrix/client/v3/user/" TH_ALICE "/openid/request_token"

/*
 * TestResolver: the process's resolver during the call-server test.
 * Answers IP literals and localhost, refuses every other name, and
 * counts the lookups of FOREIGN_HOST: a request to the other call server
 * shows up here and never leaves this machine.
 */
G_DECLARE_FINAL_TYPE(TestResolver, test_resolver, TEST, RESOLVER, GResolver)

struct _TestResolver
{
	GResolver parent_instance;
};

G_DEFINE_FINAL_TYPE(TestResolver, test_resolver, G_TYPE_RESOLVER)

static guint foreign_lookups;
static gboolean foreign_served;   /* FOREIGN_HOST answers with 127.0.0.1 (the TLS mock) */

static GList *
test_resolver_answer(
	const gchar  *hostname,
	GError      **error
){
	GInetAddress *address;

	address = g_inet_address_new_from_string(hostname);
	if (address == NULL && g_ascii_strcasecmp(hostname, "localhost") == 0)
		address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	if (address != NULL)
		return g_list_append(NULL, address);
	if (g_ascii_strcasecmp(hostname, FOREIGN_HOST) == 0)
	{
		foreign_lookups++;
		if (foreign_served)
			return g_list_append(NULL, g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4));
	}
	g_set_error(error, G_RESOLVER_ERROR, G_RESOLVER_ERROR_NOT_FOUND, "%s: no network in tests", hostname);
	return NULL;
}

static GList *
test_resolver_lookup_by_name(
	GResolver     *resolver,
	const gchar   *hostname,
	GCancellable  *cancellable,
	GError       **error
){
	(void)resolver;
	(void)cancellable;
	return test_resolver_answer(hostname, error);
}

static GList *
test_resolver_lookup_by_name_with_flags(
	GResolver                 *resolver,
	const gchar               *hostname,
	GResolverNameLookupFlags   flags,
	GCancellable              *cancellable,
	GError                   **error
){
	(void)resolver;
	(void)flags;
	(void)cancellable;
	return test_resolver_answer(hostname, error);
}

static void
test_resolver_lookup_by_name_async(
	GResolver           *resolver,
	const gchar         *hostname,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	GList *addresses;
	GError *error;

	error = NULL;
	task = g_task_new(resolver, cancellable, callback, user_data);
	addresses = test_resolver_answer(hostname, &error);
	if (addresses != NULL)
		g_task_return_pointer(task, addresses, (GDestroyNotify)g_resolver_free_addresses);
	else
		g_task_return_error(task, error);
	g_object_unref(task);
}

static void
test_resolver_lookup_by_name_with_flags_async(
	GResolver                *resolver,
	const gchar              *hostname,
	GResolverNameLookupFlags  flags,
	GCancellable             *cancellable,
	GAsyncReadyCallback       callback,
	gpointer                  user_data
){
	(void)flags;
	test_resolver_lookup_by_name_async(resolver, hostname, cancellable, callback, user_data);
}

static GList *
test_resolver_lookup_by_name_finish(
	GResolver     *resolver,
	GAsyncResult  *result,
	GError       **error
){
	(void)resolver;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_resolver_class_init(
	TestResolverClass *klass
){
	GResolverClass *resolver_class = G_RESOLVER_CLASS(klass);

	resolver_class->lookup_by_name = test_resolver_lookup_by_name;
	resolver_class->lookup_by_name_async = test_resolver_lookup_by_name_async;
	resolver_class->lookup_by_name_finish = test_resolver_lookup_by_name_finish;
	resolver_class->lookup_by_name_with_flags = test_resolver_lookup_by_name_with_flags;
	resolver_class->lookup_by_name_with_flags_async = test_resolver_lookup_by_name_with_flags_async;
	resolver_class->lookup_by_name_with_flags_finish = test_resolver_lookup_by_name_finish;
}

static void
test_resolver_init(
	TestResolver *self
){
	(void)self;
}

static gboolean
foreign_known(
	LatticeCall *call
){
	return lattice_call_get_foreign_call_server(call) != NULL;
}

/*
 * Bob's older-style membership is the oldest and names another server's
 * JWT service: joining asks first (naming the host), nothing goes there
 * before the user agrees; "use my server" joins on ours; agreeing sends
 * the OpenID token and the SFU request there; every answer is forgotten
 * when the call ends.
 */
static void
test_rtc_call_server(void)
{
	Fixture f;
	LatticeCall *call;
	g_autoptr(GResolver) previous = NULL;
	g_autoptr(TestResolver) resolver = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sync = NULL;
	GAsyncResult *result;
	guint openid_before;
	guint sfu_before;
	gint64 now;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_init(&f, FALSE);
	previous = g_resolver_get_default();
	resolver = g_object_new(test_resolver_get_type(), NULL);
	g_resolver_set_default(G_RESOLVER(resolver));
	foreign_lookups = 0;
	call = lattice_app_get_call(f.app, DM_ROOM);
	g_assert_nonnull(call);
	lattice_call_set_media_enabled(call, FALSE);
	g_assert_null(lattice_call_get_foreign_call_server(call));

	/* Bob's membership, a minute old: the oldest, naming his service */
	now = g_get_real_time() / 1000;
	sync = g_strdup_printf(
		"{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"org.matrix.msc3401.call.member\",\"state_key\":\"_" TH_BOB "_" BOB_DEVICE "_m.call\","
		"\"sender\":\"" TH_BOB "\",\"event_id\":\"$member\",\"origin_server_ts\":%" G_GINT64_FORMAT ","
		"\"content\":{\"application\":\"m.call\",\"call_id\":\"\",\"scope\":\"m.room\",\"device_id\":\"" BOB_DEVICE
		"\",\"created_ts\":%" G_GINT64_FORMAT ",\"expires\":14400000,"
		"\"focus_active\":{\"type\":\"livekit\",\"focus_selection\":\"oldest_membership\"},"
		"\"foci_preferred\":[{\"type\":\"livekit\",\"livekit_service_url\":\"" FOREIGN_SERVICE "\","
		"\"livekit_alias\":\"" DM_ROOM "\"}]}}"
		"],\"limited\":false}}}}}",
		now - 60000, now - 60000);
	th_push_sync(f.th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	TH_WAIT_UNTIL(call_ongoing(call));

	/* joining at once (our own call server may not be looked up yet):
	 * the join asks, the call stays idle, nothing published or sent */
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_join_finish(call, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_assert_nonnull(strstr(error->message, FOREIGN_HOST));
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_IDLE);

	/* the question names the host; the command asks the same */
	TH_WAIT_UNTIL(foreign_known(call));
	g_assert_cmpstr(lattice_call_get_foreign_call_server(call), ==, FOREIGN_HOST);
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_assert_cmpstr(error->message, ==, "This call uses a call server at " FOREIGN_HOST
	                                    ", which will learn your Matrix ID. Join through it?");
	g_clear_error(&error);
	g_assert_false(lattice_call_run_command(call, "call", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	th_spin(20);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, OPENID_PATH), ==, 0);
	g_assert_cmpuint(foreign_lookups, ==, 0);
	g_assert_null(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM
	                                          "/state/org.matrix.msc3401.call.member/"));

	/* "use my server": our own SFU, nothing to the other one */
	lattice_call_use_own_call_server(call);
	g_assert_null(lattice_call_get_foreign_call_server(call));
	g_assert_true(lattice_call_check_join(call, &error));
	g_assert_no_error(error);
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_CONNECTED);
	g_assert_cmpstr(f.sfu->last_token, ==, "sfu-jwt");
	g_assert_cmpuint(foreign_lookups, ==, 0);
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));

	/* that answer was for that call only */
	g_assert_cmpstr(lattice_call_get_foreign_call_server(call), ==, FOREIGN_HOST);
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);

	/* "join through it": the OpenID token is requested and the SFU
	 * request goes to the other service (which this test's resolver
	 * refuses, so the join fails there), not to ours */
	lattice_call_confirm_call_server(call);
	g_assert_null(lattice_call_get_foreign_call_server(call));
	g_assert_true(lattice_call_check_join(call, &error));
	g_assert_no_error(error);
	openid_before = mock_homeserver_count(f.th->mock, OPENID_PATH);
	sfu_before = mock_homeserver_count(f.th->mock, "/jwt/sfu/get");
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_join_finish(call, result, &error));
	g_clear_error(&error);
	g_clear_object(&result);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_FAILED));
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, OPENID_PATH), >, openid_before);
	g_assert_cmpuint(foreign_lookups, >, 0);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/jwt/sfu/get"), ==, sfu_before);

	/* a failed call forgets the answer too */
	g_assert_cmpstr(lattice_call_get_foreign_call_server(call), ==, FOREIGN_HOST);
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);

	g_resolver_set_default(previous);
	fixture_clear(&f);
}

/*
 * The other server's call service, for real: its JWT service and its SFU
 * on one TLS server on 127.0.0.1, under FOREIGN_HOST (the test resolver
 * answers it with loopback, the test CA in tests/fixtures/tls signed its
 * certificate, and this process trusts that CA alone for the test).
 */
static void
h_foreign_sfu_get(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	MockSfu *sfu = user_data;
	g_autofree gchar *body = g_strdup_printf("{\"url\":\"%s\",\"jwt\":\"foreign-jwt\"}", sfu->url);

	(void)server;
	(void)path;
	(void)query;
	soup_server_message_set_status(msg, 200, NULL);
	soup_server_message_set_response(msg, "application/json", SOUP_MEMORY_COPY, body, strlen(body));
}

static MockSfu *
mock_foreign_service_new(
	gchar **service_url
){
	MockSfu *sfu;
	GSList *uris;
	g_autoptr(GError) error = NULL;
	g_autoptr(GTlsCertificate) cert = NULL;
	g_autofree gchar *cert_path = g_build_filename(LATTICE_TEST_FIXTURES, "tls", "calls.pem", NULL);
	g_autofree gchar *key_path = g_build_filename(LATTICE_TEST_FIXTURES, "tls", "calls-key.pem", NULL);
	gint port;

	cert = g_tls_certificate_new_from_files(cert_path, key_path, &error);
	g_assert_no_error(error);
	sfu = g_new0(MockSfu, 1);
	sfu->server = soup_server_new("tls-certificate", cert, NULL);
	soup_server_add_websocket_handler(sfu->server, "/sfu/rtc", NULL, NULL, sfu_on_connection, sfu, NULL);
	soup_server_add_handler(sfu->server, "/livekit/jwt/sfu/get", h_foreign_sfu_get, sfu, NULL);
	g_assert_true(soup_server_listen_local(sfu->server, 0,
	                                       SOUP_SERVER_LISTEN_IPV4_ONLY | SOUP_SERVER_LISTEN_HTTPS, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(sfu->server);
	port = g_uri_get_port(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	sfu->url = g_strdup_printf("wss://" FOREIGN_HOST ":%d/sfu", port);
	*service_url = g_strdup_printf("https://" FOREIGN_HOST ":%d/livekit/jwt", port);
	return sfu;
}

/*
 * Agreeing to the other server's call service joins through it: the
 * OpenID token goes to its JWT service (over TLS, by name), its token
 * reaches its SFU, the call connects, and our own JWT service is never
 * asked.
 */
static void
test_rtc_call_server_join(void)
{
	Fixture f;
	LatticeCall *call;
	MockSfu *foreign;
	g_autoptr(GResolver) previous = NULL;
	g_autoptr(TestResolver) resolver = NULL;
	g_autoptr(GTlsDatabase) previous_db = NULL;
	g_autoptr(GTlsDatabase) test_db = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sync = NULL;
	g_autofree gchar *service = NULL;
	g_autofree gchar *ca_path = g_build_filename(LATTICE_TEST_FIXTURES, "tls", "ca.pem", NULL);
	GTlsBackend *backend;
	GAsyncResult *result;
	guint own_before;
	gint64 now;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	/* only the test CA is trusted while this runs */
	backend = g_tls_backend_get_default();
	previous_db = g_tls_backend_get_default_database(backend);
	test_db = g_tls_file_database_new(ca_path, &error);
	g_assert_no_error(error);
	g_tls_backend_set_default_database(backend, test_db);

	fixture_init(&f, FALSE);
	previous = g_resolver_get_default();
	resolver = g_object_new(test_resolver_get_type(), NULL);
	g_resolver_set_default(G_RESOLVER(resolver));
	foreign_lookups = 0;
	foreign_served = TRUE;
	foreign = mock_foreign_service_new(&service);
	call = lattice_app_get_call(f.app, DM_ROOM);
	g_assert_nonnull(call);
	lattice_call_set_media_enabled(call, FALSE);

	now = g_get_real_time() / 1000;
	sync = g_strdup_printf(
		"{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"org.matrix.msc3401.call.member\",\"state_key\":\"_" TH_BOB "_" BOB_DEVICE "_m.call\","
		"\"sender\":\"" TH_BOB "\",\"event_id\":\"$member\",\"origin_server_ts\":%" G_GINT64_FORMAT ","
		"\"content\":{\"application\":\"m.call\",\"call_id\":\"\",\"scope\":\"m.room\",\"device_id\":\"" BOB_DEVICE
		"\",\"created_ts\":%" G_GINT64_FORMAT ",\"expires\":14400000,"
		"\"focus_active\":{\"type\":\"livekit\",\"focus_selection\":\"oldest_membership\"},"
		"\"foci_preferred\":[{\"type\":\"livekit\",\"livekit_service_url\":\"%s\","
		"\"livekit_alias\":\"" DM_ROOM "\"}]}}"
		"],\"limited\":false}}}}}",
		now - 60000, now - 60000, service);
	th_push_sync(f.th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	TH_WAIT_UNTIL(call_ongoing(call));
	TH_WAIT_UNTIL(foreign_known(call));
	g_assert_cmpstr(lattice_call_get_foreign_call_server(call), ==, FOREIGN_HOST);
	g_assert_cmpuint(foreign_lookups, ==, 0);

	/* agreed: through the other server, end to end */
	lattice_call_confirm_call_server(call);
	own_before = mock_homeserver_count(f.th->mock, "/jwt/sfu/get");
	result = NULL;
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_call_join_finish(call, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_CONNECTED));
	g_assert_cmpstr(foreign->last_token, ==, "foreign-jwt");
	g_assert_cmpuint(foreign->connections, ==, 1);
	g_assert_cmpuint(foreign_lookups, >, 0);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/jwt/sfu/get"), ==, own_before);
	g_assert_null(f.sfu->last_token);
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));

	/* and that consent is gone with the call */
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);

	foreign_served = FALSE;
	g_resolver_set_default(previous);
	fixture_clear(&f);
	mock_sfu_free(foreign);
	g_tls_backend_set_default_database(backend, previous_db);
}

/* The call went away: on which thread. */
static void
on_call_gone(
	gpointer  data,
	GObject  *where_the_object_was
){
	GThread **thread = data;

	(void)where_the_object_was;
	g_atomic_pointer_set(thread, g_thread_self());
}

/*
 * The device lists are probed on a worker thread: asking returns at once
 * with lists that fill later (here, with no devices, stay empty), and
 * the app going away while the probe still runs is safe.
 */
static void
test_rtc_devices_async(void)
{
	Fixture f;
	LatticeCall *call;
	GListModel *microphones;
	GListModel *cameras;
	GThread *gone = NULL;
	gint64 started;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	g_assert_nonnull(call);
	started = g_get_monotonic_time();
	microphones = lattice_call_get_microphones(call);
	cameras = lattice_call_get_cameras(call);
	g_assert_nonnull(microphones);
	g_assert_nonnull(cameras);
	/* nothing listed yet: the probe has not answered on this thread */
	g_assert_cmpuint(g_list_model_get_n_items(microphones), ==, 0);
	g_assert_cmpuint(g_list_model_get_n_items(cameras), ==, 0);
	g_assert_cmpint(g_get_monotonic_time() - started, <, 2 * G_USEC_PER_SEC);
	/* gone at once, the probe perhaps still running: the probe holds the
	 * call until it has answered, then lets it go (nothing touched after),
	 * here and never on the worker's thread */
	g_object_weak_ref(G_OBJECT(call), on_call_gone, &gone);
	fixture_clear(&f);
	TH_WAIT_UNTIL(g_atomic_pointer_get(&gone) != NULL);
	g_assert_true(gone == g_thread_self());
}

/* ── hanging up, devices, the proxy, the server's mute ───────────────── */

/* @events (JSON objects, comma separated) come down the direct chat. */
static void
push_dm_events(
	Fixture     *f,
	const gchar *batch,
	const gchar *events
){
	g_autofree gchar *sync = NULL;

	sync = g_strdup_printf("{\"next_batch\":\"%s\",\"rooms\":{\"join\":{\"" DM_ROOM "\":{\"timeline\":{\"events\":[%s],"
	                       "\"limited\":false}}}}}", batch, events);
	th_push_sync(f->th, TH_ALICE_TOKEN, sync);
}

/* A call membership of @user's @device since @ts, on FOREIGN_SERVICE (which
 * nothing here ever asks). */
static gchar *
member_event(
	const gchar *user,
	const gchar *device,
	gint64       ts
){
	return g_strdup_printf(
		"{\"type\":\"org.matrix.msc3401.call.member\",\"state_key\":\"_%s_%s_m.call\",\"sender\":\"%s\","
		"\"event_id\":\"$member%s\",\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":{\"application\":\"m.call\","
		"\"call_id\":\"\",\"scope\":\"m.room\",\"device_id\":\"%s\",\"created_ts\":%" G_GINT64_FORMAT
		",\"expires\":14400000,\"focus_active\":{\"type\":\"livekit\",\"focus_selection\":\"oldest_membership\"},"
		"\"foci_preferred\":[{\"type\":\"livekit\",\"livekit_service_url\":\"" FOREIGN_SERVICE "\",\"livekit_alias\":\""
		DM_ROOM "\"}]}}", user, device, user, device, ts, device, ts);
}

/* Bob rings us at @ts; the ring's event is @id. */
static gchar *
ring_event(
	const gchar *id,
	gint64       ts
){
	return g_strdup_printf(
		"{\"type\":\"org.matrix.msc4075.rtc.notification\",\"sender\":\"" TH_BOB "\",\"event_id\":\"%s\","
		"\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":{\"notification_type\":\"ring\",\"sender_ts\":%"
		G_GINT64_FORMAT ",\"lifetime\":90000,\"m.mentions\":{\"user_ids\":[\"" TH_ALICE "\"],\"room\":false},"
		"\"m.relates_to\":{\"rel_type\":\"m.reference\",\"event_id\":\"$member" BOB_DEVICE "\"}}}", id, ts, ts);
}

/* A join that was hung up: an error (the same one behind a daemon). */
static void
assert_join_cancelled(
	LatticeCall  *call,
	GAsyncResult *result
){
	g_autoptr(GError) error = NULL;

	g_assert_false(lattice_call_join_finish(call, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

static SoupServerMessage *held_transports;   /* the held lookup of our call server */

static void
h_hold_transports(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	(void)mock;
	(void)request;
	(void)user_data;
	g_assert_null(held_transports);
	held_transports = g_object_ref(msg);
	soup_server_message_pause(msg);
}

/* Hanging up while the join still looks our call server up: the call is
 * not joined when the answer comes, and /hangup does the same. */
static void
test_rtc_hangup_discovery(void)
{
	guint round;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	for (round = 0; round < 2; round++)
	{
		Fixture f;
		LatticeCall *call;
		g_autoptr(GAsyncResult) result = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *member = NULL;

		fixture_init(&f, FALSE);
		mock_homeserver_add_handler(f.th->mock, "GET", "/_matrix/client/v1/rtc/transports", h_hold_transports, NULL);
		route_first(f.th);
		call = lattice_app_get_call(f.app, DM_ROOM);
		lattice_call_set_media_enabled(call, FALSE);
		member = member_event(TH_BOB, BOB_DEVICE, g_get_real_time() / 1000);
		push_dm_events(&f, "s2", member);
		TH_WAIT_UNTIL(call_ongoing(call) && held_transports != NULL);

		lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
		th_spin(50);
		g_assert_null(result);
		if (round == 0)
			lattice_call_hang_up(call);
		else
		{
			g_assert_true(lattice_call_run_command(call, "hangup", NULL, NULL, &error));
			g_assert_no_error(error);
		}
		/* behind a daemon the hang-up has to get there first */
		th_spin(50);
		/* it is ours: nothing left to ask, a join would go on */
		th_respond(held_transports, 200, "{\"transports\":[{\"type\":\"livekit\",\"livekit_service_url\":\""
		           FOREIGN_SERVICE "\"}]}");
		soup_server_message_unpause(held_transports);
		g_clear_object(&held_transports);
		mock_await(&result);
		assert_join_cancelled(call, result);
		th_spin(100);
		g_assert_false(lattice_call_get_joined(call));
		g_assert_cmpuint(f.sfu->connections, ==, 0);
		g_assert_null(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" DM_ROOM "/state/"));
		fixture_clear(&f);
	}
}

#ifdef LATTICE_HAVE_CALLS

/*
 * FakeMicrophone, FakeCamera: what "autoaudiosrc" and "autovideosrc" are in
 * this process, so no test can reach a real device; each one made counts.
 * FakeDevices is the one device provider: a microphone and a camera with
 * names.
 */
static gint default_mics;      /* atomic */
static gint default_cameras;   /* atomic */
static gint picked_mics;       /* atomic */
static gint picked_cameras;    /* atomic */

#define FAKE_MIC    "Desk microphone"
#define FAKE_CAMERA "Window camera"

typedef GstBin FakeMicrophone;
typedef GstBinClass FakeMicrophoneClass;
typedef GstBin FakeCamera;
typedef GstBinClass FakeCameraClass;

GType fake_microphone_get_type(void);
GType fake_camera_get_type(void);
G_DEFINE_TYPE(FakeMicrophone, fake_microphone, GST_TYPE_BIN)
G_DEFINE_TYPE(FakeCamera, fake_camera, GST_TYPE_BIN)

static void
fake_source_class(
	GstElementClass *klass,
	const gchar     *kind,
	const gchar     *caps_text
){
	g_autoptr(GstCaps) caps = gst_caps_from_string(caps_text);

	gst_element_class_add_pad_template(klass, gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS, caps));
	gst_element_class_set_static_metadata(klass, kind, kind, "A generated source", "lattice");
}

static void
fake_microphone_class_init(
	FakeMicrophoneClass *klass
){
	fake_source_class(GST_ELEMENT_CLASS(klass), "Source/Audio", "audio/x-raw");
}

static void
fake_camera_class_init(
	FakeCameraClass *klass
){
	fake_source_class(GST_ELEMENT_CLASS(klass), "Source/Video", "video/x-raw");
}

static void
fake_source_fill(
	GstBin      *bin,
	const gchar *element
){
	GstElement *source = gst_element_factory_make(element, NULL);
	GstPad *pad;

	g_assert_nonnull(source);
	g_object_set(source, "is-live", TRUE, NULL);
	gst_bin_add(bin, source);
	pad = gst_element_get_static_pad(source, "src");
	gst_element_add_pad(GST_ELEMENT(bin), gst_ghost_pad_new("src", pad));
	gst_object_unref(pad);
}

static void
fake_microphone_init(
	FakeMicrophone *self
){
	g_atomic_int_inc(&default_mics);
	fake_source_fill(self, "audiotestsrc");
}

static void
fake_camera_init(
	FakeCamera *self
){
	g_atomic_int_inc(&default_cameras);
	fake_source_fill(self, "videotestsrc");
}

typedef GstDevice FakeDevice;
typedef GstDeviceClass FakeDeviceClass;

GType fake_device_get_type(void);
G_DEFINE_TYPE(FakeDevice, fake_device, GST_TYPE_DEVICE)

static GstElement *
fake_device_create_element(
	GstDevice   *device,
	const gchar *name
){
	gboolean audio = gst_device_has_classes(device, "Audio");
	GstElement *source = gst_element_factory_make(audio ? "audiotestsrc" : "videotestsrc", name);

	g_atomic_int_inc(audio ? &picked_mics : &picked_cameras);
	g_object_set(source, "is-live", TRUE, NULL);
	return source;
}

static void
fake_device_class_init(
	FakeDeviceClass *klass
){
	klass->create_element = fake_device_create_element;
}

static void
fake_device_init(
	FakeDevice *self
){
	(void)self;
}

typedef GstDeviceProvider FakeDevices;
typedef GstDeviceProviderClass FakeDevicesClass;

GType fake_devices_get_type(void);
G_DEFINE_TYPE(FakeDevices, fake_devices, GST_TYPE_DEVICE_PROVIDER)

static GList *
fake_devices_probe(
	GstDeviceProvider *provider
){
	g_autoptr(GstCaps) audio = gst_caps_from_string("audio/x-raw");
	g_autoptr(GstCaps) video = gst_caps_from_string("video/x-raw");
	GList *list = NULL;

	(void)provider;
	list = g_list_append(list, gst_object_ref_sink(g_object_new(fake_device_get_type(), "display-name", FAKE_MIC,
	                                                            "device-class", "Audio/Source", "caps", audio, NULL)));
	return g_list_append(list, gst_object_ref_sink(g_object_new(fake_device_get_type(), "display-name", FAKE_CAMERA,
	                                                            "device-class", "Video/Source", "caps", video, NULL)));
}

static void
fake_devices_class_init(
	FakeDevicesClass *klass
){
	klass->probe = fake_devices_probe;
	gst_device_provider_class_set_static_metadata(klass, "Fake devices", "Audio/Video/Source", "Named test sources",
	                                              "lattice");
}

static void
fake_devices_init(
	FakeDevices *self
){
	(void)self;
}

/* From here on this process has the fake devices and no others. */
static void
use_fake_devices(void)
{
	static gboolean done = FALSE;   /* registered for the process */
	GList *providers;
	GList *l;

	gst_init(NULL, NULL);
	if (!done)
	{
		providers = gst_registry_get_feature_list(gst_registry_get(), GST_TYPE_DEVICE_PROVIDER_FACTORY);
		for (l = providers; l != NULL; l = l->next)
			gst_plugin_feature_set_rank(l->data, GST_RANK_NONE);
		gst_plugin_feature_list_free(providers);
		g_assert_true(gst_device_provider_register(NULL, "latticefakedevices", GST_RANK_PRIMARY, fake_devices_get_type()));
		g_assert_true(gst_element_register(NULL, "autoaudiosrc", GST_RANK_NONE, fake_microphone_get_type()));
		g_assert_true(gst_element_register(NULL, "autovideosrc", GST_RANK_NONE, fake_camera_get_type()));
		done = TRUE;
	}
	g_atomic_int_set(&default_mics, 0);
	g_atomic_int_set(&default_cameras, 0);
	g_atomic_int_set(&picked_mics, 0);
	g_atomic_int_set(&picked_cameras, 0);
}

static guint
devices_opened(void)
{
	return (guint)(g_atomic_int_get(&default_mics) + g_atomic_int_get(&default_cameras) + g_atomic_int_get(&picked_mics) +
	               g_atomic_int_get(&picked_cameras));
}

/* Joins (@intent, media on) and waits until it is in the call. */
static void
join_with_media(
	LatticeCall       *call,
	LatticeCallIntent  intent
){
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	lattice_call_join_async(call, intent, NULL, store_result, &result);
	mock_await(&result);
	lattice_call_join_finish(call, result, &error);
	g_assert_no_error(error);
}

static void
hang_up_and_wait(
	LatticeCall *call
){
	lattice_call_hang_up(call);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));
}
#endif

/*
 * Hanging up while the devices are still looked for, and while the call
 * connects: the join ends as cancelled, no microphone or camera is ever
 * made, nothing is published after the hang-up, and the call can be joined
 * again.
 */
static void
test_rtc_hangup_devices(void)
{
#ifdef LATTICE_HAVE_CALLS
	Fixture f;
	LatticeCall *call;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GAsyncResult) again = NULL;
	g_autoptr(GError) error = NULL;

	use_fake_devices();
	fixture_init(&f, FALSE);
	g_assert_true(lattice_config_set_string(f.config, "calls.audio_device", FAKE_MIC, NULL));
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	lattice_call_join_async(call, LATTICE_CALL_INTENT_VIDEO, NULL, store_result, &result);
	lattice_call_hang_up(call);
	mock_await(&result);
	assert_join_cancelled(call, result);
	TH_WAIT_UNTIL(call_in_state(call, LATTICE_CALL_STATE_ENDED));
	th_spin(200);
	g_assert_cmpuint(devices_opened(), ==, 0);
	g_assert_cmpuint(f.sfu->connections, ==, 0);
	g_assert_false(lattice_call_get_joined(call));
	g_assert_null(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" GROUP_ROOM "/state/"));

	/* hung up and joined anew before the first join has noticed: only the
	 * second one opens anything */
	g_clear_object(&result);
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	lattice_call_hang_up(call);
	/* behind a daemon the end has to be known here before joining again */
	TH_WAIT_UNTIL(!lattice_call_get_joined(call));
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &again);
	mock_await(&result);
	mock_await(&again);
	assert_join_cancelled(call, result);
	lattice_call_join_finish(call, again, &error);
	g_assert_no_error(error);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_CONNECTED);
	TH_WAIT_UNTIL(g_atomic_int_get(&picked_mics) == 1);
	g_assert_cmpint(g_atomic_int_get(&default_mics), ==, 0);
	g_assert_cmpuint(f.sfu->connections, ==, 1);
	hang_up_and_wait(call);
	fixture_clear(&f);
#else
	g_test_skip("built without calls (CALLS=0)");
#endif
}

#ifdef LATTICE_HAVE_CALLS
/* The name of the microphone the lists say is used, or NULL. */
static const gchar *
used_microphone(
	LatticeCall *call
){
	GListModel *list = lattice_call_get_microphones(call);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeCallDevice) device = g_list_model_get_item(list, i);

		if (lattice_call_device_get_selected(device))
			return lattice_call_device_get_name(device);   /* the list keeps it */
	}
	return NULL;
}
#endif

/* calls.audio_device and calls.video_device are what a join opens, without
 * anyone having looked at the device lists; one that is not there gives the
 * system's default. */
static void
test_rtc_configured_devices(void)
{
#ifdef LATTICE_HAVE_CALLS
	Fixture f;
	LatticeCall *call;

	use_fake_devices();
	fixture_init(&f, FALSE);
	g_assert_true(lattice_config_set_string(f.config, "calls.audio_device", FAKE_MIC, NULL));
	g_assert_true(lattice_config_set_string(f.config, "calls.video_device", FAKE_CAMERA, NULL));
	g_assert_true(lattice_config_set_boolean(f.config, "calls.default_camera_on", TRUE, NULL));
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	join_with_media(call, LATTICE_CALL_INTENT_VIDEO);
	TH_WAIT_UNTIL(g_atomic_int_get(&picked_mics) == 1 && g_atomic_int_get(&picked_cameras) == 1);
	g_assert_cmpint(g_atomic_int_get(&default_mics), ==, 0);
	g_assert_cmpint(g_atomic_int_get(&default_cameras), ==, 0);
	TH_WAIT_UNTIL(g_strcmp0(used_microphone(call), FAKE_MIC) == 0);
	hang_up_and_wait(call);

	/* unplugged since */
	g_assert_true(lattice_config_set_string(f.config, "calls.audio_device", "No such microphone", NULL));
	join_with_media(call, LATTICE_CALL_INTENT_AUDIO);
	TH_WAIT_UNTIL(g_atomic_int_get(&default_mics) == 1);
	g_assert_cmpint(g_atomic_int_get(&picked_mics), ==, 1);
	hang_up_and_wait(call);
	fixture_clear(&f);
#else
	g_test_skip("built without calls (CALLS=0)");
#endif
}

/* The call server mutes us, switches our camera off and ends our screen
 * share: the call and our tile say so. */
static void
test_rtc_server_mute(void)
{
#ifdef LATTICE_HAVE_CALLS
	Fixture f;
	LatticeCall *call;
	MatrixRtcCall *rtc;
	LatticeCallParticipant *me;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	g_setenv("LATTICE_CALL_TEST_SOURCES", "1", TRUE);
	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	g_assert_true(lattice_config_set_boolean(f.config, "calls.default_camera_on", TRUE, NULL));
	join_with_media(call, LATTICE_CALL_INTENT_VIDEO);
	TH_WAIT_UNTIL(lattice_call_get_camera_enabled(call));
	g_assert_false(lattice_call_get_microphone_muted(call));
	me = nth_participant(call, 0);
	/* our own picture, from the camera's streaming thread */
	TH_WAIT_UNTIL(lattice_call_participant_get_has_frame(me));
	lattice_call_set_screen_share_enabled_async(call, TRUE, NULL, NULL, store_result, &result);
	mock_await(&result);
	lattice_call_set_screen_share_enabled_finish(call, result, &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_call_get_screen_sharing(call));
	TH_WAIT_UNTIL(lattice_call_participant_get_has_screen_frame(me));

	/* what matrix-glib does when the server says so */
	rtc = joined_rtc(&f, call);
	matrix_rtc_call_set_microphone_muted(rtc, TRUE);
	TH_WAIT_UNTIL(lattice_call_get_microphone_muted(call));
	TH_WAIT_UNTIL(lattice_call_participant_get_audio_muted(nth_participant(call, 0)));
	matrix_rtc_call_set_camera_enabled(rtc, FALSE);
	TH_WAIT_UNTIL(!lattice_call_get_camera_enabled(call));
	TH_WAIT_UNTIL(!lattice_call_participant_get_has_frame(nth_participant(call, 0)));
	matrix_rtc_call_stop_screen_share(rtc);
	TH_WAIT_UNTIL(!lattice_call_get_screen_sharing(call));
	/* no late picture comes back */
	th_spin(200);
	g_assert_false(lattice_call_participant_get_has_frame(nth_participant(call, 0)));
	g_assert_false(lattice_call_participant_get_has_screen_frame(nth_participant(call, 0)));

	/* and we can undo it */
	lattice_call_set_microphone_muted(call, FALSE);
	TH_WAIT_UNTIL(!matrix_rtc_call_get_microphone_muted(rtc));
	g_assert_false(lattice_call_get_microphone_muted(call));
	hang_up_and_wait(call);
	fixture_clear(&f);
	g_unsetenv("LATTICE_CALL_TEST_SOURCES");
#else
	g_test_skip("built without calls (CALLS=0)");
#endif
}

/* With matrix.proxy set, a call with media asks before it goes around it;
 * the answer is for one call. */
static void
test_rtc_direct_media(void)
{
#ifdef LATTICE_HAVE_CALLS
	Fixture f;
	LatticeCall *call;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	g_setenv("LATTICE_CALL_TEST_SOURCES", "1", TRUE);
	fixture_through_proxy = TRUE;
	fixture_init(&f, FALSE);
	fixture_through_proxy = FALSE;
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	TH_WAIT_UNTIL(lattice_call_get_asks_direct_media(call));
	g_assert_null(lattice_call_get_foreign_call_server(call));
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_assert_nonnull(strstr(error->message, "IP address"));
	g_clear_error(&error);
	g_assert_false(lattice_call_run_command(call, "call", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_call_join_finish(call, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_cmpint(lattice_call_get_state(call), ==, LATTICE_CALL_STATE_IDLE);
	g_assert_null(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" GROUP_ROOM "/state/"));
	/* without media nothing goes around it: no question */
	lattice_call_set_media_enabled(call, FALSE);
	g_assert_false(lattice_call_get_asks_direct_media(call));
	g_assert_true(lattice_call_check_join(call, &error));
	lattice_call_set_media_enabled(call, TRUE);

	/* agreed: matrix-glib goes on (this "proxy" does no websocket, so the
	 * call fails later, not for its refusal); then it asks again */
	lattice_call_confirm_direct_media(call);
	g_assert_false(lattice_call_get_asks_direct_media(call));
	g_assert_true(lattice_call_check_join(call, &error));
	g_assert_no_error(error);
	lattice_call_join_async(call, LATTICE_CALL_INTENT_AUDIO, NULL, store_result, &result);
	TH_WAIT_UNTIL(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" GROUP_ROOM "/state/") != NULL);
	lattice_call_hang_up(call);
	mock_await(&result);
	g_assert_false(lattice_call_join_finish(call, result, &error));
	g_assert_false(g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_DENIED));
	g_assert_false(g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION));
	g_clear_error(&error);
	TH_WAIT_UNTIL(!lattice_call_get_joined(call));
	g_assert_true(lattice_call_get_asks_direct_media(call));
	fixture_clear(&f);
	g_unsetenv("LATTICE_CALL_TEST_SOURCES");
#else
	g_test_skip("built without calls (CALLS=0)");
#endif
}

/*
 * A ring stops when it is answered on another device of ours, or declined
 * there; a device that was in the call before does not count as an answer,
 * and one that is in it by the time we hear of the ring does.
 */
static void
test_rtc_answered_elsewhere(void)
{
	Fixture f;
	LatticeCall *call;
	gint64 now;
	g_autofree gchar *bob = NULL;
	g_autofree gchar *old = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *third = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *late = NULL;
	g_autofree gchar *events = NULL;
	g_autofree gchar *events_late = NULL;

	if (!lattice_call_is_supported())
	{
		g_test_skip("built without calls (CALLS=0)");
		return;
	}
	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, DM_ROOM);
	now = g_get_real_time() / 1000;

	/* a crashed device of ours left its membership: it rings all the same */
	bob = member_event(TH_BOB, BOB_DEVICE, now - 1000);
	old = member_event(TH_ALICE, "OLDDEV", now - 600000);
	first = ring_event("$ring1", now);
	events = g_strdup_printf("%s,%s,%s", bob, old, first);
	push_dm_events(&f, "s2", events);
	TH_WAIT_UNTIL(lattice_call_get_ringing(call));
	th_spin(50);
	g_assert_true(lattice_call_get_ringing(call));

	/* declined on another device */
	push_dm_events(&f, "s3", "{\"type\":\"org.matrix.msc4310.rtc.decline\",\"sender\":\"" TH_ALICE "\","
	               "\"event_id\":\"$no\",\"origin_server_ts\":5,\"content\":{\"m.relates_to\":{\"rel_type\":\"m.reference\","
	               "\"event_id\":\"$ring1\"}}}");
	TH_WAIT_UNTIL(!lattice_call_get_ringing(call));

	/* rung again, answered on the phone */
	second = ring_event("$ring2", now + 10);
	push_dm_events(&f, "s4", second);
	TH_WAIT_UNTIL(lattice_call_get_ringing(call));
	other = member_event(TH_ALICE, "PHONE", now + 20);
	push_dm_events(&f, "s5", other);
	TH_WAIT_UNTIL(!lattice_call_get_ringing(call));

	/* the ring and the answer in one sync, whatever their order */
	third = ring_event("$ring3", now + 30);
	late = member_event(TH_ALICE, "TABLET", now + 40);
	events_late = g_strdup_printf("%s,%s", third, late);
	push_dm_events(&f, "s6", events_late);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	th_spin(100);
	g_assert_false(lattice_call_get_ringing(call));
	fixture_clear(&f);
}

/* calls.enabled off: no call buttons, nothing watched. */
static void
test_rtc_disabled(void)
{
	Fixture f;
	LatticeCall *call;
	g_autoptr(GError) error = NULL;

	fixture_init(&f, FALSE);
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	if (!lattice_call_is_supported())
	{
		g_assert_false(lattice_call_get_available(call));
		g_assert_false(lattice_call_check_join(call, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
		fixture_clear(&f);
		return;
	}
	g_assert_true(lattice_call_get_available(call));
	fixture_clear(&f);

	/* the option is read when the rooms are set up (it needs a restart) */
	memset(&f, 0, sizeof(f));
	{
		LatticeAccountManager *manager;
		g_autofree gchar *sync = NULL;

		f.th = th_server_new(FALSE);
		f.sfu = mock_sfu_new();
		f.config = th_config_new();
		g_assert_true(lattice_config_set_boolean(f.config, "calls.enabled", FALSE, &error));
		f.app = lattice_app_new(f.config);
		manager = lattice_app_get_accounts(f.app);
		f.dir = th_fresh_dir();
		lattice_account_manager_set_data_dir(manager, f.dir);
		lattice_account_manager_use_memory_secrets(manager);
		f.account = th_login(f.th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
		sync = initial_sync();
		th_push_sync(f.th, TH_ALICE_TOKEN, sync);
		TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
		th_spin(20);
	}
	call = lattice_app_get_call(f.app, GROUP_ROOM);
	g_assert_nonnull(call);
	g_assert_false(lattice_call_get_available(call));
	g_assert_cmpstr(lattice_call_get_unavailable_reason(call), ==, "Calls are turned off (calls.enabled)");
	g_assert_false(lattice_call_check_join(call, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	fixture_clear(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/calls/config", test_config);
	g_test_add_func("/calls/demo/call", test_demo_call);
	g_test_add_func("/calls/demo/recording", test_demo_recording);
	g_test_add_func("/calls/demo/ring", test_demo_ring);
	g_test_add_func("/calls/demo/ring-timeout", test_ring_timeout);
	g_test_add_func("/calls/demo/screen-share", test_demo_screen_share);
	g_test_add_func("/calls/rtc/join-participants-leave", test_rtc_join_leave);
	g_test_add_func("/calls/rtc/incoming-ring-decline", test_rtc_incoming);
	g_test_add_func("/calls/rtc/outgoing-ring", test_rtc_outgoing_ring);
	g_test_add_func("/calls/rtc/unencrypted-refusal", test_rtc_unencrypted_refusal);
	g_test_add_func("/calls/rtc/call-server-consent", test_rtc_call_server);
	g_test_add_func("/calls/rtc/call-server-join", test_rtc_call_server_join);
	g_test_add_func("/calls/rtc/devices-async", test_rtc_devices_async);
	g_test_add_func("/calls/rtc/hangup-while-looking-up", test_rtc_hangup_discovery);
	g_test_add_func("/calls/rtc/hangup-while-starting", test_rtc_hangup_devices);
	g_test_add_func("/calls/rtc/configured-devices", test_rtc_configured_devices);
	g_test_add_func("/calls/rtc/server-mute", test_rtc_server_mute);
	g_test_add_func("/calls/rtc/direct-media", test_rtc_direct_media);
	g_test_add_func("/calls/rtc/answered-elsewhere", test_rtc_answered_elsewhere);
	g_test_add_func("/calls/rtc/disabled", test_rtc_disabled);
	g_test_add_func("/calls/rtc/screen-share", test_rtc_screen_share);
	g_test_add_func("/calls/rtc/already-going-on", test_rtc_already_going_on);
	g_test_add_func("/calls/rtc/late-member-video", test_rtc_late_member_video);
	g_test_add_func("/calls/rtc/late-member-camera-off", test_rtc_late_member_camera_off);
	g_test_add_func("/calls/preview-pixels", test_preview_pixels);
	return g_test_run();
}
