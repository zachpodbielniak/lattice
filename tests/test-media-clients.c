/* test-media-clients.c - recording, playing, films and the scanner, as the frontends use them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * clients/lattice-{voice,video,scan}-client.c without a frontend, on sources
 * of our own: no microphone, no camera, no network but 127.0.0.1.
 *
 *   - no source is opened, closed or started on the main thread, and one that
 *     is closed while it is being opened says nothing afterwards
 *   - a camera that is opened again waits until it was closed
 *   - a recording whose source goes away ends then, and keeps a whole file
 *   - a sound that cannot be played says so
 *   - a film with an orientation tag stands upright, one larger than
 *     LATTICE_VIDEO_MAX_SIDE is made smaller, from a link too, and a jump
 *     that is refused is over
 */

#include <lattice.h>

#ifdef LATTICE_HAVE_GST

#include <glib/gstdio.h>
#include <gst/gst.h>
#include <libsoup/soup.h>
#include <string.h>

#include "lattice-scan-client.h"
#include "lattice-video-client.h"
#include "lattice-voice-client.h"

#define UNTIL(cond) \
	G_STMT_START { \
		gint64 until_ = g_get_monotonic_time() + 30 * G_USEC_PER_SEC; \
		while (!(cond)) \
		{ \
			if (g_get_monotonic_time() > until_) \
				g_error("timed out waiting for: %s", #cond); \
			if (!g_main_context_iteration(NULL, FALSE)) \
				g_usleep(1000); \
		} \
	} G_STMT_END

static void
spin(
	guint ms
){
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(1000);
}

/* ── sources that take their time ─────────────────────────────────────── */

static GThread *main_thread;
static gint opened;        /* times, and how many are open now */
static gint open_now;
static gint overlapped;    /* one was opened while another still was */
static gint on_main;       /* a state was changed on the main thread */

typedef struct { GstBin parent; } Slow;
typedef struct { GstBinClass parent; } SlowClass;

static gpointer slow_parent;

static GstStateChangeReturn
slow_change_state(
	GstElement     *element,
	GstStateChange  change
){
	GstStateChangeReturn ret;

	if (g_thread_self() == main_thread)
		g_atomic_int_inc(&on_main);
	if (change == GST_STATE_CHANGE_NULL_TO_READY)
	{
		if (g_atomic_int_add(&open_now, 1) > 0)
			g_atomic_int_inc(&overlapped);
		g_atomic_int_inc(&opened);
		g_usleep(150 * 1000);
	}
	ret = GST_ELEMENT_CLASS(slow_parent)->change_state(element, change);
	if (change == GST_STATE_CHANGE_READY_TO_NULL)
	{
		g_usleep(50 * 1000);
		(void)g_atomic_int_add(&open_now, -1);
	}
	return ret;
}

static void
slow_class_init(
	gpointer klass,
	gpointer data
){
	(void)data;
	slow_parent = g_type_class_peek_parent(klass);
	GST_ELEMENT_CLASS(klass)->change_state = slow_change_state;
	gst_element_class_set_static_metadata(GST_ELEMENT_CLASS(klass), "Slow source", "Source", "A device that takes its time", "lattice");
}

static void
fill_slow(
	GstBin      *bin,
	const gchar *description
){
	GstElement *inner = gst_parse_bin_from_description(description, TRUE, NULL);
	g_autoptr(GstPad) pad = gst_element_get_static_pad(inner, "src");

	gst_bin_add(bin, inner);
	gst_element_add_pad(GST_ELEMENT(bin), gst_ghost_pad_new("src", pad));
}

static void
slow_video_init(
	GTypeInstance *instance,
	gpointer       klass
){
	(void)klass;
	fill_slow(GST_BIN(instance), "videotestsrc is-live=true");
}

static void
slow_audio_init(
	GTypeInstance *instance,
	gpointer       klass
){
	(void)klass;
	fill_slow(GST_BIN(instance), "audiotestsrc is-live=true");
}

/* a microphone that is pulled out after about half a second */
static void
pulled_audio_init(
	GTypeInstance *instance,
	gpointer       klass
){
	(void)klass;
	fill_slow(GST_BIN(instance), "audiotestsrc is-live=true samplesperbuffer=2205 ! identity error-after=12");
}

/* and one that is not there although it opened */
static void
dead_audio_init(
	GTypeInstance *instance,
	gpointer       klass
){
	(void)klass;
	fill_slow(GST_BIN(instance), "audiotestsrc is-live=true ! identity error-after=1");
}

static void
slow_register(
	const gchar       *name,
	const gchar       *type_name,
	GInstanceInitFunc  init
){
	GType type = g_type_register_static_simple(GST_TYPE_BIN, type_name, sizeof(SlowClass), (GClassInitFunc)slow_class_init, sizeof(Slow),
	                                           init, 0);

	g_assert_true(gst_element_register(NULL, name, GST_RANK_NONE, type));
}

static void
devices_reset(void)
{
	UNTIL(g_atomic_int_get(&open_now) == 0);
	g_atomic_int_set(&opened, 0);
	g_atomic_int_set(&overlapped, 0);
	g_atomic_int_set(&on_main, 0);
}

/* ── the scanner ──────────────────────────────────────────────────────── */

typedef struct
{
	guint     frames;
	guint     done;
	gchar    *why;
} Seen;

static void
on_frame(
	GBytes   *gray,
	guint     width,
	guint     height,
	guint     stride,
	gpointer  user_data
){
	g_assert_cmpuint(g_bytes_get_size(gray), >=, (gsize)stride * (height - 1) + width);
	((Seen *)user_data)->frames++;
}

static void
on_done(
	GBytes      *payload,
	const gchar *why,
	gpointer     user_data
){
	Seen *seen = user_data;

	g_assert_null(payload);
	seen->done++;
	g_free(seen->why);
	seen->why = g_strdup(why);
}

static void
test_scan(void)
{
	Seen seen = { 0 };
	LatticeScanner *scanner;
	guint i;

	devices_reset();
	scanner = lattice_scanner_new("slowvideo", on_frame, on_done, &seen);
	UNTIL(seen.frames >= 5);
	g_assert_cmpuint(seen.done, ==, 0);
	/* closed, and opened again at once: the camera is one */
	lattice_scanner_free(scanner);
	seen.frames = 0;
	scanner = lattice_scanner_new("slowvideo", on_frame, on_done, &seen);
	UNTIL(seen.frames >= 2);
	lattice_scanner_free(scanner);
	seen.frames = 0;
	UNTIL(g_atomic_int_get(&open_now) == 0);
	g_assert_cmpint(g_atomic_int_get(&opened), ==, 2);
	g_assert_cmpint(g_atomic_int_get(&overlapped), ==, 0);

	/* closed while it opens: nobody hears of it, and it does not stay open */
	scanner = lattice_scanner_new("slowvideo", on_frame, on_done, &seen);
	UNTIL(g_atomic_int_get(&open_now) == 1);
	lattice_scanner_free(scanner);
	UNTIL(g_atomic_int_get(&open_now) == 0);
	/* before it was even tried */
	lattice_scanner_free(lattice_scanner_new("slowvideo", on_frame, on_done, &seen));
	spin(400);
	g_assert_cmpint(g_atomic_int_get(&open_now), ==, 0);
	g_assert_cmpuint(seen.frames, ==, 0);
	g_assert_cmpuint(seen.done, ==, 0);

	/* with a picture on its way to be read */
	for (i = 0; i < 6; i++)
	{
		seen.frames = 0;
		scanner = lattice_scanner_new("videotestsrc is-live=true pattern=snow", on_frame, on_done, &seen);
		UNTIL(seen.frames >= 1 + i % 3);
		lattice_scanner_free(scanner);
		seen.frames = 0;
	}
	spin(200);
	g_assert_cmpuint(seen.frames, ==, 0);

	/* no such camera: said once, and not from the call */
	scanner = lattice_scanner_new("no-such-camera", on_frame, on_done, &seen);
	g_assert_cmpuint(seen.done, ==, 0);
	UNTIL(seen.done > 0);
	spin(100);
	g_assert_cmpuint(seen.done, ==, 1);
	g_assert_nonnull(seen.why);
	lattice_scanner_free(scanner);
	g_free(seen.why);
	g_assert_cmpint(g_atomic_int_get(&on_main), ==, 0);
}

/* ── recording ────────────────────────────────────────────────────────── */

typedef struct
{
	guint   levels;
	guint   finished;
	guint   stopped;
	gchar  *error;
} Heard;

static void
on_recorder(
	LatticeVoiceRecorder *recorder,
	gboolean              finished,
	gpointer              user_data
){
	Heard *heard = user_data;

	(void)recorder;
	if (finished)
		heard->finished++;
	else
		heard->levels++;
}

static void
on_stopped(
	LatticeVoiceRecorder *recorder,
	const GError         *error,
	gpointer              user_data
){
	Heard *heard = user_data;

	(void)recorder;
	heard->stopped++;
	g_clear_pointer(&heard->error, g_free);
	heard->error = error != NULL ? g_strdup(error->message) : NULL;
}

/* An Ogg file that was finished: its last page says that it is. */
static void
check_whole(
	const gchar *path
){
	g_autofree gchar *data = NULL;
	gsize length = 0;
	gsize i;
	gssize last = -1;

	g_assert_true(g_file_get_contents(path, &data, &length, NULL));
	g_assert_cmpuint(length, >, 100);
	for (i = 0; i + 6 < length; i++)
		if (memcmp(data + i, "OggS", 4) == 0)
			last = (gssize)i;
	g_assert_cmpint(last, >, 0);
	g_assert_cmpint(data[last + 5] & 4, ==, 4);
}

static void
wait_recorders(void)
{
	gboolean main_context;

	UNTIL(!lattice_voice_client_is_busy(&main_context));
}

/* @source ends by itself, with something recorded before. */
static void
check_broken(
	const gchar *source
){
	Heard heard = { 0 };
	LatticeVoiceRecorder *recorder = lattice_voice_recorder_start(source, on_recorder, &heard);
	g_autofree guint16 *wave = NULL;
	g_autofree gchar *path = NULL;
	guint n = 0;

	/* nobody presses Stop */
	UNTIL(heard.finished > 0);
	lattice_voice_recorder_stop_async(recorder, on_stopped, &heard);
	UNTIL(heard.stopped > 0);
	g_assert_null(heard.error);
	g_assert_nonnull(lattice_voice_recorder_get_broken(recorder));
	g_assert_cmpuint(heard.finished, ==, 1);
	g_assert_cmpuint(heard.levels, >, 0);
	g_assert_cmpint(lattice_voice_recorder_get_duration(recorder), >, 100);
	wave = lattice_voice_recorder_get_waveform(recorder, &n);
	g_assert_cmpuint(n, >, 0);
	path = g_strdup(lattice_voice_recorder_get_path(recorder));
	check_whole(path);
	lattice_voice_recorder_free(recorder);
	wait_recorders();
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
}

static gboolean
no_opus(void)
{
	g_autoptr(GstElement) encoder = gst_element_factory_make("opusenc", NULL);
	g_autoptr(GstElement) mux = gst_element_factory_make("oggmux", NULL);

	if (encoder != NULL)
		gst_object_ref_sink(encoder);
	if (mux != NULL)
		gst_object_ref_sink(mux);
	if (encoder != NULL && mux != NULL)
		return FALSE;
	g_test_skip("no Opus encoder in GStreamer here");
	return TRUE;
}

static void
test_record_breaks(void)
{
	Heard heard = { 0 };
	LatticeVoiceRecorder *recorder;

	if (no_opus())
		return;
	/* with an error, and as if it had all been said */
	check_broken("pulledaudio");
	check_broken("audiotestsrc is-live=true num-buffers=30");

	/* gone before anything was heard: there is no recording, and why */
	recorder = lattice_voice_recorder_start("deadaudio", on_recorder, &heard);
	UNTIL(heard.finished > 0);
	lattice_voice_recorder_stop_async(recorder, on_stopped, &heard);
	UNTIL(heard.stopped > 0);
	g_assert_nonnull(heard.error);
	lattice_voice_recorder_free(recorder);
	g_clear_pointer(&heard.error, g_free);

	/* freed by nobody's leave in the middle of it */
	recorder = lattice_voice_recorder_start("pulledaudio", NULL, NULL);
	UNTIL(lattice_voice_recorder_get_broken(recorder) != NULL);
	lattice_voice_recorder_free(recorder);
	wait_recorders();
}

static void
test_record_opens(void)
{
	Heard heard = { 0 };
	LatticeVoiceRecorder *recorder;
	guint i;

	if (no_opus())
		return;
	devices_reset();
	recorder = lattice_voice_recorder_start("slowaudio", on_recorder, &heard);
	g_assert_cmpint(lattice_voice_recorder_get_duration(recorder), ==, 0);
	UNTIL(heard.levels > 3);
	lattice_voice_recorder_stop_async(recorder, on_stopped, &heard);
	UNTIL(heard.stopped > 0);
	g_assert_null(heard.error);
	g_assert_null(lattice_voice_recorder_get_broken(recorder));
	g_assert_cmpuint(heard.finished, ==, 0);
	check_whole(lattice_voice_recorder_get_path(recorder));
	/* the microphone is closed, not only quiet */
	g_assert_cmpint(g_atomic_int_get(&open_now), ==, 0);
	lattice_voice_recorder_free(recorder);

	/* stopped as soon as it is open: it does not hang, whatever came of it */
	for (i = 0; i < 20; i++)
	{
		heard.stopped = 0;
		recorder = lattice_voice_recorder_start("audiotestsrc is-live=true", on_recorder, &heard);
		if (i % 2 == 0)
			UNTIL(lattice_voice_recorder_get_path(recorder) != NULL);
		lattice_voice_recorder_stop_async(recorder, on_stopped, &heard);
		UNTIL(heard.stopped > 0);
		lattice_voice_recorder_free(recorder);
	}

	/* thrown away while it opens */
	heard.levels = heard.stopped = 0;
	recorder = lattice_voice_recorder_start("slowaudio", on_recorder, &heard);
	UNTIL(g_atomic_int_get(&open_now) == 1);
	lattice_voice_recorder_free(recorder);
	wait_recorders();
	g_assert_cmpint(g_atomic_int_get(&open_now), ==, 0);
	g_assert_cmpuint(heard.levels, ==, 0);

	/* one that does not exist: the end of the recording, and why */
	recorder = lattice_voice_recorder_start("no-such-microphone", on_recorder, &heard);
	g_assert_cmpuint(heard.finished, ==, 0);
	UNTIL(heard.finished > 0);
	lattice_voice_recorder_stop_async(recorder, on_stopped, &heard);
	UNTIL(heard.stopped > 0);
	g_assert_nonnull(heard.error);
	lattice_voice_recorder_free(recorder);
	wait_recorders();
	g_free(heard.error);
	g_assert_cmpint(g_atomic_int_get(&on_main), ==, 0);
}

/* ── playing ──────────────────────────────────────────────────────────── */

typedef struct
{
	guint   ended;
	gchar  *error;
} Played;

static void
on_play_ended(
	const GError *error,
	gpointer      user_data
){
	Played *played = user_data;

	played->ended++;
	g_free(played->error);
	played->error = error != NULL ? g_strdup(error->message) : NULL;
}

static void
test_play(void)
{
	Played played = { 0 };
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "lattice-not-a-sound", NULL);
	g_autofree gchar *none = g_build_filename(g_get_tmp_dir(), "lattice-no-such-file", NULL);

	/* not a sound: that is not how a sound ends */
	g_assert_true(g_file_set_contents(path, "this is no sound at all, whatever it says it is\n", -1, NULL));
	lattice_voice_play_file(path, on_play_ended, &played);
	g_assert_true(lattice_voice_is_playing());
	g_assert_cmpuint(played.ended, ==, 0);
	UNTIL(played.ended > 0);
	g_assert_nonnull(played.error);
	g_assert_true(g_str_has_prefix(played.error, "The sound cannot be played"));
	g_assert_false(lattice_voice_is_playing());
	lattice_voice_play_file(none, on_play_ended, &played);
	UNTIL(played.ended > 1);
	g_assert_nonnull(played.error);

	/* stopped while it starts: silence, and nobody hears of it */
	lattice_voice_play_file(path, on_play_ended, &played);
	lattice_voice_play_stop();
	g_assert_false(lattice_voice_is_playing());
	spin(300);
	g_assert_cmpuint(played.ended, ==, 2);
	/* another one while the first starts: only the last is heard of */
	lattice_voice_play_file(path, on_play_ended, &played);
	lattice_voice_play_file(path, on_play_ended, &played);
	UNTIL(played.ended > 2);
	spin(300);
	g_assert_cmpuint(played.ended, ==, 3);
	g_free(played.error);
	(void)g_unlink(path);
}

/* ── films ────────────────────────────────────────────────────────────── */

typedef struct
{
	guint  frames;
	guint  width;
	guint  height;
	guint8 first[4];     /* the pixel at the top left */
	guint8 last[4];      /* and at the bottom left */
} Film;

static void
on_film_changed(
	gpointer user_data
){
	(void)user_data;
}

static void
on_film_frame(
	GBytes   *pixels,
	guint     width,
	guint     height,
	guint     stride,
	gpointer  user_data
){
	Film *film = user_data;
	const guint8 *data = g_bytes_get_data(pixels, NULL);

	film->frames++;
	film->width = width;
	film->height = height;
	memcpy(film->first, data + (gsize)stride * 4 + 16, 4);
	memcpy(film->last, data + (gsize)stride * (height - 5) + 16, 4);
}

/* A film of @width by @height, its left half red and its right one blue; NULL without the elements. */
static GBytes *
film_make(
	guint        width,
	guint        height,
	const gchar *tags
){
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "lattice-film.mov", NULL);
	g_autofree gchar *line = g_strdup_printf(
		"compositor name=mix sink_1::xpos=%u ! video/x-raw,format=I420,width=%u,height=%u ! jpegenc ! %s qtmux ! filesink location=\"%s\" "
		"videotestsrc num-buffers=8 pattern=red ! video/x-raw,width=%u,height=%u,framerate=10/1 ! mix.sink_0 "
		"videotestsrc num-buffers=8 pattern=blue ! video/x-raw,width=%u,height=%u,framerate=10/1 ! mix.sink_1",
		width / 2, width, height, tags, path, width / 2, height, width / 2, height);
	g_autoptr(GError) error = NULL;
	GstElement *pipeline = gst_parse_launch(line, &error);
	g_autoptr(GstBus) bus = NULL;
	GstMessage *message;
	gchar *data = NULL;
	gsize length = 0;

	if (pipeline == NULL || error != NULL)
	{
		g_clear_object(&pipeline);
		g_test_skip("no JPEG, compositor or QuickTime elements in GStreamer here");
		return NULL;
	}
	gst_object_ref_sink(pipeline);
	bus = gst_element_get_bus(pipeline);
	(void)gst_element_set_state(pipeline, GST_STATE_PLAYING);
	message = gst_bus_timed_pop_filtered(bus, 60 * GST_SECOND, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
	g_assert_nonnull(message);
	g_assert_cmpint(GST_MESSAGE_TYPE(message), ==, GST_MESSAGE_EOS);
	gst_message_unref(message);
	(void)gst_element_set_state(pipeline, GST_STATE_NULL);
	gst_object_unref(pipeline);
	g_assert_true(g_file_get_contents(path, &data, &length, NULL));
	(void)g_unlink(path);
	return g_bytes_new_take(data, length);
}

static LatticeVideoPlayback *
film_play(
	Film               *film,
	LatticeVideoFormat *format,
	GBytes             *bytes
){
	memset(film, 0, sizeof *film);
	return lattice_video_playback_new(format, bytes, 0.0, TRUE, NULL, 0, FALSE, on_film_changed, on_film_frame, film);
}

static void
film_end(
	LatticeVideoPlayback *pb
){
	lattice_video_playback_stop(pb);
	lattice_video_playback_unref(pb);
	spin(100);
}

static void
test_film_upright(void)
{
	g_autoptr(GBytes) flat = film_make(320, 180, "");
	g_autoptr(GBytes) turned = NULL;
	g_autoptr(GBytes) large = NULL;
	g_autoptr(GstElement) flip = gst_element_factory_make("videoflip", NULL);
	LatticeVideoPlayback *pb;
	Film film;

	if (flat == NULL)
		return;
	if (flip == NULL)
	{
		g_test_skip("no videoflip in GStreamer here");
		return;
	}
	gst_object_ref_sink(flip);
	pb = film_play(&film, NULL, flat);
	UNTIL(film.frames > 0);
	g_assert_cmpuint(film.width, ==, 320);
	g_assert_cmpuint(film.height, ==, 180);
	film_end(pb);

	/* turned to the right by a quarter: what was left is on top */
	turned = film_make(320, 180, "taginject tags=\"image-orientation=rotate-90\" !");
	pb = film_play(&film, NULL, turned);
	UNTIL(film.frames > 0);
	g_assert_cmpuint(film.width, ==, 180);
	g_assert_cmpuint(film.height, ==, 320);
	g_assert_cmpuint(film.first[0], >, 180);
	g_assert_cmpuint(film.first[2], <, 80);
	g_assert_cmpuint(film.last[0], <, 80);
	g_assert_cmpuint(film.last[2], >, 180);
	film_end(pb);

	/* the limit is one of what is shown, and the shape stays */
	large = film_make(4400, 440, "taginject tags=\"image-orientation=rotate-90\" !");
	pb = film_play(&film, NULL, large);
	UNTIL(film.frames > 0);
	g_assert_cmpuint(film.height, <=, LATTICE_VIDEO_MAX_SIDE);
	g_assert_cmpuint(film.height, >, LATTICE_VIDEO_MAX_SIDE * 9 / 10);
	g_assert_cmpuint(ABS((gint)film.height - (gint)film.width * 10), <=, 20);
	film_end(pb);
}

static void
on_request(
	SoupServer        *server,
	SoupServerMessage *message,
	const gchar       *path,
	GHashTable        *query,
	gpointer           user_data
){
	(void)server;
	(void)path;
	(void)query;
	soup_message_body_append_bytes(soup_server_message_get_response_body(message), user_data);
	soup_message_headers_append(soup_server_message_get_response_headers(message), "Content-Type", "video/quicktime");
	soup_server_message_set_status(message, 200, NULL);
}

/* A link's stream is held to the same limit as a file: no frontend draws a larger one. */
static void
test_film_link(void)
{
	g_autoptr(GBytes) large = film_make(4400, 440, "");
	g_autoptr(GstElement) source = gst_element_factory_make("souphttpsrc", NULL);
	g_autoptr(SoupServer) server = NULL;
	g_autoptr(LatticeVideoInfo) info = NULL;
	g_autoptr(LatticeVideoFormat) format = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *json = NULL;
	LatticeVideoPlayback *pb;
	GSList *uris;
	Film film;

	if (large == NULL)
		return;
	if (source == NULL)
	{
		g_test_skip("no souphttpsrc in GStreamer here");
		return;
	}
	gst_object_ref_sink(source);
	server = soup_server_new(NULL, NULL);
	soup_server_add_handler(server, "/film.mov", on_request, large, NULL);
	g_assert_true(soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	uris = soup_server_get_uris(server);
	json = g_strdup_printf("{\"title\":\"large\",\"formats\":[{\"format_id\":\"1\",\"url\":\"http://127.0.0.1:%d/film.mov\",\"height\":440,"
	                       "\"width\":4400,\"vcodec\":\"avc1\",\"acodec\":\"mp4a\",\"protocol\":\"http\",\"ext\":\"mp4\"}]}",
	                       g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	info = lattice_video_info_new_from_json("http://127.0.0.1/page", json, -1, &error);
	g_assert_no_error(error);
	format = g_list_model_get_item(lattice_video_info_get_formats(info), 0);
	pb = film_play(&film, format, NULL);
	UNTIL(film.frames > 0 || pb->error != NULL);
	g_assert_cmpstr(pb->error, ==, NULL);
	g_assert_cmpuint(film.width, <=, LATTICE_VIDEO_MAX_SIDE);
	g_assert_cmpuint(film.width, >, LATTICE_VIDEO_MAX_SIDE * 9 / 10);
	film_end(pb);
	soup_server_disconnect(server);
}

/* A jump nobody makes is over: the place in the film moves on afterwards. */
static void
test_film_seek_refused(void)
{
	g_autoptr(GBytes) flat = film_make(320, 180, "");
	LatticeVideoPlayback *pb;
	Film film;

	if (flat == NULL)
		return;
	pb = film_play(&film, NULL, flat);
	UNTIL(pb->prerolled);
	lattice_video_playback_seek(pb, 400 * GST_MSECOND);
	g_assert_true(pb->seeking);
	UNTIL(!pb->seeking);
	spin(50);
	/* a pipeline that is not running takes none */
	(void)gst_element_set_state(pb->pipeline, GST_STATE_NULL);
	lattice_video_playback_seek(pb, 100 * GST_MSECOND);
	g_assert_true(pb->seeking);
	UNTIL(!pb->seeking);
	film_end(pb);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	gst_init(NULL, NULL);
	main_thread = g_thread_self();
	slow_register("slowvideo", "TestSlowVideo", slow_video_init);
	slow_register("slowaudio", "TestSlowAudio", slow_audio_init);
	slow_register("pulledaudio", "TestPulledAudio", pulled_audio_init);
	slow_register("deadaudio", "TestDeadAudio", dead_audio_init);
	g_test_add_func("/media-clients/scan", test_scan);
	g_test_add_func("/media-clients/record/opens", test_record_opens);
	g_test_add_func("/media-clients/record/breaks", test_record_breaks);
	g_test_add_func("/media-clients/play", test_play);
	g_test_add_func("/media-clients/film/upright", test_film_upright);
	g_test_add_func("/media-clients/film/link", test_film_link);
	g_test_add_func("/media-clients/film/seek-refused", test_film_seek_refused);
	return g_test_run();
}

#else

int
main(
	int   argc,
	char *argv[]
){
	/* built without GStreamer: there are none */
	g_test_init(&argc, &argv, NULL);
	return g_test_run();
}

#endif
