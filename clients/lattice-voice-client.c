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
 * lattice_chat_controller_send_voice(), which also wipes the recording
 * once it has been read.  The microphone is opened only when the user
 * starts a recording (lattice_voice_recorder_start()) and closed when it
 * stops; nothing records in the background.  Recordings longer than
 * LATTICE_VOICE_MAX_DURATION_MS stop by themselves.
 *
 * Playback (the terminal; GTK plays through GtkMediaFile) is one
 * `playbin` at a time on a local, already decrypted file.
 */

#include "lattice-voice-client.h"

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
	gint64                    started;     /* monotonic us */
	gint64                    duration;    /* ms, once stopped */
	gboolean                  stopped;
	gchar                    *error;       /* a pipeline error, for stop() */
	gboolean                  sent;
};

static void
ensure_gst(void)
{
	if (!gst_is_initialized())
		gst_init(NULL, NULL);
}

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
		else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR && self->error == NULL)
		{
			g_autoptr(GError) error = NULL;

			gst_message_parse_error(message, &error, NULL);
			self->error = g_strdup(error != NULL ? error->message : "the recording failed");
		}
		gst_message_unref(message);
	}
	return G_SOURCE_CONTINUE;
}

static gboolean
on_limit(
	gpointer user_data
){
	LatticeVoiceRecorder *self = user_data;

	self->limit_id = 0;
	(void)lattice_voice_recorder_stop(self, NULL);
	if (self->func != NULL)
		self->func(self, TRUE, self->user_data);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_voice_recorder_start:
 *
 * Opens @source (NULL: the microphone through `autoaudiosrc`) and starts
 * recording into a fresh private file.  @func hears every level report.
 */
LatticeVoiceRecorder *
lattice_voice_recorder_start(
	const gchar              *source,
	LatticeVoiceRecorderFunc  func,
	gpointer                  user_data,
	GError                  **error
){
	LatticeVoiceRecorder *self;
	g_autofree gchar *description = NULL;

	ensure_gst();
	self = g_new0(LatticeVoiceRecorder, 1);
	self->func = func;
	self->user_data = user_data;
	self->builder = lattice_waveform_builder_new();
	self->path = lattice_voice_recording_path_new(error);
	if (self->path == NULL)
	{
		lattice_voice_recorder_free(self);
		return NULL;
	}
	description = lattice_voice_pipeline_description(source != NULL ? source : "autoaudiosrc", self->path, error);
	if (description == NULL)
	{
		lattice_voice_recorder_free(self);
		return NULL;
	}
	self->pipeline = gst_parse_launch(description, error);
	if (self->pipeline == NULL)
	{
		lattice_voice_recorder_free(self);
		return NULL;
	}
	self->bus = gst_element_get_bus(self->pipeline);
	if (gst_element_set_state(self->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the microphone could not be opened");
		lattice_voice_recorder_free(self);
		return NULL;
	}
	self->started = g_get_monotonic_time();
	self->poll_id = g_timeout_add(50, poll_bus, self);
	self->limit_id = g_timeout_add((guint)LATTICE_VOICE_MAX_DURATION_MS, on_limit, self);
	return self;
}

/*
 * lattice_voice_recorder_stop:
 *
 * Ends the stream (EOS, waited for up to five seconds, so the Ogg file
 * is complete) and closes the source.  Safe to call twice.
 */
gboolean
lattice_voice_recorder_stop(
	LatticeVoiceRecorder  *self,
	GError               **error
){
	GstMessage *message;

	if (self->stopped)
	{
		if (self->error != NULL)
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, self->error);
		return self->error == NULL;
	}
	self->stopped = TRUE;
	self->duration = (g_get_monotonic_time() - self->started) / 1000;
	if (self->limit_id != 0)
		g_source_remove(self->limit_id);
	self->limit_id = 0;
	if (self->poll_id != 0)
		g_source_remove(self->poll_id);
	self->poll_id = 0;
	poll_bus(self);
	gst_element_send_event(self->pipeline, gst_event_new_eos());
	message = gst_bus_timed_pop_filtered(self->bus, 5 * GST_SECOND,
	                                     GST_MESSAGE_EOS | GST_MESSAGE_ERROR | GST_MESSAGE_ELEMENT);
	while (message != NULL && GST_MESSAGE_TYPE(message) == GST_MESSAGE_ELEMENT)
	{
		const GstStructure *s = gst_message_get_structure(message);

		if (gst_structure_has_name(s, "level"))
			(void)lattice_waveform_builder_add_level_value(self->builder, gst_structure_get_value(s, "rms"));
		gst_message_unref(message);
		message = gst_bus_timed_pop_filtered(self->bus, 5 * GST_SECOND,
		                                     GST_MESSAGE_EOS | GST_MESSAGE_ERROR | GST_MESSAGE_ELEMENT);
	}
	if (message == NULL && self->error == NULL)
		self->error = g_strdup("the recording did not finish");
	else if (message != NULL && GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR && self->error == NULL)
		self->error = g_strdup("the recording failed");
	if (message != NULL)
		gst_message_unref(message);
	gst_element_set_state(self->pipeline, GST_STATE_NULL);
	if (self->error != NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, self->error);
	return self->error == NULL;
}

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
	if (self->stopped)
		return self->duration;
	return (g_get_monotonic_time() - self->started) / 1000;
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

/*
 * lattice_voice_recorder_send:
 *
 * Stops if needed and sends the recording through @controller; the
 * library wipes the file once it has read it.
 */
gboolean
lattice_voice_recorder_send(
	LatticeVoiceRecorder   *self,
	LatticeChatController  *controller,
	GError                **error
){
	g_autofree guint16 *waveform = NULL;
	guint n = 0;

	if (!lattice_voice_recorder_stop(self, error))
		return FALSE;
	waveform = lattice_voice_recorder_get_waveform(self, &n);
	if (!lattice_chat_controller_send_voice(controller, self->path, MAX(self->duration, 1), waveform, n, error))
		return FALSE;
	self->sent = TRUE;
	return TRUE;
}

/* Stops, and wipes the recording unless it was sent (the library wipes those). */
void
lattice_voice_recorder_free(
	LatticeVoiceRecorder *self
){
	if (self == NULL)
		return;
	if (self->pipeline != NULL && !self->stopped)
		(void)lattice_voice_recorder_stop(self, NULL);
	if (self->limit_id != 0)
		g_source_remove(self->limit_id);
	if (self->poll_id != 0)
		g_source_remove(self->poll_id);
	if (self->pipeline != NULL)
		gst_element_set_state(self->pipeline, GST_STATE_NULL);
	g_clear_object(&self->bus);
	g_clear_object(&self->pipeline);
	if (!self->sent)
		lattice_voice_recording_discard(self->path);
	g_clear_object(&self->builder);
	g_free(self->path);
	g_free(self->error);
	g_free(self);
}

/* ── playback ────────────────────────────────────────────────────────── */

static GstElement *player;
static guint player_watch;

static gboolean
on_player_bus(
	GstBus     *bus,
	GstMessage *message,
	gpointer    user_data
){
	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS || GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR)
	{
		lattice_voice_play_stop();
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/* Plays a local file (stopping whatever played). */
gboolean
lattice_voice_play_file(
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *uri = NULL;
	g_autoptr(GstBus) bus = NULL;

	ensure_gst();
	lattice_voice_play_stop();
	uri = g_filename_to_uri(path, NULL, error);
	if (uri == NULL)
		return FALSE;
	player = gst_element_factory_make("playbin", NULL);
	if (player == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "GStreamer's playbin is missing");
		return FALSE;
	}
	gst_object_ref_sink(player);
	g_object_set(player, "uri", uri, NULL);
	bus = gst_element_get_bus(player);
	player_watch = gst_bus_add_watch(bus, on_player_bus, NULL);
	if (gst_element_set_state(player, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
	{
		lattice_voice_play_stop();
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the recording cannot be played");
		return FALSE;
	}
	return TRUE;
}

void
lattice_voice_play_stop(void)
{
	if (player == NULL)
		return;
	if (player_watch != 0)
		g_source_remove(player_watch);
	player_watch = 0;
	gst_element_set_state(player, GST_STATE_NULL);
	gst_clear_object(&player);
}

gboolean
lattice_voice_is_playing(void)
{
	return player != NULL;
}
