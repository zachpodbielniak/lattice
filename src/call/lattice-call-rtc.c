/* lattice-call-rtc.c - LatticeCall on matrix-glib's MatrixRTC library
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The only file that uses libmatrix-glib-rtc-1.0 (built with CALLS=1;
 * with CALLS=0 every function below is a stub and no LatticeCallRtc is
 * ever made, so calls are unavailable).
 *
 * Watching.  Each joined room gets a MatrixRtcSession that is never
 * joined: its memberships say whether a call is going on (and who is in
 * it, before we join), its ::notification-received says whether a call
 * rings for us (MSC4075 "ring" naming our user id), its ::declined
 * whether our ring was declined (MSC4310).
 *
 * Joining.  A MatrixRtcCall per join (matrix-glib does membership,
 * delayed leave, SFU token, LiveKit signalling, media keys over Olm and
 * frame encryption).  Its participants become LatticeCallParticipants:
 * names and avatars from the room's members (never the SFU's
 * self-declared name), media and speaking state from LiveKit, the
 * device's verification from the crypto machine.  The library's default
 * video sinks are RGBA appsinks; their frames are copied into the
 * participants (lattice-call-participant.c), so frontends need no
 * GStreamer.  A sink that comes before its participant is a call member
 * waits for the membership (attach_sink()).  A video join wraps the camera in a bin whose tee feeds a
 * small RGBA preview appsink for the local tile.
 *
 * Screen sharing.  Only on the user's request: LatticeScreenCast asks the
 * desktop's ScreenCast portal (its picker, every time), the chosen stream
 * becomes a pipewiresrc in a bin whose tee also feeds a small preview for
 * our own tile, and matrix-glib publishes it as the call's screen share
 * track (encrypted like the camera).  Stopping, leaving, the call failing
 * and the desktop's own "stop sharing" control all end the capture and
 * the portal session.  Remote screen shares arrive on their own RGBA
 * appsink (::remote-screen-share-added) and become the participant's
 * screen frames.
 *
 * Starting a call.  When nobody else is in the call after we join, a
 * direct chat rings the other members (MSC4075 "ring", mentioning them)
 * and a group room gets a "notification" (Element Call's behaviour).
 *
 * Nothing here opens a device unless media is enabled and a join runs;
 * tests join with media off.
 */

#include "lattice.h"
#include "call/lattice-call-private.h"
#include "account/lattice-account-private.h"
#include "bridge/lattice-event-convert-private.h"

#ifdef LATTICE_HAVE_CALLS

#include <matrix-glib-rtc.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>

/* The local preview's width; the height keeps the camera's aspect. */
#define PREVIEW_WIDTH (480)

/* Our own shared screen's preview width (the tile shows it large). */
#define SCREEN_PREVIEW_WIDTH (960)

/* The pictures taken from a remote sink at once, the newest shown: more
 * than matrix-glib's sinks queue (2). */
#define SINK_HELD_MAX (4)

struct _LatticeCallRtc
{
	LatticeCall          *call;          /* owner, not a reference */
	GWeakRef              account;
	MatrixClient         *client;        /* ref */
	MatrixRoom           *room;          /* ref */
	MatrixRtcSession     *watch;         /* never joined: memberships and rings */
	MatrixRtcCall        *rtc;           /* while joined, else NULL */
	GHashTable           *by_identity;   /* identity -> LatticeCallParticipant (ref) */
	GHashTable           *camera_sinks;  /* identity -> GstAppSink (ref): the camera track's sink */
	GHashTable           *screen_sinks;  /* identity -> GstAppSink (ref): the shared screen's sink */
	GPtrArray            *watched;       /* MatrixRtcParticipant refs whose ::notify we follow */
	guint                 sync_id;       /* coalesced participant sync */
	guint                 drop_id;       /* dropping a failed call, outside its signal */
	MatrixEvent          *ring;          /* our ring's local echo, or NULL */
	gchar                *end_message;   /* shown when the call ends (a decline) */
	GstDevice            *audio_device;  /* chosen microphone (ref), or NULL: default */
	GstDevice            *video_device;  /* chosen camera (ref), or NULL: default */
	LatticeScreenCast    *cast;          /* the portal's screen while asking or sharing, or NULL */
	GCancellable         *share_cancel;  /* the portal request in progress, or NULL */
	struct _RecordTap    *tap;           /* the recorder remote audio feeds (shared, locked) */
	gchar                *own_service;   /* our homeserver's JWT service, once looked up, or NULL */
	gboolean              discovered;    /* the lookup finished (own_service NULL: it found none) */
	GCancellable         *discovery;     /* the lookup in progress, or NULL */
	GPtrArray            *discover_waiters; /* GTask (owned) of joins waiting for the lookup */
};

/*
 * RecordTap: what the remote audio appsinks (GStreamer streaming threads)
 * push into, shared with them by reference.  @recorder is set while
 * recording, else NULL.
 */
typedef struct _RecordTap
{
	gint                 ref_count;   /* atomic */
	GMutex               lock;
	LatticeCallRecorder *recorder;    /* ref, or NULL */
} RecordTap;

static RecordTap *
record_tap_new(void)
{
	RecordTap *tap = g_new0(RecordTap, 1);

	tap->ref_count = 1;
	g_mutex_init(&tap->lock);
	return tap;
}

static RecordTap *
record_tap_ref(
	RecordTap *tap
){
	g_atomic_int_inc(&tap->ref_count);
	return tap;
}

static void
record_tap_unref(
	gpointer data
){
	RecordTap *tap = data;

	if (!g_atomic_int_dec_and_test(&tap->ref_count))
		return;
	if (tap->recorder != NULL)
		lattice_call_recorder_unref(tap->recorder);
	g_mutex_clear(&tap->lock);
	g_free(tap);
}

/* a remote audio track's sample: into the recording, when there is one */
static GstFlowReturn
on_record_sample(
	GstAppSink *sink,
	gpointer    data
){
	RecordTap *tap = data;
	GstSample *sample = gst_app_sink_pull_sample(sink);
	LatticeCallRecorder *recorder = NULL;

	if (sample == NULL)
		return GST_FLOW_OK;
	g_mutex_lock(&tap->lock);
	if (tap->recorder != NULL)
		recorder = lattice_call_recorder_ref(tap->recorder);
	g_mutex_unlock(&tap->lock);
	if (recorder != NULL)
	{
		lattice_call_recorder_push(recorder, GST_OBJECT_NAME(sink), sample);
		lattice_call_recorder_unref(recorder);
	}
	gst_sample_unref(sample);
	return GST_FLOW_OK;
}

/*
 * record_sink_factory:
 *
 * A remote audio track plays through a tee: the speakers (a fakesink
 * under LATTICE_CALL_TEST_SOURCES) and a leaky appsink that hands its
 * samples to the recorder while the call is being recorded (dropped
 * otherwise).  Video keeps matrix-glib's default sink.
 */
static GstElement *
record_sink_factory(
	MatrixRtcParticipant *participant,
	MatrixRtcMediaKind    kind,
	gpointer              user_data
){
	static gint tracks = 0;
	GstElement *bin;
	GstElement *tee;
	GstElement *play_queue;
	GstElement *play;
	GstElement *tap_queue;
	GstElement *tap_sink;
	GstPad *pad;
	GstAppSinkCallbacks callbacks = { 0 };
	g_autofree gchar *name = NULL;

	(void)participant;
	if (kind != MATRIX_RTC_MEDIA_KIND_AUDIO)
		return NULL;
	tee = gst_element_factory_make("tee", NULL);
	play_queue = gst_element_factory_make("queue", NULL);
	play = gst_element_factory_make(g_strcmp0(g_getenv("LATTICE_CALL_TEST_SOURCES"), "1") == 0 ? "fakesink"
	                                                                                          : "autoaudiosink",
	                                NULL);
	tap_queue = gst_element_factory_make("queue", NULL);
	/* a name per track: the recorder keeps one branch per name */
	name = g_strdup_printf("lattice-record-tap-%d", g_atomic_int_add(&tracks, 1));
	tap_sink = gst_element_factory_make("appsink", name);
	if (tee == NULL || play_queue == NULL || play == NULL || tap_queue == NULL || tap_sink == NULL)
	{
		GstElement *all[] = { tee, play_queue, play, tap_queue, tap_sink };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(all); i++)
			if (all[i] != NULL)
				gst_object_unref(gst_object_ref_sink(all[i]));
		return NULL;
	}
	g_object_set(tap_queue, "leaky", 2, "max-size-buffers", 50u, NULL);
	g_object_set(tap_sink, "sync", FALSE, "drop", TRUE, "max-buffers", 50u, NULL);
	callbacks.new_sample = on_record_sample;
	gst_app_sink_set_callbacks(GST_APP_SINK(tap_sink), &callbacks, record_tap_ref(user_data), record_tap_unref);
	bin = gst_bin_new(NULL);
	gst_bin_add_many(GST_BIN(bin), tee, play_queue, play, tap_queue, tap_sink, NULL);
	if (!gst_element_link_many(tee, play_queue, play, NULL) || !gst_element_link_many(tee, tap_queue, tap_sink, NULL))
	{
		gst_object_unref(gst_object_ref_sink(bin));
		return NULL;
	}
	pad = gst_element_get_static_pad(tee, "sink");
	gst_element_add_pad(bin, gst_ghost_pad_new("sink", pad));
	gst_object_unref(pad);
	return bin;
}

/**
 * lattice_call_rtc_set_recorder:
 * @self: the call's glue
 * @recorder: (nullable): the recording remote audio goes to, or %NULL
 *
 * Starts or stops feeding the other participants' audio to a recording.
 */
void
lattice_call_rtc_set_recorder(
	LatticeCallRtc      *self,
	LatticeCallRecorder *recorder
){
	LatticeCallRecorder *old;

	g_mutex_lock(&self->tap->lock);
	old = self->tap->recorder;
	self->tap->recorder = recorder != NULL ? lattice_call_recorder_ref(recorder) : NULL;
	g_mutex_unlock(&self->tap->lock);
	if (old != NULL)
		lattice_call_recorder_unref(old);
}

/**
 * lattice_call_rtc_make_record_microphone:
 * @self: the call's glue
 *
 * A second capture of the chosen microphone, for a recording (a silent
 * tone under LATTICE_CALL_TEST_SOURCES).
 *
 * Returns: (transfer floating) (nullable): the source
 */
GstElement *
lattice_call_rtc_make_record_microphone(
	LatticeCallRtc *self
){
	GstElement *source;

	if (g_strcmp0(g_getenv("LATTICE_CALL_TEST_SOURCES"), "1") == 0)
	{
		source = gst_element_factory_make("audiotestsrc", NULL);
		if (source != NULL)
			g_object_set(source, "is-live", TRUE, "volume", 0.0, NULL);
		return source;
	}
	return (self->audio_device != NULL) ? gst_device_create_element(self->audio_device, NULL)
	                                    : gst_element_factory_make("autoaudiosrc", NULL);
}

/* What an asynchronous join or leave needs when it completes. */
typedef struct
{
	LatticeCall *call;   /* ref */
	GTask       *task;   /* ref, or NULL */
} Pending;

static void sync_participants(LatticeCallRtc *self);

static Pending *
pending_new(
	LatticeCall *call,
	GTask       *task
){
	Pending *p;

	p = g_new0(Pending, 1);
	p->call = g_object_ref(call);
	p->task = task;
	return p;
}

static void
pending_free(
	Pending *p
){
	g_object_unref(p->call);
	g_clear_object(&p->task);
	g_free(p);
}

static const gchar *
own_user_id(
	LatticeCallRtc *self
){
	return matrix_client_get_user_id(self->client);
}

static const gchar *
own_device_id(
	LatticeCallRtc *self
){
	return matrix_client_get_device_id(self->client);
}

/*
 * machine_of:
 *
 * The account's crypto machine when end-to-end encryption is fully up
 * (keys published: others can send us media keys over Olm), else NULL:
 * this session cannot encrypt a call.
 */
static MatrixCryptoMachine *
machine_of(
	LatticeCallRtc *self
){
	g_autoptr(LatticeAccount) account = g_weak_ref_get(&self->account);
	LatticeSecurityCenter *security;

	if (account == NULL)
		return NULL;
	security = lattice_account_get_security(account);
	if (security == NULL || lattice_security_center_get_crypto_state(security) != LATTICE_CRYPTO_STATE_READY)
		return NULL;
	return lattice_account_get_crypto_internal(account);
}

/* The member's display name and avatar (untrusted; cleaned by the participant). */
static void
apply_profile(
	LatticeCallRtc         *self,
	LatticeCallParticipant *participant,
	const gchar            *user_id
){
	MatrixRoomMember *member;
	g_autofree gchar *name = NULL;

	member = (user_id != NULL) ? matrix_room_get_member(self->room, user_id) : NULL;
	name = lattice_convert_sender_name(self->room, user_id);
	lattice_call_participant_set_profile_internal(participant, name,
	                                              member != NULL ? matrix_room_member_get_avatar_url(member) : NULL);
}

/* ── frames ──────────────────────────────────────────────────────────── */

/*
 * frame_from_sample:
 *
 * Streaming thread.  Copies an RGBA sample into @participant; anything
 * else (another format, impossible geometry) is dropped.
 */
static void
frame_from_sample(
	GstSample              *sample,
	LatticeCallParticipant *participant,
	gboolean                screen
){
	GstCaps *caps;
	GstBuffer *buffer;
	GstVideoInfo info;
	GstMapInfo map;
	guint width;
	guint height;
	guint stride;
	g_autoptr(GBytes) bytes = NULL;

	caps = gst_sample_get_caps(sample);
	buffer = gst_sample_get_buffer(sample);
	if (caps == NULL || buffer == NULL || !gst_video_info_from_caps(&info, caps) ||
	    GST_VIDEO_INFO_FORMAT(&info) != GST_VIDEO_FORMAT_RGBA)
		return;
	width = GST_VIDEO_INFO_WIDTH(&info);
	height = GST_VIDEO_INFO_HEIGHT(&info);
	stride = GST_VIDEO_INFO_PLANE_STRIDE(&info, 0);
	if (width == 0 || height == 0 || width > LATTICE_CALL_MAX_FRAME_SIDE || height > LATTICE_CALL_MAX_FRAME_SIDE)
		return;
	if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
		return;
	if ((guint64)stride * height <= map.size)
		bytes = g_bytes_new(map.data, (gsize)stride * height);
	gst_buffer_unmap(buffer, &map);
	if (bytes != NULL && screen)
		lattice_call_participant_push_screen_frame_internal(participant, bytes, width, height, stride);
	else if (bytes != NULL)
		lattice_call_participant_push_frame_internal(participant, bytes, width, height, stride);
}

/*
 * RemoteTile: where a remote video sink's pictures go, the user data of
 * its callback.  @lock keeps the pictures in order between the streaming
 * thread and the main thread's first look (attach_sink()).
 */
typedef struct
{
	GMutex                  lock;
	LatticeCallParticipant *participant;   /* ref */
	gboolean                screen;        /* the shared screen, not the camera */
} RemoteTile;

static void
remote_tile_free(
	gpointer data
){
	RemoteTile *tile = data;

	g_mutex_clear(&tile->lock);
	g_object_unref(tile->participant);
	g_free(tile);
}

/*
 * take_newest:
 *
 * Shows the newest picture @sink holds and drops the older ones, so a
 * tile is never behind; with @show FALSE drops them all.  Never waits
 * for a picture.  The caller holds @tile's lock.  A few at a time: the
 * stream may go on filling the queue.
 */
static void
take_newest(
	GstAppSink *sink,
	RemoteTile *tile,
	gboolean    show
){
	GstSample *newest;
	GstSample *next;
	guint i;

	newest = NULL;
	for (i = 0; i < SINK_HELD_MAX; i++)
	{
		next = gst_app_sink_try_pull_sample(sink, 0);
		if (next == NULL)
			break;
		g_clear_pointer(&newest, gst_sample_unref);
		newest = next;
	}
	if (newest == NULL)
		return;
	if (show)
		frame_from_sample(newest, tile->participant, tile->screen);
	gst_sample_unref(newest);
}

/* A remote participant's appsink, camera or shared screen (streaming thread). */
static GstFlowReturn
on_remote_sample(
	GstAppSink *sink,
	gpointer    user_data
){
	RemoteTile *tile = user_data;

	g_mutex_lock(&tile->lock);
	take_newest(sink, tile, TRUE);
	g_mutex_unlock(&tile->lock);
	return GST_FLOW_OK;
}

/* Our own shared screen's preview: into our tile while we share. */
static GstFlowReturn
on_screen_preview_sample(
	GstAppSink *sink,
	gpointer    user_data
){
	GstSample *sample;
	g_autoptr(LatticeCall) call = NULL;

	sample = gst_app_sink_pull_sample(sink);
	if (sample == NULL)
		return GST_FLOW_EOS;
	call = g_weak_ref_get((GWeakRef *)user_data);
	if (call != NULL && lattice_call_get_screen_sharing(call))
	{
		LatticeCallParticipant *local = lattice_call_get_local_participant(call);

		if (local != NULL)
			frame_from_sample(sample, local, TRUE);
	}
	gst_sample_unref(sample);
	return GST_FLOW_OK;
}

/* The local preview's appsink: only while the camera sends. */
static GstFlowReturn
on_preview_sample(
	GstAppSink *sink,
	gpointer    user_data
){
	GstSample *sample;
	g_autoptr(LatticeCall) call = NULL;

	sample = gst_app_sink_pull_sample(sink);
	if (sample == NULL)
		return GST_FLOW_EOS;
	call = g_weak_ref_get((GWeakRef *)user_data);
	if (call != NULL && lattice_call_get_camera_enabled(call))
	{
		LatticeCallParticipant *local = lattice_call_get_local_participant(call);

		if (local != NULL)
			frame_from_sample(sample, local, FALSE);
	}
	gst_sample_unref(sample);
	return GST_FLOW_OK;
}

static void
weak_ref_free(
	gpointer data
){
	g_weak_ref_clear((GWeakRef *)data);
	g_free(data);
}

/*
 * lattice_call_preview_bin_new_internal:
 *
 * @source (floating, consumed) in a bin whose tee also feeds a small RGBA
 * appsink (@preview_width wide, square pixels) calling @on_sample with a
 * weak reference to the call; the bin's ghost "src" pad is what
 * matrix-glib encodes.  NULL when an element is missing.
 *
 * The source is asked for square pixels first and for anything second:
 * PipeWire's V4L2 cameras announce a pixel shape of 1/2147483647 when
 * nobody asks, and a preview scaled by that is one line high (a tile of
 * one flat colour).
 */
GstElement *
lattice_call_preview_bin_new_internal(
	LatticeCall                 *call,
	GstElement                  *source,
	const gchar                 *name,
	gint                         preview_width,
	GstAppSinkNewSampleCallback  on_sample
){
	GstElement *bin;
	GstElement *square;
	GstElement *tee;
	GstElement *out_queue;
	GstElement *preview_queue;
	GstElement *convert;
	GstElement *scale;
	GstElement *filter;
	GstElement *sink;
	GstPad *pad;
	GstAppSinkCallbacks callbacks = { 0 };
	g_autoptr(GstCaps) caps = NULL;
	g_autoptr(GstCaps) square_caps = NULL;
	GWeakRef *ref;

	square = gst_element_factory_make("capsfilter", NULL);
	tee = gst_element_factory_make("tee", NULL);
	out_queue = gst_element_factory_make("queue", NULL);
	preview_queue = gst_element_factory_make("queue", NULL);
	convert = gst_element_factory_make("videoconvert", NULL);
	scale = gst_element_factory_make("videoscale", NULL);
	filter = gst_element_factory_make("capsfilter", NULL);
	sink = gst_element_factory_make("appsink", NULL);
	if (source == NULL || square == NULL || tee == NULL || out_queue == NULL || preview_queue == NULL ||
	    convert == NULL || scale == NULL || filter == NULL || sink == NULL)
	{
		GstElement *all[] = { source, square, tee, out_queue, preview_queue, convert, scale, filter, sink };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(all); i++)
			if (all[i] != NULL)
				gst_object_unref(gst_object_ref_sink(all[i]));
		return NULL;
	}
	bin = gst_bin_new(name);
	caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "RGBA", "width", G_TYPE_INT, preview_width,
	                           "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL);
	g_object_set(filter, "caps", caps, NULL);
	square_caps = gst_caps_from_string("video/x-raw, pixel-aspect-ratio=(fraction)1/1; video/x-raw");
	g_object_set(square, "caps", square_caps, NULL);
	g_object_set(preview_queue, "leaky", 2, "max-size-buffers", 2u, NULL);
	g_object_set(sink, "drop", TRUE, "max-buffers", 1u, "sync", FALSE, NULL);
	ref = g_new0(GWeakRef, 1);
	g_weak_ref_init(ref, call);
	callbacks.new_sample = on_sample;
	gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, ref, weak_ref_free);
	gst_bin_add_many(GST_BIN(bin), source, square, tee, out_queue, preview_queue, convert, scale, filter, sink, NULL);
	if (!gst_element_link_many(source, square, tee, NULL) || !gst_element_link(tee, out_queue) ||
	    !gst_element_link_many(tee, preview_queue, convert, scale, filter, sink, NULL))
	{
		gst_object_unref(gst_object_ref_sink(bin));
		return NULL;
	}
	pad = gst_element_get_static_pad(out_queue, "src");
	gst_element_add_pad(bin, gst_ghost_pad_new("src", pad));
	gst_object_unref(pad);
	return bin;
}

/*
 * make_camera:
 *
 * The camera (the chosen device, else autovideosrc) with a preview for
 * the local tile.  NULL when an element is missing.
 */
/*
 * test_sources:
 *
 * LATTICE_CALL_TEST_SOURCES=1 (interop and manual tests on a developer's
 * machine only): a real call that never opens the microphone or camera
 * and plays nothing on the speakers: a silent test tone, a moving test
 * pattern, and remote audio to a fakesink; sharing the screen publishes
 * colour bars without asking the desktop's portal.  Remote video still
 * reaches the tiles.
 */
static gboolean
test_sources(void)
{
	return g_strcmp0(g_getenv("LATTICE_CALL_TEST_SOURCES"), "1") == 0;
}

static GstElement *
make_camera(
	LatticeCallRtc *self
){
	GstElement *source;

	if (test_sources())
	{
		source = gst_element_factory_make("videotestsrc", NULL);
		if (source != NULL)
			g_object_set(source, "is-live", TRUE, "pattern", 18 /* ball */, NULL);
	}
	else
		source = (self->video_device != NULL) ? gst_device_create_element(self->video_device, NULL)
		                                      : gst_element_factory_make("autovideosrc", NULL);
	return lattice_call_preview_bin_new_internal(self->call, source, "lattice-camera", PREVIEW_WIDTH, on_preview_sample);
}

/*
 * make_screen:
 *
 * The screen the user picked through the portal: pipewiresrc on the
 * portal's PipeWire remote and stream node, copying buffers out of
 * PipeWire (no DMA-BUF reaches the encoder) and repeating the last frame
 * once a second while the screen is still (PipeWire sends damage only),
 * with a preview for our own tile.  NULL without pipewiresrc.
 */
static GstElement *
make_screen(
	LatticeCallRtc    *self,
	LatticeScreenCast *cast
){
	GstElement *source;
	g_autofree gchar *node = NULL;
	GObjectClass *klass;

	source = gst_element_factory_make("pipewiresrc", NULL);
	if (source == NULL)
		return NULL;
	klass = G_OBJECT_GET_CLASS(source);
	node = g_strdup_printf("%u", lattice_screen_cast_get_node_id(cast));
	g_object_set(source, "fd", lattice_screen_cast_get_fd(cast), "path", node, NULL);
	if (g_object_class_find_property(klass, "always-copy") != NULL)
		g_object_set(source, "always-copy", TRUE, NULL);
	if (g_object_class_find_property(klass, "keepalive-time") != NULL)
		g_object_set(source, "keepalive-time", 1000, NULL);
	return lattice_call_preview_bin_new_internal(self->call, source, "lattice-screen", SCREEN_PREVIEW_WIDTH, on_screen_preview_sample);
}

/* ── participants ────────────────────────────────────────────────────── */

static LatticeTrustLevel
device_trust(
	LatticeCallRtc *self,
	const gchar    *user_id,
	const gchar    *device_id,
	gboolean        encrypted
){
	MatrixCryptoMachine *machine;
	MatrixDevice *device;

	if (!encrypted || user_id == NULL || device_id == NULL)
		return LATTICE_TRUST_LEVEL_NONE;
	machine = machine_of(self);
	device = (machine != NULL) ? matrix_crypto_machine_get_device(machine, user_id, device_id) : NULL;
	return (device != NULL && matrix_device_is_verified(device)) ? LATTICE_TRUST_LEVEL_VERIFIED
	                                                             : LATTICE_TRUST_LEVEL_UNVERIFIED;
}

/* The participant for @key, made on first sight. */
static LatticeCallParticipant *
participant_for(
	LatticeCallRtc *self,
	const gchar    *key,
	const gchar    *user_id,
	const gchar    *device_id,
	gboolean        is_local
){
	LatticeCallParticipant *p;

	p = g_hash_table_lookup(self->by_identity, key);
	if (p == NULL)
	{
		p = lattice_call_participant_new_internal(key, user_id, device_id, is_local);
		g_hash_table_insert(self->by_identity, g_strdup(key), p);
	}
	apply_profile(self, p, user_id);
	return p;
}

/* Replaces the store's contents only when the sequence changed (tiles stay). */
static void
publish(
	LatticeCallRtc *self,
	GPtrArray      *list
){
	GListStore *store;
	guint n;
	guint i;
	gboolean same;

	store = self->call->participants;
	n = g_list_model_get_n_items(G_LIST_MODEL(store));
	same = n == list->len;
	for (i = 0; same && i < n; i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(G_LIST_MODEL(store), i);

		same = p == g_ptr_array_index(list, i);
	}
	if (!same)
		g_list_store_splice(store, 0, n, list->pdata, list->len);
}

/* Before joining: one entry per other device holding a membership. */
static void
sync_from_memberships(
	LatticeCallRtc *self
){
	GListModel *memberships;
	g_autoptr(GPtrArray) list = NULL;
	guint i;
	guint n;
	gboolean others;

	memberships = matrix_rtc_session_get_memberships(self->watch);
	list = g_ptr_array_new();
	others = FALSE;
	n = g_list_model_get_n_items(memberships);
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixRtcMembership) m = g_list_model_get_item(memberships, i);
		const gchar *user;
		const gchar *device;
		g_autofree gchar *key = NULL;
		LatticeCallParticipant *p;
		guint j;
		gboolean dup;

		user = matrix_rtc_membership_get_user_id(m);
		device = matrix_rtc_membership_get_device_id(m);
		if (g_strcmp0(user, own_user_id(self)) == 0 && g_strcmp0(device, own_device_id(self)) == 0)
			continue;
		others = TRUE;
		/* a member shows once, whatever number of devices they joined with */
		key = g_strdup_printf("member:%s", user != NULL ? user : "");
		p = participant_for(self, key, user, NULL, FALSE);
		dup = FALSE;
		for (j = 0; j < list->len; j++)
			dup = dup || g_ptr_array_index(list, j) == p;
		if (!dup)
			g_ptr_array_add(list, p);
	}
	lattice_call_set_ongoing_internal(self->call, others);
	if (self->rtc == NULL)
		publish(self, list);
}

static void
on_participant_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	sync_participants(user_data);
}

/*
 * attach_sink:
 *
 * Hands @identity's sink in @sinks, if there is one, to @p, the tile of
 * the member with that identity.  The SFU often announces a device, and
 * its tracks, before the room's call membership has come down the sync:
 * the sinks are kept (on_remote_track()) and reach the tile here, once
 * there is a member to show them under.  Someone who is no member is
 * never given them.
 *
 * What the sink holds by then is shown at once: a screen that stands
 * still sends no other picture for a long time.  A camera that is off by
 * now shows none.
 */
static void
attach_sink(
	GHashTable             *sinks,
	const gchar            *identity,
	LatticeCallParticipant *p,
	gboolean                screen
){
	GstElement *sink;
	GstAppSinkCallbacks callbacks = { 0 };
	RemoteTile *tile;

	/* the callback keeps @p alive, so the same address is the same tile */
	sink = g_hash_table_lookup(sinks, identity);
	if (sink == NULL || g_object_get_data(G_OBJECT(sink), "lattice-call-tile") == (gpointer)p)
		return;
	tile = g_new0(RemoteTile, 1);
	g_mutex_init(&tile->lock);
	tile->participant = g_object_ref(p);
	tile->screen = screen;
	callbacks.new_sample = on_remote_sample;
	gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, tile, remote_tile_free);
	g_object_set_data(G_OBJECT(sink), "lattice-call-tile", p);
	/* The callback first, so no picture falls between it and this look.
	 * A lock that is taken is the callback's, which takes what was held
	 * too: the main loop never waits for it.  @tile lives while the sink
	 * is kept: only this thread replaces the callback. */
	if (g_mutex_trylock(&tile->lock))
	{
		take_newest(GST_APP_SINK(sink), tile, screen || !lattice_call_participant_get_video_muted(p));
		g_mutex_unlock(&tile->lock);
	}
}

/* Forgets the sinks of identities the SFU no longer lists. */
static void
prune_sinks(
	GHashTable *sinks,
	GHashTable *present
){
	GHashTableIter iter;
	gpointer key;

	g_hash_table_iter_init(&iter, sinks);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		if (!g_hash_table_contains(present, key))
			g_hash_table_iter_remove(&iter);
}

/* Joined: every device in the call, ourselves first. */
static void
sync_from_call(
	LatticeCallRtc *self
){
	GListModel *model;
	g_autoptr(GPtrArray) list = NULL;
	g_autoptr(GHashTable) present = NULL;
	guint i;
	guint n;
	gboolean encrypted;

	model = matrix_rtc_call_get_participants(self->rtc);
	encrypted = matrix_rtc_call_is_encrypted(self->rtc);
	list = g_ptr_array_new();
	present = g_hash_table_new(g_str_hash, g_str_equal);
	n = g_list_model_get_n_items(model);
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixRtcParticipant) mp = g_list_model_get_item(model, i);
		LatticeCallParticipant *p;
		const gchar *user;
		const gchar *device;
		gboolean local;
		gboolean member;
		gboolean seen;
		guint j;

		local = matrix_rtc_participant_is_local(mp);
		member = local || matrix_rtc_participant_is_member(mp);
		user = member ? matrix_rtc_participant_get_user_id(mp) : NULL;
		device = member ? matrix_rtc_participant_get_device_id(mp) : NULL;
		if (matrix_rtc_participant_get_identity(mp) != NULL)
			g_hash_table_add(present, (gpointer)matrix_rtc_participant_get_identity(mp));
		if (member)
			p = participant_for(self, matrix_rtc_participant_get_identity(mp), user, device, local);
		else
		{
			/*
			 * Someone the SFU announces but no call membership of the room
			 * names (a joining member not yet seen, or anyone the SFU
			 * likes): never shown under a Matrix name or with a trust of
			 * a real session.  Kept apart by key, so the tile is made
			 * anew, with the real person, once the membership arrives.
			 */
			g_autofree gchar *key = g_strconcat("nonmember:", matrix_rtc_participant_get_identity(mp), NULL);

			p = g_hash_table_lookup(self->by_identity, key);
			if (p == NULL)
			{
				p = lattice_call_participant_new_internal(key, NULL, NULL, FALSE);
				g_hash_table_insert(self->by_identity, g_strdup(key), p);
			}
			lattice_call_participant_set_profile_internal(p, "Unknown participant (not in the call)", NULL);
		}
		if (local)
			lattice_call_participant_set_media_internal(p, TRUE, self->call->intent == LATTICE_CALL_INTENT_VIDEO,
			                                            self->call->mic_muted, !self->call->camera_enabled,
			                                            encrypted);
		else
			lattice_call_participant_set_media_internal(p, matrix_rtc_participant_has_audio(mp),
			                                            matrix_rtc_participant_has_video(mp),
			                                            matrix_rtc_participant_is_audio_muted(mp),
			                                            matrix_rtc_participant_is_video_muted(mp),
			                                            encrypted && matrix_rtc_participant_is_encrypted(mp));
		/* a paused share shows no stale picture */
		lattice_call_participant_set_screen_share_internal(p, local ? self->call->screen_sharing
		                                                            : matrix_rtc_participant_has_screen_share(mp) &&
		                                                              !matrix_rtc_participant_is_screen_share_muted(mp));
		lattice_call_participant_set_speaking_internal(p, matrix_rtc_participant_is_speaking(mp));
		lattice_call_participant_set_trust_internal(p, local ? LATTICE_TRUST_LEVEL_NONE
		                                                     : !member ? LATTICE_TRUST_LEVEL_UNVERIFIED
		                                                     : device_trust(self, user, device, encrypted));
		/* after the flags: a camera that was off clears its picture there */
		if (member && !local)
		{
			attach_sink(self->camera_sinks, matrix_rtc_participant_get_identity(mp), p, FALSE);
			attach_sink(self->screen_sinks, matrix_rtc_participant_get_identity(mp), p, TRUE);
		}
		seen = FALSE;
		for (j = 0; j < self->watched->len; j++)
			seen = seen || g_ptr_array_index(self->watched, j) == (gpointer)mp;
		if (!seen)
		{
			g_signal_connect(mp, "notify", G_CALLBACK(on_participant_notify), self);
			g_ptr_array_add(self->watched, g_object_ref(mp));
		}
		if (local)
			g_ptr_array_insert(list, 0, p);
		else
			g_ptr_array_add(list, p);
	}
	prune_sinks(self->camera_sinks, present);
	prune_sinks(self->screen_sinks, present);
	publish(self, list);
}

static gboolean
sync_now(
	gpointer user_data
){
	LatticeCallRtc *self;

	self = user_data;
	self->sync_id = 0;
	if (self->rtc != NULL)
		sync_from_call(self);
	sync_from_memberships(self);
	return G_SOURCE_REMOVE;
}

/* Coalesces bursts (speakers change many times a second). */
static void
sync_participants(
	LatticeCallRtc *self
){
	if (self->sync_id == 0)
		self->sync_id = g_idle_add(sync_now, self);
}

static void
unwatch_participants(
	LatticeCallRtc *self
){
	guint i;

	for (i = 0; i < self->watched->len; i++)
		g_signal_handlers_disconnect_by_data(g_ptr_array_index(self->watched, i), self);
	g_ptr_array_set_size(self->watched, 0);
}

/* ── the watching session ────────────────────────────────────────────── */

/* ── whose call server ───────────────────────────────────────────────── */

static void update_foreign(LatticeCallRtc *self);

/* The proposed transport's JWT service (oldest_membership), or NULL. */
static const gchar *
proposed_service(
	LatticeCallRtc *self
){
	MatrixRtcTransport *proposed;

	proposed = matrix_rtc_session_get_proposed_transport(self->watch);
	return proposed != NULL ? matrix_rtc_transport_get_livekit_service_url(proposed) : NULL;
}

typedef struct
{
	LatticeCall  *call;     /* ref */
	GCancellable *cancel;   /* ref: cancelled when the glue is freed */
} DiscoverOp;

/* Completes every join waiting for the lookup. */
static void
release_waiters(
	LatticeCallRtc *self,
	const gchar    *failure
){
	g_autoptr(GPtrArray) waiters = NULL;
	guint i;

	waiters = g_steal_pointer(&self->discover_waiters);
	self->discover_waiters = g_ptr_array_new();
	for (i = 0; i < waiters->len; i++)
	{
		GTask *task = g_ptr_array_index(waiters, i);

		if (failure != NULL)
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", failure);
		else
			g_task_return_boolean(task, TRUE);
		g_object_unref(task);
	}
}

static void
on_transports_discovered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	DiscoverOp *op;
	LatticeCallRtc *self;
	g_autoptr(GPtrArray) transports = NULL;
	guint i;

	op = user_data;
	transports = matrix_rtc_discover_transports_finish(MATRIX_CLIENT(source), result, NULL);
	if (g_cancellable_is_cancelled(op->cancel))
		goto out;
	self = lattice_call_get_rtc_internal(op->call);
	g_clear_object(&self->discovery);
	/* ours is what matrix-glib's session joins with: the first legacy
	 * (JWT service) transport the homeserver advertises */
	g_clear_pointer(&self->own_service, g_free);
	for (i = 0; transports != NULL && i < transports->len && self->own_service == NULL; i++)
	{
		MatrixRtcTransport *t = g_ptr_array_index(transports, i);

		if (!matrix_rtc_transport_uses_hashed_identity(t) && matrix_rtc_transport_get_livekit_service_url(t) != NULL)
			self->own_service = g_strdup(matrix_rtc_transport_get_livekit_service_url(t));
	}
	self->discovered = TRUE;
	update_foreign(self);
	release_waiters(self, NULL);
out:
	g_object_unref(op->call);
	g_object_unref(op->cancel);
	g_free(op);
}

/* Looks up our own call server (once at a time). */
static void
start_discovery(
	LatticeCallRtc *self
){
	DiscoverOp *op;

	if (self->discovery != NULL)
		return;
	self->discovery = g_cancellable_new();
	op = g_new0(DiscoverOp, 1);
	op->call = g_object_ref(self->call);
	op->cancel = g_object_ref(self->discovery);
	matrix_rtc_discover_transports_async(self->client, self->discovery, on_transports_discovered, op);
}

/*
 * update_foreign:
 *
 * Tells the call whether the call's oldest member proposes a call server
 * other than ours.  A proposal from a room event never reaches the
 * network here: it is only compared with ours, which is looked up first
 * when not known yet.  When the lookup found none, any proposal is
 * another server (and the only one the call can run on).
 */
static void
update_foreign(
	LatticeCallRtc *self
){
	const gchar *service;

	service = proposed_service(self);
	if (service != NULL && !self->discovered)
	{
		lattice_call_set_foreign_service_internal(self->call, NULL);
		start_discovery(self);
		return;
	}
	lattice_call_set_foreign_service_internal(self->call,
		service != NULL && !lattice_call_service_url_equal_internal(service, self->own_service) ? service : NULL);
}

gboolean
lattice_call_rtc_needs_discovery(
	LatticeCallRtc *self
){
	/* a lookup that found nothing is tried again on the next join */
	return proposed_service(self) != NULL && (!self->discovered || self->own_service == NULL);
}

/*
 * lattice_call_rtc_discover:
 * @task: (transfer full): completed (TRUE) when our call server was
 *   looked up, whatever the lookup found
 */
void
lattice_call_rtc_discover(
	LatticeCallRtc *self,
	GTask          *task
){
	g_ptr_array_add(self->discover_waiters, task);
	self->discovered = self->discovered && self->own_service != NULL;
	start_discovery(self);
}

static void
on_memberships_changed(
	MatrixRtcSession *session,
	gpointer          user_data
){
	(void)session;
	sync_participants(user_data);
	update_foreign(user_data);
}

static void
on_notification_received(
	MatrixRtcSession      *session,
	MatrixRtcNotification *notification,
	gpointer               user_data
){
	LatticeCallRtc *self;
	const gchar *sender;
	g_autofree gchar *name = NULL;
	gint64 left;

	(void)session;
	self = user_data;
	sender = matrix_rtc_notification_get_sender(notification);
	/* our own other devices ring nobody; group "notification"s only show
	 * the banner; a ring must name us */
	if (g_strcmp0(sender, own_user_id(self)) == 0 ||
	    matrix_rtc_notification_get_kind(notification) != MATRIX_RTC_NOTIFICATION_KIND_RING ||
	    !matrix_rtc_notification_mentions_user(notification, own_user_id(self)))
		return;
	left = matrix_rtc_notification_get_expires_ts(notification) - g_get_real_time() / 1000;
	name = lattice_convert_sender_name(self->room, sender);
	lattice_call_start_ringing_internal(self->call, sender, name, matrix_rtc_notification_get_event_id(notification),
	                                    matrix_rtc_notification_get_intent(notification) == MATRIX_RTC_CALL_INTENT_VIDEO
	                                    ? LATTICE_CALL_INTENT_VIDEO : LATTICE_CALL_INTENT_AUDIO, left);
}

static void
on_declined(
	MatrixRtcSession *session,
	const gchar      *sender,
	const gchar      *notification_event_id,
	gpointer          user_data
){
	LatticeCallRtc *self;
	g_autofree gchar *name = NULL;

	(void)session;
	self = user_data;
	if (self->ring == NULL || g_strcmp0(sender, own_user_id(self)) == 0 ||
	    g_strcmp0(matrix_event_get_event_id(self->ring), notification_event_id) != 0)
		return;
	/* our ring was declined; with nobody else in the call, end it */
	if (self->rtc != NULL && !lattice_call_get_ongoing(self->call))
	{
		name = lattice_convert_sender_name(self->room, sender);
		g_free(self->end_message);
		self->end_message = g_strdup_printf("%s declined the call", name);
		lattice_call_hang_up(self->call);
	}
}

/* ── joining ─────────────────────────────────────────────────────────── */

static LatticeCallState
map_state(
	MatrixRtcCallState state
){
	switch (state)
	{
	case MATRIX_RTC_CALL_STATE_CONNECTED:    return LATTICE_CALL_STATE_CONNECTED;
	case MATRIX_RTC_CALL_STATE_RECONNECTING: return LATTICE_CALL_STATE_RECONNECTING;
	case MATRIX_RTC_CALL_STATE_ENDED:        return LATTICE_CALL_STATE_ENDED;
	case MATRIX_RTC_CALL_STATE_FAILED:       return LATTICE_CALL_STATE_FAILED;
	case MATRIX_RTC_CALL_STATE_IDLE:
	case MATRIX_RTC_CALL_STATE_CONNECTING:
	default:                                 return LATTICE_CALL_STATE_CONNECTING;
	}
}

/* Ends our screen share, if any: matrix-glib stops the capture, then the
 * portal session and its fd are closed (in that order: pipewiresrc reads
 * the fd), and a portal request still up is cancelled. */
static void
stop_share(
	LatticeCallRtc *self
){
	LatticeCallParticipant *local;

	if (self->share_cancel != NULL)
	{
		g_cancellable_cancel(self->share_cancel);
		g_clear_object(&self->share_cancel);
	}
	if (self->rtc != NULL)
		matrix_rtc_call_stop_screen_share(self->rtc);
	if (self->cast != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->cast, self);
		lattice_screen_cast_stop(self->cast);
		g_clear_object(&self->cast);
	}
	local = lattice_call_get_local_participant(self->call);
	if (local != NULL)
		lattice_call_participant_clear_screen_frame_internal(local);
	lattice_call_set_screen_sharing_internal(self->call, FALSE);
}

/* Drops the MatrixRtcCall (left or failed); the participants go back to the memberships. */
static void
drop_call(
	LatticeCallRtc *self
){
	if (self->rtc == NULL)
		return;
	stop_share(self);
	g_signal_handlers_disconnect_by_data(self->rtc, self);
	g_signal_handlers_disconnect_by_data(matrix_rtc_call_get_participants(self->rtc), self);
	unwatch_participants(self);
	g_clear_object(&self->rtc);
	g_clear_object(&self->ring);
	g_hash_table_remove_all(self->by_identity);
	g_hash_table_remove_all(self->camera_sinks);
	g_hash_table_remove_all(self->screen_sinks);
	g_list_store_remove_all(self->call->participants);
	sync_participants(self);
}

/* A call that failed after joining (reconnection gave up) is let go. */
static gboolean
drop_failed(
	gpointer user_data
){
	LatticeCallRtc *self;

	self = user_data;
	self->drop_id = 0;
	if (self->rtc != NULL && matrix_rtc_call_get_state(self->rtc) == MATRIX_RTC_CALL_STATE_FAILED)
		drop_call(self);
	return G_SOURCE_REMOVE;
}

static void
on_call_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeCallRtc *self;
	MatrixRtcCallState state;
	const GError *error;

	(void)pspec;
	self = user_data;
	state = matrix_rtc_call_get_state(MATRIX_RTC_CALL(object));
	/* a join in progress reports its own outcome (on_joined) */
	if (state == MATRIX_RTC_CALL_STATE_FAILED)
	{
		error = matrix_rtc_call_get_error(MATRIX_RTC_CALL(object));
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;   /* left while connecting: on_left ends it */
		lattice_call_set_state_internal(self->call, LATTICE_CALL_STATE_FAILED,
		                                error != NULL ? error->message : "The call failed");
		if (self->drop_id == 0)
			self->drop_id = g_idle_add(drop_failed, self);
		return;
	}
	if (state == MATRIX_RTC_CALL_STATE_ENDED)
		return;   /* on_left finishes */
	lattice_call_set_state_internal(self->call, map_state(state), NULL);
}

static void
on_items_changed(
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
	sync_participants(user_data);
}

static void
on_remote_track(
	MatrixRtcCall        *rtc,
	MatrixRtcParticipant *mp,
	MatrixRtcMediaKind    kind,
	GstElement           *sink,
	gpointer              user_data
){
	LatticeCallRtc *self;

	(void)rtc;
	self = user_data;
	if (kind != MATRIX_RTC_MEDIA_KIND_VIDEO || !GST_IS_APP_SINK(sink) ||
	    matrix_rtc_participant_get_identity(mp) == NULL)
		return;   /* audio plays through autoaudiosink */
	/* kept until the device leaves: its membership may not be here yet,
	 * and the tile it then gets must still find its picture */
	g_hash_table_replace(self->camera_sinks, g_strdup(matrix_rtc_participant_get_identity(mp)),
	                     gst_object_ref(sink));
	sync_from_call(self);
}

static void
on_remote_screen_share(
	MatrixRtcCall        *rtc,
	MatrixRtcParticipant *mp,
	GstElement           *sink,
	gpointer              user_data
){
	LatticeCallRtc *self;

	(void)rtc;
	self = user_data;
	if (!GST_IS_APP_SINK(sink) || matrix_rtc_participant_get_identity(mp) == NULL)
		return;
	g_hash_table_replace(self->screen_sinks, g_strdup(matrix_rtc_participant_get_identity(mp)),
	                     gst_object_ref(sink));
	sync_from_call(self);
}

/* Who a direct chat rings: every other joined member. */
static GPtrArray *
ring_targets(
	LatticeCallRtc *self
){
	GListModel *members;
	GPtrArray *ids;
	guint i;
	guint n;

	ids = g_ptr_array_new_with_free_func(g_free);
	members = matrix_room_get_members(self->room);
	n = (members != NULL) ? g_list_model_get_n_items(members) : 0;
	for (i = 0; i < n && ids->len < 16; i++)
	{
		g_autoptr(MatrixRoomMember) m = g_list_model_get_item(members, i);

		if (matrix_room_member_get_membership(m) == MATRIX_MEMBERSHIP_JOIN &&
		    g_strcmp0(matrix_room_member_get_user_id(m), own_user_id(self)) != 0)
			g_ptr_array_add(ids, g_strdup(matrix_room_member_get_user_id(m)));
	}
	g_ptr_array_add(ids, NULL);
	return ids;
}

/* We started the call: ring a direct chat, notify a group room. */
static void
announce(
	LatticeCallRtc *self
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) targets = NULL;
	MatrixEvent *event;

	if (lattice_call_get_ongoing(self->call))
		return;
	if (self->call->is_direct)
	{
		targets = ring_targets(self);
		if (targets->len <= 1)
			return;
		event = matrix_rtc_session_send_notification(matrix_rtc_call_get_session(self->rtc),
		                                             MATRIX_RTC_NOTIFICATION_KIND_RING,
		                                             (const gchar * const *)targets->pdata, &error);
	}
	else
		event = matrix_rtc_session_send_notification(matrix_rtc_call_get_session(self->rtc),
		                                             MATRIX_RTC_NOTIFICATION_KIND_NOTIFICATION, NULL, &error);
	if (event == NULL)
	{
		g_message("call: could not announce the call: %s", error != NULL ? error->message : "unknown");
		return;
	}
	g_clear_object(&self->ring);
	self->ring = event;
}

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Pending *p;
	LatticeCallRtc *self;
	g_autoptr(GError) error = NULL;
	gint code;

	p = user_data;
	self = p->call->rtc;
	if (matrix_rtc_call_join_finish(MATRIX_RTC_CALL(source), result, &error))
	{
		if (self != NULL && self->rtc == MATRIX_RTC_CALL(source))
		{
			lattice_call_set_encrypted_internal(p->call, p->call->room_encrypted,
			                                    matrix_rtc_call_is_encrypted(self->rtc));
			lattice_call_set_state_internal(p->call, LATTICE_CALL_STATE_CONNECTED, NULL);
			sync_from_call(self);
			announce(self);
		}
		g_task_return_boolean(p->task, TRUE);
		pending_free(p);
		return;
	}
	/* map matrix-glib's verdict; the message carries no secret */
	if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_UNTRUSTED))
		code = LATTICE_ERROR_DENIED;
	else if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_NOT_SUPPORTED))
		code = LATTICE_ERROR_NOT_SUPPORTED;
	else
		code = LATTICE_ERROR_FAILED;
	if (self != NULL && self->rtc == MATRIX_RTC_CALL(source) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		lattice_call_set_state_internal(p->call, LATTICE_CALL_STATE_FAILED, error->message);
		drop_call(self);
	}
	g_task_return_new_error(p->task, LATTICE_ERROR, code, "Could not join the call: %s", error->message);
	pending_free(p);
}

static void
on_left(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Pending *p;
	LatticeCallRtc *self;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;

	p = user_data;
	self = p->call->rtc;
	if (!matrix_rtc_call_leave_finish(MATRIX_RTC_CALL(source), result, &error))
		g_message("call: leaving: %s", error->message);
	if (self != NULL && self->rtc == MATRIX_RTC_CALL(source))
	{
		message = g_steal_pointer(&self->end_message);
		drop_call(self);
	}
	lattice_call_set_state_internal(p->call, LATTICE_CALL_STATE_ENDED, message);
	if (p->task != NULL)
		g_task_return_boolean(p->task, TRUE);
	pending_free(p);
}

/* ── LatticeCallRtc ──────────────────────────────────────────────────── */

/*
 * media_init:
 *
 * GStreamer and MatrixRTC's elements, started on first use: joining a
 * call, listing devices or sharing the screen.  Watching a room's call
 * memberships (every joined room has a LatticeCallRtc) needs neither, and
 * starting GStreamer scans its plugin registry, which took most of a
 * second on the main loop during the first sync of an account with
 * nothing cached.  The answer is remembered; a failure is reported to the
 * action that needed media, not logged per room.
 */
static gint media_done = 0;   /* atomic: media_init() has finished once */

static gboolean
media_init(
	GError **error
){
	static gsize inited = 0;
	static gboolean ok = FALSE;

	if (g_once_init_enter(&inited))
	{
		g_autoptr(GError) local_error = NULL;

		ok = matrix_rtc_init(&local_error);
		if (!ok)
			g_warning("calls: MatrixRTC is unavailable: %s", local_error->message);
		g_once_init_leave(&inited, 1);
		g_atomic_int_set(&media_done, 1);
	}
	if (!ok)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "Calls are unavailable: GStreamer could not be started");
	return ok;
}

typedef struct
{
	LatticeCallIntent  intent;
	gboolean           allow_unencrypted;
	GTask             *task;
} JoinArgs;

typedef struct
{
	gchar *parent_window;
	GTask *task;
} ShareArgs;

/*
 * with_media:
 *
 * Runs @ready on the main loop once GStreamer is started.  The first time
 * the start (a scan of the plugin registry, most of a second cold) runs
 * on a worker thread, never on the main loop; later calls go straight on.
 * The task holds @call, so it outlives the wait; the call's LatticeCallRtc
 * may not (lattice_call_get_rtc_internal() says whether it is still there).
 */
typedef void (*MediaReady)(LatticeCall *call, gpointer data, const GError *error);

typedef struct
{
	MediaReady ready;
	gpointer   data;
} MediaWait;

static void join_media_ready(LatticeCall *call, gpointer data, const GError *init_error);
static void share_media_ready(LatticeCall *call, gpointer data, const GError *init_error);

static void
media_init_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	GError *error = NULL;

	(void)source;
	(void)task_data;
	(void)cancellable;
	if (media_init(&error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_media_inited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	MediaWait *wait = user_data;
	g_autoptr(GError) error = NULL;

	(void)g_task_propagate_boolean(G_TASK(result), &error);
	wait->ready(LATTICE_CALL(source), wait->data, error);
	g_free(wait);
}

static void
with_media(
	LatticeCall *call,
	MediaReady   ready,
	gpointer     data
){
	g_autoptr(GTask) task = NULL;
	MediaWait *wait;

	if (g_atomic_int_get(&media_done))
	{
		g_autoptr(GError) error = NULL;

		(void)media_init(&error);
		ready(call, data, error);
		return;
	}
	wait = g_new0(MediaWait, 1);
	wait->ready = ready;
	wait->data = data;
	task = g_task_new(call, NULL, on_media_inited, wait);
	g_task_run_in_thread(task, media_init_thread);
}

LatticeCallRtc *
lattice_call_rtc_new(
	LatticeCall    *call,
	LatticeAccount *account,
	MatrixClient   *client,
	MatrixRoom     *room
){
	LatticeCallRtc *self;

	self = g_new0(LatticeCallRtc, 1);
	self->call = call;
	g_weak_ref_init(&self->account, account);
	self->client = g_object_ref(client);
	self->room = g_object_ref(room);
	self->by_identity = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->camera_sinks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, gst_object_unref);
	self->screen_sinks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, gst_object_unref);
	self->watched = g_ptr_array_new_with_free_func(g_object_unref);
	self->tap = record_tap_new();
	self->watch = matrix_rtc_session_new(client, room, lattice_account_get_crypto_internal(account));
	g_signal_connect(self->watch, "memberships-changed", G_CALLBACK(on_memberships_changed), self);
	g_signal_connect(self->watch, "notification-received", G_CALLBACK(on_notification_received), self);
	g_signal_connect(self->watch, "declined", G_CALLBACK(on_declined), self);
	self->discover_waiters = g_ptr_array_new();
	sync_from_memberships(self);
	update_foreign(self);
	return self;
}

void
lattice_call_rtc_free(
	LatticeCallRtc *self
){
	if (self == NULL)
		return;
	if (self->rtc != NULL)
	{
		MatrixRtcCall *rtc = g_object_ref(self->rtc);

		drop_call(self);
		/* leave on the way out; the server's delayed leave covers a crash */
		matrix_rtc_call_leave_async(rtc, NULL, NULL, NULL);
		g_object_unref(rtc);
	}
	stop_share(self);
	if (self->discovery != NULL)
	{
		g_cancellable_cancel(self->discovery);
		g_clear_object(&self->discovery);
	}
	release_waiters(self, "The call was closed");
	g_ptr_array_unref(self->discover_waiters);
	g_free(self->own_service);
	if (self->sync_id != 0)
		g_source_remove(self->sync_id);
	if (self->drop_id != 0)
		g_source_remove(self->drop_id);
	g_signal_handlers_disconnect_by_data(self->watch, self);
	g_clear_object(&self->watch);
	g_clear_object(&self->ring);
	gst_clear_object(&self->audio_device);
	gst_clear_object(&self->video_device);
	g_hash_table_unref(self->by_identity);
	g_hash_table_unref(self->camera_sinks);
	g_hash_table_unref(self->screen_sinks);
	g_ptr_array_unref(self->watched);
	lattice_call_rtc_set_recorder(self, NULL);
	record_tap_unref(self->tap);
	g_weak_ref_clear(&self->account);
	g_object_unref(self->room);
	g_object_unref(self->client);
	g_free(self->end_message);
	g_free(self);
}

/*
 * lattice_call_rtc_get_joined_internal:
 *
 * Returns: (transfer none) (nullable): the joined MatrixRtcCall, or NULL;
 *   for the tests, which hand it the sinks a media connection would
 */
GObject *
lattice_call_rtc_get_joined_internal(
	LatticeCallRtc *self
){
	return (GObject *)self->rtc;
}

gboolean
lattice_call_rtc_e2ee_available(
	LatticeCallRtc *self
){
	return machine_of(self) != NULL;
}

void
lattice_call_rtc_join(
	LatticeCallRtc    *self,
	LatticeCallIntent  intent,
	gboolean           allow_unencrypted,
	GTask             *task
){
	JoinArgs *args;

	args = g_new0(JoinArgs, 1);
	args->intent = intent;
	args->allow_unencrypted = allow_unencrypted;
	args->task = task;
	with_media(self->call, join_media_ready, args);
}

/* GStreamer is up (or failed): the join proper. */
static void
join_media_ready(
	LatticeCall  *call,
	gpointer      data,
	const GError *init_error
){
	JoinArgs *args = data;
	LatticeCallRtc *self = lattice_call_get_rtc_internal(call);
	LatticeCallIntent intent = args->intent;
	gboolean allow_unencrypted = args->allow_unencrypted;
	GTask *task = args->task;

	g_free(args);
	if (init_error != NULL || self == NULL)
	{
		const gchar *why = init_error != NULL ? init_error->message : "The call was closed";

		lattice_call_set_state_internal(call, LATTICE_CALL_STATE_FAILED, why);
		g_task_return_new_error(task, LATTICE_ERROR, init_error != NULL ? LATTICE_ERROR_NOT_SUPPORTED
		                                                                 : LATTICE_ERROR_FAILED, "%s", why);
		g_object_unref(task);
		return;
	}
	drop_call(self);
	g_clear_pointer(&self->end_message, g_free);
	self->rtc = matrix_rtc_call_new(self->client, self->room, machine_of(self));
	/* the call server the user accepted for this call (asked by
	 * lattice_call_check_join()): trusted on this join's session only,
	 * so it goes with the session when the call ends */
	if (call->call_server_confirmed != NULL)
	{
		g_autoptr(MatrixRtcTransport) accepted = matrix_rtc_transport_new_livekit(call->call_server_confirmed);
		g_autoptr(GError) error = NULL;

		if (!matrix_rtc_session_trust_transport(matrix_rtc_call_get_session(self->rtc), accepted, &error))
		{
			drop_call(self);
			lattice_call_set_state_internal(call, LATTICE_CALL_STATE_FAILED, error->message);
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED, "%s", error->message);
			g_object_unref(task);
			return;
		}
	}
	matrix_rtc_call_set_allow_unencrypted(self->rtc, allow_unencrypted);
	matrix_rtc_call_set_media_enabled(self->rtc, call->media_enabled);
	if (call->media_enabled)
	{
		g_autoptr(GError) error = NULL;

		if (test_sources())
		{
			GstElement *tone = gst_element_factory_make("audiotestsrc", NULL);

			if (tone != NULL)
			{
				g_object_set(tone, "is-live", TRUE, "volume", 0.0, NULL);
				matrix_rtc_call_set_audio_source(self->rtc, tone);
			}
		}
		else if (self->audio_device != NULL &&
		         !matrix_rtc_call_set_audio_device(self->rtc, self->audio_device, &error))
			g_message("call: microphone: %s", error->message);
		/* remote audio: the speakers, and a recording when one is made */
		matrix_rtc_call_set_sink_factory(self->rtc, record_sink_factory, record_tap_ref(self->tap), record_tap_unref);
		if (intent == LATTICE_CALL_INTENT_VIDEO)
		{
			GstElement *camera = make_camera(self);

			if (camera != NULL)
				matrix_rtc_call_set_video_source(self->rtc, camera);
		}
	}
	matrix_rtc_call_set_microphone_muted(self->rtc, call->mic_muted);
	matrix_rtc_call_set_camera_enabled(self->rtc, call->camera_enabled);
	g_signal_connect(self->rtc, "notify::state", G_CALLBACK(on_call_state), self);
	g_signal_connect(self->rtc, "remote-track-added", G_CALLBACK(on_remote_track), self);
	g_signal_connect(self->rtc, "remote-screen-share-added", G_CALLBACK(on_remote_screen_share), self);
	g_signal_connect(matrix_rtc_call_get_participants(self->rtc), "items-changed", G_CALLBACK(on_items_changed),
	                 self);
	matrix_rtc_call_join_async(self->rtc, intent == LATTICE_CALL_INTENT_VIDEO ? MATRIX_RTC_CALL_INTENT_VIDEO
	                                                                          : MATRIX_RTC_CALL_INTENT_AUDIO,
	                           NULL, on_joined, pending_new(call, task));
}

void
lattice_call_rtc_leave(
	LatticeCallRtc *self,
	GTask          *task
){
	if (self->rtc == NULL)
	{
		lattice_call_set_state_internal(self->call, LATTICE_CALL_STATE_ENDED, NULL);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	matrix_rtc_call_leave_async(self->rtc, NULL, on_left, pending_new(self->call, task));
}

void
lattice_call_rtc_set_microphone_muted(
	LatticeCallRtc *self,
	gboolean        muted
){
	if (self->rtc != NULL)
		matrix_rtc_call_set_microphone_muted(self->rtc, muted);
}

void
lattice_call_rtc_set_camera_enabled(
	LatticeCallRtc *self,
	gboolean        enabled
){
	LatticeCallParticipant *local;

	if (self->rtc != NULL)
		matrix_rtc_call_set_camera_enabled(self->rtc, enabled);
	local = lattice_call_get_local_participant(self->call);
	if (!enabled && local != NULL)
		lattice_call_participant_clear_frame_internal(local);
}

/* The desktop's own "stop sharing" control ended the portal session. */
static void
on_cast_closed(
	LatticeScreenCast *cast,
	gpointer           user_data
){
	LatticeCallRtc *self;

	(void)cast;
	self = user_data;
	stop_share(self);
}

/* The user picked a screen (or did not): publish it. */
static void
on_cast_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Pending *p;
	LatticeCallRtc *self;
	g_autoptr(GError) error = NULL;
	GstElement *screen;

	p = user_data;
	self = p->call->rtc;
	if (!lattice_screen_cast_start_finish(LATTICE_SCREEN_CAST(source), result, &error))
	{
		if (self != NULL && self->cast == LATTICE_SCREEN_CAST(source))
		{
			g_clear_object(&self->cast);
			g_clear_object(&self->share_cancel);
		}
		g_task_return_error(p->task, g_steal_pointer(&error));
		pending_free(p);
		return;
	}
	/* the call ended (or the share was stopped) while the picker was up */
	if (self == NULL || self->cast != LATTICE_SCREEN_CAST(source) || self->rtc == NULL ||
	    matrix_rtc_call_get_state(self->rtc) != MATRIX_RTC_CALL_STATE_CONNECTED)
	{
		lattice_screen_cast_stop(LATTICE_SCREEN_CAST(source));
		g_task_return_new_error(p->task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "The call ended before the screen could be shared");
		pending_free(p);
		return;
	}
	g_clear_object(&self->share_cancel);
	screen = make_screen(self, self->cast);
	if (screen == NULL || !matrix_rtc_call_start_screen_share(self->rtc, screen, &error))
	{
		g_signal_handlers_disconnect_by_data(self->cast, self);
		lattice_screen_cast_stop(self->cast);
		g_clear_object(&self->cast);
		if (screen == NULL)
			g_task_return_new_error(p->task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
			                        "Could not capture the screen (GStreamer's PipeWire source failed)");
		else
			g_task_return_new_error(p->task, LATTICE_ERROR,
			                        g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_NOT_SUPPORTED)
			                        ? LATTICE_ERROR_NOT_SUPPORTED : LATTICE_ERROR_FAILED,
			                        "Could not share the screen: %s", error->message);
		pending_free(p);
		return;
	}
	g_signal_connect(self->cast, "closed", G_CALLBACK(on_cast_closed), self);
	lattice_call_set_screen_sharing_internal(p->call, TRUE);
	g_task_return_boolean(p->task, TRUE);
	pending_free(p);
}

/*
 * lattice_call_rtc_start_screen_share:
 *
 * Asks the desktop (LatticeScreenCast: the ScreenCast portal shows its
 * picker every time) and publishes the picked screen.  Needs a connected
 * call with media and GStreamer's pipewiresrc.
 */
void
lattice_call_rtc_start_screen_share(
	LatticeCallRtc *self,
	const gchar    *parent_window,
	GTask          *task
){
	ShareArgs *args;

	args = g_new0(ShareArgs, 1);
	args->parent_window = g_strdup(parent_window);
	args->task = task;
	with_media(self->call, share_media_ready, args);
}

/* GStreamer is up (or failed): the screen share proper. */
static void
share_media_ready(
	LatticeCall  *call,
	gpointer      data,
	const GError *init_error
){
	ShareArgs *args = data;
	LatticeCallRtc *self = lattice_call_get_rtc_internal(call);
	g_autofree gchar *parent_window = args->parent_window;
	GTask *task = args->task;
	g_autoptr(GstElementFactory) pipewire = NULL;
	GError *error;

	g_free(args);
	error = NULL;
	if (init_error != NULL || self == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, init_error != NULL ? LATTICE_ERROR_NOT_SUPPORTED
		                                                                 : LATTICE_ERROR_FAILED, "%s",
		                        init_error != NULL ? init_error->message : "The call was closed");
		g_object_unref(task);
		return;
	}
	if (self->rtc == NULL || matrix_rtc_call_get_state(self->rtc) != MATRIX_RTC_CALL_STATE_CONNECTED)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Join the call before sharing your screen");
		g_object_unref(task);
		return;
	}
	if (self->cast != NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "Already asking which screen to share");
		g_object_unref(task);
		return;
	}
	/* LATTICE_CALL_TEST_SOURCES=1: a test pattern for a screen, no portal
	 * (no picker on the developer's desktop), the same publishing path */
	if (test_sources())
	{
		GstElement *pattern;
		GstElement *screen;

		/* a 1280x720 "screen": a real one has its own size, a bare
		 * videotestsrc would take whatever the branches allow */
		pattern = gst_parse_bin_from_description("videotestsrc is-live=true pattern=0 ! "
		                                         "capsfilter caps=video/x-raw,width=1280,height=720", TRUE, NULL);
		screen = (pattern != NULL)
			? lattice_call_preview_bin_new_internal(self->call, pattern, "lattice-screen", SCREEN_PREVIEW_WIDTH, on_screen_preview_sample)
			: NULL;
		if (screen == NULL || !matrix_rtc_call_start_screen_share(self->rtc, screen, &error))
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "Could not share the test screen: %s",
			                        error != NULL ? error->message : "no videotestsrc");
			g_clear_error(&error);
			g_object_unref(task);
			return;
		}
		lattice_call_set_screen_sharing_internal(self->call, TRUE);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	pipewire = gst_element_factory_find("pipewiresrc");
	if (pipewire == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "GStreamer's PipeWire source (pipewiresrc) is missing; install pipewire-gstreamer");
		g_object_unref(task);
		return;
	}
	self->cast = lattice_screen_cast_new();
	self->share_cancel = g_cancellable_new();
	if (g_task_get_cancellable(task) != NULL)
		g_cancellable_connect(g_task_get_cancellable(task), G_CALLBACK(g_cancellable_cancel),
		                      g_object_ref(self->share_cancel), g_object_unref);
	lattice_screen_cast_start_async(self->cast, parent_window, self->share_cancel, on_cast_started,
	                                pending_new(self->call, task));
}

void
lattice_call_rtc_stop_screen_share(
	LatticeCallRtc *self
){
	stop_share(self);
}

gboolean
lattice_call_rtc_decline(
	LatticeCallRtc  *self,
	const gchar     *event_id,
	GError         **error
){
	g_autoptr(MatrixEvent) echo = NULL;
	g_autoptr(GError) local_error = NULL;

	echo = matrix_rtc_session_send_decline(self->watch, event_id, &local_error);
	if (echo == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "Could not decline: %s",
		            local_error != NULL ? local_error->message : "unknown");
		return FALSE;
	}
	return TRUE;
}

typedef struct
{
	GListStore *microphones;  /* ref */
	GListStore *cameras;      /* ref */
	GList      *devices;      /* GstDevice refs, from the worker */
} DeviceProbe;

static void
device_probe_free(
	gpointer data
){
	DeviceProbe *probe = data;

	g_clear_object(&probe->microphones);
	g_clear_object(&probe->cameras);
	g_list_free_full(probe->devices, gst_object_unref);
	g_free(probe);
}

/* The worker: starts GStreamer if needed and probes the devices. */
static void
probe_devices_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	DeviceProbe *probe = task_data;
	g_autoptr(GstDeviceMonitor) monitor = NULL;

	(void)source;
	(void)cancellable;
	if (media_init(NULL))
	{
		monitor = gst_device_monitor_new();
		gst_device_monitor_add_filter(monitor, "Audio/Source", NULL);
		gst_device_monitor_add_filter(monitor, "Video/Source", NULL);
		/* lists (probes) the devices; none is opened */
		probe->devices = gst_device_monitor_get_devices(monitor);
	}
	g_task_return_boolean(task, TRUE);
}

static void fill_devices(LatticeCallRtc *self, GList *devices, GListStore *microphones, GListStore *cameras);

/*
 * Back on the main loop: the stores fill (and their views follow).
 *
 * The call and the stores are let go here, not with the task: GTask's
 * worker drops its own hold on the task after it has answered, so the task
 * (and all it holds) may be freed on that thread, and a call must only ever
 * be taken apart on the main loop.
 */
static void
on_devices_probed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeCall) call = user_data;
	DeviceProbe *probe = g_task_get_task_data(G_TASK(result));
	LatticeCallRtc *self = lattice_call_get_rtc_internal(call);

	(void)source;
	if (self != NULL)
		fill_devices(self, probe->devices, probe->microphones, probe->cameras);
	g_clear_object(&probe->microphones);
	g_clear_object(&probe->cameras);
}

/*
 * lattice_call_rtc_list_devices:
 *
 * Fills @microphones and @cameras once the probe (on a worker thread:
 * starting GStreamer and asking PipeWire, Pulse and V4L2 can take a
 * while) has answered; they start empty.
 */
void
lattice_call_rtc_list_devices(
	LatticeCallRtc *self,
	GListStore     *microphones,
	GListStore     *cameras
){
	g_autoptr(GTask) task = NULL;
	DeviceProbe *probe;

	probe = g_new0(DeviceProbe, 1);
	probe->microphones = g_object_ref(microphones);
	probe->cameras = g_object_ref(cameras);
	/* the call is the callback's to let go of, never the task's (see there) */
	task = g_task_new(NULL, NULL, on_devices_probed, g_object_ref(self->call));
	g_task_set_task_data(task, probe, device_probe_free);
	g_task_run_in_thread(task, probe_devices_thread);
}

static void
fill_devices(
	LatticeCallRtc *self,
	GList          *devices,
	GListStore     *microphones,
	GListStore     *cameras
){
	g_autofree gchar *want_audio = NULL;
	g_autofree gchar *want_video = NULL;
	GList *l;

	want_audio = lattice_config_get_string(self->call->config, "calls.audio_device");
	want_video = lattice_config_get_string(self->call->config, "calls.video_device");
	for (l = devices; l != NULL; l = l->next)
	{
		GstDevice *device = l->data;
		g_autofree gchar *name = gst_device_get_display_name(device);
		g_autoptr(LatticeCallDevice) entry = NULL;
		gboolean camera;

		camera = gst_device_has_classes(device, "Video/Source");
		if (!camera && !gst_device_has_classes(device, "Audio/Source"))
			continue;
		entry = lattice_call_device_new(name, camera ? LATTICE_CALL_DEVICE_KIND_CAMERA
		                                             : LATTICE_CALL_DEVICE_KIND_MICROPHONE);
		lattice_call_device_set_handle_internal(entry, G_OBJECT(device));
		if (g_strcmp0(lattice_call_device_get_name(entry), camera ? want_video : want_audio) == 0)
		{
			lattice_call_device_set_selected_internal(entry, TRUE);
			g_set_object(camera ? &self->video_device : &self->audio_device, device);
		}
		g_list_store_append(camera ? cameras : microphones, entry);
	}
}

gboolean
lattice_call_rtc_select_device(
	LatticeCallRtc     *self,
	LatticeCallDevice  *device,
	GError            **error
){
	GObject *handle;

	handle = lattice_call_device_get_handle_internal(device);
	if (handle != NULL && !GST_IS_DEVICE(handle))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a capture device");
		return FALSE;
	}
	/* kept for the next join, and switched at once in a running call
	 * (matrix-glib swaps the source in the live track: same track, key and
	 * transceiver, nothing renegotiated) */
	if (lattice_call_device_get_kind(device) == LATTICE_CALL_DEVICE_KIND_CAMERA)
	{
		g_set_object(&self->video_device, (GstDevice *)handle);
		if (self->rtc != NULL && self->call->media_enabled)
		{
			/* the camera with our own tile's preview, as at join */
			GstElement *camera = make_camera(self);

			if (camera == NULL)
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "Could not open the camera");
				return FALSE;
			}
			matrix_rtc_call_set_video_source(self->rtc, camera);
		}
	}
	else
	{
		g_set_object(&self->audio_device, (GstDevice *)handle);
		if (self->rtc != NULL && self->call->media_enabled &&
		    !matrix_rtc_call_set_audio_device(self->rtc, self->audio_device, error))
			return FALSE;
	}
	return TRUE;
}

#else /* !LATTICE_HAVE_CALLS: no MatrixRTC in this build */

LatticeCallRtc *
lattice_call_rtc_new(
	LatticeCall    *call,
	LatticeAccount *account,
	MatrixClient   *client,
	MatrixRoom     *room
){
	(void)call;
	(void)account;
	(void)client;
	(void)room;
	return NULL;
}

void
lattice_call_rtc_free(
	LatticeCallRtc *self
){
	(void)self;
}

gboolean
lattice_call_rtc_e2ee_available(
	LatticeCallRtc *self
){
	(void)self;
	return FALSE;
}

void
lattice_call_rtc_join(
	LatticeCallRtc    *self,
	LatticeCallIntent  intent,
	gboolean           allow_unencrypted,
	GTask             *task
){
	(void)self;
	(void)intent;
	(void)allow_unencrypted;
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "This build has no calls (CALLS=0)");
	g_object_unref(task);
}

gboolean
lattice_call_rtc_needs_discovery(
	LatticeCallRtc *self
){
	(void)self;
	return FALSE;
}

void
lattice_call_rtc_discover(
	LatticeCallRtc *self,
	GTask          *task
){
	(void)self;
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

void
lattice_call_rtc_leave(
	LatticeCallRtc *self,
	GTask          *task
){
	(void)self;
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

void
lattice_call_rtc_set_microphone_muted(
	LatticeCallRtc *self,
	gboolean        muted
){
	(void)self;
	(void)muted;
}

void
lattice_call_rtc_set_camera_enabled(
	LatticeCallRtc *self,
	gboolean        enabled
){
	(void)self;
	(void)enabled;
}

void
lattice_call_rtc_start_screen_share(
	LatticeCallRtc *self,
	const gchar    *parent_window,
	GTask          *task
){
	(void)self;
	(void)parent_window;
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "This build has no calls (CALLS=0)");
	g_object_unref(task);
}

void
lattice_call_rtc_stop_screen_share(
	LatticeCallRtc *self
){
	(void)self;
}

gboolean
lattice_call_rtc_decline(
	LatticeCallRtc  *self,
	const gchar     *event_id,
	GError         **error
){
	(void)self;
	(void)event_id;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "This build has no calls (CALLS=0)");
	return FALSE;
}

void
lattice_call_rtc_list_devices(
	LatticeCallRtc *self,
	GListStore     *microphones,
	GListStore     *cameras
){
	(void)self;
	(void)microphones;
	(void)cameras;
}

gboolean
lattice_call_rtc_select_device(
	LatticeCallRtc     *self,
	LatticeCallDevice  *device,
	GError            **error
){
	(void)self;
	(void)device;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "This build has no calls (CALLS=0)");
	return FALSE;
}

#endif /* LATTICE_HAVE_CALLS */
