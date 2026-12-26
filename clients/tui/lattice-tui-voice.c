/* lattice-tui-voice.c - voice messages in the terminal frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only (waveforms, labels, paths and sending are
 * liblattice's; recording and playback are clients/lattice-voice-client.c,
 * GST=1):
 *
 *   - lattice_tui_voice_line(): a voice row is "[voice 0:12]" and a small
 *     block-character waveform;
 *   - Enter on an empty composer plays the newest voice message in the
 *     view (Enter again stops), and /play does the same: the recording is
 *     downloaded (decrypted in memory), written to a private 0700
 *     directory for `playbin` and wiped when playback stops;
 *   - /voice records: the microphone opens on that command only; the
 *     status line shows the time and level; Enter stops and shows the
 *     preview (p listens, Enter sends, Esc discards); Esc cancels and the
 *     recording is wiped.
 */

#include "lattice-tui-private.h"

#ifdef LATTICE_HAVE_GST
#include "../lattice-voice-client.h"
#endif

#include <string.h>

#define SPARK_POINTS (16)

/*
 * lattice_tui_voice_line:
 *
 * "[voice 0:12] ▁▃▅▇▅▃..." for a voice row: the label from the library and
 * a sparkline of the waveform in eight block heights.
 */
gchar *
lattice_tui_voice_line(
	LatticeTimelineItem *item
){
	g_autofree gchar *label = NULL;
	g_autofree guint16 *spark = NULL;
	const guint16 *wave;
	GString *line;
	guint n = 0;
	guint got = 0;
	guint i;
	static const gchar *const blocks[] = {
		"\xe2\x96\x81", "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x84",
		"\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x87", "\xe2\x96\x88"
	};

	label = lattice_voice_describe(lattice_timeline_item_get_audio_duration(item));
	line = g_string_new(label);
	wave = lattice_timeline_item_get_waveform(item, &n);
	spark = lattice_voice_waveform_resample(wave, n, SPARK_POINTS, &got);
	if (spark != NULL)
	{
		g_string_append_c(line, ' ');
		for (i = 0; i < got; i++)
			g_string_append(line, blocks[MIN(spark[i] * 8 / (LATTICE_VOICE_WAVEFORM_MAX + 1), 7u)]);
	}
	return g_string_free(line, FALSE);
}

#ifdef LATTICE_HAVE_GST

/* ── playback ────────────────────────────────────────────────────────── */

static gchar *play_dir;  /* the private directory of what plays */
static gboolean play_loading;  /* a download for playback runs */

static void
play_cleanup(void)
{
	lattice_voice_play_stop();
	/* wiped on the I/O thread */
	if (play_dir != NULL)
		lattice_file_wipe_dir_async(play_dir, NULL, NULL, NULL);
	g_clear_pointer(&play_dir, g_free);
}

/* played to its end, or it cannot be played: the decrypted file goes at once */
static void
on_play_ended(
	const GError *error,
	gpointer      user_data
){
	LatticeTuiBackend *self = user_data;

	play_cleanup();
	if (error != NULL)
		lattice_tui_set_status(self, error->message);
	lattice_tui_queue_redraw(self);
}

typedef struct
{
	LatticeTuiBackend *self;
	gchar             *event_id;
} PlayJob;

static void
on_play_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeTuiBackend) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	(void)source;
	if (play_dir == NULL)
		return;
	path = g_build_filename(play_dir, "voice.ogg", NULL);
	if (!lattice_file_write_finish(result, &error))
	{
		lattice_tui_set_status(self, error->message);
		play_cleanup();
	}
	else
	{
		/* until the frontend goes, which stops it: voice_close() */
		lattice_voice_play_file(path, on_play_ended, self);
		lattice_tui_set_status(self, "Playing the voice message (Enter stops)");
	}
	lattice_tui_queue_redraw(self);
}

static void
on_play_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PlayJob *job = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	play_loading = FALSE;
	if (bytes == NULL)
		lattice_tui_set_status(job->self, error->message);
	else if ((play_dir = lattice_file_make_private_dir("lattice-play", &error)) == NULL)
		lattice_tui_set_status(job->self, error->message);
	else
	{
		/* written on the I/O thread, played when it is there */
		path = g_build_filename(play_dir, "voice.ogg", NULL);
		lattice_file_write_async(path, bytes, 0600, NULL, on_play_written, g_object_ref(job->self));
		lattice_tui_set_status(job->self, "Loading the voice message\xe2\x80\xa6");
	}
	lattice_tui_queue_redraw(job->self);
	g_object_unref(job->self);
	g_free(job->event_id);
	g_free(job);
}

/* The newest voice message of the open view, or NULL. */
static LatticeTimelineItem *
newest_voice(
	LatticeTuiBackend *self
){
	GListModel *items;
	guint i;

	if (self->timeline == NULL)
		return NULL;
	items = G_LIST_MODEL(self->timeline);
	for (i = g_list_model_get_n_items(items); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(items, i - 1);

		if (lattice_timeline_item_get_is_voice(item) && lattice_timeline_item_get_media_mxc(item) != NULL)
			return g_steal_pointer(&item);
	}
	return NULL;
}

/*
 * lattice_tui_voice_play_newest:
 *
 * Plays the newest voice message, or stops what plays.  Returns FALSE
 * when there is nothing to play (the key does what it did before).
 */
gboolean
lattice_tui_voice_play_newest(
	LatticeTuiBackend *self
){
	g_autoptr(LatticeTimelineItem) item = NULL;
	PlayJob *job;

	if (play_loading)
		return TRUE;
	if (lattice_voice_is_playing())
	{
		play_cleanup();
		lattice_tui_set_status(self, "Stopped");
		return TRUE;
	}
	/* a finished playback leaves its file: wipe it before the next one */
	play_cleanup();
	item = newest_voice(self);
	if (item == NULL)
		return FALSE;
	job = g_new0(PlayJob, 1);
	job->self = g_object_ref(self);
	job->event_id = g_strdup(lattice_timeline_item_get_event_id(item));
	play_loading = TRUE;
	lattice_tui_set_status(self, "Loading the voice message\xe2\x80\xa6");
	lattice_app_download_media_async(self->app, lattice_timeline_item_get_media_mxc(item), 0, 0, NULL, on_play_bytes,
	                                 job);
	return TRUE;
}

/* ── recording ───────────────────────────────────────────────────────── */

static gboolean
on_voice_tick(
	gpointer user_data
){
	LatticeTuiBackend *self = user_data;

	if (self->voice_recorder == NULL)
	{
		self->voice_tick = 0;
		return G_SOURCE_REMOVE;
	}
	lattice_tui_queue_redraw(self);
	return G_SOURCE_CONTINUE;
}

static void
voice_close(
	LatticeTuiBackend *self
){
	if (self->voice_tick != 0)
		g_source_remove(self->voice_tick);
	self->voice_tick = 0;
	play_cleanup();
	/* wipes the recording unless it was sent */
	g_clear_pointer(&self->voice_recorder, lattice_voice_recorder_free);
	self->voice_preview = FALSE;
}

/* stopped (off the UI thread): the preview, or the reason it failed */
static void
on_tui_stopped(
	LatticeVoiceRecorder *recorder,
	const GError         *error,
	gpointer              user_data
){
	LatticeTuiBackend *self = user_data;
	const gchar *broken = lattice_voice_recorder_get_broken(recorder);

	if (error != NULL)
	{
		lattice_tui_set_status(self, error->message);
		voice_close(self);
	}
	else
	{
		self->voice_preview = TRUE;
		if (broken != NULL)
		{
			g_autofree gchar *text = g_strdup_printf("The recording broke off (%s); what was said until then is kept", broken);

			lattice_tui_set_status(self, text);
		}
	}
	lattice_tui_queue_redraw(self);
}

static void on_tui_sent(LatticeVoiceRecorder *recorder, const GError *error, gpointer user_data);

/* "Send anyway" (TuiSendAgain): the recording that was refused (@data
 * only says which), in the same room. */
static void
send_voice_again(
	LatticeTuiBackend     *self,
	LatticeChatController *controller,
	gpointer               data
){
	if (self->voice_recorder != NULL && self->voice_recorder == data && self->voice_preview)
		lattice_voice_recorder_send_async(self->voice_recorder, controller, on_tui_sent, self);
}

/* the voice message was queued (or refused) */
static void
on_tui_sent(
	LatticeVoiceRecorder *recorder,
	const GError         *error,
	gpointer              user_data
){
	LatticeTuiBackend *self = user_data;

	/* unverified sessions: the recording stays until they are answered for */
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) && self->controller != NULL)
	{
		if (self->overlay == TUI_OVERLAY_NONE)
		{
			lattice_tui_send_confirm_ask(self, self->controller, error->message, FALSE, send_voice_again, recorder,
			                             NULL);
			self->send_shown_at = g_get_monotonic_time();
		}
		else
			lattice_tui_set_status(self, error->message);
		lattice_tui_queue_redraw(self);
		return;
	}
	if (error != NULL)
		lattice_tui_set_status(self, error->message);
	voice_close(self);
	lattice_tui_timeline_bottom(self);
	lattice_tui_queue_redraw(self);
}

static void
on_recorder(
	LatticeVoiceRecorder *recorder,
	gboolean              finished,
	gpointer              user_data
){
	LatticeTuiBackend *self = user_data;

	/* the longest recording, or the microphone failed or went away: stop it */
	if (finished)
		lattice_voice_recorder_stop_async(recorder, on_tui_stopped, self);
}

/* /voice: start recording (the microphone opens here, on the command). */
static void
voice_start(
	LatticeTuiBackend *self
){
	if (self->voice_recorder != NULL || self->controller == NULL)
		return;
	if (self->thread_root != NULL)
	{
		lattice_tui_set_status(self, "Send voice messages from the room, not from a thread");
		return;
	}
	self->voice_recorder = lattice_voice_recorder_start(NULL, on_recorder, self);
	self->voice_preview = FALSE;
	self->voice_tick = g_timeout_add(250, on_voice_tick, self);
}

/*
 * lattice_tui_voice_status:
 *
 * The status line while recording or previewing, else NULL.
 */
gchar *
lattice_tui_voice_status(
	LatticeTuiBackend *self
){
	g_autofree gchar *time = NULL;
	g_autofree gchar *bars = NULL;
	guint n = 0;
	guint i;
	GString *meter;

	if (self->voice_recorder == NULL)
		return NULL;
	time = lattice_voice_format_duration(lattice_voice_recorder_get_duration(self->voice_recorder));
	/* a reason nothing was sent shows until the next key */
	if (self->voice_preview && self->status != NULL)
		return NULL;
	if (self->voice_preview)
		return g_strdup_printf("Voice message %s \xc2\xb7 p listen \xc2\xb7 Enter send \xc2\xb7 Esc discard ", time);
	meter = g_string_new(NULL);
	n = (guint)(lattice_voice_recorder_get_level(self->voice_recorder) * 10.0 + 0.5);
	for (i = 0; i < 10; i++)
		g_string_append(meter, i < n ? "\xe2\x96\xae" : "\xe2\x96\xaf");
	bars = g_string_free(meter, FALSE);
	return g_strdup_printf("\xe2\x97\x8f Recording %s %s \xc2\xb7 Enter stop \xc2\xb7 Esc cancel ", time, bars);
}

/*
 * lattice_tui_voice_key:
 *
 * Keys while recording or previewing.  Returns FALSE when no recording is
 * under way.
 */
gboolean
lattice_tui_voice_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	gboolean enter;

	if (self->voice_recorder == NULL)
		return FALSE;
	enter = (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
	if (!function_key && ch == 27)
	{
		voice_close(self);
		lattice_tui_set_status(self, "Voice message discarded");
		return TRUE;
	}
	if (!self->voice_preview)
	{
		/* stopped off the UI thread; the preview shows when it is */
		if (enter)
			lattice_voice_recorder_stop_async(self->voice_recorder, on_tui_stopped, self);
		return TRUE;
	}
	if (!function_key && ch == 'p')
	{
		if (lattice_voice_is_playing())
			lattice_voice_play_stop();
		else
			lattice_voice_play_file(lattice_voice_recorder_get_path(self->voice_recorder), on_play_ended, self);
		return TRUE;
	}
	if (enter && self->controller != NULL)
	{
		lattice_voice_play_stop();
		/* the file is checked on a worker thread; the bar closes after */
		lattice_voice_recorder_send_async(self->voice_recorder, self->controller, on_tui_sent, self);
	}
	return TRUE;
}

/* Stops everything (the frontend is closing). */
void
lattice_tui_voice_shutdown(
	LatticeTuiBackend *self
){
	voice_close(self);
}

#else /* !LATTICE_HAVE_GST */

gboolean
lattice_tui_voice_play_newest(
	LatticeTuiBackend *self
){
	return FALSE;
}

gchar *
lattice_tui_voice_status(
	LatticeTuiBackend *self
){
	return NULL;
}

gboolean
lattice_tui_voice_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	return FALSE;
}

void
lattice_tui_voice_shutdown(
	LatticeTuiBackend *self
){
}

#endif /* LATTICE_HAVE_GST */

/*
 * lattice_tui_voice_command:
 *
 * /voice (record) and /play (the newest voice message).  Returns FALSE
 * for any other command.
 */
gboolean
lattice_tui_voice_command(
	LatticeTuiBackend *self,
	const gchar       *command
){
	if (g_strcmp0(command, "voice") == 0)
	{
#ifdef LATTICE_HAVE_GST
		voice_start(self);
#else
		lattice_tui_set_status(self, "This build cannot record (GST=0)");
#endif
		return TRUE;
	}
	if (g_strcmp0(command, "play") == 0)
	{
		if (!lattice_tui_voice_play_newest(self))
			lattice_tui_set_status(self, "No voice message to play here");
		return TRUE;
	}
	return FALSE;
}
