/* lattice-voice-client.c - recording and playing voice messages (GStreamer)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only.  The recording pipeline is the library's
 * (lattice_voice_pipeline_description(): source, 48 kHz mono, a `level`
 * element, Opus in Ogg, a file in a private 0700 directory); this file
 * runs it, feeds the level reports to a LatticeWaveformBuilder, stops it
 * cleanly (EOS, so the Ogg file is complete) and hands the result to
 * lattice_chat_controller_send_voice_async(), which also wipes the
 * recording once it has been read.  Nothing here waits on the UI thread:
 * GStreamer starts, the private directory is made and the microphone opens
 * on a worker, the end of stream is watched for from the 50 ms bus poll, and
 * the pipeline is shut down (and a discarded recording wiped) on a worker.
 * The microphone is opened only when the user starts a recording
 * (lattice_voice_recorder_start()) and closed when it stops; nothing records
 * in the background.  Recordings longer than LATTICE_VOICE_MAX_DURATION_MS
 * stop by themselves, and so does one whose microphone goes away: what was
 * said until then is kept.
 *
 * Playback (the terminal; GTK plays through GtkMediaFile) is one
 * `playbin` at a time on a local, already decrypted file.
 */

#include "lattice-voice-client.h"
#include "lattice-video-client.h"

#include <gst/gst.h>

struct _LatticeVoiceRecorder
{
	GstElement               *pipeline;
	GstBus                   *bus;
	gchar                    *path;
	LatticeWaveformBuilder   *builder;
	LatticeVoiceRecorderFunc  func;
	gpointer                  user_data;
	guint                     poll_id;     /* bus messages while recording */
	guint                     limit_id;    /* the maximum duration */
	gint64                    started;     /* monotonic us, 0 until the source is open */
	gint64                    duration;    /* ms, once stopped */
	gboolean                  stopped;     /* stopped and shut down */
	gboolean                  stopping;    /* EOS sent, waiting for it */
	gint64                    deadline;    /* monotonic us: give up on EOS */
	GPtrArray                *waiters;     /* StopWaiter*, told when stopped */
	gboolean                  sending;     /* the send is in flight */
	gboolean                  starting;    /* the source is being opened on a worker */
	gboolean                  stop_asked;  /* stop asked for while starting */
	gboolean                  free_pending;/* freed while stopping or sending */
	gchar                    *error;       /* why there is no recording, for stop() */
	gchar                    *broken;      /* why it ended by itself; there may be a recording all the same */
	gboolean                  sent;
};

typedef struct
{
	LatticeVoiceRecorderDone done;
	gpointer                 user_data;
} StopWaiter;

static void finish_stop(LatticeVoiceRecorder *self);
static void on_stopped_for_send(LatticeVoiceRecorder *self, const GError *error, gpointer user_data);
static void recorder_destroy(LatticeVoiceRecorder *self);

/* recorders not destroyed yet (main thread only), and workers that close
 * one and wipe its file */
static guint live_recorders;
static GMutex teardown_lock;
static GCond teardown_cond;
static guint teardowns;

/* Workers only: the first gst_init() of a profile scans every plugin and
 * waits for the programs that do it, for seconds.  Any thread may ask, and
 * all but the first find it done. */
static gboolean
ensure_gst(
	GError **error
){
	return gst_init_check(NULL, NULL, error);
}

/* how long a recording that broke off has to finish its file */
#define BROKEN_US (2 * G_USEC_PER_SEC)

/* Level reports and errors, read from the bus (no watch, so stop() can wait). */
static gboolean
poll_bus(
	gpointer user_data
){
	LatticeVoiceRecorder *self = user_data;
	GstMessage *message;

	while ((message = gst_bus_pop(self->bus)) != NULL)
	{
		if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ELEMENT)
		{
			const GstStructure *s = gst_message_get_structure(message);

			if (gst_structure_has_name(s, "level") &&
			    lattice_waveform_builder_add_level_value(self->builder, gst_structure_get_value(s, "rms")) &&
			    self->func != NULL)
				self->func(self, FALSE, self->user_data);
		}
		else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR && self->broken == NULL && self->error == NULL)
		{
			g_autoptr(GError) error = NULL;

			gst_message_parse_error(message, &error, NULL);
			if (self->stopping)
			{
				self->error = g_strdup("the recording failed");
				gst_message_unref(message);
				finish_stop(self);
				return G_SOURCE_REMOVE;
			}
			/* it ends here, not when somebody presses Stop: the file is
			 * finished with what it has.  Elements further down say the
			 * same again; only the first is heard */
			self->broken = g_strdup(error != NULL ? error->message : "the recording failed");
			lattice_voice_recorder_stop_async(self, NULL, NULL);
			self->deadline = g_get_monotonic_time() + BROKEN_US;
			/* nothing was heard: no file worth waiting for */
			if (lattice_waveform_builder_get_n_levels(self->builder) == 0)
			{
				self->error = g_strdup(self->broken);
				self->deadline = 0;
			}
			/* stopping: it outlives a frontend that frees it here */
			if (self->func != NULL && !self->free_pending)
				self->func(self, TRUE, self->user_data);
		}
		else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS && self->stopping)
		{
			gst_message_unref(message);
			/* the file is whole, but nothing was heard before it broke off */
			if (self->broken != NULL && lattice_waveform_builder_get_n_levels(self->builder) == 0)
				self->error = g_strdup(self->broken);
			finish_stop(self);
			return G_SOURCE_REMOVE;
		}
		else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS)
		{
			gst_message_unref(message);
			/* a source that ended without an error: the file is whole */
			self->broken = g_strdup("the microphone went away");
			lattice_voice_recorder_stop_async(self, NULL, NULL);
			if (lattice_waveform_builder_get_n_levels(self->builder) == 0)
				self->error = g_strdup(self->broken);
			finish_stop(self);
			if (self->func != NULL)
				self->func(self, TRUE, self->user_data);
			return G_SOURCE_REMOVE;
		}
		gst_message_unref(message);
	}
	/* no end of stream in time: the file is incomplete */
	if (self->stopping && g_get_monotonic_time() >= self->deadline)
	{
		if (self->error == NULL)
			self->error = g_strdup(self->broken != NULL ? self->broken : "the recording did not finish");
		finish_stop(self);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static gboolean
on_limit(
	gpointer user_data
){
	LatticeVoiceRecorder *self = user_data;

	self->limit_id = 0;
	/* the frontend hears it (finished) and stops the recording itself */
	if (self->func != NULL)
		self->func(self, TRUE, self->user_data);
	return G_SOURCE_REMOVE;
}

/* What a worker makes for a recording */
typedef struct
{
	gchar      *source;
	gchar      *path;
	GstElement *pipeline;
} Start;

static void
start_free(
	gpointer data
){
	Start *s = data;

	g_clear_object(&s->pipeline);
	g_free(s->source);
	g_free(s->path);
	g_free(s);
}

/* the private directory, the pipeline and the source, all of which may wait */
static void
start_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Start *s = data;
	g_autofree gchar *description = NULL;
	GError *error = NULL;

	(void)source;
	(void)cancellable;
	if (!ensure_gst(&error) || (s->path = lattice_voice_recording_path_new(&error)) == NULL ||
	    (description = lattice_voice_pipeline_description(s->source, s->path, &error)) == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	s->pipeline = gst_parse_launch(description, &error);
	if (s->pipeline != NULL)
		gst_object_ref_sink(s->pipeline);
	if (error != NULL)
	{
		g_clear_object(&s->pipeline);
		g_task_return_error(task, error);
	}
	else if (gst_element_set_state(s->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the microphone could not be opened");
	else
		g_task_return_boolean(task, TRUE);
}

/* the source is open (or not): a failure ends the recording */
static void
on_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeVoiceRecorder *self = user_data;
	Start *s = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;

	(void)source;
	self->starting = FALSE;
	self->path = g_steal_pointer(&s->path);
	self->pipeline = g_steal_pointer(&s->pipeline);
	self->started = g_get_monotonic_time();
	if (!g_task_propagate_boolean(G_TASK(result), &error))
		self->error = g_strdup(error->message);
	if (self->free_pending)
	{
		recorder_destroy(self);
		return;
	}
	if (self->error == NULL)
	{
		self->bus = gst_element_get_bus(self->pipeline);
		self->poll_id = g_timeout_add(50, poll_bus, self);
		self->limit_id = g_timeout_add((guint)LATTICE_VOICE_MAX_DURATION_MS, on_limit, self);
	}
	if (self->stop_asked)
	{
		self->stop_asked = FALSE;
		lattice_voice_recorder_stop_async(self, NULL, NULL);
		return;
	}
	/* the frontend hears of a failure as the end of the recording */
	if (self->error != NULL && self->func != NULL)
		self->func(self, TRUE, self->user_data);
}

/*
 * lattice_voice_recorder_start:
 *
 * Opens @source (NULL: the microphone through `autoaudiosrc`) and starts
 * recording into a fresh private file, on a worker thread.  @func hears
 * every level report, and the end when it comes by itself: the longest
 * recording, a source that does not open, one that goes away.  The stop then
 * says what there is.
 */
LatticeVoiceRecorder *
lattice_voice_recorder_start(
	const gchar              *source,
	LatticeVoiceRecorderFunc  func,
	gpointer                  user_data
){
	LatticeVoiceRecorder *self = g_new0(LatticeVoiceRecorder, 1);
	g_autoptr(GTask) task = g_task_new(NULL, NULL, on_started, self);
	Start *s = g_new0(Start, 1);

	live_recorders++;
	self->func = func;
	self->user_data = user_data;
	self->builder = lattice_waveform_builder_new();
	self->starting = TRUE;
	s->source = g_strdup(source != NULL ? source : "autoaudiosrc");
	g_task_set_task_data(task, s, start_free);
	g_task_run_in_thread(task, start_thread);
	return self;
}

/* the pipeline set to NULL (the source closed) on a worker thread */
static void
shutdown_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	if (data != NULL)
		gst_element_set_state(GST_ELEMENT(data), GST_STATE_NULL);
	g_task_return_boolean(task, TRUE);
}

/* stopped: the waiters hear it (unless the recorder was freed meanwhile) */
static void
on_shut_down(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeVoiceRecorder *self = user_data;
	g_autoptr(GPtrArray) waiters = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	(void)source;
	(void)result;
	self->stopped = TRUE;
	waiters = g_steal_pointer(&self->waiters);
	if (self->error != NULL)
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, self->error);
	/* still "stopping" while they are told: one that frees the recorder
	 * only marks it, and it is destroyed below.  A send that was asked for
	 * goes on all the same */
	for (i = 0; waiters != NULL && i < waiters->len; i++)
	{
		StopWaiter *w = g_ptr_array_index(waiters, i);

		if (!self->free_pending || w->done == on_stopped_for_send)
			w->done(self, error, w->user_data);
	}
	self->stopping = FALSE;
	if (self->free_pending && !self->sending)
		recorder_destroy(self);
}

/* the end of stream (or an error, or the deadline): shut the pipeline down */
static void
finish_stop(
	LatticeVoiceRecorder *self
){
	g_autoptr(GTask) task = NULL;

	if (self->poll_id != 0)
		g_source_remove(self->poll_id);
	self->poll_id = 0;
	task = g_task_new(NULL, NULL, on_shut_down, self);
	/* one that never started has none */
	if (self->pipeline != NULL)
		g_task_set_task_data(task, gst_object_ref(self->pipeline), gst_object_unref);
	g_task_run_in_thread(task, shutdown_thread);
}

/*
 * eos_thread:
 *
 * Sending the end of stream holds the pipeline's state and waits for the
 * source, which may wait for the file, which may wait for the pipeline to get
 * to its state: for ever, when it is sent before all of it plays (a stop right
 * after the start).  So that is waited for first, and all of it on a worker.
 * What never plays gets no end; the deadline of the stop ends it.
 */
static void
eos_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	GstState state = GST_STATE_NULL;

	(void)source;
	(void)cancellable;
	if (gst_element_get_state(GST_ELEMENT(data), &state, NULL, 4 * GST_SECOND) != GST_STATE_CHANGE_FAILURE && state == GST_STATE_PLAYING)
		(void)gst_element_send_event(GST_ELEMENT(data), gst_event_new_eos());
	g_task_return_boolean(task, TRUE);
}

/*
 * lattice_voice_recorder_stop_async:
 *
 * Ends the stream (EOS, watched for up to five seconds from the bus poll,
 * so the Ogg file is complete) and closes the source on a worker thread;
 * @done hears the outcome.  Never waits on the caller's thread.  Safe to
 * call twice; a stopped recorder answers at once.
 */
void
lattice_voice_recorder_stop_async(
	LatticeVoiceRecorder     *self,
	LatticeVoiceRecorderDone  done,
	gpointer                  user_data
){
	StopWaiter *waiter;

	if (self->stopped)
	{
		g_autoptr(GError) error = NULL;

		if (self->error != NULL)
			error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, self->error);
		if (done != NULL)
			done(self, error, user_data);
		return;
	}
	if (self->waiters == NULL)
		self->waiters = g_ptr_array_new_with_free_func(g_free);
	if (done != NULL)
	{
		waiter = g_new0(StopWaiter, 1);
		waiter->done = done;
		waiter->user_data = user_data;
		g_ptr_array_add(self->waiters, waiter);
	}
	if (self->stopping)
		return;
	if (self->starting)
	{
		self->stop_asked = TRUE;
		return;
	}
	self->stopping = TRUE;
	self->duration = (g_get_monotonic_time() - self->started) / 1000;
	self->deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	if (self->limit_id != 0)
		g_source_remove(self->limit_id);
	self->limit_id = 0;
	/* the pipeline already failed: no stream to end */
	if (self->error != NULL)
	{
		finish_stop(self);
		return;
	}
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, NULL, NULL);

		g_task_set_task_data(task, gst_object_ref(self->pipeline), gst_object_unref);
		g_task_run_in_thread(task, eos_thread);
	}
	if (self->poll_id == 0)
		self->poll_id = g_timeout_add(50, poll_bus, self);
}

/* Why the recording ended by itself (the microphone went away), or NULL;
 * what was recorded until then is there when the stop had no error. */
const gchar *
lattice_voice_recorder_get_broken(
	LatticeVoiceRecorder *self
){
	return self->broken;
}

/* NULL while the source is being opened. */
const gchar *
lattice_voice_recorder_get_path(
	LatticeVoiceRecorder *self
){
	return self->path;
}

/* Milliseconds recorded so far (or in all, once stopped). */
gint64
lattice_voice_recorder_get_duration(
	LatticeVoiceRecorder *self
){
	if (self->stopped || self->stopping)
		return self->duration;
	return self->started != 0 ? (g_get_monotonic_time() - self->started) / 1000 : 0;
}

/* The newest level (0..1), for a meter. */
gdouble
lattice_voice_recorder_get_level(
	LatticeVoiceRecorder *self
){
	return lattice_waveform_builder_get_last_level(self->builder);
}

/* The waveform so far, LATTICE_VOICE_WAVEFORM_POINTS at most (free it). */
guint16 *
lattice_voice_recorder_get_waveform(
	LatticeVoiceRecorder *self,
	guint                *n_points
){
	return lattice_waveform_builder_finish(self->builder, LATTICE_VOICE_WAVEFORM_POINTS, n_points);
}

typedef struct
{
	LatticeVoiceRecorder     *self;
	LatticeChatController    *controller;
	LatticeVoiceRecorderDone  done;
	gpointer                  user_data;
} SendJob;

static void
on_voice_queued(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SendJob *job = user_data;
	LatticeVoiceRecorder *self = job->self;
	g_autoptr(GError) error = NULL;

	if (lattice_chat_controller_send_file_finish(LATTICE_CHAT_CONTROLLER(source), result, &error))
		self->sent = TRUE;
	self->sending = FALSE;
	if (self->free_pending)
		recorder_destroy(self);
	else if (job->done != NULL)
		job->done(self, error, job->user_data);
	g_object_unref(job->controller);
	g_free(job);
}

static void
on_stopped_for_send(
	LatticeVoiceRecorder *self,
	const GError         *error,
	gpointer              user_data
){
	SendJob *job = user_data;
	g_autofree guint16 *waveform = NULL;
	guint n = 0;

	if (error != NULL)
	{
		self->sending = FALSE;
		if (job->done != NULL && !self->free_pending)
			job->done(self, error, job->user_data);
		g_object_unref(job->controller);
		g_free(job);
		return;
	}
	waveform = lattice_voice_recorder_get_waveform(self, &n);
	lattice_chat_controller_send_voice_async(job->controller, self->path, MAX(self->duration, 1), waveform, n, NULL,
	                                         on_voice_queued, job);
}

/*
 * lattice_voice_recorder_send_async:
 *
 * Stops if needed and sends the recording through @controller (the file
 * checked on a worker thread); the library wipes it once it has read it.
 * @done hears the outcome; freeing the recorder meanwhile is safe (then
 * @done is not called).
 */
void
lattice_voice_recorder_send_async(
	LatticeVoiceRecorder     *self,
	LatticeChatController    *controller,
	LatticeVoiceRecorderDone  done,
	gpointer                  user_data
){
	SendJob *job;

	if (self->sending)
		return;
	self->sending = TRUE;
	job = g_new0(SendJob, 1);
	job->self = self;
	job->controller = g_object_ref(controller);
	job->done = done;
	job->user_data = user_data;
	lattice_voice_recorder_stop_async(self, on_stopped_for_send, job);
}

/* the pipeline shut down and, when it was not sent, the recording wiped:
 * both on a worker thread */
typedef struct
{
	GstElement *pipeline;   /* (nullable) */
	gchar      *path;       /* (nullable) a recording to discard */
} Teardown;

static void
teardown_free(
	gpointer data
){
	Teardown *t = data;

	if (t->pipeline != NULL)
		gst_object_unref(t->pipeline);
	g_free(t->path);
	g_free(t);
}

static void
teardown_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Teardown *t = data;

	(void)source;
	(void)cancellable;
	if (t->pipeline != NULL)
		gst_element_set_state(t->pipeline, GST_STATE_NULL);
	if (t->path != NULL)
		lattice_voice_recording_discard(t->path);
	g_mutex_lock(&teardown_lock);
	teardowns--;
	g_cond_broadcast(&teardown_cond);
	g_mutex_unlock(&teardown_lock);
	g_task_return_boolean(task, TRUE);
}

static void
recorder_destroy(
	LatticeVoiceRecorder *self
){
	g_autoptr(GTask) task = NULL;
	Teardown *t;

	if (self->limit_id != 0)
		g_source_remove(self->limit_id);
	if (self->poll_id != 0)
		g_source_remove(self->poll_id);
	live_recorders--;
	t = g_new0(Teardown, 1);
	if (self->pipeline != NULL && !self->stopped)
		t->pipeline = gst_object_ref(self->pipeline);
	if (!self->sent)
		t->path = g_strdup(self->path);
	if (t->pipeline != NULL || t->path != NULL)
	{
		task = g_task_new(NULL, NULL, NULL, NULL);
		g_task_set_task_data(task, t, teardown_free);
		g_mutex_lock(&teardown_lock);
		teardowns++;
		g_mutex_unlock(&teardown_lock);
		g_task_run_in_thread(task, teardown_thread);
	}
	else
		teardown_free(t);
	g_clear_object(&self->bus);
	g_clear_object(&self->pipeline);
	g_clear_pointer(&self->waiters, g_ptr_array_unref);
	g_clear_object(&self->builder);
	g_free(self->path);
	g_free(self->error);
	g_free(self->broken);
	g_free(self);
}

/* Closes the source and wipes the recording unless it was sent (the
 * library wipes those), off the UI thread.  While a stop or a send is in
 * flight, that finishes first and nobody is called back. */
void
lattice_voice_recorder_free(
	LatticeVoiceRecorder *self
){
	if (self == NULL)
		return;
	if (self->stopping || self->sending || self->starting)
	{
		self->free_pending = TRUE;
		return;
	}
	recorder_destroy(self);
}

gboolean
lattice_voice_client_is_busy(
	gboolean *main_context
){
	gboolean busy;

	*main_context = live_recorders > 0;
	g_mutex_lock(&teardown_lock);
	busy = teardowns > 0;
	g_mutex_unlock(&teardown_lock);
	return busy || *main_context;
}

/* Waits for the workers, five seconds at most: the end of the program. */
void
lattice_voice_client_flush(void)
{
	gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

	g_mutex_lock(&teardown_lock);
	while (teardowns > 0 && g_cond_wait_until(&teardown_cond, &teardown_lock, until))
		;
	g_mutex_unlock(&teardown_lock);
}

/* ── playback ────────────────────────────────────────────────────────── */

static GstElement *player;          /* NULL while it starts, too */
static gboolean player_starting;
static guint player_turn;           /* tells a start that was stopped from the current one */
static gdouble player_volume = 1.0;
static guint player_watch;
static LatticeVoicePlayEnded player_ended;
static gpointer player_ended_data;

/* the player shut down (its threads joined, the device closed) on a worker */
static void
player_shutdown_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	gst_element_set_state(GST_ELEMENT(data), GST_STATE_NULL);
	g_task_return_boolean(task, TRUE);
}

static void
shut_down(
	GstElement *element   /* taken */
){
	g_autoptr(GTask) task = g_task_new(NULL, NULL, NULL, NULL);

	g_task_set_task_data(task, element, gst_object_unref);
	g_task_run_in_thread(task, player_shutdown_thread);
}

/* it stopped by itself: at its end, or with @error */
static void
play_over(
	const GError *error
){
	LatticeVoicePlayEnded ended = player_ended;
	gpointer data = player_ended_data;

	lattice_voice_play_stop();
	if (ended != NULL)
		ended(error, data);
}

static gboolean
on_player_bus(
	GstBus     *bus,
	GstMessage *message,
	gpointer    user_data
){
	(void)bus;
	(void)user_data;
	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR)
	{
		g_autoptr(GError) why = NULL;
		g_autoptr(GError) error = NULL;

		gst_message_parse_error(message, &why, NULL);
		error = g_error_new(LATTICE_ERROR, LATTICE_ERROR_FAILED, "The sound cannot be played: %s",
		                    why != NULL ? why->message : "GStreamer stopped");
		player_watch = 0;
		play_over(error);
		return G_SOURCE_REMOVE;
	}
	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS)
	{
		player_watch = 0;
		play_over(NULL);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

typedef struct
{
	gchar      *path;
	guint       turn;
	gdouble     volume;
	GstElement *element;
} PlayStart;

static void
play_start_free(
	gpointer data
){
	PlayStart *p = data;

	g_clear_object(&p->element);
	g_free(p->path);
	g_free(p);
}

static void
play_start_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	PlayStart *p = data;
	g_autofree gchar *uri = NULL;
	GError *error = NULL;

	(void)source;
	(void)cancellable;
	/* players go by the content: a "sound" that is a list of addresses would
	 * be opened as one */
	{
		g_autoptr(GMappedFile) file = g_mapped_file_new(p->path, FALSE, &error);
		g_autoptr(GBytes) bytes = file != NULL ? g_mapped_file_get_bytes(file) : NULL;

		if (bytes == NULL || !lattice_media_check_playable(bytes, &error))
		{
			g_prefix_error_literal(&error, "The sound cannot be played: ");
			g_task_return_error(task, error);
			return;
		}
	}
	if (!ensure_gst(&error) || (uri = g_filename_to_uri(p->path, NULL, &error)) == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	p->element = gst_element_factory_make("playbin", NULL);
	if (p->element == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "GStreamer's playbin is missing");
		return;
	}
	gst_object_ref_sink(p->element);
	lattice_video_guard_pipeline(p->element, LATTICE_VIDEO_GUARD_FILE);
	/* sound only: a file that claims to be audio may hold a picture track,
	 * for which playbin would open a window (GST_PLAY_FLAG_AUDIO,
	 * GST_PLAY_FLAG_SOFT_VOLUME) */
	g_object_set(p->element, "uri", uri, "flags", 0x12, "volume", p->volume, NULL);
	if (gst_element_set_state(p->element, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
	{
		(void)gst_element_set_state(p->element, GST_STATE_NULL);
		g_clear_object(&p->element);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "The sound cannot be played");
		return;
	}
	g_task_return_boolean(task, TRUE);
}

static void
on_play_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PlayStart *p = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;
	gboolean ok = g_task_propagate_boolean(G_TASK(result), &error);

	(void)source;
	(void)user_data;
	/* stopped meanwhile, or something else plays */
	if (p->turn != player_turn)
	{
		if (p->element != NULL)
			shut_down(g_steal_pointer(&p->element));
		return;
	}
	player_starting = FALSE;
	if (!ok)
	{
		play_over(error);
		return;
	}
	player = g_steal_pointer(&p->element);
	g_object_set(player, "volume", player_volume, NULL);
	{
		g_autoptr(GstBus) bus = gst_element_get_bus(player);

		player_watch = gst_bus_add_watch(bus, on_player_bus, NULL);
	}
}

/*
 * lattice_voice_play_file:
 *
 * Plays a local file (stopping whatever played), started on a worker
 * thread.  @ended hears when it stopped by itself: with NULL at its end,
 * with why when it could not be played or broke off.
 */
void
lattice_voice_play_file(
	const gchar           *path,
	LatticeVoicePlayEnded  ended,
	gpointer               user_data
){
	g_autoptr(GTask) task = NULL;
	PlayStart *p = g_new0(PlayStart, 1);

	lattice_voice_play_stop();
	player_starting = TRUE;
	player_ended = ended;
	player_ended_data = user_data;
	p->path = g_strdup(path);
	p->turn = player_turn;
	p->volume = player_volume;
	task = g_task_new(NULL, NULL, on_play_started, NULL);
	g_task_set_task_data(task, p, play_start_free);
	g_task_run_in_thread(task, play_start_thread);
}

void
lattice_voice_play_stop(void)
{
	/* a start still on its way finds that it is not wanted */
	player_turn++;
	player_starting = FALSE;
	player_ended = NULL;
	player_ended_data = NULL;
	if (player_watch != 0)
		g_source_remove(player_watch);
	player_watch = 0;
	if (player != NULL)
		shut_down(g_steal_pointer(&player));
}

gboolean
lattice_voice_is_playing(void)
{
	return player != NULL || player_starting;
}

/* Where the playback is, in ms; FALSE while it cannot say. */
gboolean
lattice_voice_play_get_position(
	gint64 *position_ms,
	gint64 *duration_ms
){
	gint64 position = 0;
	gint64 duration = 0;

	if (player == NULL || !gst_element_query_position(player, GST_FORMAT_TIME, &position) ||
	    !gst_element_query_duration(player, GST_FORMAT_TIME, &duration) || duration <= 0)
		return FALSE;
	*position_ms = CLAMP(position, 0, duration) / GST_MSECOND;
	*duration_ms = duration / GST_MSECOND;
	return TRUE;
}

/* How loud what plays is, and what plays next: 0..1. */
void
lattice_voice_play_set_volume(
	gdouble volume
){
	player_volume = CLAMP(volume, 0.0, 1.0);
	if (player != NULL)
		g_object_set(player, "volume", player_volume, NULL);
}

gdouble
lattice_voice_play_get_volume(void)
{
	return player_volume;
}

/* Goes to a share (0..1) of what plays. */
void
lattice_voice_play_seek(
	gdouble fraction
){
	gint64 duration = 0;

	if (player == NULL || !gst_element_query_duration(player, GST_FORMAT_TIME, &duration) || duration <= 0)
		return;
	(void)gst_element_seek_simple(player, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT,
	                              (gint64)(CLAMP(fraction, 0.0, 1.0) * (gdouble)duration));
}
