/* lattice-call-recorder.c - a call's audio, mixed into a WAV file for AI call notes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Only ever started by lattice_call_start_recording_async(), which the
 * user agreed to and the room was told about (lattice-commands-ai.c).
 *
 * The recording is its own pipeline, apart from the call's:
 *
 *   audiotestsrc (silence, live: keeps the mixer's clock running)  -.
 *   microphone ! convert ! resample ! caps ! volume (mute) ! queue  -+-> audiomixer
 *   appsrc (one per remote audio track) ! convert ! resample ! caps -'      |
 *                                                                           v
 *            audioconvert ! audioresample ! 16 kHz mono S16 ! wavenc ! filesink
 *
 * Remote audio reaches it from the call's own pipeline: each remote audio
 * track plays through a tee whose second branch is an appsink
 * (lattice-call-rtc.c); its samples are pushed here, from GStreamer's
 * streaming threads, so the recorder is thread-safe (one mutex) and
 * reference-counted.  A track's branch is made when its first sample
 * arrives.  The microphone is a second capture of the chosen device,
 * silenced while the call's microphone is muted.
 *
 * Stopping sends end-of-stream through every source and waits (on the
 * main context, at most STOP_TIMEOUT_MS) for the file to be finished, so
 * wavenc writes a correct header.
 */

#include "call/lattice-call-private.h"

#ifdef LATTICE_HAVE_CALLS

#include <gst/gst.h>
#include <gst/app/gstappsrc.h>

/* every branch is converted to this before the mixer */
#define RECORD_CAPS "audio/x-raw,format=S16LE,layout=interleaved,rate=16000,channels=1"

/* longest wait for the file to be finished */
#define STOP_TIMEOUT_MS (5000)

struct _LatticeCallRecorder
{
	gint        ref_count;   /* atomic */
	GMutex      lock;        /* everything below */
	GstElement *pipeline;    /* NULL once stopping */
	GstElement *mixer;       /* owned by the pipeline */
	GstElement *mic_volume;  /* owned by the pipeline, or NULL without a microphone */
	GHashTable *tracks;      /* track key -> GstElement appsrc (ref) */
	gchar      *path;
	gboolean    muted;
};

/**
 * lattice_call_recorder_ref:
 * @self: a #LatticeCallRecorder
 *
 * Returns: @self, with one more reference
 */
LatticeCallRecorder *
lattice_call_recorder_ref(
	LatticeCallRecorder *self
){
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lattice_call_recorder_unref:
 * @self: a #LatticeCallRecorder
 *
 * Drops a reference; the last one stops the pipeline without waiting.
 */
void
lattice_call_recorder_unref(
	LatticeCallRecorder *self
){
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	if (self->pipeline != NULL)
	{
		gst_element_set_state(self->pipeline, GST_STATE_NULL);
		gst_object_unref(self->pipeline);
	}
	g_hash_table_unref(self->tracks);
	g_mutex_clear(&self->lock);
	g_free(self->path);
	g_free(self);
}

/* @a ! @b, adding @b to the pipeline first; FALSE when @b is missing */
static gboolean
add_link(
	GstElement  *pipeline,
	GstElement **last,
	GstElement  *next
){
	if (next == NULL)
		return FALSE;
	gst_bin_add(GST_BIN(pipeline), next);
	if (*last != NULL && !gst_element_link(*last, next))
		return FALSE;
	*last = next;
	return TRUE;
}

static GstElement *
record_caps(void)
{
	GstElement *filter = gst_element_factory_make("capsfilter", NULL);
	g_autoptr(GstCaps) caps = gst_caps_from_string(RECORD_CAPS);

	if (filter != NULL)
		g_object_set(filter, "caps", caps, NULL);
	return filter;
}

/* @first ! convert ! resample ! caps [! volume] ! queue ! mixer */
static gboolean
add_branch(
	LatticeCallRecorder  *self,
	GstElement           *first,
	GstElement          **volume
){
	GstElement *last = NULL;

	if (!add_link(self->pipeline, &last, first) ||
	    !add_link(self->pipeline, &last, gst_element_factory_make("audioconvert", NULL)) ||
	    !add_link(self->pipeline, &last, gst_element_factory_make("audioresample", NULL)) ||
	    !add_link(self->pipeline, &last, record_caps()))
		return FALSE;
	if (volume != NULL)
	{
		*volume = gst_element_factory_make("volume", NULL);
		if (!add_link(self->pipeline, &last, *volume))
			return FALSE;
	}
	if (!add_link(self->pipeline, &last, gst_element_factory_make("queue", NULL)))
		return FALSE;
	return gst_element_link(last, self->mixer);
}

/**
 * lattice_call_recorder_new:
 * @path: the WAV file to write (in a private directory)
 * @microphone: (transfer full) (nullable): the microphone's source, or
 *   %NULL to record the other participants only
 * @error: return location for a #GError
 *
 * Starts recording: the microphone and, as they are pushed, the remote
 * tracks (lattice_call_recorder_push()), mixed into @path.
 *
 * Returns: (transfer full) (nullable): the recorder, or %NULL with
 *   @error set when an element is missing or the file cannot be opened
 */
LatticeCallRecorder *
lattice_call_recorder_new(
	const gchar  *path,
	GstElement   *microphone,
	GError      **error
){
	LatticeCallRecorder *self;
	GstElement *silence;
	GstElement *last;
	GstElement *sink;

	g_return_val_if_fail(path != NULL && g_path_is_absolute(path), NULL);
	self = g_new0(LatticeCallRecorder, 1);
	self->ref_count = 1;
	g_mutex_init(&self->lock);
	self->tracks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, gst_object_unref);
	self->path = g_strdup(path);
	if (microphone != NULL)
		gst_object_ref_sink(microphone);
	if (!lattice_call_gst_init_internal(error))
		goto fail;
	self->pipeline = gst_pipeline_new("lattice-call-recorder");
	self->mixer = gst_element_factory_make("audiomixer", NULL);
	if (self->mixer == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "recording needs GStreamer's audiomixer (gstreamer1-plugins-base)");
		goto fail;
	}
	gst_bin_add(GST_BIN(self->pipeline), self->mixer);

	/* mixer ! convert ! resample ! caps ! wavenc ! filesink */
	last = self->mixer;
	sink = gst_element_factory_make("filesink", NULL);
	if (sink != NULL)
		g_object_set(sink, "location", path, "sync", FALSE, NULL);
	if (!add_link(self->pipeline, &last, gst_element_factory_make("audioconvert", NULL)) ||
	    !add_link(self->pipeline, &last, gst_element_factory_make("audioresample", NULL)) ||
	    !add_link(self->pipeline, &last, record_caps()) ||
	    !add_link(self->pipeline, &last, gst_element_factory_make("wavenc", NULL)) ||
	    !add_link(self->pipeline, &last, sink))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "recording needs GStreamer's wavenc and filesink (gstreamer1-plugins-good)");
		goto fail;
	}

	/* silence keeps time while nobody speaks */
	silence = gst_element_factory_make("audiotestsrc", NULL);
	if (silence != NULL)
		g_object_set(silence, "is-live", TRUE, "wave", 4 /* silence */, NULL);
	if (!add_branch(self, silence, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "recording needs GStreamer's audiotestsrc and audioconvert");
		goto fail;
	}
	if (microphone != NULL)
	{
		GstElement *mic = g_steal_pointer(&microphone);
		gboolean added = add_branch(self, mic, &self->mic_volume);

		/* the pipeline holds its own reference now */
		gst_object_unref(mic);
		if (!added)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the microphone cannot be recorded");
			goto fail;
		}
	}
	if (gst_element_set_state(self->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "cannot start recording to %s", path);
		goto fail;
	}
	return self;

fail:
	if (microphone != NULL)
		gst_object_unref(microphone);
	lattice_call_recorder_unref(self);
	return NULL;
}

/**
 * lattice_call_recorder_get_path:
 * @self: a #LatticeCallRecorder
 *
 * Returns: (transfer none): the file being written
 */
const gchar *
lattice_call_recorder_get_path(
	LatticeCallRecorder *self
){
	return self->path;
}

/**
 * lattice_call_recorder_set_mic_muted:
 * @self: a #LatticeCallRecorder
 * @muted: whether the microphone is muted in the call
 *
 * What is muted in the call is not recorded either.
 */
void
lattice_call_recorder_set_mic_muted(
	LatticeCallRecorder *self,
	gboolean             muted
){
	g_mutex_lock(&self->lock);
	self->muted = muted;
	if (self->mic_volume != NULL)
		g_object_set(self->mic_volume, "mute", muted, NULL);
	g_mutex_unlock(&self->lock);
}

/* a new remote track: appsrc ! ... ! mixer, under the lock */
static GstElement *
add_track(
	LatticeCallRecorder *self,
	const gchar         *key,
	GstCaps             *caps
){
	GstElement *src = gst_element_factory_make("appsrc", NULL);

	if (src == NULL)
		return NULL;
	g_object_set(src, "is-live", TRUE, "do-timestamp", TRUE, "format", GST_FORMAT_TIME, "caps", caps,
	             "max-bytes", (guint64)(1 << 20), "block", FALSE, NULL);
	gst_object_ref(src);
	if (!add_branch(self, src, NULL))
	{
		gst_object_unref(src);
		return NULL;
	}
	gst_bin_sync_children_states(GST_BIN(self->pipeline));
	g_hash_table_insert(self->tracks, g_strdup(key), src);
	return src;
}

/**
 * lattice_call_recorder_push:
 * @self: a #LatticeCallRecorder
 * @key: the remote track it is from
 * @sample: decoded audio from that track
 *
 * Adds a remote track's audio to the recording.  Called from GStreamer's
 * streaming threads; does nothing once stopping.
 */
void
lattice_call_recorder_push(
	LatticeCallRecorder *self,
	const gchar         *key,
	GstSample           *sample
){
	GstBuffer *buffer = gst_sample_get_buffer(sample);
	GstElement *src;

	if (buffer == NULL || key == NULL)
		return;
	g_mutex_lock(&self->lock);
	if (self->pipeline == NULL)
	{
		g_mutex_unlock(&self->lock);
		return;
	}
	src = g_hash_table_lookup(self->tracks, key);
	if (src == NULL && gst_sample_get_caps(sample) != NULL)
		src = add_track(self, key, gst_sample_get_caps(sample));
	if (src != NULL)
	{
		/* the recorder's clock times it, not the call's */
		GstBuffer *copy = gst_buffer_copy(buffer);

		GST_BUFFER_PTS(copy) = GST_CLOCK_TIME_NONE;
		GST_BUFFER_DTS(copy) = GST_CLOCK_TIME_NONE;
		gst_app_src_push_buffer(GST_APP_SRC(src), copy);
	}
	g_mutex_unlock(&self->lock);
}

/* ── stopping ────────────────────────────────────────────────────────── */

typedef struct
{
	GstElement *pipeline;   /* ref */
	guint       watch;
	guint       timeout;
	gchar      *error;
} Stop;

static void
stop_free(
	Stop *stop
){
	if (stop->watch != 0)
		g_source_remove(stop->watch);
	if (stop->timeout != 0)
		g_source_remove(stop->timeout);
	gst_element_set_state(stop->pipeline, GST_STATE_NULL);
	gst_object_unref(stop->pipeline);
	g_free(stop->error);
	g_free(stop);
}

static void
stop_done(
	GTask *task
){
	Stop *stop = g_task_get_task_data(task);

	/* whichever came first: the other one does not fire again */
	if (stop->watch != 0)
	{
		g_source_remove(stop->watch);
		stop->watch = 0;
	}
	if (stop->timeout != 0)
	{
		g_source_remove(stop->timeout);
		stop->timeout = 0;
	}
	if (stop->error != NULL)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "recording: %s", stop->error);
	else
		g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static gboolean
on_stop_bus(
	GstBus     *bus,
	GstMessage *message,
	gpointer    data
){
	GTask *task = data;
	Stop *stop = g_task_get_task_data(task);

	(void)bus;
	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR)
	{
		g_autoptr(GError) error = NULL;

		gst_message_parse_error(message, &error, NULL);
		stop->error = g_strdup(error != NULL ? error->message : "failed");
	}
	else if (GST_MESSAGE_TYPE(message) != GST_MESSAGE_EOS)
		return G_SOURCE_CONTINUE;
	stop->watch = 0;
	stop_done(task);
	return G_SOURCE_REMOVE;
}

static gboolean
on_stop_timeout(
	gpointer data
){
	GTask *task = data;
	Stop *stop = g_task_get_task_data(task);

	/* finished or not, the file is closed now (the header may be short) */
	stop->timeout = 0;
	stop_done(task);
	return G_SOURCE_REMOVE;
}

/**
 * lattice_call_recorder_stop_async:
 * @self: a #LatticeCallRecorder
 * @callback: called once the file is finished
 * @user_data: data for @callback
 *
 * Ends the recording: end-of-stream through every source, then the file
 * is closed.  Never blocks the main context.
 */
void
lattice_call_recorder_stop_async(
	LatticeCallRecorder *self,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(NULL, NULL, callback, user_data);
	Stop *stop;
	GHashTableIter it;
	gpointer src;
	g_autoptr(GstBus) bus = NULL;

	g_mutex_lock(&self->lock);
	if (self->pipeline == NULL)
	{
		g_mutex_unlock(&self->lock);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	stop = g_new0(Stop, 1);
	stop->pipeline = g_steal_pointer(&self->pipeline);
	self->mic_volume = NULL;
	g_hash_table_iter_init(&it, self->tracks);
	while (g_hash_table_iter_next(&it, NULL, &src))
		gst_app_src_end_of_stream(GST_APP_SRC(src));
	g_hash_table_remove_all(self->tracks);
	g_mutex_unlock(&self->lock);

	g_task_set_task_data(task, stop, (GDestroyNotify)stop_free);
	bus = gst_element_get_bus(stop->pipeline);
	stop->watch = gst_bus_add_watch(bus, on_stop_bus, task);
	stop->timeout = g_timeout_add(STOP_TIMEOUT_MS, on_stop_timeout, task);
	/* the live sources (silence, microphone) end too */
	gst_element_send_event(stop->pipeline, gst_event_new_eos());
}

/**
 * lattice_call_recorder_stop_finish:
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the file was finished cleanly
 */
gboolean
lattice_call_recorder_stop_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_boolean(G_TASK(result), error);
}

#endif /* LATTICE_HAVE_CALLS */
