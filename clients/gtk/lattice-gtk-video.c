/* lattice-gtk-video.c - video links played in the chat
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A message that links a video (media.video.sites, found by liblattice's
 * lattice_video_link_find()) gets a card under it: the site, and once the
 * link was looked up (lattice_video_resolve_async(): yt-dlp, off the main
 * loop), the title, uploader, length and thumbnail.  Play does what
 * media.video.open says:
 *
 *   inline    plays in the card: the picture, and a control bar with
 *             play/pause, the position, the volume, the quality menu,
 *             and buttons to pop out, go fullscreen, open the external
 *             player and stop;
 *   popout    plays in a window of its own, with the same bar;
 *   external  hands it to the video player (liblattice's
 *             lattice_external_players_choose(): mpv, Clapper, ... on
 *             PATH or as a Flatpak).
 *
 * The playback is GStreamer: a uridecodebin per stream (a video-only
 * stream and an audio-only one play together in one pipeline, so every
 * quality yt-dlp offers works, not only the low "progressive" ones), the
 * picture into an RGBA appsink whose frames become GdkTextures (wrapping
 * the mapped buffer, no copy), the sound through a volume element.
 * Nothing waits on the main loop: building the pipeline, every state
 * change, seek, volume change and position query, and the teardown run
 * on one control thread (in order); the bus is watched on the main loop;
 * frames are handed over at most one per main-loop turn.
 *
 * A video file sent to the room (m.video) gets the same card and the same
 * bar (lattice_gtk_video_upload_card()): Play downloads it through
 * liblattice (decrypted in an encrypted room) into memory, and the
 * pipeline reads it from there (giostreamsrc over a GMemoryInputStream,
 * seekable, never a file on disk); the external player gets a private
 * copy in $XDG_RUNTIME_DIR, wiped when it exits
 * (lattice_gtk_player_open_external()).  It has no quality menu (there is
 * one stream), and Download saves the file as the message menu does.
 * Stop lets go of the downloaded bytes.
 *
 * The transcript recycles rows, so a video's state is not the card's: it
 * lives in a VideoSession per message and link (in the backend), which a
 * card shows when it is bound and lets go of when it is not.  A video
 * playing inline pauses when its card scrolls away; one in its own
 * window or fullscreen keeps playing.
 */

#include "lattice-gtk-private.h"

#include <string.h>

#ifdef LATTICE_HAVE_GST
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#endif

/* the card at most (16:9); a narrower pane shrinks it, keeping the shape */
#define VIDEO_CARD_WIDTH   (640)
#define VIDEO_CARD_HEIGHT  (360)
/* an uploaded file's frames at most this many pixels on a side (scaled down) */
#define VIDEO_MAX_SIDE     (3840)
/* an uploaded file's card at most this tall (its width follows its shape) */
#define VIDEO_CARD_MAX_HEIGHT (480)
#define POLL_MS            (250)
#define SEEK_STEP_NS       (G_GINT64_CONSTANT(10) * GST_SECOND_NS)
#define GST_SECOND_NS      (G_GINT64_CONSTANT(1000000000))

/* ── the picture: a paintable of the newest frame ────────────────────── */

#define LATTICE_TYPE_VIDEO_PAINTABLE (lattice_video_paintable_get_type())
G_DECLARE_FINAL_TYPE(LatticeVideoPaintable, lattice_video_paintable, LATTICE, VIDEO_PAINTABLE, GObject)

struct _LatticeVideoPaintable
{
	GObject     parent_instance;
	GdkTexture *texture;
};

static void lattice_video_paintable_iface_init(GdkPaintableInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeVideoPaintable, lattice_video_paintable, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(GDK_TYPE_PAINTABLE, lattice_video_paintable_iface_init))

static void
lattice_video_paintable_finalize(
	GObject *object
){
	g_clear_object(&LATTICE_VIDEO_PAINTABLE(object)->texture);
	G_OBJECT_CLASS(lattice_video_paintable_parent_class)->finalize(object);
}

static void
lattice_video_paintable_class_init(
	LatticeVideoPaintableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_video_paintable_finalize;
}

static void
lattice_video_paintable_init(
	LatticeVideoPaintable *self
){
	(void)self;
}

/* letterboxed: the frame keeps its aspect ratio on black */
static void
paintable_snapshot(
	GdkPaintable *paintable,
	GdkSnapshot  *snapshot,
	double        width,
	double        height
){
	LatticeVideoPaintable *self = LATTICE_VIDEO_PAINTABLE(paintable);
	GdkRGBA black = { 0, 0, 0, 1 };
	double tw;
	double th;
	double scale;

	gtk_snapshot_append_color(GTK_SNAPSHOT(snapshot), &black, &GRAPHENE_RECT_INIT(0, 0, width, height));
	if (self->texture == NULL)
		return;
	tw = gdk_texture_get_width(self->texture);
	th = gdk_texture_get_height(self->texture);
	if (tw <= 0 || th <= 0)
		return;
	scale = MIN(width / tw, height / th);
	gtk_snapshot_append_scaled_texture(GTK_SNAPSHOT(snapshot), self->texture, GSK_SCALING_FILTER_LINEAR,
	                                   &GRAPHENE_RECT_INIT((width - tw * scale) / 2, (height - th * scale) / 2,
	                                                       tw * scale, th * scale));
}

static double
paintable_ratio(
	GdkPaintable *paintable
){
	LatticeVideoPaintable *self = LATTICE_VIDEO_PAINTABLE(paintable);

	if (self->texture == NULL || gdk_texture_get_height(self->texture) == 0)
		return 16.0 / 9.0;
	return (double)gdk_texture_get_width(self->texture) / gdk_texture_get_height(self->texture);
}

static void
lattice_video_paintable_iface_init(
	GdkPaintableInterface *iface
){
	iface->snapshot = paintable_snapshot;
	iface->get_intrinsic_aspect_ratio = paintable_ratio;
}

#ifdef LATTICE_HAVE_GST
/* a new frame: drawn on the next paint (only GStreamer makes frames) */
static void
paintable_set_texture(
	LatticeVideoPaintable *self,
	GdkTexture            *texture
){
	gboolean resized = self->texture == NULL || texture == NULL ||
	                   gdk_texture_get_width(self->texture) != gdk_texture_get_width(texture) ||
	                   gdk_texture_get_height(self->texture) != gdk_texture_get_height(texture);

	g_set_object(&self->texture, texture);
	if (resized)
		gdk_paintable_invalidate_size(GDK_PAINTABLE(self));
	gdk_paintable_invalidate_contents(GDK_PAINTABLE(self));
}
#endif /* LATTICE_HAVE_GST */

/* ── the playback ────────────────────────────────────────────────────── */

typedef struct _Playback Playback;
typedef struct _VideoSession VideoSession;

static void session_changed(VideoSession *s);

#ifdef LATTICE_HAVE_GST

/*
 * Playback:
 * One pipeline playing one format.  The control thread owns the pipeline
 * (it is built, changed and torn down there); the main loop owns
 * everything else.  Reference counted: the control jobs, the idle
 * callbacks and the session each hold one.
 */
struct _Playback
{
	gatomicrefcount         ref;
	VideoSession           *session;    /* main loop; NULL once stopped */
	LatticeVideoPaintable  *paintable;
	gchar                  *video_uri;
	gchar                  *audio_uri;
	GStrv                   headers;
	gchar                  *proxy;
	GBytes                 *bytes;      /* an uploaded file, played from memory (or NULL) */
	GPtrArray              *removed;    /* a branch the file does not feed, out of the pipeline
	                                     * (kept alive: the control thread may still name it) */
	gdouble                 volume;     /* 0..1 */
	gboolean                muted;

	/* control thread */
	GstElement             *pipeline;
	GstElement             *volume_el;
	GstElement             *video_in;   /* the video branch's first element */
	GstElement             *audio_in;   /* the audio branch's first element */
	gint                    video_linked; /* atomic */
	gint                    audio_linked; /* atomic */

	GstElement             *audio_sink; /* where the sound's position is asked */

	/* frames: streaming thread -> main loop */
	GMutex                  lock;
	GstSample              *latest;
	gboolean                frame_pending;
	gint64                  frame_time; /* the newest frame's stream time, ns (-1 none) */

	/* main loop */
	guint                   bus_watch;
	guint                   poll_id;
	gboolean                playing;    /* wanted */
	gboolean                buffering;
	gboolean                ended;
	gboolean                prerolled;
	gint64                  position;   /* ns */
	gint64                  duration;   /* ns, 0 unknown */
	gint64                  sound;      /* the audio sink's position, ns (-1 none) */
	gint64                  pending_seek; /* ns, -1 none */
	gint                    seek_serial;  /* atomic: the newest seek asked for */
	gboolean                seeking;      /* main loop: a jump under way (the slider keeps its target) */
	gchar                  *error;
	gboolean                stopped;
	GHashTable             *levels;     /* main loop: element -> buffering percent */
	GCancellable           *cancel;     /* the chunked reads, cancelled at the stop */
};

static Playback *
playback_ref(
	Playback *pb
){
	g_atomic_ref_count_inc(&pb->ref);
	return pb;
}

static void
playback_unref(
	gpointer data
){
	Playback *pb = data;

	if (!g_atomic_ref_count_dec(&pb->ref))
		return;
	g_clear_object(&pb->paintable);
	g_free(pb->video_uri);
	g_free(pb->audio_uri);
	g_strfreev(pb->headers);
	g_free(pb->proxy);
	g_clear_pointer(&pb->bytes, g_bytes_unref);
	g_clear_pointer(&pb->removed, g_ptr_array_unref);
	g_free(pb->error);
	g_clear_pointer(&pb->levels, g_hash_table_unref);
	g_clear_object(&pb->cancel);
	if (pb->latest != NULL)
		gst_sample_unref(pb->latest);
	g_mutex_clear(&pb->lock);
	/* the pipeline went with the teardown job */
	g_free(pb);
}

/* ── the control thread ──────────────────────────────────────────────── */

typedef enum
{
	JOB_BUILD,
	JOB_STATE,
	JOB_SEEK,
	JOB_VOLUME,
	JOB_QUERY,
	JOB_TEARDOWN
} JobKind;

typedef struct
{
	JobKind   kind;
	Playback *pb;
	GstState  state;
	gint64    position;
	gint      serial;    /* JOB_SEEK: which ask it is */
} Job;

static void job_run(gpointer data, gpointer user_data);

/* one thread for every playback: jobs run in the order pushed */
static GThreadPool *
control(void)
{
	static GThreadPool *pool;

	if (g_once_init_enter_pointer(&pool))
		g_once_init_leave_pointer(&pool, g_thread_pool_new(job_run, NULL, 1, FALSE, NULL));
	return pool;
}

static void
push_job(
	Playback *pb,
	JobKind   kind,
	GstState  state,
	gint64    position
){
	Job *job = g_new0(Job, 1);

	job->kind = kind;
	job->pb = playback_ref(pb);
	job->state = state;
	job->position = position;
	if (kind == JOB_SEEK)
		job->serial = g_atomic_int_add(&pb->seek_serial, 1) + 1;
	g_thread_pool_push(control(), job, NULL);
}

/* a frame from the streaming thread: kept, handed over in an idle */
static gboolean deliver_frame(gpointer data);

/* a decoded frame (streaming thread): the latest one, to the main loop */
static void
take_sample(
	Playback  *pb,
	GstSample *sample
){
	gboolean schedule;

	if (sample == NULL)
		return;
	g_mutex_lock(&pb->lock);
	{
		/* where in the video this frame is (what the picture shows) */
		GstBuffer *buffer = gst_sample_get_buffer(sample);
		const GstSegment *segment = gst_sample_get_segment(sample);

		if (buffer != NULL && segment != NULL && GST_BUFFER_PTS_IS_VALID(buffer) && segment->format == GST_FORMAT_TIME)
			pb->frame_time = (gint64)gst_segment_to_stream_time(segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buffer));
	}
	if (pb->latest != NULL)
		gst_sample_unref(pb->latest);
	pb->latest = sample;
	schedule = !pb->frame_pending;
	pb->frame_pending = TRUE;
	g_mutex_unlock(&pb->lock);
	if (schedule)
		g_idle_add_full(G_PRIORITY_DEFAULT, deliver_frame, playback_ref(pb), playback_unref);
}

static GstFlowReturn
on_new_sample(
	GstAppSink *sink,
	gpointer    user_data
){
	take_sample(user_data, gst_app_sink_pull_sample(sink));
	return GST_FLOW_OK;
}

/* the first frame while paused (after loading, after a seek): shown, so
 * a paused video is a picture, never black */
static GstFlowReturn
on_new_preroll(
	GstAppSink *sink,
	gpointer    user_data
){
	take_sample(user_data, gst_app_sink_pull_preroll(sink));
	return GST_FLOW_OK;
}

/* ── YouTube's streams, read in bounded ranges ───────────────────────── */

#define CHUNK_READ_BYTES (64 * 1024)
#define CHUNK_MAX_PULL   (64 * 1024 * 1024)   /* the most one pull may ask for */

/*
 * Chunked:
 * An appsrc fed from a LatticeVideoStream (bounded range requests: YouTube
 * throttles one open-ended request to about the video's bitrate), in one
 * of two ways:
 *
 * - by time, for a fragmented MP4 with a segment index (YouTube's video
 *   and audio streams), the way a DASH player feeds the demuxer: the
 *   header (ftyp, moov, sidx), then the fragments in order.  A seek (to a
 *   time) gives it the header again and goes straight to the fragment
 *   holding that time.  Pulled instead, the demuxer reaches a time by
 *   reading every fragment's header on the way there: dozens of requests
 *   while the sound has long moved on and the picture stands still.
 * - by bytes, random access, for everything else (WebM, a plain MP4): the
 *   demuxer pulls exactly what it wants where it wants it, and seeks with
 *   its own index.
 *
 * Reads run on GStreamer's streaming threads, never the main loop.  A
 * seek's flush cancels the read under way, so a jump never waits for the
 * network; stopping the playback cancels it too.
 */
typedef struct
{
	LatticeVideoStream *stream;
	GCancellable       *cancel;       /* the playback's (it stops) */
	gulong              cancel_id;
	GMutex              lock;
	GCancellable       *read_cancel;  /* the read under way: a flush cancels it */
	gboolean            by_time;
	GBytes             *init;         /* by time: the header, given again after each jump */
	gboolean            send_init;
	gint64              offset;       /* the next byte to give */
	guint               generation;   /* a seek moves it: a read from before is dropped */
	gint64              size_told;
} Chunked;

static void
chunked_free(
	gpointer data
){
	Chunked *c = data;

	if (c->cancel_id != 0)
		g_cancellable_disconnect(c->cancel, c->cancel_id);
	g_object_unref(c->stream);
	g_object_unref(c->cancel);
	g_clear_object(&c->read_cancel);
	g_clear_pointer(&c->init, g_bytes_unref);
	g_mutex_clear(&c->lock);
	g_free(c);
}

/* the read under way gives up (a flush, a stop) */
static void
chunked_cancel_read(
	Chunked *c
){
	g_mutex_lock(&c->lock);
	if (c->read_cancel != NULL)
		g_cancellable_cancel(c->read_cancel);
	g_mutex_unlock(&c->lock);
}

static void
chunked_on_stop(
	GCancellable *cancellable,
	gpointer      user_data
){
	(void)cancellable;
	chunked_cancel_read(user_data);
}

/* a flush starts (a seek, from either side of the source): the read
 * under way is not waited for */
static GstPadProbeReturn
chunked_on_flush(
	GstPad          *pad,
	GstPadProbeInfo *info,
	gpointer         user_data
){
	(void)pad;
	if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) == GST_EVENT_FLUSH_START)
		chunked_cancel_read(user_data);
	return GST_PAD_PROBE_OK;
}

static void
chunked_need_data(
	GstAppSrc *src,
	guint      length,
	gpointer   user_data
){
	Chunked *c = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GCancellable) cancel = NULL;
	GstBuffer *buffer;
	GstMapInfo map;
	gint64 offset;
	gint64 size;
	guint generation;
	gsize want;
	gsize got = 0;
	gssize n = 0;

	g_mutex_lock(&c->lock);
	if (c->by_time && c->send_init)
	{
		/* by time, after a jump (and at the start): the header first; the
		 * demuxer starts afresh from it */
		buffer = gst_buffer_new_wrapped_bytes(c->init);
		GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DISCONT);
		c->send_init = FALSE;
		gst_app_src_push_buffer(src, buffer);
		g_mutex_unlock(&c->lock);
		return;
	}
	offset = c->offset;
	generation = c->generation;
	g_clear_object(&c->read_cancel);
	c->read_cancel = g_cancellable_new();
	cancel = g_object_ref(c->read_cancel);
	if (g_cancellable_is_cancelled(c->cancel))
		g_cancellable_cancel(cancel);
	g_mutex_unlock(&c->lock);

	/* pulled (by bytes): exactly @length, a short buffer being the end;
	 * pushed (by time): what comes */
	want = !c->by_time && length > 0 ? MIN((gsize)length, (gsize)CHUNK_MAX_PULL) : CHUNK_READ_BYTES;
	buffer = gst_buffer_new_allocate(NULL, want, NULL);
	if (buffer == NULL || !gst_buffer_map(buffer, &map, GST_MAP_WRITE))
	{
		if (buffer != NULL)
			gst_buffer_unref(buffer);
		GST_ELEMENT_ERROR(src, RESOURCE, READ, ("out of memory for %" G_GSIZE_FORMAT " bytes", want), (NULL));
		return;
	}
	while (got < want)
	{
		n = lattice_video_stream_read(c->stream, offset + (gint64)got, map.data + got, want - got, cancel, &error);
		if (n <= 0)
			break;
		got += (gsize)n;
		if (c->by_time)
			break;
	}
	gst_buffer_unmap(buffer, &map);
	if (n < 0)
	{
		gst_buffer_unref(buffer);
		/* cancelled: a seek (it asks again from the new place) or a stop */
		if (!g_cancellable_is_cancelled(cancel))
			GST_ELEMENT_ERROR(src, RESOURCE, READ, ("%s", error != NULL ? error->message : "read failed"), (NULL));
		return;
	}
	if (got == 0)
	{
		gst_buffer_unref(buffer);
		gst_app_src_end_of_stream(src);
		return;
	}
	gst_buffer_set_size(buffer, (gssize)got);
	if (!c->by_time)
	{
		GST_BUFFER_OFFSET(buffer) = (guint64)offset;
		GST_BUFFER_OFFSET_END(buffer) = (guint64)offset + got;
	}
	size = lattice_video_stream_get_size(c->stream);
	g_mutex_lock(&c->lock);
	if (!c->by_time && size > 0 && size != c->size_told)
	{
		c->size_told = size;
		g_object_set(src, "size", size, NULL);
	}
	if (generation == c->generation)
	{
		c->offset = offset + (gint64)got;
		gst_app_src_push_buffer(src, buffer);
	}
	else
		gst_buffer_unref(buffer);  /* read before a seek: not wanted */
	g_mutex_unlock(&c->lock);
}

/* where to go on: by time, @offset is a time (ns): the fragment holding
 * it, after the header; by bytes, a byte */
static gboolean
chunked_seek_data(
	GstAppSrc *src,
	guint64    offset,
	gpointer   user_data
){
	Chunked *c = user_data;

	(void)src;
	g_mutex_lock(&c->lock);
	if (c->by_time)
	{
		gint64 to = offset == GST_CLOCK_TIME_NONE ? 0 : (gint64)MIN(offset, (guint64)G_MAXINT64);
		gint64 at = lattice_video_stream_find_fragment(c->stream, to, NULL);

		c->offset = at >= 0 ? at : 0;
		c->send_init = TRUE;
	}
	else
		c->offset = (gint64)offset;
	c->generation++;
	g_mutex_unlock(&c->lock);
	return TRUE;
}

/*
 * chunked_setup:
 * An appsrc made by uridecodebin for "appsrc://", fed from the real URL.
 * The stream's index is read here (the control thread, as the pipeline
 * starts; the network, never the main loop): with one it goes by time,
 * else by bytes.
 */
static void
chunked_setup(
	Playback    *pb,
	GstElement  *source,
	const gchar *uri
){
	GstAppSrcCallbacks callbacks = { 0 };
	g_autoptr(GstPad) pad = NULL;
	Chunked *c;

	c = g_new0(Chunked, 1);
	c->stream = lattice_video_stream_new(uri, (const gchar * const *)pb->headers, pb->proxy);
	if (c->stream == NULL)
	{
		g_free(c);
		return;
	}
	g_mutex_init(&c->lock);
	c->cancel = g_object_ref(pb->cancel);
	c->by_time = lattice_video_stream_load_index(c->stream, pb->cancel, NULL);
	if (c->by_time)
	{
		gint64 duration = lattice_video_stream_get_duration(c->stream);

		c->init = lattice_video_stream_get_init(c->stream);
		c->send_init = TRUE;
		c->offset = lattice_video_stream_find_fragment(c->stream, 0, NULL);
		g_object_set(source, "stream-type", GST_APP_STREAM_TYPE_SEEKABLE, "format", GST_FORMAT_TIME,
		             "max-bytes", (guint64)(4 * 1024 * 1024), NULL);
		if (duration > 0)
			g_object_set(source, "duration", (guint64)duration, NULL);
	}
	else
	{
		c->size_told = lattice_video_stream_get_size(c->stream);
		g_object_set(source, "stream-type", GST_APP_STREAM_TYPE_RANDOM_ACCESS, "format", GST_FORMAT_BYTES, "size",
		             c->size_told, "max-bytes", (guint64)(4 * 1024 * 1024), NULL);
	}
	callbacks.need_data = chunked_need_data;
	callbacks.seek_data = chunked_seek_data;
	gst_app_src_set_callbacks(GST_APP_SRC(source), &callbacks, c, chunked_free);
	/* a flush (a seek) and a stop cancel the read under way; the probe
	 * goes with the pad, before the appsrc frees @c */
	pad = gst_element_get_static_pad(source, "src");
	if (pad != NULL)
		gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_FLUSH | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM |
		                  GST_PAD_PROBE_TYPE_EVENT_UPSTREAM, chunked_on_flush, c, NULL);
	c->cancel_id = g_cancellable_connect(c->cancel, G_CALLBACK(chunked_on_stop), c, NULL);
}

/* a pad of a decoder: into the video or the audio branch, else nowhere */
static void
on_pad_added(
	GstElement *decoder,
	GstPad     *pad,
	gpointer    user_data
){
	Playback *pb = user_data;
	g_autoptr(GstCaps) caps = gst_pad_get_current_caps(pad);
	const gchar *name;
	GstElement *target = NULL;
	gboolean from_audio_uri = g_object_get_data(G_OBJECT(decoder), "lattice-audio") != NULL;

	if (caps == NULL)
		caps = gst_pad_query_caps(pad, NULL);
	name = gst_structure_get_name(gst_caps_get_structure(caps, 0));
	if (g_str_has_prefix(name, "video/") && !from_audio_uri && pb->video_in != NULL &&
	    g_atomic_int_compare_and_exchange(&pb->video_linked, 0, 1))
		target = pb->video_in;
	else if (g_str_has_prefix(name, "audio/") && pb->audio_in != NULL && (from_audio_uri || pb->audio_uri == NULL) &&
	         g_atomic_int_compare_and_exchange(&pb->audio_linked, 0, 1))
		target = pb->audio_in;
	if (target == NULL)
	{
		/* a stream nobody plays (a second audio track): drained */
		GstElement *sink = gst_element_factory_make("fakesink", NULL);

		gst_bin_add(GST_BIN(pb->pipeline), sink);
		gst_element_sync_state_with_parent(sink);
		target = sink;
	}
	{
		g_autoptr(GstPad) sinkpad = gst_element_get_static_pad(target, "sink");

		if (gst_pad_link(pad, sinkpad) != GST_PAD_LINK_OK)
			g_debug("video: a pad could not be linked");
	}
}

/* the network source: the stream's headers, the proxy */
static void
on_source_setup(
	GstElement *decoder,
	GstElement *source,
	gpointer    user_data
){
	Playback *pb = user_data;
	GObjectClass *klass = G_OBJECT_GET_CLASS(source);
	guint i;

	if (GST_IS_APP_SRC(source))
	{
		const gchar *uri = g_object_get_data(G_OBJECT(decoder), "lattice-uri");

		if (uri != NULL)
			chunked_setup(pb, source, uri);
		return;
	}
	if (g_object_class_find_property(klass, "extra-headers") != NULL && pb->headers != NULL)
	{
		GstStructure *headers = gst_structure_new_empty("extra-headers");

		for (i = 0; pb->headers[i] != NULL; i++)
		{
			g_auto(GStrv) kv = g_strsplit(pb->headers[i], ": ", 2);

			if (kv[0] == NULL || kv[1] == NULL)
				continue;
			if (g_ascii_strcasecmp(kv[0], "User-Agent") == 0 &&
			    g_object_class_find_property(klass, "user-agent") != NULL)
				g_object_set(source, "user-agent", kv[1], NULL);
			else
				gst_structure_set(headers, kv[0], G_TYPE_STRING, kv[1], NULL);
		}
		g_object_set(source, "extra-headers", headers, NULL);
		gst_structure_free(headers);
	}
	if (pb->proxy != NULL && g_object_class_find_property(klass, "proxy") != NULL &&
	    (g_str_has_prefix(pb->proxy, "http://") || g_str_has_prefix(pb->proxy, "https://")))
		g_object_set(source, "proxy", pb->proxy, NULL);
}

/* a test source (the demo): a pattern or a tone, never the network */
static GstElement *
test_source(
	Playback    *pb,
	const gchar *uri,
	gboolean     audio
){
	GstElement *bin = gst_bin_new(NULL);
	GstElement *src;
	GstElement *filter;
	g_autoptr(GstCaps) caps = NULL;
	g_autoptr(GstPad) pad = NULL;

	(void)pb;
	if (audio)
	{
		src = gst_element_factory_make("audiotestsrc", NULL);
		g_object_set(src, "wave", 0, "freq", 330.0, "volume", 0.05, "num-buffers", 90 * 44100 / 1024, NULL);
		gst_bin_add(GST_BIN(bin), src);
		pad = gst_element_get_static_pad(src, "src");
	}
	else
	{
		const gchar *h = strstr(uri, "height=");
		gint height = h != NULL ? CLAMP(atoi(h + 7), 144, 2160) : 720;

		src = gst_element_factory_make("videotestsrc", NULL);
		g_object_set(src, "pattern", 0, "num-buffers", 90 * 30, NULL);
		filter = gst_element_factory_make("capsfilter", NULL);
		caps = gst_caps_new_simple("video/x-raw", "width", G_TYPE_INT, height * 16 / 9, "height", G_TYPE_INT, height,
		                           "framerate", GST_TYPE_FRACTION, 30, 1, NULL);
		g_object_set(filter, "caps", caps, NULL);
		gst_bin_add_many(GST_BIN(bin), src, filter, NULL);
		gst_element_link(src, filter);
		pad = gst_element_get_static_pad(filter, "src");
	}
	gst_element_add_pad(bin, gst_ghost_pad_new("src", pad));
	return bin;
}

/* a decoder for @uri (a test source for the demo's scheme) */
static GstElement *
source_for(
	Playback    *pb,
	const gchar *uri,
	gboolean     audio
){
	GstElement *dec;

	if (g_str_has_prefix(uri, LATTICE_VIDEO_TEST_SCHEME "://"))
		return test_source(pb, uri, audio);
	dec = gst_element_factory_make("uridecodebin", NULL);
	if (dec == NULL)
		return NULL;
	if (lattice_video_uri_wants_chunks(uri))
	{
		/* uridecodebin makes an appsrc, chunked_setup() feeds it */
		g_object_set_data_full(G_OBJECT(dec), "lattice-uri", g_strdup(uri), g_free);
		g_object_set(dec, "uri", "appsrc://", NULL);
	}
	else
		g_object_set(dec, "uri", uri, "use-buffering", TRUE, NULL);
	if (audio)
		g_object_set_data(G_OBJECT(dec), "lattice-audio", GINT_TO_POINTER(1));
	g_signal_connect(dec, "pad-added", G_CALLBACK(on_pad_added), pb);
	g_signal_connect(dec, "source-setup", G_CALLBACK(on_source_setup), pb);
	return dec;
}

/*
 * remove_branch:
 *
 * The elements from @first down to its sink leave the pipeline, stopped.
 * The pipeline does not wait for a sink nothing feeds, and a seek is not
 * refused because it cannot travel up a branch with no source.  Each
 * element stays referenced in pb->removed until the playback goes: the
 * control thread may still set the volume or ask a removed sink for its
 * position (which then fails, as with no sound at all).
 */
static void
remove_branch(
	Playback   *pb,
	GstElement *first
){
	GstElement *element = gst_object_ref(first);

	if (pb->removed == NULL)
		pb->removed = g_ptr_array_new_with_free_func(gst_object_unref);
	while (element != NULL)
	{
		g_autoptr(GstPad) out = gst_element_get_static_pad(element, "src");
		g_autoptr(GstPad) peer = out != NULL ? gst_pad_get_peer(out) : NULL;
		GstElement *next = peer != NULL ? gst_pad_get_parent_element(peer) : NULL;

		gst_element_set_locked_state(element, TRUE);
		gst_element_set_state(element, GST_STATE_NULL);
		gst_bin_remove(GST_BIN(pb->pipeline), element);
		g_ptr_array_add(pb->removed, element);   /* our reference */
		element = next;
	}
}

/*
 * on_memory_no_more_pads:
 *
 * The file's streams are all known: a branch nothing feeds (a video with
 * no sound, a file with no picture) leaves the pipeline.
 */
static void
on_memory_no_more_pads(
	GstElement *decoder,
	gpointer    user_data
){
	Playback *pb = user_data;

	(void)decoder;
	if (pb->video_in != NULL && g_atomic_int_compare_and_exchange(&pb->video_linked, 0, 1))
		remove_branch(pb, pb->video_in);
	if (pb->audio_in != NULL && g_atomic_int_compare_and_exchange(&pb->audio_linked, 0, 1))
		remove_branch(pb, pb->audio_in);
}

/*
 * memory_source:
 *
 * An uploaded file from memory: giostreamsrc over a GMemoryInputStream
 * (seekable, so the position slider works) into a decodebin whose pads
 * go where uridecodebin's do (on_pad_added).  Nothing touches the disk.
 */
static gboolean
memory_source(
	Playback  *pb,
	gchar    **why
){
	GstElement *src = gst_element_factory_make("giostreamsrc", NULL);
	GstElement *dec = gst_element_factory_make("decodebin", NULL);
	g_autoptr(GInputStream) input = NULL;

	if (src == NULL || dec == NULL)
	{
		if (src != NULL)
			gst_object_unref(src);
		if (dec != NULL)
			gst_object_unref(dec);
		*why = g_strdup("GStreamer's giostreamsrc or decodebin is missing (gstreamer1-plugins-base)");
		return FALSE;
	}
	input = g_memory_input_stream_new_from_bytes(pb->bytes);
	g_object_set(src, "stream", input, NULL);
	g_signal_connect(dec, "pad-added", G_CALLBACK(on_pad_added), pb);
	g_signal_connect(dec, "no-more-pads", G_CALLBACK(on_memory_no_more_pads), pb);
	gst_bin_add_many(GST_BIN(pb->pipeline), src, dec, NULL);
	if (!gst_element_link(src, dec))
	{
		*why = g_strdup("the video could not be opened");
		return FALSE;
	}
	return TRUE;
}

/* the control thread: the pipeline, built */
static gboolean
build(
	Playback  *pb,
	gchar    **why
){
	GstElement *convert;
	GstElement *scale;
	GstElement *filter;
	GstElement *sink;
	GstElement *aconv;
	GstElement *resample;
	GstElement *asink;
	GstElement *src;
	g_autoptr(GstCaps) caps = NULL;
	GstAppSinkCallbacks callbacks = { 0 };

	if (!gst_is_initialized())
		gst_init(NULL, NULL);
	pb->pipeline = gst_pipeline_new("lattice-video");
	if (pb->video_uri != NULL || pb->bytes != NULL)
	{
		pb->video_in = gst_element_factory_make("queue", NULL);
		convert = gst_element_factory_make("videoconvert", NULL);
		scale = gst_element_factory_make("videoscale", NULL);
		filter = gst_element_factory_make("capsfilter", NULL);
		sink = gst_element_factory_make("appsink", NULL);
		if (pb->video_in == NULL || convert == NULL || scale == NULL || filter == NULL || sink == NULL)
		{
			*why = g_strdup("GStreamer's video elements are missing (gstreamer1-plugins-base)");
			return FALSE;
		}
		caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "RGBA", "pixel-aspect-ratio",
		                           GST_TYPE_FRACTION, 1, 1, NULL);
		/* a stranger's file: frames larger than VIDEO_MAX_SIDE on a side
		 * are scaled down (keeping their shape) before they become RGBA
		 * textures; a link's streams are yt-dlp's chosen quality */
		if (pb->bytes != NULL)
			gst_caps_set_simple(caps, "width", GST_TYPE_INT_RANGE, 1, VIDEO_MAX_SIDE, "height", GST_TYPE_INT_RANGE, 1,
			                    VIDEO_MAX_SIDE, NULL);
		g_object_set(filter, "caps", caps, NULL);
		/* like a video sink: a frame later than 20 ms is dropped and the
		 * decoder told (QoS), so a slow decode (1440p after a jump) skips
		 * frames to catch up with the sound instead of falling behind it */
		g_object_set(sink, "sync", TRUE, "max-buffers", 2, "drop", TRUE, "qos", TRUE, "max-lateness",
		             (gint64)(20 * GST_MSECOND), NULL);
		/* conversion to RGBA on every core (0: as many threads as CPUs) */
		g_object_set(convert, "n-threads", 0, NULL);
		g_object_set(scale, "n-threads", 0, NULL);
		callbacks.new_sample = on_new_sample;
		callbacks.new_preroll = on_new_preroll;
		gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, playback_ref(pb), playback_unref);
		gst_bin_add_many(GST_BIN(pb->pipeline), pb->video_in, convert, scale, filter, sink, NULL);
		gst_element_link_many(pb->video_in, convert, scale, filter, sink, NULL);
	}
	pb->audio_in = gst_element_factory_make("queue", NULL);
	aconv = gst_element_factory_make("audioconvert", NULL);
	resample = gst_element_factory_make("audioresample", NULL);
	pb->volume_el = gst_element_factory_make("volume", NULL);
	asink = gst_element_factory_make("autoaudiosink", NULL);
	pb->audio_sink = asink;
	if (pb->audio_in == NULL || aconv == NULL || resample == NULL || pb->volume_el == NULL || asink == NULL)
	{
		*why = g_strdup("GStreamer's audio elements are missing (gstreamer1-plugins-base, -good)");
		return FALSE;
	}
	g_object_set(pb->volume_el, "volume", pb->volume, "mute", pb->muted, NULL);
	gst_bin_add_many(GST_BIN(pb->pipeline), pb->audio_in, aconv, resample, pb->volume_el, asink, NULL);
	gst_element_link_many(pb->audio_in, aconv, resample, pb->volume_el, asink, NULL);

	/* the sources: an uploaded file from memory, one stream with both,
	 * or a video and an audio stream */
	if (pb->bytes != NULL && !memory_source(pb, why))
		return FALSE;
	if (pb->video_uri != NULL)
	{
		src = source_for(pb, pb->video_uri, FALSE);
		if (src == NULL)
		{
			*why = g_strdup("GStreamer's uridecodebin is missing (gstreamer1-plugins-base)");
			return FALSE;
		}
		gst_bin_add(GST_BIN(pb->pipeline), src);
		if (g_str_has_prefix(pb->video_uri, LATTICE_VIDEO_TEST_SCHEME "://"))
		{
			g_autoptr(GstPad) out = gst_element_get_static_pad(src, "src");
			g_autoptr(GstPad) in = gst_element_get_static_pad(pb->video_in, "sink");

			gst_pad_link(out, in);
			g_atomic_int_set(&pb->video_linked, 1);
		}
	}
	if (pb->audio_uri != NULL)
	{
		src = source_for(pb, pb->audio_uri, TRUE);
		if (src == NULL)
		{
			*why = g_strdup("GStreamer's uridecodebin is missing (gstreamer1-plugins-base)");
			return FALSE;
		}
		gst_bin_add(GST_BIN(pb->pipeline), src);
		if (g_str_has_prefix(pb->audio_uri, LATTICE_VIDEO_TEST_SCHEME "://"))
		{
			g_autoptr(GstPad) out = gst_element_get_static_pad(src, "src");
			g_autoptr(GstPad) in = gst_element_get_static_pad(pb->audio_in, "sink");

			gst_pad_link(out, in);
			g_atomic_int_set(&pb->audio_linked, 1);
		}
	}
	else if ((pb->video_uri == NULL && pb->bytes == NULL) ||
	         (pb->video_uri != NULL && g_str_has_prefix(pb->video_uri, LATTICE_VIDEO_TEST_SCHEME "://")))
	{
		/* nothing feeds the audio branch: take it out */
		gst_bin_remove_many(GST_BIN(pb->pipeline), pb->audio_in, aconv, resample, pb->volume_el, asink, NULL);
		pb->audio_in = NULL;
		pb->audio_sink = NULL;
		pb->volume_el = NULL;
	}
	return TRUE;
}

static gboolean on_built(gpointer data);

typedef struct
{
	Playback *pb;
	gint64    position;
	gint64    duration;
	gint64    sound;     /* the audio sink's position, ns (-1 none) */
	gchar    *error;
} Answer;

static void
answer_free(
	gpointer data
){
	Answer *a = data;

	playback_unref(a->pb);
	g_free(a->error);
	g_free(a);
}

static gboolean on_queried(gpointer data);

static void
job_run(
	gpointer data,
	gpointer user_data
){
	Job *job = data;
	Playback *pb = job->pb;

	(void)user_data;
	switch (job->kind)
	{
	case JOB_BUILD:
	{
		Answer *a = g_new0(Answer, 1);

		a->pb = playback_ref(pb);
		if (!build(pb, &a->error))
			g_clear_object(&pb->pipeline);
		else
			gst_element_set_state(pb->pipeline, GST_STATE_PAUSED);
		g_idle_add_full(G_PRIORITY_DEFAULT, on_built, a, answer_free);
		break;
	}
	case JOB_STATE:
		if (pb->pipeline != NULL)
			gst_element_set_state(pb->pipeline, job->state);
		break;
	case JOB_SEEK:
		/* a slider dragged asks many times: only the newest jump is made
		 * (each one waits for the network), the ones before it are dropped */
		/* accurate, not to a key frame: every stream starts exactly at the
		 * time asked (a video and an audio stream are separate files with
		 * key frames in different places; snapped, their timelines would
		 * differ by the gap and the picture trail the sound) */
		if (pb->pipeline != NULL && job->serial == g_atomic_int_get(&pb->seek_serial))
			gst_element_seek_simple(pb->pipeline, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
			                        MAX(job->position, 0));
		break;
	case JOB_VOLUME:
		if (pb->volume_el != NULL)
			g_object_set(pb->volume_el, "volume", pb->volume, "mute", pb->muted, NULL);
		break;
	case JOB_QUERY:
		if (pb->pipeline != NULL)
		{
			Answer *a = g_new0(Answer, 1);
			gint64 v = 0;

			a->pb = playback_ref(pb);
			a->position = gst_element_query_position(pb->pipeline, GST_FORMAT_TIME, &v) ? v : -1;
			a->duration = gst_element_query_duration(pb->pipeline, GST_FORMAT_TIME, &v) ? v : -1;
			a->sound = pb->audio_sink != NULL && gst_element_query_position(pb->audio_sink, GST_FORMAT_TIME, &v) ? v : -1;
			g_idle_add_full(G_PRIORITY_DEFAULT, on_queried, a, answer_free);
		}
		break;
	case JOB_TEARDOWN:
		g_cancellable_cancel(pb->cancel);
		if (pb->pipeline != NULL)
		{
			gst_element_set_state(pb->pipeline, GST_STATE_NULL);
			gst_object_unref(pb->pipeline);
			pb->pipeline = NULL;
		}
		break;
	}
	playback_unref(pb);
	g_free(job);
}

/* ── the main loop's side ────────────────────────────────────────────── */

static void
frame_unmap(
	gpointer data
){
	GstVideoFrame *frame = data;
	GstBuffer *buffer = frame->buffer;

	gst_video_frame_unmap(frame);
	(void)buffer;
	g_free(frame);
}

static gboolean
deliver_frame(
	gpointer data
){
	Playback *pb = data;
	GstSample *sample;
	GstVideoInfo vinfo;
	GstVideoFrame *frame;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GdkTexture) texture = NULL;

	g_mutex_lock(&pb->lock);
	sample = g_steal_pointer(&pb->latest);
	pb->frame_pending = FALSE;
	g_mutex_unlock(&pb->lock);
	if (sample == NULL || pb->stopped)
	{
		if (sample != NULL)
			gst_sample_unref(sample);
		return G_SOURCE_REMOVE;
	}
	frame = g_new0(GstVideoFrame, 1);
	if (!gst_video_info_from_caps(&vinfo, gst_sample_get_caps(sample)) ||
	    !gst_video_frame_map(frame, &vinfo, gst_sample_get_buffer(sample), GST_MAP_READ))
	{
		g_free(frame);
		gst_sample_unref(sample);
		return G_SOURCE_REMOVE;
	}
	/* the texture wraps the mapped frame; it is unmapped when GTK lets go */
	bytes = g_bytes_new_with_free_func(GST_VIDEO_FRAME_PLANE_DATA(frame, 0),
	                                   (gsize)GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0) * GST_VIDEO_FRAME_HEIGHT(frame),
	                                   frame_unmap, frame);
	texture = gdk_memory_texture_new(GST_VIDEO_FRAME_WIDTH(frame), GST_VIDEO_FRAME_HEIGHT(frame),
	                                 GDK_MEMORY_R8G8B8A8, bytes, (gsize)GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0));
	gst_sample_unref(sample);  /* the frame keeps its buffer */
	paintable_set_texture(pb->paintable, texture);
	return G_SOURCE_REMOVE;
}

static void
playback_notify(
	Playback *pb
){
	if (pb->session != NULL)
		session_changed(pb->session);
}

static gboolean
on_queried(
	gpointer data
){
	Answer *a = data;
	Playback *pb = a->pb;

	if (pb->stopped)
		return G_SOURCE_REMOVE;
	/* while a jump is under way the pipeline still reports where it was:
	 * the slider stays at the target until the jump lands */
	if (a->position >= 0 && !pb->seeking)
		pb->position = a->position;
	if (a->duration > 0)
		pb->duration = a->duration;
	pb->sound = a->sound;
	playback_notify(pb);
	return G_SOURCE_REMOVE;
}

static gboolean
on_poll(
	gpointer data
){
	Playback *pb = data;

	if (pb->playing && !pb->stopped)
		push_job(pb, JOB_QUERY, GST_STATE_VOID_PENDING, 0);
	return G_SOURCE_CONTINUE;
}

static void
playback_fail(
	Playback    *pb,
	const gchar *why
){
	g_free(pb->error);
	pb->error = g_strdup(why);
	pb->playing = FALSE;
	push_job(pb, JOB_STATE, GST_STATE_NULL, 0);
	playback_notify(pb);
}

static gboolean
on_bus(
	GstBus     *bus,
	GstMessage *message,
	gpointer    data
){
	Playback *pb = data;

	(void)bus;
	if (pb->stopped)
		return G_SOURCE_REMOVE;
	switch (GST_MESSAGE_TYPE(message))
	{
	case GST_MESSAGE_ERROR:
	{
		g_autoptr(GError) error = NULL;

		g_autofree gchar *debug = NULL;
		g_autofree gchar *why = NULL;

		gst_message_parse_error(message, &error, &debug);
		g_warning("video: %s (%s)", error != NULL ? error->message : "error", debug != NULL ? debug : "");
		if (error != NULL && error->domain == GST_STREAM_ERROR &&
		    (error->code == GST_STREAM_ERROR_CODEC_NOT_FOUND || error->code == GST_STREAM_ERROR_TYPE_NOT_FOUND))
			why = g_strdup("this video's format cannot be decoded here (install gstreamer1-plugin-libav, or "
			               "pick another quality)");
		else
			why = g_strdup_printf("the video could not be played: %s",
			                      error != NULL ? error->message : "GStreamer stopped");
		playback_fail(pb, why);
		break;
	}
	case GST_MESSAGE_EOS:
		pb->playing = FALSE;
		pb->ended = TRUE;
		if (pb->duration > 0)
			pb->position = pb->duration;
		push_job(pb, JOB_STATE, GST_STATE_PAUSED, 0);
		playback_notify(pb);
		break;
	case GST_MESSAGE_BUFFERING:
	{
		gint percent = 100;
		gboolean was = pb->buffering;
		GHashTableIter it;
		gpointer level;

		/* each network stream (a video and an audio one) reports its
		 * own fill: the video waits while any of them is short */
		gst_message_parse_buffering(message, &percent);
		g_hash_table_replace(pb->levels, gst_object_ref(GST_MESSAGE_SRC(message)), GINT_TO_POINTER(percent));
		pb->buffering = FALSE;
		g_hash_table_iter_init(&it, pb->levels);
		while (g_hash_table_iter_next(&it, NULL, &level))
			pb->buffering |= GPOINTER_TO_INT(level) < 100;
		if (pb->playing && was != pb->buffering)
			push_job(pb, JOB_STATE, pb->buffering ? GST_STATE_PAUSED : GST_STATE_PLAYING, 0);
		if (was != pb->buffering)
			playback_notify(pb);
		break;
	}
	case GST_MESSAGE_ASYNC_DONE:
		/* a flushing jump has landed (or the first frame is in) */
		pb->seeking = FALSE;
		if (!pb->prerolled)
		{
			pb->prerolled = TRUE;
			if (pb->pending_seek > 0)
				push_job(pb, JOB_SEEK, GST_STATE_VOID_PENDING, pb->pending_seek);
			pb->pending_seek = -1;
			if (pb->playing && !pb->buffering)
				push_job(pb, JOB_STATE, GST_STATE_PLAYING, 0);
		}
		push_job(pb, JOB_QUERY, GST_STATE_VOID_PENDING, 0);
		break;
	case GST_MESSAGE_DURATION_CHANGED:
		push_job(pb, JOB_QUERY, GST_STATE_VOID_PENDING, 0);
		break;
	default:
		break;
	}
	return G_SOURCE_CONTINUE;
}

static gboolean
on_built(
	gpointer data
){
	Answer *a = data;
	Playback *pb = a->pb;
	g_autoptr(GstBus) bus = NULL;

	if (pb->stopped)
		return G_SOURCE_REMOVE;
	if (a->error != NULL)
	{
		playback_fail(pb, a->error);
		return G_SOURCE_REMOVE;
	}
	bus = gst_element_get_bus(pb->pipeline);
	pb->bus_watch = gst_bus_add_watch_full(bus, G_PRIORITY_DEFAULT, on_bus, playback_ref(pb), playback_unref);
	pb->poll_id = g_timeout_add_full(G_PRIORITY_DEFAULT, POLL_MS, on_poll, playback_ref(pb), playback_unref);
	return G_SOURCE_REMOVE;
}

/*
 * playback_new:
 *
 * A pipeline for @format (a link's stream) or @bytes (an uploaded file,
 * played from memory), built on the control thread; it plays once it has
 * prerolled (at @start ns), unless @play is FALSE.
 */
static Playback *
playback_new(
	VideoSession          *session,
	LatticeVideoPaintable *paintable,
	LatticeVideoFormat    *format,
	GBytes                *bytes,
	gdouble                volume,
	gboolean               muted,
	const gchar           *proxy,
	gint64                 start,
	gboolean               play
){
	Playback *pb = g_new0(Playback, 1);

	g_atomic_ref_count_init(&pb->ref);
	g_mutex_init(&pb->lock);
	pb->session = session;
	/* the session's picture: a new quality draws where the old one did,
	 * so no widget is rebuilt (and the last frame stays until the next) */
	pb->paintable = g_object_ref(paintable);
	pb->levels = g_hash_table_new_full(g_direct_hash, g_direct_equal, gst_object_unref, NULL);
	pb->frame_time = -1;
	pb->sound = -1;
	pb->cancel = g_cancellable_new();
	if (format != NULL)
	{
		pb->video_uri = g_strdup(lattice_video_format_get_video_uri(format));
		pb->audio_uri = g_strdup(lattice_video_format_get_audio_uri(format));
		pb->headers = lattice_video_format_get_headers(format);
	}
	pb->bytes = bytes != NULL ? g_bytes_ref(bytes) : NULL;
	pb->proxy = g_strdup(proxy);
	pb->volume = volume;
	pb->muted = muted;
	pb->pending_seek = start > 0 ? start : -1;
	pb->position = start > 0 ? start : 0;
	pb->playing = play;
	push_job(pb, JOB_BUILD, GST_STATE_VOID_PENDING, 0);
	return pb;
}

/* the pipeline goes (on the control thread); nothing calls back after */
static void
playback_stop(
	Playback *pb
){
	if (pb == NULL || pb->stopped)
		return;
	pb->stopped = TRUE;
	pb->session = NULL;
	g_cancellable_cancel(pb->cancel);  /* a read under way gives up now */
	g_clear_handle_id(&pb->bus_watch, g_source_remove);
	g_clear_handle_id(&pb->poll_id, g_source_remove);
	push_job(pb, JOB_TEARDOWN, GST_STATE_NULL, 0);
}

static void
playback_set_playing(
	Playback *pb,
	gboolean  play
){
	pb->playing = play;
	if (play && pb->ended)
	{
		pb->ended = FALSE;
		push_job(pb, JOB_SEEK, GST_STATE_VOID_PENDING, 0);
		pb->position = 0;
	}
	if (pb->prerolled && !pb->buffering)
		push_job(pb, JOB_STATE, play ? GST_STATE_PLAYING : GST_STATE_PAUSED, 0);
	playback_notify(pb);
}

static void
playback_seek(
	Playback *pb,
	gint64    position
){
	if (pb->duration > 0)
		position = CLAMP(position, 0, pb->duration);
	pb->position = MAX(position, 0);
	pb->ended = FALSE;
	if (pb->prerolled)
	{
		pb->seeking = TRUE;
		push_job(pb, JOB_SEEK, GST_STATE_VOID_PENDING, pb->position);
	}
	else
		pb->pending_seek = pb->position;
}

static void
playback_set_volume(
	Playback *pb,
	gdouble   volume,
	gboolean  muted
){
	pb->volume = CLAMP(volume, 0.0, 1.0);
	pb->muted = muted;
	push_job(pb, JOB_VOLUME, GST_STATE_VOID_PENDING, 0);
}

#else /* !LATTICE_HAVE_GST */

struct _Playback
{
	LatticeVideoPaintable *paintable;
	gboolean               playing;
	gboolean               buffering;
	gboolean               ended;
	gboolean               prerolled;
	gint64                 position;
	gint64                 duration;
	gchar                 *error;
};

#endif /* LATTICE_HAVE_GST */

/* ── sessions: a video's state, whatever row shows it ────────────────── */

typedef enum
{
	SESSION_IDLE,
	SESSION_RESOLVING,
	SESSION_READY,
	SESSION_FAILED,
	SESSION_NO_VIDEO    /* the post has none (a text post on X) */
} SessionState;

typedef enum
{
	WHERE_NONE,
	WHERE_INLINE,
	WHERE_POPOUT,
	WHERE_FULLSCREEN
} Where;

struct _VideoSession
{
	gint                ref;
	LatticeGtkBackend  *backend;
	gchar              *key;
	gchar              *url;
	gchar              *site;
	gboolean            encrypted_room;
	SessionState        state;
	LatticeVideoInfo   *info;
	LatticeVideoPaintable *paintable; /* the picture every playback draws into */
	LatticeVideoFormat *format;
	gchar              *error;
	GdkTexture         *thumbnail;
	gboolean            thumbnail_asked;
	GCancellable       *cancellable;
	Playback           *playback;
	Where               where;
	Where               before_fullscreen;
	gboolean            play_when_ready;  /* Play pressed before the lookup finished */
	Where               want;             /* where Play goes once ready */
	GtkWidget          *card;             /* weak: the card showing it now */
	GtkWidget          *popout;           /* its window, or NULL */
	GtkWidget          *fullscreen;       /* its fullscreen window, or NULL */
	GPtrArray          *controls;         /* Controls*, the bars showing it */
	/* an uploaded file (m.video) instead of a link */
	gboolean            upload;
	LatticeTimelineItem *item;            /* the message (Download saves its file) */
	gchar              *filename;
	GBytes             *bytes;            /* the file, downloaded and decrypted (memory only) */
	gdouble             aspect;           /* width / height, as the event says (16:9 unknown) */
	guint               click_id;         /* a click on the picture, waiting to see if a second comes */
};

typedef struct
{
	VideoSession *session;
	GtkWidget    *root;      /* weak */
	GtkWidget    *play;
	GtkWidget    *scale;
	GtkWidget    *time;
	GtkWidget    *volume;
	GtkWidget    *volume_button;
	GtkWidget    *quality;
	GtkWidget    *spinner;
	gboolean      updating;  /* values set by lattice, not the user */
	gint64        moved_at;  /* when the user last moved the position slider (monotonic us) */
} Controls;

/* how long after the user moves the position slider lattice leaves it
 * alone (a drag is not fought by the position updates) */
#define SLIDER_HANDS_OFF_US (G_USEC_PER_SEC / 2)

static void card_fill(VideoSession *s);

static VideoSession *
session_ref(
	VideoSession *s
){
	s->ref++;
	return s;
}

static void
session_unref(
	gpointer data
){
	VideoSession *s = data;

	if (--s->ref > 0)
		return;
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL)
	{
		playback_stop(s->playback);
		playback_unref(s->playback);
	}
#endif
	if (s->cancellable != NULL)
		g_cancellable_cancel(s->cancellable);
	g_clear_object(&s->cancellable);
	g_free(s->key);
	g_free(s->url);
	g_free(s->site);
	g_clear_object(&s->info);
	g_clear_object(&s->format);
	g_free(s->error);
	g_clear_object(&s->thumbnail);
	g_clear_object(&s->paintable);
	g_clear_object(&s->item);
	g_free(s->filename);
	g_clear_pointer(&s->bytes, g_bytes_unref);
	g_ptr_array_unref(s->controls);
	g_free(s);
}

static void controls_refresh(Controls *c);

/* the state moved: every bar and the card show it */
static void
session_changed(
	VideoSession *s
){
	guint i;

	for (i = 0; i < s->controls->len; i++)
		controls_refresh(g_ptr_array_index(s->controls, i));
}

/* the session for @url under @event_id (made on first use) */
static VideoSession *
session_for(
	LatticeGtkBackend *self,
	const gchar       *event_id,
	const gchar       *url,
	gboolean           encrypted
){
	g_autofree gchar *key = g_strdup_printf("%s\n%s", event_id != NULL ? event_id : "", url);
	VideoSession *s;

	if (self->video_sessions == NULL)
		self->video_sessions = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, session_unref);
	s = g_hash_table_lookup(self->video_sessions, key);
	if (s != NULL)
		return s;
	s = g_new0(VideoSession, 1);
	s->ref = 1;
	s->backend = self;
	s->key = g_steal_pointer(&key);
	s->url = g_strdup(url);
	s->site = lattice_video_link_site_name(url);
	s->encrypted_room = encrypted;
	s->controls = g_ptr_array_new();
	s->paintable = g_object_new(LATTICE_TYPE_VIDEO_PAINTABLE, NULL);
	s->aspect = (gdouble)VIDEO_CARD_WIDTH / VIDEO_CARD_HEIGHT;
	g_hash_table_insert(self->video_sessions, s->key, s);
	return s;
}

static LatticeConfig *
session_config(
	VideoSession *s
){
	return lattice_app_get_config(s->backend->app);
}

/* ── the external player ─────────────────────────────────────────────── */

static void
on_players_found(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeGtkBackend) self = user_data;
	GListModel *found;

	(void)source;
	found = lattice_external_players_detect_finish(result, NULL);
	if (found != NULL)
	{
		g_clear_object(&self->video_players);
		self->video_players = found;
	}
	/* cards drawn before the players were known get their "Open in"
	 * button now (one not playing: a playing one keeps its bar as it is,
	 * the next it builds has the button) */
	if (self->video_sessions != NULL)
	{
		GHashTableIter it;
		gpointer value;

		g_hash_table_iter_init(&it, self->video_sessions);
		while (g_hash_table_iter_next(&it, NULL, &value))
		{
			VideoSession *s = value;

			if (s->card != NULL && s->playback == NULL)
				card_fill(s);
		}
	}
}

/*
 * lattice_gtk_video_init:
 *
 * Looks for external players (on a worker thread) as the frontend starts.
 */
void
lattice_gtk_video_init(
	LatticeGtkBackend *self
){
	lattice_external_players_detect_async(NULL, on_players_found, g_object_ref(self));
}

/*
 * lattice_gtk_video_player:
 *
 * The external player media.video.external_player picks, or NULL with
 * the reason.
 */
LatticeExternalPlayer *
lattice_gtk_video_player(
	LatticeGtkBackend  *self,
	GError            **error
){
	return lattice_external_players_choose(self->video_players, lattice_app_get_config(self->app), error);
}

/* the external player on a link: a page or the stream it resolved */
static void
open_external(
	VideoSession *s
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeExternalPlayer) player = lattice_gtk_video_player(s->backend, &error);
	const gchar *uri = s->url;
	guint start = 0;

	if (player == NULL)
	{
		lattice_gtk_toast(s->backend, error->message);
		return;
	}
	if (s->upload)
	{
		/* a file: a private copy for the player, wiped when it exits */
#ifdef LATTICE_HAVE_GST
		if (s->playback != NULL && s->playback->playing)
			playback_set_playing(s->playback, FALSE);
#endif
		if (s->bytes != NULL)
			lattice_gtk_player_open_external(s->backend, s->bytes, s->filename);
		return;
	}
	if (!lattice_external_player_get_takes_pages(player))
	{
		/* a stream it can open: the one chosen, else the best with sound */
		if (s->format != NULL && lattice_video_format_get_audio_uri(s->format) == NULL &&
		    lattice_video_format_get_video_uri(s->format) != NULL &&
		    !g_str_has_prefix(lattice_video_format_get_video_uri(s->format), LATTICE_VIDEO_TEST_SCHEME))
			uri = lattice_video_format_get_video_uri(s->format);
		else if (s->info != NULL && lattice_video_info_get_direct_uri(s->info) != NULL)
			uri = lattice_video_info_get_direct_uri(s->info);
	}
#ifdef LATTICE_HAVE_GST
	/* the one in lattice pauses: two players at once is not what you want */
	if (s->playback != NULL && s->playback->playing)
		playback_set_playing(s->playback, FALSE);
#endif
	/* where it starts: where lattice's own player got to, else where the
	 * link says (?t=90), for the players that take a start time */
	if (s->playback != NULL && s->playback->position >= G_GINT64_CONSTANT(1000000000) &&
	    (s->info == NULL || !lattice_video_info_get_is_live(s->info)))
		start = (guint)MIN(s->playback->position / G_GINT64_CONSTANT(1000000000), LATTICE_VIDEO_MAX_START_S);
	else if (s->info != NULL)
		start = lattice_video_info_get_start(s->info);
	else
		start = lattice_video_link_start(s->url);
	if (!lattice_external_player_launch_at(player, uri, start, &error))
		lattice_gtk_toast(s->backend, error->message);
	else
	{
		g_autofree gchar *name = lattice_external_player_describe(player);
		g_autofree gchar *text = g_strdup_printf("Opening in %s", name);

		lattice_gtk_toast(s->backend, text);
	}
}

/* ── where it plays ──────────────────────────────────────────────────── */

static void show_in(VideoSession *s, Where where);
static GtkWidget *controls_new(VideoSession *s, gboolean in_window);

static void
start_playback(
	VideoSession *s,
	gint64        start
){
#ifdef LATTICE_HAVE_GST
	g_autofree gchar *proxy = lattice_config_get_string(session_config(s), "matrix.proxy");
	gdouble volume = lattice_config_get_int(session_config(s), "media.video.volume") / 100.0;
	gboolean muted = FALSE;

	if (s->playback != NULL)
	{
		volume = s->playback->volume;
		muted = s->playback->muted;
		playback_stop(s->playback);
		playback_unref(s->playback);
	}
	s->playback = playback_new(s, s->paintable, s->format, s->bytes, volume, muted, proxy, start, TRUE);
#else
	(void)start;
	g_free(s->error);
	s->error = g_strdup("this build of lattice plays videos only in an external player (GST=0)");
	s->state = SESSION_FAILED;
#endif
}

static GdkPaintable *
session_paintable(
	VideoSession *s
){
	return GDK_PAINTABLE(s->paintable);
}

/* a window's reference to its session, dropped with the window's
 * handler: on close-request and on a destroy alike (leave_fullscreen,
 * session_stop and show_in destroy windows without a close-request) */
static void
session_unref_closure(
	gpointer  data,
	GClosure *closure
){
	(void)closure;
	session_unref(data);
}

/* the window it plays in on its own */
static gboolean
on_popout_close(
	GtkWindow *window,
	gpointer   user_data
){
	VideoSession *s = user_data;

	(void)window;
	s->popout = NULL;
	if (s->where == WHERE_POPOUT)
	{
		/* closed: back in the card, paused */
#ifdef LATTICE_HAVE_GST
		if (s->playback != NULL)
			playback_set_playing(s->playback, FALSE);
#endif
		s->where = WHERE_INLINE;
		card_fill(s);
	}
	return FALSE;
}

/* the window's and fullscreen's keys */
static gboolean on_video_key(GtkEventControllerKey *key, guint keyval, guint code, GdkModifierType mods,
                             gpointer user_data);
static void on_picture_pressed(GtkGestureClick *click, gint n, gdouble x, gdouble y, gpointer user_data);

static GtkWidget *
video_picture(
	VideoSession *s
){
	GtkWidget *picture = gtk_picture_new_for_paintable(session_paintable(s));
	GtkGesture *click = gtk_gesture_click_new();

	gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_CONTAIN);
	gtk_widget_set_hexpand(picture, TRUE);
	gtk_widget_set_vexpand(picture, TRUE);
	gtk_widget_add_css_class(picture, "lattice-video-picture");
	g_signal_connect(click, "pressed", G_CALLBACK(on_picture_pressed), s);
	gtk_widget_add_controller(picture, GTK_EVENT_CONTROLLER(click));
	return picture;
}

static GtkWidget *
video_window(
	VideoSession *s,
	gboolean      fullscreen
){
	GtkWidget *window = gtk_window_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkEventController *key = gtk_event_controller_key_new();
	const gchar *title = s->info != NULL ? lattice_video_info_get_title(s->info) : NULL;

	gtk_window_set_application(GTK_WINDOW(window), GTK_APPLICATION(s->backend->adw_app));
	gtk_window_set_title(GTK_WINDOW(window), title != NULL ? title : s->filename != NULL ? s->filename : s->site);
	gtk_window_set_default_size(GTK_WINDOW(window), 960, 600);
	gtk_widget_add_css_class(window, "lattice-video-window");
	gtk_box_append(GTK_BOX(box), video_picture(s));
	gtk_box_append(GTK_BOX(box), controls_new(s, TRUE));
	gtk_window_set_child(GTK_WINDOW(window), box);
	g_signal_connect(key, "key-pressed", G_CALLBACK(on_video_key), s);
	gtk_widget_add_controller(window, key);
	if (fullscreen)
		gtk_window_fullscreen(GTK_WINDOW(window));
	return window;
}

static void
leave_fullscreen(
	VideoSession *s
){
	GtkWidget *window = g_steal_pointer(&s->fullscreen);

	if (window == NULL)
		return;
	s->where = s->before_fullscreen == WHERE_POPOUT && s->popout != NULL ? WHERE_POPOUT : WHERE_INLINE;
	gtk_window_unfullscreen(GTK_WINDOW(window));
	gtk_window_destroy(GTK_WINDOW(window));
	if (s->where == WHERE_INLINE)
		card_fill(s);
}

static gboolean
on_fullscreen_close(
	GtkWindow *window,
	gpointer   user_data
){
	VideoSession *s = user_data;

	(void)window;
	if (s->fullscreen != NULL)
	{
		s->fullscreen = NULL;
		s->where = s->before_fullscreen == WHERE_POPOUT && s->popout != NULL ? WHERE_POPOUT : WHERE_INLINE;
		if (s->where == WHERE_INLINE)
			card_fill(s);
	}
	return FALSE;
}

/* Where the picture goes: the card, a window of its own, fullscreen. */
static void
show_in(
	VideoSession *s,
	Where         where
){
	/* no window of its own while the app lock is closed */
	if ((where == WHERE_POPOUT || where == WHERE_FULLSCREEN) && lattice_gtk_is_locked(s->backend))
		return;
	switch (where)
	{
	case WHERE_POPOUT:
		if (s->fullscreen != NULL)
			leave_fullscreen(s);
		if (s->popout == NULL)
		{
			s->popout = video_window(s, FALSE);
			g_signal_connect_data(s->popout, "close-request", G_CALLBACK(on_popout_close), session_ref(s),
			                      session_unref_closure, 0);
		}
		s->where = WHERE_POPOUT;
		gtk_window_present(GTK_WINDOW(s->popout));
		card_fill(s);
		break;
	case WHERE_FULLSCREEN:
		if (s->fullscreen != NULL)
		{
			leave_fullscreen(s);
			return;
		}
		s->before_fullscreen = s->where;
		s->fullscreen = video_window(s, TRUE);
		g_signal_connect_data(s->fullscreen, "close-request", G_CALLBACK(on_fullscreen_close), session_ref(s),
		                      session_unref_closure, 0);
		s->where = WHERE_FULLSCREEN;
		gtk_window_present(GTK_WINDOW(s->fullscreen));
		card_fill(s);
		break;
	case WHERE_INLINE:
		if (s->fullscreen != NULL)
			leave_fullscreen(s);
		if (s->popout != NULL)
		{
			GtkWidget *window = g_steal_pointer(&s->popout);

			s->where = WHERE_INLINE;
			gtk_window_destroy(GTK_WINDOW(window));
		}
		s->where = WHERE_INLINE;
		card_fill(s);
		break;
	case WHERE_NONE:
	default:
		break;
	}
}

/* Stop: the pipeline goes, windows close, the card shows Play again. */
static void
session_stop(
	VideoSession *s
){
	if (s->fullscreen != NULL)
	{
		GtkWidget *w = g_steal_pointer(&s->fullscreen);

		gtk_window_destroy(GTK_WINDOW(w));
	}
	if (s->popout != NULL)
	{
		GtkWidget *w = g_steal_pointer(&s->popout);

		gtk_window_destroy(GTK_WINDOW(w));
	}
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL)
	{
		playback_stop(s->playback);
		g_clear_pointer(&s->playback, playback_unref);
	}
#endif
	s->where = WHERE_NONE;
	if (s->upload)
	{
		/* the downloaded file goes with the stop; Play fetches it again */
		g_clear_pointer(&s->bytes, g_bytes_unref);
		if (s->state == SESSION_READY)
			s->state = SESSION_IDLE;
	}
	card_fill(s);
}

/* Play, now that the video is described: where media.video.open says */
static void
play_ready(
	VideoSession *s,
	Where         where
){
	if (s->format == NULL && !s->upload)
	{
		g_autofree gchar *quality = lattice_config_get_string(session_config(s), "media.video.quality");

		s->format = g_object_ref(lattice_video_info_pick_format(s->info, quality));
	}
	/* a link that says where to start (?t=90) starts there; a file, and
	 * a live stream, from the beginning (lattice_video_info_get_start()) */
	if (s->playback == NULL)
		start_playback(s, !s->upload && s->info != NULL
		                  ? (gint64)lattice_video_info_get_start(s->info) * G_GINT64_CONSTANT(1000000000) : 0);
	if (s->state == SESSION_FAILED)
	{
		card_fill(s);
		return;
	}
	show_in(s, where);
}

/* ── looking it up ───────────────────────────────────────────────────── */

static void
on_thumbnail_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	VideoSession *s = user_data;
	g_autoptr(GBytes) rgba = NULL;
	guint w = 0;
	guint h = 0;

	(void)source;
	rgba = lattice_media_decode_image_finish(result, &w, &h, NULL);
	if (rgba != NULL)
	{
		g_clear_object(&s->thumbnail);
		s->thumbnail = gdk_memory_texture_new((gint)w, (gint)h, GDK_MEMORY_R8G8B8A8, rgba, (gsize)w * 4);
		if (s->where == WHERE_NONE)
			card_fill(s);
	}
	session_unref(s);
}

static void
on_thumbnail(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	VideoSession *s = user_data;
	g_autoptr(GBytes) bytes = NULL;

	(void)source;
	bytes = lattice_video_fetch_thumbnail_finish(result, NULL);
	if (bytes == NULL)
	{
		session_unref(s);
		return;
	}
	/* decoded off the UI thread, at the card's size */
	lattice_media_decode_image_async(bytes, VIDEO_CARD_WIDTH * 2, VIDEO_CARD_HEIGHT * 2, NULL, on_thumbnail_decoded,
	                                 s);
}

static void
on_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	VideoSession *s = user_data;
	g_autoptr(GError) error = NULL;
	LatticeVideoInfo *info;

	(void)source;
	info = lattice_video_resolve_finish(result, &error);
	g_clear_object(&s->cancellable);
	if (info == NULL)
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA))
		{
			s->state = SESSION_NO_VIDEO;
			card_fill(s);
		}
		else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			s->state = SESSION_FAILED;
			g_free(s->error);
			s->error = g_strdup(error->message);
			card_fill(s);
		}
		session_unref(s);
		return;
	}
	s->info = info;
	s->state = SESSION_READY;
	if (!s->thumbnail_asked && lattice_video_info_get_thumbnail_url(info) != NULL)
	{
		s->thumbnail_asked = TRUE;
		lattice_video_fetch_thumbnail_async(s->backend->app, info, NULL, on_thumbnail, session_ref(s));
	}
	if (s->play_when_ready)
	{
		s->play_when_ready = FALSE;
		if (s->want == WHERE_NONE)
			open_external(s);
		else
			play_ready(s, s->want);
	}
	else
		card_fill(s);
	session_unref(s);
}

/* an uploaded file is in (decrypted): Play goes on where it was asked to */
static void
on_upload_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	VideoSession *s = user_data;
	g_autoptr(GError) error = NULL;
	GBytes *bytes;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	g_clear_object(&s->cancellable);
	if (bytes == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			s->state = SESSION_FAILED;
			s->play_when_ready = FALSE;
			g_free(s->error);
			s->error = g_strdup(error->message);
			card_fill(s);
		}
		session_unref(s);
		return;
	}
	g_clear_pointer(&s->bytes, g_bytes_unref);
	s->bytes = bytes;
	s->state = SESSION_READY;
	if (s->play_when_ready)
	{
		s->play_when_ready = FALSE;
		if (s->want == WHERE_NONE)
		{
			open_external(s);
			card_fill(s);
		}
		else
			play_ready(s, s->want);
	}
	else
		card_fill(s);
	session_unref(s);
}

static void
resolve(
	VideoSession *s
){
	if (s->state == SESSION_RESOLVING || s->state == SESSION_READY)
		return;
	s->state = SESSION_RESOLVING;
	g_clear_pointer(&s->error, g_free);
	s->cancellable = g_cancellable_new();
	if (s->upload)
	{
		/* the user's click: no media.auto_download_max_mb limit, as for any file opened */
		lattice_app_download_media_async(s->backend->app, s->url, 0, 0, s->cancellable, on_upload_loaded,
		                                 session_ref(s));
		card_fill(s);
		return;
	}
	lattice_video_resolve_async(s->backend->app, s->url, s->cancellable, on_resolved, session_ref(s));
	card_fill(s);
}

/* Play: where it goes (WHERE_NONE: the external player) */
static void
session_play(
	VideoSession *s,
	Where         where
){
	/* players that read the page themselves need no lookup */
	if (where == WHERE_NONE && !s->upload)
	{
		g_autoptr(LatticeExternalPlayer) player = lattice_gtk_video_player(s->backend, NULL);

		if (player != NULL && lattice_external_player_get_takes_pages(player))
		{
			open_external(s);
			return;
		}
	}
	if (s->state != SESSION_READY)
	{
		s->play_when_ready = TRUE;
		s->want = where;
		if (s->state == SESSION_FAILED)
			s->state = SESSION_IDLE;
		if (s->state == SESSION_RESOLVING)
			card_fill(s);  /* already being looked up (for its thumbnail): now busy */
		else
			resolve(s);
		return;
	}
	if (where == WHERE_NONE)
		open_external(s);
	else
		play_ready(s, where);
}

static Where
default_where(
	VideoSession *s
){
	g_autofree gchar *open = lattice_config_get_string(session_config(s), "media.video.open");

	if (g_strcmp0(open, "popout") == 0)
		return WHERE_POPOUT;
	if (g_strcmp0(open, "external") == 0)
		return WHERE_NONE;
	return WHERE_INLINE;
}

/* ── the control bar ─────────────────────────────────────────────────── */

static void
controls_free(
	gpointer data
){
	Controls *c = data;

	g_ptr_array_remove(c->session->controls, c);
	session_unref(c->session);
	g_free(c);
}

static gchar *
time_text(
	gint64 position,
	gint64 duration
){
	g_autofree gchar *p = lattice_video_format_duration(position / G_GINT64_CONSTANT(1000000000));
	g_autofree gchar *d = lattice_video_format_duration(duration / G_GINT64_CONSTANT(1000000000));

	if (*p == '\0')
	{
		g_free(p);
		p = g_strdup("0:00");
	}
	if (*d == '\0')
		return g_steal_pointer(&p);
	return g_strdup_printf("%s / %s", p, d);
}

static void
controls_refresh(
	Controls *c
){
	VideoSession *s = c->session;
	Playback *pb = s->playback;
	gint64 duration;

	if (c->root == NULL || pb == NULL)
		return;
	c->updating = TRUE;
	gtk_button_set_icon_name(GTK_BUTTON(c->play), pb->playing ? "media-playback-pause-symbolic"
	                                                          : "media-playback-start-symbolic");
	gtk_widget_set_tooltip_text(c->play, pb->playing ? "Pause (Space)" : "Play (Space)");
	duration = pb->duration > 0 ? pb->duration
	         : (s->info != NULL ? lattice_video_info_get_duration(s->info) * G_GINT64_CONSTANT(1000000000) : 0);
	gtk_widget_set_sensitive(c->scale, duration > 0);
	if (duration > 0 && g_get_monotonic_time() - c->moved_at > SLIDER_HANDS_OFF_US)
	{
		gtk_range_set_range(GTK_RANGE(c->scale), 0, (gdouble)duration / 1e9);
		gtk_range_set_value(GTK_RANGE(c->scale), (gdouble)pb->position / 1e9);
	}
	{
		g_autofree gchar *t = time_text(pb->position, duration);

		gtk_label_set_text(GTK_LABEL(c->time), t);
	}
	gtk_widget_set_visible(c->spinner, pb->playing && (pb->buffering || !pb->prerolled) && pb->error == NULL);
	if (pb->error != NULL)
		gtk_widget_set_tooltip_text(c->time, pb->error);
	c->updating = FALSE;
}

static void
on_play_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Controls *c = user_data;

	(void)button;
#ifdef LATTICE_HAVE_GST
	if (c->session->playback != NULL)
		playback_set_playing(c->session->playback, !c->session->playback->playing);
#else
	(void)c;
#endif
}

static gboolean
on_scale_changed(
	GtkRange      *range,
	GtkScrollType  scroll,
	gdouble        value,
	gpointer       user_data
){
	Controls *c = user_data;

	(void)range;
	(void)scroll;
#ifdef LATTICE_HAVE_GST
	if (!c->updating && c->session->playback != NULL)
	{
		c->moved_at = g_get_monotonic_time();
		playback_seek(c->session->playback, (gint64)(value * 1e9));
	}
#else
	(void)c;
	(void)value;
#endif
	return FALSE;
}

/* the volume slider: applied now, remembered (media.video.volume) */
static void
on_volume_changed(
	GtkRange *range,
	gpointer  user_data
){
	Controls *c = user_data;
	gint percent = (gint)(gtk_range_get_value(range) + 0.5);
	g_autoptr(GError) error = NULL;

	if (c->updating)
		return;
#ifdef LATTICE_HAVE_GST
	if (c->session->playback != NULL)
		playback_set_volume(c->session->playback, percent / 100.0, FALSE);
#endif
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(c->volume_button),
	                              percent == 0 ? "audio-volume-muted-symbolic"
	                              : percent < 34 ? "audio-volume-low-symbolic"
	                              : percent < 67 ? "audio-volume-medium-symbolic" : "audio-volume-high-symbolic");
	if (lattice_config_get_int(session_config(c->session), "media.video.volume") != percent &&
	    lattice_config_set_int(session_config(c->session), "media.video.volume", percent, &error) &&
	    lattice_config_get_path(session_config(c->session)) != NULL)
		lattice_config_save_in_background(session_config(c->session));
}

/* a quality picked: the same moment, in the new quality */
static void
on_quality_selected(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Controls *c = user_data;
	VideoSession *s = c->session;
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(object));
	g_autoptr(LatticeVideoFormat) format = NULL;
	gint64 at = 0;
	gboolean playing = TRUE;

	(void)pspec;
	if (c->updating || s->info == NULL || i == GTK_INVALID_LIST_POSITION)
		return;
	format = g_list_model_get_item(lattice_video_info_get_formats(s->info), i);
	if (format == NULL || format == s->format)
		return;
	if (s->playback != NULL)
	{
		at = s->playback->position;
		playing = s->playback->playing;
	}
	g_set_object(&s->format, format);
	start_playback(s, at);
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL && !playing)
		s->playback->playing = FALSE;
#else
	(void)playing;
#endif
	/* nothing is rebuilt: this runs inside the drop-down's own click
	 * (its popover still handling the event), and every picture already
	 * shows the session's paintable, which the new stream draws into */
	session_changed(s);
}

/*
 * Later:
 * A change of where the video plays (or its stop) asked for from inside
 * an event of a widget it destroys (a bar button, a key or a double
 * click in the fullscreen or pop-out window): run once the event is
 * handled, never under it.
 */
typedef enum
{
	LATER_SHOW,
	LATER_LEAVE_FULLSCREEN,
	LATER_STOP
} LaterKind;

typedef struct
{
	VideoSession *session;
	LaterKind     kind;
	Where         where;
} Later;

static void session_stop(VideoSession *s);
static void leave_fullscreen(VideoSession *s);

static void
later_free(
	gpointer data
){
	Later *l = data;

	session_unref(l->session);
	g_free(l);
}

static gboolean
later_run(
	gpointer data
){
	Later *l = data;

	switch (l->kind)
	{
	case LATER_SHOW:
		show_in(l->session, l->where);
		break;
	case LATER_LEAVE_FULLSCREEN:
		if (l->session->fullscreen != NULL)
			leave_fullscreen(l->session);
		break;
	case LATER_STOP:
		session_stop(l->session);
		break;
	}
	return G_SOURCE_REMOVE;
}

static void
later(
	VideoSession *s,
	LaterKind     kind,
	Where         where
){
	Later *l = g_new0(Later, 1);

	l->session = session_ref(s);
	l->kind = kind;
	l->where = where;
	g_idle_add_full(G_PRIORITY_DEFAULT, later_run, l, later_free);
}

static void
on_popout_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Controls *c = user_data;

	(void)button;
	later(c->session, LATER_SHOW, c->session->where == WHERE_POPOUT ? WHERE_INLINE : WHERE_POPOUT);
}

static void
on_fullscreen_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	later(((Controls *)user_data)->session, LATER_SHOW, WHERE_FULLSCREEN);
}

static void
on_external_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	open_external(((Controls *)user_data)->session);
}

/* Download: where to, in the minibuffer (C-x C-s's video save) */
static void
on_download_clicked(
	GtkButton *button,
	gpointer   user_data
){
	VideoSession *s = ((Controls *)user_data)->session;

	(void)button;
	if (s->upload)
		lattice_gtk_media_save(s->backend, s->item);
	else if (s->backend->commands != NULL)
		lattice_commands_save_video(s->backend->commands, s->url);
}

static void
on_stop_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	later(((Controls *)user_data)->session, LATER_STOP, WHERE_NONE);
}

static GtkWidget *
icon_button(
	const gchar *icon,
	const gchar *tooltip,
	GCallback    callback,
	Controls    *c
){
	GtkWidget *b = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(b, "flat");
	gtk_widget_set_tooltip_text(b, tooltip);
	gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
	g_signal_connect(b, "clicked", callback, c);
	return b;
}

/* The bar: the position across the whole width; under it play, the
 * time, then volume, quality, pop out, fullscreen, external player,
 * download, stop.  (One row left the position slider no room beside
 * eight buttons in a card.) */
static GtkWidget *
controls_new(
	VideoSession *s,
	gboolean      in_window
){
	Controls *c = g_new0(Controls, 1);
	GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	/* play and the time on the left, the rest on the right; in a narrow
	 * pane the rest wraps onto lines of its own (no minimum the panes
	 * beside it must make room for) */
	GtkWidget *row = adw_wrap_box_new();
	GtkWidget *right = adw_wrap_box_new();
	GtkWidget *popover;
	GtkWidget *vbox;
	GtkStringList *labels;
	g_autoptr(LatticeExternalPlayer) player = lattice_gtk_video_player(s->backend, NULL);
	guint i;

	c->session = session_ref(s);
	c->root = root;
	g_object_add_weak_pointer(G_OBJECT(root), (gpointer *)&c->root);
	g_object_set_data_full(G_OBJECT(root), "lattice-video-controls", c, controls_free);
	g_ptr_array_add(s->controls, c);
	gtk_widget_add_css_class(root, "lattice-video-controls");
	gtk_widget_set_margin_start(root, 4);
	gtk_widget_set_margin_end(root, 4);

	/* the position, the whole width */
	c->scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 1);
	gtk_scale_set_draw_value(GTK_SCALE(c->scale), FALSE);
	gtk_widget_set_hexpand(c->scale, TRUE);
	gtk_widget_set_tooltip_text(c->scale, "Position (Left / Right: 10 s)");
	g_signal_connect(c->scale, "change-value", G_CALLBACK(on_scale_changed), c);
	gtk_box_append(GTK_BOX(root), c->scale);
	adw_wrap_box_set_justify(ADW_WRAP_BOX(row), ADW_JUSTIFY_SPREAD);
	/* one line is the last line: spread it too (the rest at the right end) */
	adw_wrap_box_set_justify_last_line(ADW_WRAP_BOX(row), TRUE);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(row), 2);
	adw_wrap_box_append(ADW_WRAP_BOX(row), bar);
	adw_wrap_box_append(ADW_WRAP_BOX(row), right);
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(right), 4);
	gtk_box_append(GTK_BOX(root), row);

	c->play = icon_button("media-playback-start-symbolic", "Play (Space)", G_CALLBACK(on_play_clicked), c);
	gtk_box_append(GTK_BOX(bar), c->play);
	c->time = gtk_label_new("0:00");
	gtk_widget_add_css_class(c->time, "numeric");
	gtk_widget_add_css_class(c->time, "caption");
	gtk_box_append(GTK_BOX(bar), c->time);
	c->spinner = gtk_spinner_new();
	gtk_spinner_start(GTK_SPINNER(c->spinner));
	gtk_widget_set_visible(c->spinner, FALSE);
	gtk_box_append(GTK_BOX(bar), c->spinner);

	/* the volume: a slider in a popover */
	c->volume_button = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(c->volume_button), "audio-volume-high-symbolic");
	gtk_widget_add_css_class(c->volume_button, "flat");
	gtk_widget_set_tooltip_text(c->volume_button, "Volume (Up / Down, M mutes)");
	popover = gtk_popover_new();
	vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	c->volume = gtk_scale_new_with_range(GTK_ORIENTATION_VERTICAL, 0, 100, 1);
	gtk_range_set_inverted(GTK_RANGE(c->volume), TRUE);
	gtk_widget_set_size_request(c->volume, -1, 140);
	gtk_scale_set_draw_value(GTK_SCALE(c->volume), TRUE);
	gtk_scale_set_value_pos(GTK_SCALE(c->volume), GTK_POS_BOTTOM);
	c->updating = TRUE;
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL)
		gtk_range_set_value(GTK_RANGE(c->volume), s->playback->volume * 100);
	else
#endif
		gtk_range_set_value(GTK_RANGE(c->volume),
		                    (gdouble)lattice_config_get_int(session_config(s), "media.video.volume"));
	c->updating = FALSE;
	g_signal_connect(c->volume, "value-changed", G_CALLBACK(on_volume_changed), c);
	gtk_box_append(GTK_BOX(vbox), c->volume);
	gtk_popover_set_child(GTK_POPOVER(popover), vbox);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(c->volume_button), popover);
	adw_wrap_box_append(ADW_WRAP_BOX(right), c->volume_button);

	/* the quality: the labels liblattice made ("1080p60 (Full HD)") */
	labels = gtk_string_list_new(NULL);
	for (i = 0; s->info != NULL && i < g_list_model_get_n_items(lattice_video_info_get_formats(s->info)); i++)
	{
		g_autoptr(LatticeVideoFormat) f = g_list_model_get_item(lattice_video_info_get_formats(s->info), i);

		gtk_string_list_append(labels, lattice_video_format_get_label(f));
	}
	c->quality = gtk_drop_down_new(G_LIST_MODEL(labels), NULL);
	gtk_widget_set_tooltip_text(c->quality, "Quality");
	gtk_widget_set_valign(c->quality, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(c->quality, "flat");
	for (i = 0; s->info != NULL && i < g_list_model_get_n_items(lattice_video_info_get_formats(s->info)); i++)
	{
		g_autoptr(LatticeVideoFormat) f = g_list_model_get_item(lattice_video_info_get_formats(s->info), i);

		if (f == s->format)
			gtk_drop_down_set_selected(GTK_DROP_DOWN(c->quality), i);
	}
	g_signal_connect(c->quality, "notify::selected", G_CALLBACK(on_quality_selected), c);
	/* an uploaded file has one stream: nothing to choose */
	gtk_widget_set_visible(c->quality, !s->upload);
	adw_wrap_box_append(ADW_WRAP_BOX(right), c->quality);

	adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button(s->where == WHERE_POPOUT ? "view-restore-symbolic" : "window-new-symbolic",
	                                         s->where == WHERE_POPOUT ? "Back into the chat" : "Pop out (P)",
	                                         G_CALLBACK(on_popout_clicked), c));
	adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button(s->where == WHERE_FULLSCREEN ? "view-restore-symbolic"
	                                                                       : "view-fullscreen-symbolic",
	                                         "Fullscreen (F, double click)", G_CALLBACK(on_fullscreen_clicked), c));
	if (player != NULL)
	{
		g_autofree gchar *name = lattice_external_player_describe(player);
		g_autofree gchar *tip = g_strdup_printf("Open in %s (O)", name);

		adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button("video-display-symbolic", tip, G_CALLBACK(on_external_clicked), c));
	}
	adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button("folder-download-symbolic",
	                                         s->upload ? "Download" : "Download (C-x C-s)",
	                                         G_CALLBACK(on_download_clicked), c));
	if (!in_window)
		adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button("media-playback-stop-symbolic", "Stop",
		                                         G_CALLBACK(on_stop_clicked), c));
	controls_refresh(c);
	return root;
}

/* keys in the window and fullscreen */
static gboolean
on_video_key(
	GtkEventControllerKey *key,
	guint                  keyval,
	guint                  code,
	GdkModifierType        mods,
	gpointer               user_data
){
	VideoSession *s = user_data;
	Playback *pb = s->playback;

	(void)key;
	(void)code;
	(void)mods;
	switch (keyval)
	{
	case GDK_KEY_Escape:
		if (s->fullscreen != NULL)
		{
			later(s, LATER_LEAVE_FULLSCREEN, WHERE_NONE);
			return TRUE;
		}
		return FALSE;
	case GDK_KEY_f:
	case GDK_KEY_F:
		later(s, LATER_SHOW, WHERE_FULLSCREEN);
		return TRUE;
	case GDK_KEY_o:
	case GDK_KEY_O:
		open_external(s);
		return TRUE;
#ifdef LATTICE_HAVE_GST
	case GDK_KEY_space:
	case GDK_KEY_k:
		if (pb != NULL)
			playback_set_playing(pb, !pb->playing);
		return TRUE;
	case GDK_KEY_Left:
	case GDK_KEY_Right:
		if (pb != NULL)
			playback_seek(pb, pb->position + (keyval == GDK_KEY_Left ? -SEEK_STEP_NS : SEEK_STEP_NS));
		return TRUE;
	case GDK_KEY_Up:
	case GDK_KEY_Down:
		if (pb != NULL)
			playback_set_volume(pb, pb->volume + (keyval == GDK_KEY_Up ? 0.1 : -0.1), FALSE);
		return TRUE;
	case GDK_KEY_m:
	case GDK_KEY_M:
		if (pb != NULL)
			playback_set_volume(pb, pb->volume, !pb->muted);
		return TRUE;
#endif
	default:
		(void)pb;
		return FALSE;
	}
}

/* the double-click time ran out with one press: it was a click (play or pause) */
static gboolean
on_single_click(
	gpointer user_data
){
	VideoSession *s = user_data;

	s->click_id = 0;
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL && !s->playback->stopped)
		playback_set_playing(s->playback, !s->playback->playing);
#endif
	return G_SOURCE_REMOVE;
}

/*
 * on_picture_pressed:
 *
 * A click plays or pauses; a double click goes fullscreen (or back) and
 * leaves playing or paused as it was.  GTK reports a double click as a
 * press counted 1, then one counted 2, so the click waits out the
 * desktop's double-click time (gtk-double-click-time) before it acts, and
 * a second press in that time cancels it.  (Acting at once paused the
 * video on the way into fullscreen and played it on the way out: #458.)
 */
static void
on_picture_pressed(
	GtkGestureClick *click,
	gint             n,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	VideoSession *s = user_data;
	GtkWidget *widget = click != NULL ? gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(click)) : NULL;
	GtkSettings *settings = widget != NULL ? gtk_widget_get_settings(widget) : gtk_settings_get_default();
	gint wait_ms = 400;

	(void)x;
	(void)y;
	if (n >= 2)
	{
		g_clear_handle_id(&s->click_id, g_source_remove);
		if (n == 2)
			later(s, LATER_SHOW, WHERE_FULLSCREEN);
		return;
	}
	if (settings != NULL)
		g_object_get(settings, "gtk-double-click-time", &wait_ms, NULL);
	g_clear_handle_id(&s->click_id, g_source_remove);
	s->click_id = g_timeout_add_full(G_PRIORITY_DEFAULT, (guint)CLAMP(wait_ms, 100, 2000), on_single_click,
	                                 session_ref(s), session_unref);
}

/* ── the card ────────────────────────────────────────────────────────── */

static void
on_card_play(
	GtkButton *button,
	gpointer   user_data
){
	VideoSession *s = user_data;
	const gchar *how = g_object_get_data(G_OBJECT(button), "lattice-where");

	if (how == NULL)
		session_play(s, default_where(s));
	else if (strcmp(how, "popout") == 0)
		session_play(s, WHERE_POPOUT);
	else if (strcmp(how, "external") == 0)
		session_play(s, WHERE_NONE);
	else if (strcmp(how, "download") == 0)
	{
		/* an uploaded file: saved as the message menu does; a link:
		 * where to, in the minibuffer, and yt-dlp downloads it */
		if (s->upload)
			lattice_gtk_media_save(s->backend, s->item);
		else if (s->backend->commands != NULL)
			lattice_commands_save_video(s->backend->commands, s->url);
	}
	else
		session_play(s, WHERE_INLINE);
}

static GtkWidget *
card_button(
	VideoSession *s,
	const gchar  *icon,
	const gchar  *label,
	const gchar  *where
){
	GtkWidget *b = gtk_button_new();
	GtkWidget *content = adw_button_content_new();

	adw_button_content_set_icon_name(ADW_BUTTON_CONTENT(content), icon);
	adw_button_content_set_label(ADW_BUTTON_CONTENT(content), label);
	gtk_button_set_child(GTK_BUTTON(b), content);
	gtk_widget_add_css_class(b, "flat");
	g_object_set_data(G_OBJECT(b), "lattice-where", (gpointer)where);
	g_signal_connect(b, "clicked", G_CALLBACK(on_card_play), s);
	return b;
}

/* the heading: site, title, uploader, length */
static GtkWidget *
card_heading(
	VideoSession *s
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *site = gtk_label_new(NULL);
	const gchar *title = s->info != NULL ? lattice_video_info_get_title(s->info) : NULL;
	g_autofree gchar *line = NULL;

	if (s->upload && title == NULL)
		title = s->filename;
	gtk_label_set_text(GTK_LABEL(site), s->site != NULL ? s->site : "Video");
	gtk_widget_add_css_class(site, "caption-heading");
	gtk_widget_add_css_class(site, "dim-label");
	gtk_label_set_xalign(GTK_LABEL(site), 0);
	gtk_box_append(GTK_BOX(box), site);
	if (title != NULL)
	{
		GtkWidget *label = gtk_label_new(title);

		gtk_label_set_xalign(GTK_LABEL(label), 0);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_label_set_lines(GTK_LABEL(label), 2);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(label, "heading");
		gtk_box_append(GTK_BOX(box), label);
	}
	if (s->info != NULL)
	{
		g_autofree gchar *length = lattice_video_info_get_is_live(s->info)
		                           ? g_strdup("live") : lattice_video_format_duration(lattice_video_info_get_duration(s->info));
		const gchar *who = lattice_video_info_get_uploader(s->info);
		guint start = lattice_video_info_get_start(s->info);
		g_autofree gchar *from = start > 0 ? lattice_video_format_duration(start) : NULL;

		/* "Uploader · 4:13 · from 0:03": a link with ?t= starts there */
		line = g_strdup_printf("%s%s%s%s%s", who != NULL ? who : "", who != NULL && *length != '\0' ? " \xc2\xb7 " : "",
		                       length, from != NULL ? " \xc2\xb7 from " : "", from != NULL ? from : "");
	}
	else if (s->state == SESSION_FAILED)
		line = g_strdup(s->error != NULL ? s->error : "it could not be played");
	else if (s->state == SESSION_NO_VIDEO)
		line = g_strdup("No video in this post");
	else if (s->upload)
		line = s->item != NULL && lattice_timeline_item_get_media_size(s->item) > 0
		       ? lattice_text_format_size(lattice_timeline_item_get_media_size(s->item)) : NULL;
	else
		line = g_strdup(s->url);
	if (line != NULL && *line != '\0')
	{
		GtkWidget *label = gtk_label_new(line);

		gtk_label_set_xalign(GTK_LABEL(label), 0);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
		gtk_widget_add_css_class(label, "caption");
		if (s->state == SESSION_FAILED)
			gtk_widget_add_css_class(label, "error");
		else
			gtk_widget_add_css_class(label, "dim-label");
		gtk_box_append(GTK_BOX(box), label);
	}
	return box;
}

/* an uploaded file's BlurHash, small (GTK scales it up, blurred anyway) */
static GdkTexture *
upload_blurhash(
	const gchar *hash,
	gdouble      aspect
){
	g_autoptr(GBytes) pixels = NULL;
	guint w = 32;
	guint h = (guint)CLAMP(32.0 / aspect + 0.5, 1.0, 64.0);

	pixels = lattice_blurhash_decode(hash, w, h, 1.0, NULL);
	if (pixels == NULL)
		return NULL;
	return gdk_memory_texture_new((gint)w, (gint)h, GDK_MEMORY_R8G8B8A8, pixels, (gsize)w * 4);
}

/* The card's contents, for the state the video is in now. */
/* the picture's place: 640 x 360 when there is room, narrower (16:9
 * still) in a narrow pane, never a minimum the panes must make room for */
static GtkWidget *
video_bin(
	VideoSession *s,
	GtkWidget    *child
){
	/* a link is 16:9; an uploaded file has its own shape, no taller
	 * than VIDEO_CARD_MAX_HEIGHT (a phone's portrait video stays a card) */
	gint width = MIN(VIDEO_CARD_WIDTH, (gint)(VIDEO_CARD_MAX_HEIGHT * s->aspect + 0.5));

	return lattice_gtk_size_bin_new(child, MIN(LATTICE_GTK_MEDIA_MIN_W, width), width, 1.0 / s->aspect);
}

static void
card_fill(
	VideoSession *s
){
	GtkWidget *card = s->card;
	GtkWidget *child;
	GtkWidget *frame;
	g_autoptr(LatticeExternalPlayer) player = NULL;

	if (card == NULL)
		return;
	while ((child = gtk_widget_get_first_child(card)) != NULL)
		gtk_box_remove(GTK_BOX(card), child);
	gtk_box_append(GTK_BOX(card), card_heading(s));
	/* nothing to play: the heading says so, no player under it */
	if (s->state == SESSION_NO_VIDEO)
		return;

	/* playing here: the picture and the bar */
	if (s->playback != NULL && s->where == WHERE_INLINE)
	{
		frame = gtk_aspect_frame_new(0.5, 0.5, (gfloat)s->aspect, FALSE);
		gtk_aspect_frame_set_child(GTK_ASPECT_FRAME(frame), video_picture(s));
		gtk_box_append(GTK_BOX(card), video_bin(s, frame));
		gtk_box_append(GTK_BOX(card), controls_new(s, FALSE));
		return;
	}
	/* playing elsewhere: say where, with a way back and the bar */
	if (s->playback != NULL && (s->where == WHERE_POPOUT || s->where == WHERE_FULLSCREEN))
	{
		GtkWidget *note = gtk_label_new(s->where == WHERE_POPOUT ? "Playing in its own window"
		                                                         : "Playing fullscreen");

		gtk_widget_add_css_class(note, "dim-label");
		gtk_box_append(GTK_BOX(card), note);
		gtk_box_append(GTK_BOX(card), controls_new(s, FALSE));
		return;
	}

	/* not playing: the thumbnail (or the site) with a big Play */
	{
		GtkWidget *overlay = gtk_overlay_new();
		GtkWidget *base;
		/* busy only once Play was pressed (a lookup for the thumbnail
		 * alone leaves Play to press) */
		gboolean busy = s->state == SESSION_RESOLVING && s->play_when_ready;
		const gchar *hash = s->upload && s->item != NULL ? lattice_timeline_item_get_media_blurhash(s->item) : NULL;
		g_autoptr(GdkTexture) blur = hash != NULL ? upload_blurhash(hash, s->aspect) : NULL;
		GtkWidget *big = gtk_button_new_from_icon_name(busy ? "content-loading-symbolic" : "media-playback-start-symbolic");

		if (s->thumbnail != NULL || blur != NULL)
		{
			/* a link's thumbnail, or an uploaded file's BlurHash */
			base = gtk_picture_new_for_paintable(GDK_PAINTABLE(s->thumbnail != NULL ? s->thumbnail : blur));
			gtk_picture_set_content_fit(GTK_PICTURE(base), GTK_CONTENT_FIT_COVER);
		}
		else
		{
			base = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
			gtk_widget_add_css_class(base, "lattice-video-placeholder");
		}
		frame = gtk_aspect_frame_new(0.5, 0.5, (gfloat)s->aspect, FALSE);
		gtk_aspect_frame_set_child(GTK_ASPECT_FRAME(frame), base);
		gtk_overlay_set_child(GTK_OVERLAY(overlay), frame);
		gtk_widget_add_css_class(big, "circular");
		gtk_widget_add_css_class(big, "osd");
		gtk_widget_add_css_class(big, "lattice-video-play");
		gtk_widget_set_halign(big, GTK_ALIGN_CENTER);
		gtk_widget_set_valign(big, GTK_ALIGN_CENTER);
		gtk_widget_set_size_request(big, 64, 64);
		gtk_widget_set_sensitive(big, !busy);
		gtk_widget_set_tooltip_text(big, busy ? (s->upload ? "Downloading the video\xe2\x80\xa6"
		                                                  : "Looking the video up\xe2\x80\xa6") : "Play");
		g_signal_connect(big, "clicked", G_CALLBACK(on_card_play), s);
		gtk_overlay_add_overlay(GTK_OVERLAY(overlay), big);
		gtk_box_append(GTK_BOX(card), video_bin(s, overlay));
	}
	{
		/* the buttons wrap onto a second line in a narrow pane */
		GtkWidget *row = adw_wrap_box_new();

		adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "media-playback-start-symbolic", "Play here", "inline"));
		adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "window-new-symbolic", "Pop out", "popout"));
		player = lattice_gtk_video_player(s->backend, NULL);
		if (player != NULL)
		{
			g_autofree gchar *name = lattice_external_player_describe(player);
			g_autofree gchar *label = g_strdup_printf("Open in %s", name);

			adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "video-display-symbolic", label, "external"));
		}
		adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "folder-download-symbolic", "Download", "download"));
		gtk_box_append(GTK_BOX(card), row);
	}
}

static void
on_card_gone(
	gpointer  data,
	GObject  *where_the_card_was
){
	VideoSession *s = data;

	if (s->card == (GtkWidget *)where_the_card_was)
	{
		s->card = NULL;
#ifdef LATTICE_HAVE_GST
		/* scrolled away: a video playing in the chat pauses */
		if (s->where == WHERE_INLINE && s->playback != NULL && s->playback->playing)
			playback_set_playing(s->playback, FALSE);
#endif
	}
	session_unref(s);
}

/*
 * lattice_gtk_video_card:
 *
 * The player under a message that links a video (NULL when it links
 * none, or media.video.embeds is off).  @encrypted: the room is (an
 * automatic lookup never happens there).
 */
GtkWidget *
lattice_gtk_video_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             encrypted
){
	LatticeConfig *config = lattice_app_get_config(chat->backend->app);
	g_auto(GStrv) sites = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *load = NULL;
	g_autofree gchar *thumbnails = NULL;
	VideoSession *s;
	GtkWidget *card;

	if (!lattice_config_get_boolean(config, "media.video.embeds"))
		return NULL;
	sites = lattice_config_get_string_list(config, "media.video.sites");
	url = lattice_video_link_find(lattice_timeline_item_get_body(item), (const gchar * const *)sites);
	if (url == NULL)
		return NULL;
	s = session_for(chat->backend, lattice_timeline_item_get_event_id(item), url, encrypted);
	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_add_css_class(card, "card");
	gtk_widget_add_css_class(card, "lattice-video-card");
	gtk_widget_set_halign(card, GTK_ALIGN_START);
	gtk_widget_set_margin_top(card, 4);
	if (s->card != NULL)
		g_object_weak_unref(G_OBJECT(s->card), on_card_gone, s), session_unref(s);
	s->card = card;
	g_object_weak_ref(G_OBJECT(card), on_card_gone, session_ref(s));
	load = lattice_config_get_string(config, "media.video.load");
	thumbnails = lattice_config_get_string(config, "media.video.thumbnails");
	if (g_strcmp0(load, "automatic") == 0 && !encrypted && s->state == SESSION_IDLE)
		resolve(s);
	else if (s->state == SESSION_IDLE && !s->thumbnail_asked &&
	         (g_strcmp0(thumbnails, "always") == 0 || (g_strcmp0(thumbnails, "unencrypted") == 0 && !encrypted)))
	{
		/* the thumbnail before Play: YouTube's from its known address,
		 * other sites' with their description (a yt-dlp lookup) */
		g_autofree gchar *thumb = lattice_video_link_thumbnail_url(url);

		if (thumb != NULL)
		{
			s->thumbnail_asked = TRUE;
			lattice_video_fetch_thumbnail_url_async(chat->backend->app, thumb, NULL, on_thumbnail, session_ref(s));
		}
		else
			resolve(s);
	}
	card_fill(s);
	return card;
}

/* ── uploaded files (m.video) ────────────────────────────────────────── */

#ifdef LATTICE_HAVE_GST
/* the session for a video file sent to the room (made on first use) */
static VideoSession *
upload_session(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
	VideoSession *s = session_for(self, lattice_timeline_item_get_event_id(item),
	                              lattice_timeline_item_get_media_mxc(item), FALSE);
	guint w = lattice_timeline_item_get_media_width(item);
	guint h = lattice_timeline_item_get_media_height(item);

	if (!s->upload)
	{
		s->upload = TRUE;
		g_free(s->site);
		s->site = g_strdup("Video");
		s->filename = g_strdup(lattice_timeline_item_get_media_filename(item));
		/* its shape as the event says, within reason (a stranger's numbers) */
		if (w > 0 && h > 0)
			s->aspect = CLAMP((gdouble)w / h, 0.4, 3.0);
	}
	/* the newest copy of the message (an edit, a redaction's stand-in) */
	g_set_object(&s->item, item);
	return s;
}
#endif

/*
 * lattice_gtk_video_upload_card:
 *
 * The player for a video file sent to the room: the same card and bar
 * as a link's (see the top of this file), the file's name and size for
 * a heading, its BlurHash until it plays.  NULL when there is nothing to
 * play (no mxc:// address) or this build has no GStreamer (GST=0: the
 * row stays a picture that opens lattice_gtk_player_open()).
 */
GtkWidget *
lattice_gtk_video_upload_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
#ifdef LATTICE_HAVE_GST
	VideoSession *s;
	GtkWidget *card;

	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return NULL;
	s = upload_session(chat->backend, item);
	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_add_css_class(card, "card");
	gtk_widget_add_css_class(card, "lattice-video-card");
	gtk_widget_add_css_class(card, "lattice-video-upload");
	gtk_widget_set_halign(card, GTK_ALIGN_START);
	if (s->card != NULL)
		g_object_weak_unref(G_OBJECT(s->card), on_card_gone, s), session_unref(s);
	s->card = card;
	g_object_weak_ref(G_OBJECT(card), on_card_gone, session_ref(s));
	card_fill(s);
	return card;
#else
	(void)chat;
	(void)item;
	return NULL;
#endif
}

/*
 * lattice_gtk_video_play_upload:
 *
 * Plays a video file sent to the room where media.video.open says (its
 * card's Play; the message menu and keys come here too).  FALSE when
 * this build cannot (GST=0): the caller opens the dialog player.
 */
gboolean
lattice_gtk_video_play_upload(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
#ifdef LATTICE_HAVE_GST
	VideoSession *s;

	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return FALSE;
	s = upload_session(self, item);
	session_play(s, default_where(s));
	return TRUE;
#else
	(void)self;
	(void)item;
	return FALSE;
#endif
}

/*
 * lattice_gtk_video_clear:
 *
 * Every video stops and is forgotten (signing out, quitting).
 */
void
lattice_gtk_video_clear(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
		session_stop(value);
	g_clear_pointer(&self->video_sessions, g_hash_table_unref);
}

/*
 * lattice_gtk_video_pause_inline:
 *
 * The window is being hidden: a video playing in the timeline pauses; one
 * in a window of its own plays on.
 */
void
lattice_gtk_video_pause_inline(
	LatticeGtkBackend *self
){
#ifdef LATTICE_HAVE_GST
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;

		if (s->where == WHERE_INLINE && s->playback != NULL && s->playback->playing)
			playback_set_playing(s->playback, FALSE);
	}
#else
	(void)self;
#endif
}

/*
 * lattice_gtk_video_play_first:
 *
 * For make gui-smoke and the screenshots: plays the first card inline,
 * of a linked video, or with @upload of a video file sent to the room
 * (the demo's own clip).
 */
gboolean
lattice_gtk_video_play_first(
	LatticeGtkBackend *self,
	gboolean           upload
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return FALSE;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;

		if (s->card != NULL && s->upload == upload)
		{
			session_play(s, WHERE_INLINE);
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * lattice_gtk_video_describe_thumbnails:
 *
 * For make gui-smoke, before Play: "thumbnails N of M" (cards whose
 * thumbnail is shown, of all cards).
 */
gchar *
lattice_gtk_video_describe_thumbnails(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;
	guint n = 0;
	guint shown = 0;

	if (self->video_sessions != NULL)
	{
		g_hash_table_iter_init(&it, self->video_sessions);
		while (g_hash_table_iter_next(&it, NULL, &value))
		{
			VideoSession *s = value;

			if (s->card == NULL || s->upload)
				continue;
			n++;
			if (s->thumbnail != NULL)
				shown++;
		}
	}
	return g_strdup_printf("thumbnails %u of %u", shown, n);
}

/*
 * lattice_gtk_video_seek_first:
 *
 * For make gui-smoke: the first playing video jumps to @seconds, the way
 * its position slider asks.
 *
 * Returns: whether a video was playing (and ready) to seek
 */
gboolean
lattice_gtk_video_seek_first(
	LatticeGtkBackend *self,
	gdouble            seconds
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return FALSE;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;
		Controls *c;

		if (s->playback == NULL || !s->playback->prerolled || s->controls->len == 0)
			continue;
		c = g_ptr_array_index(s->controls, 0);
		/* LATTICE_GUI_SMOKE_VIDEO_PAUSED: the jump is made paused (the
		 * picture must still move to it) */
#ifdef LATTICE_HAVE_GST
		if (g_getenv("LATTICE_GUI_SMOKE_VIDEO_PAUSED") != NULL && s->playback->playing)
			playback_set_playing(s->playback, FALSE);
#endif
		/* as a click on the slider does */
		g_signal_emit_by_name(c->scale, "change-value", GTK_SCROLL_JUMP, seconds, &(gboolean){ FALSE });
		return TRUE;
	}
	return FALSE;
}

/*
 * lattice_gtk_video_smoke_step:
 *
 * For make gui-smoke (LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN): one step on
 * the first playing video, the way the user takes it: "dbl" is a double
 * click on its picture as GTK delivers one (a press counted 1, then one
 * counted 2), "f" the f key (fullscreen, or back), "popout" and "inline"
 * the bar's buttons, "pause" and "play" a click on Play, "click" one
 * click on the picture (play or pause, once the double-click time is out).
 *
 * Returns: whether there was a video to take it
 */
gboolean
lattice_gtk_video_smoke_step(
	LatticeGtkBackend *self,
	const gchar       *step
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return FALSE;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;

		if (s->playback == NULL || !s->playback->prerolled)
			continue;
		if (strcmp(step, "dbl") == 0)
		{
			on_picture_pressed(NULL, 1, 0, 0, s);
			on_picture_pressed(NULL, 2, 0, 0, s);
		}
		else if (strcmp(step, "click") == 0)
			on_picture_pressed(NULL, 1, 0, 0, s);
		else if (strcmp(step, "f") == 0)
			later(s, LATER_SHOW, WHERE_FULLSCREEN);
		else if (strcmp(step, "popout") == 0)
			later(s, LATER_SHOW, WHERE_POPOUT);
		else if (strcmp(step, "inline") == 0)
			later(s, LATER_SHOW, WHERE_INLINE);
#ifdef LATTICE_HAVE_GST
		else if (strcmp(step, "pause") == 0 || strcmp(step, "play") == 0)
			playback_set_playing(s->playback, strcmp(step, "play") == 0);
#endif
		return TRUE;
	}
	return FALSE;
}

/* make gui-smoke: the drop-down a quality was picked from */
static GtkWidget *smoke_quality_dropdown;

/*
 * lattice_gtk_video_switch_quality:
 *
 * For make gui-smoke: picks another quality in the first playing video's
 * bar, through its drop-down (the path a click takes).
 *
 * Returns: (transfer full): what was picked, or %NULL
 */
gchar *
lattice_gtk_video_switch_quality(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return NULL;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;
		Controls *c;
		guint now;
		guint to;
		g_autoptr(LatticeVideoFormat) format = NULL;

		/* only once it plays (a real link is looked up first) */
		if (s->playback == NULL || s->info == NULL || s->controls->len == 0 || !s->playback->prerolled)
			continue;
		c = g_ptr_array_index(s->controls, 0);
		now = gtk_drop_down_get_selected(GTK_DROP_DOWN(c->quality));
		to = now + 1 < g_list_model_get_n_items(lattice_video_info_get_formats(s->info)) ? now + 1 : 0;
		if (smoke_quality_dropdown != NULL)
			g_object_remove_weak_pointer(G_OBJECT(smoke_quality_dropdown), (gpointer *)&smoke_quality_dropdown);
		smoke_quality_dropdown = c->quality;
		g_object_add_weak_pointer(G_OBJECT(smoke_quality_dropdown), (gpointer *)&smoke_quality_dropdown);
		gtk_drop_down_set_selected(GTK_DROP_DOWN(c->quality), to);
		format = g_list_model_get_item(lattice_video_info_get_formats(s->info), to);
		return g_strdup(lattice_video_format_get_label(format));
	}
	return NULL;
}

/*
 * lattice_gtk_video_describe:
 *
 * For make gui-smoke: "videos N, playing M, frames yes|no".
 */
gchar *
lattice_gtk_video_describe(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;
	guint n = 0;
	guint playing = 0;
	gboolean frames = FALSE;
	g_autoptr(GString) detail = g_string_new(NULL);

	if (self->video_sessions != NULL)
	{
		g_hash_table_iter_init(&it, self->video_sessions);
		while (g_hash_table_iter_next(&it, NULL, &value))
		{
			VideoSession *s = value;

			n++;
			if (s->playback != NULL && s->playback->playing)
				playing++;
			if (s->playback != NULL && s->paintable->texture != NULL)
				frames = TRUE;
#ifdef LATTICE_HAVE_GST
			/* with LATTICE_VIDEO_DEMO_URL: where a real stream got to */
			if ((g_getenv("LATTICE_VIDEO_DEMO_URL") != NULL || g_getenv("LATTICE_GUI_SMOKE_VIDEO_SEEK") != NULL ||
			     g_getenv("LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN") != NULL ||
			     g_getenv("LATTICE_GUI_SMOKE_VIDEO_START") != NULL) &&
			    s->playback != NULL)
			{
				gint64 frame;

				g_mutex_lock(&s->playback->lock);
				frame = s->playback->frame_time;
				g_mutex_unlock(&s->playback->lock);
				g_string_append_printf(detail, "; state %d, prerolled %d, buffering %d, at %.1f s of %.1f s, "
				                       "frame at %.1f s, sound at %.1f s, error %s",
				                       (gint)s->state, s->playback->prerolled, s->playback->buffering,
				                       (gdouble)s->playback->position / GST_SECOND,
				                       (gdouble)s->playback->duration / GST_SECOND,
				                       frame >= 0 ? (gdouble)frame / GST_SECOND : -1.0,
				                       s->playback->sound >= 0 ? (gdouble)s->playback->sound / GST_SECOND : -1.0,
				                       s->playback->error != NULL ? s->playback->error : "none");
				if (g_getenv("LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN") != NULL)
					g_string_append_printf(detail, ", in %s",
					                       s->where == WHERE_FULLSCREEN ? "fullscreen"
					                       : s->where == WHERE_POPOUT ? "popout"
					                       : s->where == WHERE_INLINE ? "inline" : "none");
			}
			else if (g_getenv("LATTICE_VIDEO_DEMO_URL") != NULL)
				g_string_append_printf(detail, "; state %d, no playback, error %s", (gint)s->state,
				                       s->error != NULL ? s->error : "none");
#else
			if (g_getenv("LATTICE_VIDEO_DEMO_URL") != NULL)
				g_string_append_printf(detail, "; state %d, no playback, error %s", (gint)s->state,
				                       s->error != NULL ? s->error : "none");
#endif
		}
	}
	if (smoke_quality_dropdown != NULL || g_getenv("LATTICE_GUI_SMOKE_VIDEO_QUALITY") != NULL)
		g_string_append_printf(detail, ", bar kept %s",
		                       smoke_quality_dropdown != NULL && gtk_widget_get_root(smoke_quality_dropdown) != NULL
		                       ? "yes" : "no");
	return g_strdup_printf("videos %u, playing %u, frames %s%s", n, playing, frames ? "yes" : "no", detail->str);
}
