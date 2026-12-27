/* lattice-call-demo.c - the offline demo's call
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The demo account (lattice --demo) shows calls without a network, a
 * homeserver, an SFU or any capture device: a room with a call in
 * progress (synthetic participants), joining it, the controls, and an
 * incoming ring on request (lattice_app_demo_ring()).  With GStreamer
 * built in (CALLS=1) each participant with a camera plays a videotestsrc
 * pattern through an RGBA appsink, and the local preview is a test
 * pattern too (with a silent audiotestsrc beside it: no microphone is
 * ever opened).  A person may share a screen (another test pattern, into
 * the participant's screen frame), and "sharing your screen" in the demo
 * shares a test pattern: no portal is asked, nothing is captured.
 * Without GStreamer the tiles show avatars.
 */

#include "lattice.h"
#include "call/lattice-call-private.h"

#ifdef LATTICE_HAVE_CALLS
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#endif

/* The local preview's test pattern (videotestsrc properties) and the
 * size of every demo stream. */
#define DEMO_LOCAL_PATTERN "pattern=ball background-color=0xff181825 foreground-color=0xfff5c2e7"
#define DEMO_WIDTH  (640)
#define DEMO_HEIGHT (360)

/* A shared screen in the demo: its pattern (ours) and size. */
#define DEMO_LOCAL_SCREEN_PATTERN "pattern=checkers-8"
#define DEMO_SCREEN_WIDTH  (1280)
#define DEMO_SCREEN_HEIGHT (720)

struct _LatticeCallDemo
{
	LatticeCallDemoPerson *people;
	guint                  n_people;
	GPtrArray             *participants;  /* LatticeCallParticipant, one per person */
	GPtrArray             *pipelines;     /* GstElement (CALLS=1), the remote streams */
	gpointer               local_pipeline;/* GstElement (CALLS=1), the preview, or NULL */
	gpointer               local_screen;  /* GstElement (CALLS=1), our shared screen, or NULL */
	guint                  connect_id;
	gboolean               initialising;  /* GStreamer starting on a worker thread (CALLS=1) */
	GTask                 *task;          /* the join in progress */
};

/* ── streams (CALLS=1) ───────────────────────────────────────────────── */

#ifdef LATTICE_HAVE_CALLS

/* Where a demo stream's frames go: a participant's camera or screen. */
typedef struct
{
	LatticeCallParticipant *participant;   /* ref */
	gboolean                screen;
} DemoTarget;

static void
demo_target_free(
	gpointer data
){
	DemoTarget *t;

	t = data;
	g_object_unref(t->participant);
	g_free(t);
}

static GstFlowReturn
on_demo_sample(
	GstAppSink *sink,
	gpointer    user_data
){
	DemoTarget *target;
	GstSample *sample;
	GstBuffer *buffer;
	GstVideoInfo info;
	GstMapInfo map;
	g_autoptr(GBytes) bytes = NULL;

	sample = gst_app_sink_pull_sample(sink);
	if (sample == NULL)
		return GST_FLOW_EOS;
	buffer = gst_sample_get_buffer(sample);
	if (buffer != NULL && gst_video_info_from_caps(&info, gst_sample_get_caps(sample)) &&
	    gst_buffer_map(buffer, &map, GST_MAP_READ))
	{
		guint stride = GST_VIDEO_INFO_PLANE_STRIDE(&info, 0);
		guint height = GST_VIDEO_INFO_HEIGHT(&info);

		if ((guint64)stride * height <= map.size)
			bytes = g_bytes_new(map.data, (gsize)stride * height);
		gst_buffer_unmap(buffer, &map);
		target = user_data;
		if (bytes != NULL && target->screen)
			lattice_call_participant_push_screen_frame_internal(target->participant, bytes,
			                                                    GST_VIDEO_INFO_WIDTH(&info), height, stride);
		else if (bytes != NULL)
			lattice_call_participant_push_frame_internal(target->participant, bytes, GST_VIDEO_INFO_WIDTH(&info),
			                                             height, stride);
	}
	gst_sample_unref(sample);
	return GST_FLOW_OK;
}

/* A test-pattern stream into @participant's camera (or, with @screen,
 * shared screen) frames, playing; NULL on failure. */
static gpointer
start_stream(
	const gchar            *pattern,
	LatticeCallParticipant *participant,
	gboolean                screen
){
	GstElement *pipeline;
	GstElement *sink;
	GstAppSinkCallbacks callbacks = { 0 };
	g_autofree gchar *description = NULL;
	g_autoptr(GError) error = NULL;
	DemoTarget *target;

	if (!lattice_call_gst_init_internal(&error))
	{
		g_message("demo call: no GStreamer: %s", error->message);
		return NULL;
	}
	description = g_strdup_printf("videotestsrc %s is-live=true ! "
	                              "video/x-raw,width=%d,height=%d,framerate=%d/1 ! videoconvert ! "
	                              "video/x-raw,format=RGBA ! appsink name=sink max-buffers=1 drop=true sync=false "
	                              "audiotestsrc wave=silence volume=0 is-live=true ! fakesink sync=false",
	                              pattern, screen ? DEMO_SCREEN_WIDTH : DEMO_WIDTH,
	                              screen ? DEMO_SCREEN_HEIGHT : DEMO_HEIGHT, screen ? 5 : 15);
	pipeline = gst_parse_launch(description, &error);
	if (pipeline == NULL)
	{
		g_message("demo call: %s", error->message);
		return NULL;
	}
	sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
	callbacks.new_sample = on_demo_sample;
	target = g_new0(DemoTarget, 1);
	target->participant = g_object_ref(participant);
	target->screen = screen;
	gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, target, demo_target_free);
	gst_object_unref(sink);
	gst_element_set_state(pipeline, GST_STATE_PLAYING);
	return pipeline;
}

static void
stop_stream(
	gpointer pipeline
){
	if (pipeline == NULL)
		return;
	gst_element_set_state(GST_ELEMENT(pipeline), GST_STATE_NULL);
	gst_object_unref(pipeline);
}

/*
 * demo_gst_init_thread:
 *
 * Worker thread: initialises GStreamer.  The first gst_init() of a
 * profile (no registry cache yet, or plugins changed since) scans every
 * plugin through gst-plugin-scanner child processes and waits for them:
 * well over a second, several on a loaded machine.  That must never run
 * on the main loop.
 */
static void
demo_gst_init_thread(
	GTask        *task,
	gpointer      source_object,
	gpointer      task_data,
	GCancellable *cancellable
){
	GError *error = NULL;

	(void)source_object;
	(void)task_data;
	(void)cancellable;
	if (!lattice_call_gst_init_internal(&error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

#else

static gpointer
start_stream(
	const gchar            *pattern,
	LatticeCallParticipant *participant,
	gboolean                screen
){
	(void)pattern;
	(void)participant;
	(void)screen;
	return NULL;
}

static void
stop_stream(
	gpointer pipeline
){
	(void)pipeline;
}

#endif /* LATTICE_HAVE_CALLS */

/* ── the demo call ───────────────────────────────────────────────────── */

/* Not joined: the people in the call, without media. */
static void
show_memberships(
	LatticeCall *call
){
	LatticeCallDemo *self;
	guint i;

	self = call->demo_media;
	g_list_store_remove_all(call->participants);
	for (i = 0; i < self->participants->len; i++)
	{
		LatticeCallParticipant *p = g_ptr_array_index(self->participants, i);

		lattice_call_participant_set_media_internal(p, FALSE, FALSE, TRUE, TRUE, FALSE);
		lattice_call_participant_set_speaking_internal(p, FALSE);
		lattice_call_participant_set_screen_share_internal(p, FALSE);
		g_list_store_append(call->participants, p);
	}
	lattice_call_set_ongoing_internal(call, self->n_people > 0);
}

static void
stop_all(
	LatticeCallDemo *self
){
	if (self->pipelines != NULL)
		g_ptr_array_set_size(self->pipelines, 0);
	stop_stream(self->local_pipeline);
	self->local_pipeline = NULL;
	stop_stream(self->local_screen);
	self->local_screen = NULL;
}

LatticeCall *
lattice_call_new_demo_internal(
	const gchar                 *room_id,
	LatticeConfig               *config,
	gboolean                     room_encrypted,
	gboolean                     is_direct,
	const LatticeCallDemoPerson *people,
	guint                        n_people
){
	LatticeCall *call;
	LatticeCallDemo *self;
	guint i;

	call = lattice_call_new_internal(room_id, config, room_encrypted, is_direct);
	call->demo = TRUE;
	self = g_new0(LatticeCallDemo, 1);
	self->people = g_memdup2(people, sizeof(LatticeCallDemoPerson) * MAX(n_people, 1u));
	self->n_people = n_people;
	self->participants = g_ptr_array_new_with_free_func(g_object_unref);
	self->pipelines = g_ptr_array_new_with_free_func(stop_stream);
	for (i = 0; i < n_people; i++)
	{
		LatticeCallParticipant *p;
		g_autofree gchar *device = g_strdup_printf("DEMO%u", i + 1);

		p = lattice_call_participant_new_internal(people[i].user_id, people[i].user_id, device, FALSE);
		lattice_call_participant_set_profile_internal(p, people[i].name, people[i].avatar_mxc);
		g_ptr_array_add(self->participants, p);
	}
	call->demo_media = self;
	show_memberships(call);
	return call;
}

void
lattice_call_demo_free(
	LatticeCallDemo *self
){
	if (self == NULL)
		return;
	if (self->connect_id != 0)
		g_source_remove(self->connect_id);
	if (self->task != NULL)
	{
		g_task_return_new_error(self->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "The call went away");
		g_clear_object(&self->task);
	}
	stop_all(self);
	g_ptr_array_unref(self->pipelines);
	g_ptr_array_unref(self->participants);
	g_free(self->people);
	g_free(self);
}

/* The "SFU" answered: everyone's tiles, with media. */
static gboolean
on_demo_connected(
	gpointer user_data
){
	LatticeCall *call;
	LatticeCallDemo *self;
	g_autoptr(LatticeCallParticipant) local = NULL;
	GTask *task;
	guint i;

	call = LATTICE_CALL(user_data);
	self = call->demo_media;
	self->connect_id = 0;
	g_list_store_remove_all(call->participants);
	local = lattice_call_participant_new_internal("local", LATTICE_DEMO_OWN_USER_ID, "DEMOLOCAL", TRUE);
	lattice_call_participant_set_profile_internal(local, "You", NULL);
	lattice_call_participant_set_media_internal(local, TRUE, call->intent == LATTICE_CALL_INTENT_VIDEO,
	                                            call->mic_muted, !call->camera_enabled, call->encrypted);
	g_list_store_append(call->participants, local);
	for (i = 0; i < self->participants->len; i++)
	{
		LatticeCallParticipant *p = g_ptr_array_index(self->participants, i);
		const LatticeCallDemoPerson *who = &self->people[i];
		gpointer stream;

		lattice_call_participant_set_media_internal(p, TRUE, who->pattern != NULL, who->audio_muted,
		                                            who->pattern == NULL, call->encrypted);
		lattice_call_participant_set_speaking_internal(p, who->speaking);
		lattice_call_participant_set_trust_internal(p, call->encrypted ? LATTICE_TRUST_LEVEL_VERIFIED
		                                                               : LATTICE_TRUST_LEVEL_NONE);
		g_list_store_append(call->participants, p);
		if (who->pattern != NULL && (stream = start_stream(who->pattern, p, FALSE)) != NULL)
			g_ptr_array_add(self->pipelines, stream);
		lattice_call_participant_set_screen_share_internal(p, who->screen != NULL);
		if (who->screen != NULL && (stream = start_stream(who->screen, p, TRUE)) != NULL)
			g_ptr_array_add(self->pipelines, stream);
	}
	lattice_call_demo_set_camera_enabled(call, call->camera_enabled);
	lattice_call_set_state_internal(call, LATTICE_CALL_STATE_CONNECTED, NULL);
	task = g_steal_pointer(&self->task);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

/* The "SFU" answers LATTICE_CALL_DEMO_CONNECT_MS from now, unless it is
 * already about to. */
static void
arm_connect(
	LatticeCall *call
){
	LatticeCallDemo *self;

	self = call->demo_media;
	if (self->connect_id == 0)
		self->connect_id = g_timeout_add_full(G_PRIORITY_DEFAULT, LATTICE_CALL_DEMO_CONNECT_MS, on_demo_connected,
		                                      g_object_ref(call), g_object_unref);
}

#ifdef LATTICE_HAVE_CALLS
/* Main context: GStreamer is up (or cannot start: the tiles then show
 * avatars, and start_stream() says why); connect a join still waiting. */
static void
on_demo_gst_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeCall *call;
	LatticeCallDemo *self;
	g_autoptr(GError) error = NULL;

	(void)user_data;
	call = LATTICE_CALL(source);
	if (!g_task_propagate_boolean(G_TASK(result), &error))
		g_message("demo call: no GStreamer: %s", error->message);
	self = call->demo_media;
	if (self == NULL)
		return;
	self->initialising = FALSE;
	/* left meanwhile: nothing to connect */
	if (self->task != NULL)
		arm_connect(call);
}
#endif

/*
 * lattice_call_demo_join:
 *
 * Joins the demo call: the "SFU" answers a moment later
 * (on_demo_connected()).  With GStreamer built in it is initialised on a
 * worker thread first, so the main loop never waits for the plugin scan
 * and every test pattern starts as soon as the call connects.
 */
void
lattice_call_demo_join(
	LatticeCall       *call,
	LatticeCallIntent  intent,
	GTask             *task
){
	LatticeCallDemo *self;

	(void)intent;
	self = call->demo_media;
	g_clear_object(&self->task);
	self->task = task;
	if (self->initialising)
		return;
#ifdef LATTICE_HAVE_CALLS
	if (!gst_is_initialized())
	{
		GTask *init;

		/* the task holds a reference to the call until it is done */
		self->initialising = TRUE;
		init = g_task_new(call, NULL, on_demo_gst_ready, NULL);
		g_task_set_source_tag(init, lattice_call_demo_join);
		g_task_run_in_thread(init, demo_gst_init_thread);
		g_object_unref(init);
		return;
	}
#endif
	arm_connect(call);
}

void
lattice_call_demo_leave(
	LatticeCall *call,
	GTask       *task
){
	LatticeCallDemo *self;

	self = call->demo_media;
	if (self->connect_id != 0)
	{
		g_source_remove(self->connect_id);
		self->connect_id = 0;
	}
	if (self->task != NULL)
	{
		g_task_return_new_error(self->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Left before the call connected");
		g_clear_object(&self->task);
	}
	stop_all(self);
	show_memberships(call);
	lattice_call_set_state_internal(call, LATTICE_CALL_STATE_ENDED, NULL);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

void
lattice_call_demo_set_camera_enabled(
	LatticeCall *call,
	gboolean     enabled
){
	LatticeCallDemo *self;
	LatticeCallParticipant *local;

	self = call->demo_media;
	if (self == NULL)
		return;
	local = lattice_call_get_local_participant(call);
	if (enabled && local != NULL && call->intent == LATTICE_CALL_INTENT_VIDEO &&
	    call->state != LATTICE_CALL_STATE_ENDED && call->state != LATTICE_CALL_STATE_FAILED)
	{
		if (self->local_pipeline == NULL)
			self->local_pipeline = start_stream(DEMO_LOCAL_PATTERN, local, FALSE);
		return;
	}
	stop_stream(self->local_pipeline);
	self->local_pipeline = NULL;
	if (local != NULL)
		lattice_call_participant_clear_frame_internal(local);
}

/* The demo's "share your screen": a test pattern into our tile's screen
 * frames (no portal, nothing captured); FALSE stops it. */
void
lattice_call_demo_set_screen_share(
	LatticeCall *call,
	gboolean     enabled
){
	LatticeCallDemo *self;
	LatticeCallParticipant *local;

	self = call->demo_media;
	if (self == NULL)
		return;
	local = lattice_call_get_local_participant(call);
	stop_stream(self->local_screen);
	self->local_screen = NULL;
	if (local == NULL)
		return;
	lattice_call_participant_set_screen_share_internal(local, enabled);
	if (enabled)
		self->local_screen = start_stream(DEMO_LOCAL_SCREEN_PATTERN, local, TRUE);
}

void
lattice_call_demo_list_devices(
	GListStore *microphones,
	GListStore *cameras
){
	static const gchar *const mics[] = { "Built-in Microphone", "USB Headset", NULL };
	static const gchar *const cams[] = { "Integrated Camera", "USB Webcam", NULL };
	guint i;

	for (i = 0; mics[i] != NULL; i++)
	{
		g_autoptr(LatticeCallDevice) d = lattice_call_device_new(mics[i], LATTICE_CALL_DEVICE_KIND_MICROPHONE);

		lattice_call_device_set_selected_internal(d, i == 0);
		g_list_store_append(microphones, d);
	}
	for (i = 0; cams[i] != NULL; i++)
	{
		g_autoptr(LatticeCallDevice) d = lattice_call_device_new(cams[i], LATTICE_CALL_DEVICE_KIND_CAMERA);

		lattice_call_device_set_selected_internal(d, i == 0);
		g_list_store_append(cameras, d);
	}
}

void
lattice_call_demo_ring(
	LatticeCall *call,
	const gchar *caller_id,
	const gchar *caller_name
){
	lattice_call_start_ringing_internal(call, caller_id, caller_name, NULL, LATTICE_CALL_INTENT_VIDEO, 90000);
}
