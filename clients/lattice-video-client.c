/* lattice-video-client.c - playing video, shared by the windowed frontends
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The playback is GStreamer: a uridecodebin per stream (a video-only
 * stream and an audio-only one play together in one pipeline, so every
 * quality yt-dlp offers works, not only the low "progressive" ones), the
 * picture into an RGBA appsink whose frames the frontend makes textures of
 * (wrapping the mapped buffer, no copy), the sound through a volume element.
 * An uploaded file is played from memory (giostreamsrc over a
 * GMemoryInputStream, seekable), never from a file on disk.
 *
 * What a pipeline fetches is what it was given.  An uploaded file is played
 * only when it is a sound or a film itself (lattice_media_check_playable()),
 * and nothing in its pipeline may open an address or read a manifest.  With
 * matrix.proxy set every request goes through it, or the video is not played:
 * an http(s) proxy is GStreamer's source's own, a socks5 one is reached by
 * LatticeVideoStream, and HLS, DASH and Smooth Streaming, whose elements
 * fetch the pieces by themselves without a proxy, are refused.
 *
 * Nothing waits on the main loop: building the pipeline, every state
 * change, seek, volume change and position query, and the teardown run
 * on one control thread (in order); the bus is watched on the main loop;
 * frames are handed over at most one per main-loop turn.
 */

#include "lattice-video-client.h"

#include <string.h>

#ifdef LATTICE_HAVE_GST

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>

#define POLL_MS (250)

static LatticeVideoPlayback *
playback_ref(
	LatticeVideoPlayback *pb
){
	g_atomic_ref_count_inc(&pb->ref);
	return pb;
}

void
lattice_video_playback_unref(
	gpointer data
){
	LatticeVideoPlayback *pb = data;

	if (!g_atomic_ref_count_dec(&pb->ref))
		return;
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
	LatticeVideoPlayback *pb;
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
	LatticeVideoPlayback *pb,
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
	LatticeVideoPlayback  *pb,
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
		g_idle_add_full(G_PRIORITY_DEFAULT, deliver_frame, playback_ref(pb), lattice_video_playback_unref);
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
	LatticeVideoPlayback    *pb,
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
		/* build() has checked the proxy: only an address nobody can ask */
		g_free(c);
		GST_ELEMENT_ERROR(source, RESOURCE, OPEN_READ, ("the video's address cannot be opened"), (NULL));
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

/* ── what a pipeline may fetch ───────────────────────────────────────── */

/* GstAutoplugSelectResult, which GStreamer has in no header */
#define AUTOPLUG_TRY  (0)
#define AUTOPLUG_SKIP (2)

/* Any thread: @element cannot go on, and why. */
static void
guard_refuse(
	GstElement        *element,
	LatticeVideoGuard  guard
){
	GST_ELEMENT_ERROR(element, RESOURCE, NOT_AUTHORIZED,
	                  ("%s", guard == LATTICE_VIDEO_GUARD_FILE
	                             ? "the file points to other addresses, which are not opened"
	                             : "it comes in pieces that cannot be fetched through matrix.proxy (choose another "
	                               "quality)"), (NULL));
}

/*
 * on_autoplug_select (streaming thread):
 *
 * No element that fetches by itself: the adaptive demuxers (HLS, DASH,
 * Smooth Streaming, by what they are and by what they are for), SDP and
 * lists of addresses, and anything that opens a URI.
 */
static gint
on_autoplug_select(
	GstElement        *decoder,
	GstPad            *pad,
	GstCaps           *caps,
	GstElementFactory *factory,
	gpointer           user_data
){
	static const gchar *const lists[] = {
		"application/x-hls", "application/dash+xml", "application/vnd.ms-sstr+xml", "application/sdp",
		"application/x-rtsp", "text/uri-list"
	};
	const gchar *klass = gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS);
	const gchar *name = caps != NULL && gst_caps_get_size(caps) > 0 && !gst_caps_is_any(caps)
	                    ? gst_structure_get_name(gst_caps_get_structure(caps, 0)) : NULL;
	gboolean refuse;
	guint i;

	(void)pad;
	refuse = gst_element_factory_get_uri_type(factory) != GST_URI_UNKNOWN ||
	         (klass != NULL && (strstr(klass, "Adaptive") != NULL || strstr(klass, "Network") != NULL));
	for (i = 0; !refuse && i < G_N_ELEMENTS(lists); i++)
		refuse = g_strcmp0(name, lists[i]) == 0;
	if (!refuse)
		return AUTOPLUG_TRY;
	guard_refuse(decoder, (LatticeVideoGuard)GPOINTER_TO_INT(user_data));
	return AUTOPLUG_SKIP;
}

/* a source of a file's pipeline that is only given bytes */
static gboolean
source_is_local(
	GstElement *element
){
	GstElementFactory *factory = gst_element_get_factory(element);
	const gchar *name = factory != NULL ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)) : NULL;

	return g_strcmp0(name, "filesrc") == 0 || g_strcmp0(name, "giostreamsrc") == 0 || g_strcmp0(name, "appsrc") == 0;
}

/* any thread: an element came into the pipeline, or into a bin in it */
static void
on_deep_element_added(
	GstBin     *bin,
	GstBin     *sub_bin,
	GstElement *element,
	gpointer    user_data
){
	LatticeVideoGuard guard = (LatticeVideoGuard)GPOINTER_TO_INT(user_data);

	(void)bin;
	(void)sub_bin;
	if (g_signal_lookup("autoplug-select", G_OBJECT_TYPE(element)) != 0)
		g_signal_connect(element, "autoplug-select", G_CALLBACK(on_autoplug_select), user_data);
	/* a link's one source is checked where it is set up (on_source_setup) */
	if (guard == LATTICE_VIDEO_GUARD_FILE && GST_IS_URI_HANDLER(element) &&
	    gst_uri_handler_get_uri_type(GST_URI_HANDLER(element)) == GST_URI_SRC && !source_is_local(element))
	{
		/* never started */
		gst_element_set_locked_state(element, TRUE);
		guard_refuse(element, guard);
	}
}

/*
 * lattice_video_guard_pipeline:
 *
 * From now on nothing that is added to @pipeline (a bin, still empty or not
 * started) fetches anything by itself.  It fails with an error message
 * instead that a person can read.
 */
void
lattice_video_guard_pipeline(
	GstElement        *pipeline,
	LatticeVideoGuard  guard
){
	g_signal_connect(pipeline, "deep-element-added", G_CALLBACK(on_deep_element_added), GINT_TO_POINTER((gint)guard));
}

/* a pad of a decoder: into the video or the audio branch, else nowhere */
static void
on_pad_added(
	GstElement *decoder,
	GstPad     *pad,
	gpointer    user_data
){
	LatticeVideoPlayback *pb = user_data;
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
	LatticeVideoPlayback *pb = user_data;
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
	if (pb->proxy == NULL)
		return;
	if (g_object_class_find_property(klass, "proxy") != NULL)
		g_object_set(source, "proxy", pb->proxy, NULL);
	else
	{
		/* not one we know the proxy of: never started */
		gst_element_set_locked_state(source, TRUE);
		guard_refuse(source, LATTICE_VIDEO_GUARD_PROXY);
	}
}

/*
 * proxy_carries:
 *
 * Whether every request for @uri can go through pb->proxy; @why not, else.
 */
static gboolean
proxy_carries(
	LatticeVideoPlayback  *pb,
	const gchar           *uri,
	gchar                **why
){
	GstElement *source;
	gboolean takes;

	if (pb->proxy == NULL || uri == NULL || g_str_has_prefix(uri, LATTICE_VIDEO_TEST_SCHEME "://"))
		return TRUE;
	if (!g_str_has_prefix(uri, "https://") && !g_str_has_prefix(uri, "http://"))
	{
		*why = g_strdup("this video cannot be fetched through matrix.proxy");
		return FALSE;
	}
	if (g_str_has_prefix(pb->proxy, "socks5://"))
		return TRUE;    /* LatticeVideoStream takes it */
	if (!g_str_has_prefix(pb->proxy, "http://") && !g_str_has_prefix(pb->proxy, "https://"))
	{
		*why = g_strdup("matrix.proxy is not one a video can be fetched through (http://, https:// or socks5://)");
		return FALSE;
	}
	source = gst_element_make_from_uri(GST_URI_SRC, uri, NULL, NULL);
	takes = source != NULL && g_object_class_find_property(G_OBJECT_GET_CLASS(source), "proxy") != NULL;
	if (source != NULL)
		gst_object_unref(gst_object_ref_sink(source));
	if (!takes)
		*why = g_strdup("GStreamer's source for the web takes no proxy here (gstreamer1-plugins-good has one that does)");
	return takes;
}

/* a test source (the demo): a pattern or a tone, never the network */
static GstElement *
test_source(
	LatticeVideoPlayback    *pb,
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
		gint height = h != NULL ? CLAMP(atoi(h + 7), 144, 4320) : 720;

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
	LatticeVideoPlayback    *pb,
	const gchar *uri,
	gboolean     audio
){
	GstElement *dec;

	if (g_str_has_prefix(uri, LATTICE_VIDEO_TEST_SCHEME "://"))
		return test_source(pb, uri, audio);
	dec = gst_element_factory_make("uridecodebin", NULL);
	if (dec == NULL)
		return NULL;
	/* GStreamer's own source knows no socks5 */
	if (lattice_video_uri_wants_chunks(uri) || (pb->proxy != NULL && g_str_has_prefix(pb->proxy, "socks5://")))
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
	LatticeVideoPlayback   *pb,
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
	LatticeVideoPlayback *pb = user_data;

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
	LatticeVideoPlayback  *pb,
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
	LatticeVideoPlayback  *pb,
	gchar    **why
){
	GstElement *convert;
	GstElement *flip;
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
	if (pb->bytes != NULL)
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_media_check_playable(pb->bytes, &error))
		{
			*why = g_strdup(error->message);
			return FALSE;
		}
	}
	if (!proxy_carries(pb, pb->video_uri, why) || !proxy_carries(pb, pb->audio_uri, why))
		return FALSE;
	pb->pipeline = gst_pipeline_new("lattice-video");
	if (pb->bytes != NULL)
		lattice_video_guard_pipeline(pb->pipeline, LATTICE_VIDEO_GUARD_FILE);
	else if (pb->proxy != NULL)
		lattice_video_guard_pipeline(pb->pipeline, LATTICE_VIDEO_GUARD_PROXY);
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
		/* frames larger than LATTICE_VIDEO_MAX_SIDE on a side are scaled
		 * down (keeping their shape) before they become RGBA textures: a
		 * stranger's file, and a link's 8K stream, which no frontend draws */
		gst_caps_set_simple(caps, "width", GST_TYPE_INT_RANGE, 1, LATTICE_VIDEO_MAX_SIDE, "height", GST_TYPE_INT_RANGE, 1,
		                    LATTICE_VIDEO_MAX_SIDE, NULL);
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
		gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, playback_ref(pb), lattice_video_playback_unref);
		gst_bin_add_many(GST_BIN(pb->pipeline), pb->video_in, convert, scale, filter, sink, NULL);
		/* a phone held upright films lying down and says so in a tag: the
		 * picture is turned before it is measured and scaled, so the limit
		 * is one of what is shown.  Without gstreamer1-plugins-good it
		 * stays as it was filmed */
		flip = gst_element_factory_make("videoflip", NULL);
		if (flip != NULL)
		{
			gst_util_set_object_arg(G_OBJECT(flip), "video-direction", "auto");
			gst_bin_add(GST_BIN(pb->pipeline), flip);
			gst_element_link_many(pb->video_in, convert, flip, scale, filter, sink, NULL);
		}
		else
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
	LatticeVideoPlayback *pb;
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

	lattice_video_playback_unref(a->pb);
	g_free(a->error);
	g_free(a);
}

static gboolean on_queried(gpointer data);

/* a jump the pipeline would not make */
typedef struct
{
	LatticeVideoPlayback *pb;
	gint                  serial;
} Refused;

static void
refused_free(
	gpointer data
){
	lattice_video_playback_unref(((Refused *)data)->pb);
	g_free(data);
}

static gboolean on_seek_refused(gpointer data);

static void
job_run(
	gpointer data,
	gpointer user_data
){
	Job *job = data;
	LatticeVideoPlayback *pb = job->pb;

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
		if (job->serial == g_atomic_int_get(&pb->seek_serial) &&
		    (pb->pipeline == NULL ||
		     !gst_element_seek_simple(pb->pipeline, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
		                              MAX(job->position, 0))))
		{
			/* refused: no message says so, and nothing is on its way */
			Refused *r = g_new0(Refused, 1);

			r->pb = playback_ref(pb);
			r->serial = job->serial;
			g_idle_add_full(G_PRIORITY_DEFAULT, on_seek_refused, r, refused_free);
		}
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
	lattice_video_playback_unref(pb);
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
	LatticeVideoPlayback *pb = data;
	GstSample *sample;
	GstVideoInfo vinfo;
	GstVideoFrame *frame;
	g_autoptr(GBytes) bytes = NULL;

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
	/* the bytes wrap the mapped frame; it is unmapped when the frontend lets go */
	bytes = g_bytes_new_with_free_func(GST_VIDEO_FRAME_PLANE_DATA(frame, 0),
	                                   (gsize)GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0) * GST_VIDEO_FRAME_HEIGHT(frame),
	                                   frame_unmap, frame);
	gst_sample_unref(sample);  /* the frame keeps its buffer */
	pb->frame(bytes, (guint)GST_VIDEO_FRAME_WIDTH(frame), (guint)GST_VIDEO_FRAME_HEIGHT(frame),
	          (guint)GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0), pb->user_data);
	return G_SOURCE_REMOVE;
}

static void
playback_notify(
	LatticeVideoPlayback *pb
){
	if (!pb->stopped)
		pb->changed(pb->user_data);
}

static gboolean
on_queried(
	gpointer data
){
	Answer *a = data;
	LatticeVideoPlayback *pb = a->pb;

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

/* the slider goes back to where the video is */
static gboolean
on_seek_refused(
	gpointer data
){
	Refused *r = data;
	LatticeVideoPlayback *pb = r->pb;

	/* another one was asked for since: that one says how it went */
	if (pb->stopped || r->serial != g_atomic_int_get(&pb->seek_serial))
		return G_SOURCE_REMOVE;
	pb->seeking = FALSE;
	push_job(pb, JOB_QUERY, GST_STATE_VOID_PENDING, 0);
	return G_SOURCE_REMOVE;
}

static gboolean
on_poll(
	gpointer data
){
	LatticeVideoPlayback *pb = data;

	if (pb->playing && !pb->stopped)
		push_job(pb, JOB_QUERY, GST_STATE_VOID_PENDING, 0);
	return G_SOURCE_CONTINUE;
}

/*
 * without_addresses:
 *
 * @text with every address in it left out: a stream's holds what is watched
 * and often a signature and the user's own IP, which no log is to keep.
 */
static gchar *
without_addresses(
	const gchar *text
){
	g_autoptr(GRegex) regex = g_regex_new("[A-Za-z][A-Za-z0-9+.-]*://\\S+", G_REGEX_DEFAULT, G_REGEX_MATCH_DEFAULT, NULL);
	gchar *clean = NULL;

	if (regex != NULL)
		clean = g_regex_replace_literal(regex, text, -1, 0, "(address)", G_REGEX_MATCH_DEFAULT, NULL);
	return clean != NULL ? clean : g_strdup("error");
}

static void
playback_fail(
	LatticeVideoPlayback    *pb,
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
	LatticeVideoPlayback *pb = data;

	(void)bus;
	if (pb->stopped)
		return G_SOURCE_REMOVE;
	switch (GST_MESSAGE_TYPE(message))
	{
	case GST_MESSAGE_ERROR:
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *said = NULL;
		g_autofree gchar *why = NULL;

		/* the first one is the reason, those after it are what came of it */
		if (pb->error != NULL)
			break;
		gst_message_parse_error(message, &error, NULL);
		/* never the debug text: it names the address */
		said = without_addresses(error != NULL ? error->message : "GStreamer stopped");
		g_warning("video: %s (%s, %d)", said, error != NULL ? g_quark_to_string(error->domain) : "no domain",
		          error != NULL ? error->code : 0);
		if (error != NULL && error->domain == GST_STREAM_ERROR &&
		    (error->code == GST_STREAM_ERROR_CODEC_NOT_FOUND || error->code == GST_STREAM_ERROR_TYPE_NOT_FOUND))
			why = g_strdup("this video's format cannot be decoded here (install gstreamer1-plugin-libav, or "
			               "pick another quality)");
		else
			why = g_strdup_printf("the video could not be played: %s", said);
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
	LatticeVideoPlayback *pb = a->pb;
	g_autoptr(GstBus) bus = NULL;

	if (pb->stopped)
		return G_SOURCE_REMOVE;
	if (a->error != NULL)
	{
		playback_fail(pb, a->error);
		return G_SOURCE_REMOVE;
	}
	bus = gst_element_get_bus(pb->pipeline);
	pb->bus_watch = gst_bus_add_watch_full(bus, G_PRIORITY_DEFAULT, on_bus, playback_ref(pb), lattice_video_playback_unref);
	pb->poll_id = g_timeout_add_full(G_PRIORITY_DEFAULT, POLL_MS, on_poll, playback_ref(pb), lattice_video_playback_unref);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_video_playback_new:
 *
 * A pipeline for @format (a link's stream) or @bytes (an uploaded file,
 * played from memory), built on the control thread; it plays once it has
 * prerolled (at @start ns), unless @play is FALSE.  @changed and @frame are
 * called on the main loop, never from this function and never after
 * lattice_video_playback_stop().
 */
LatticeVideoPlayback *
lattice_video_playback_new(
	LatticeVideoFormat  *format,
	GBytes              *bytes,
	gdouble              volume,
	gboolean             muted,
	const gchar         *proxy,
	gint64               start,
	gboolean             play,
	LatticeVideoChanged  changed,
	LatticeVideoFrame    frame,
	gpointer             user_data
){
	LatticeVideoPlayback *pb = g_new0(LatticeVideoPlayback, 1);

	g_atomic_ref_count_init(&pb->ref);
	g_mutex_init(&pb->lock);
	pb->changed = changed;
	pb->frame = frame;
	pb->user_data = user_data;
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
	pb->proxy = proxy != NULL && *proxy != '\0' ? g_strdup(proxy) : NULL;
	pb->volume = volume;
	pb->muted = muted;
	pb->pending_seek = start > 0 ? start : -1;
	pb->position = start > 0 ? start : 0;
	pb->playing = play;
	push_job(pb, JOB_BUILD, GST_STATE_VOID_PENDING, 0);
	return pb;
}

/* the pipeline goes (on the control thread); nothing calls back after */
void
lattice_video_playback_stop(
	LatticeVideoPlayback *pb
){
	if (pb == NULL || pb->stopped)
		return;
	pb->stopped = TRUE;
	g_cancellable_cancel(pb->cancel);  /* a read under way gives up now */
	g_clear_handle_id(&pb->bus_watch, g_source_remove);
	g_clear_handle_id(&pb->poll_id, g_source_remove);
	push_job(pb, JOB_TEARDOWN, GST_STATE_NULL, 0);
}

void
lattice_video_playback_set_playing(
	LatticeVideoPlayback *pb,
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

void
lattice_video_playback_seek(
	LatticeVideoPlayback *pb,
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

void
lattice_video_playback_set_volume(
	LatticeVideoPlayback *pb,
	gdouble   volume,
	gboolean  muted
){
	pb->volume = CLAMP(volume, 0.0, 1.0);
	pb->muted = muted;
	push_job(pb, JOB_VOLUME, GST_STATE_VOID_PENDING, 0);
}

#endif /* LATTICE_HAVE_GST */
