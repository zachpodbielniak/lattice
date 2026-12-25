/* lattice-lrg-voice.c - playing and recording sound
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Playing: a voice message or an audio file is downloaded when its button
 * is pressed (decrypted and checked by the library), written to a private
 * directory, played as sound only, and wiped when it stops.  One plays at a
 * time.
 *
 * Recording: the microphone opens on the microphone button or /voice and
 * on nothing else.  It closes when the recording is stopped, and the
 * recording is thrown away with the room, the window and the lock; a call
 * that takes the bar's place ends it: nobody is ever recorded by a window
 * that does not say so.  What was recorded can
 * be heard before it is sent; the library wipes it afterwards.
 *
 * Built without GStreamer (GST=0) both say so.
 */

#include "lattice-lrg-private.h"

#ifdef LATTICE_HAVE_GST
#include "../lattice-voice-client.h"
#endif

#include <math.h>
#include <string.h>

#define BARS (44)

enum
{
	HIT_DROP = 100,
	HIT_STOP,
	HIT_LISTEN,
	HIT_SEND
};

/* A frame soon: the time and the level move. */
static void
tick(
	LatticeLrgBackend *self
){
	gint64 due = g_get_monotonic_time() + 66 * 1000;

	self->frame_due = self->frame_due == 0 ? due : MIN(self->frame_due, due);
}

/* A waveform, the share already heard in one colour, the rest in another. */
static void
paint_wave(
	LrgPaintList   *list,
	const guint16  *wave,
	guint           n,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	gdouble         heard,
	const GrlColor *before,
	const GrlColor *after
){
	g_autofree guint16 *bars = NULL;
	guint got = 0;
	guint count = CLAMP((guint)(width / 5.0f), 8u, BARS);
	gfloat step = width / (gfloat)count;
	guint i;

	if (wave != NULL && n > 0)
		bars = lattice_voice_waveform_resample(wave, n, count, &got);
	for (i = 0; i < count; i++)
	{
		gfloat level = i < got ? (gfloat)bars[i] / LATTICE_VOICE_WAVEFORM_MAX : 0.12f;
		gfloat h = MAX(3.0f, CLAMP(level, 0.0f, 1.0f) * height);

		lrg_paint_list_rect(list, x + (gfloat)i * step, y + (height - h) * 0.5f, 3.0f, h, 1.5f,
		                    ((gdouble)i + 0.5) / count < heard ? before : after);
	}
}

#ifdef LATTICE_HAVE_GST

struct _LatticeLrgVoice
{
	gchar                 *key;         /* of the message that plays or loads */
	gchar                 *dir;         /* what plays, in a private directory */
	gboolean               loading;
	guint                  turn;        /* tells a late download from the current one */

	LatticeVoiceRecorder  *recorder;
	LatticeChatController *controller;  /* whom the recording is for */
	gboolean               stopped;
	gboolean               busy;        /* stopping or sending */
	gboolean               drop;        /* throw it away once that is done */
};

static LatticeLrgVoice *
voice_of(
	LatticeLrgBackend *self
){
	if (self->voice == NULL)
		self->voice = g_new0(LatticeLrgVoice, 1);
	return self->voice;
}

/* ── playing ──────────────────────────────────────────────────────────── */

static void
stop_playing(
	LatticeLrgBackend *self
){
	LatticeLrgVoice *v = voice_of(self);

	lattice_voice_play_stop();
	if (v->dir != NULL)
		lattice_file_wipe_dir_async(v->dir, NULL, NULL, NULL);
	g_clear_pointer(&v->dir, g_free);
	g_clear_pointer(&v->key, g_free);
	v->loading = FALSE;
	v->turn++;
	lattice_lrg_wake(self);
}

/* Played to its end, or it cannot be played: the decrypted file goes at once. */
static void
on_play_ended(
	const GError *error,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;

	stop_playing(self);
	if (error != NULL)
		lattice_lrg_set_status(self, error->message);
}

typedef struct
{
	LatticeLrgBackend *self;
	gchar             *dir;
	GBytes            *bytes;
	guint              turn;
} Play;

static void
play_free(
	gpointer data
){
	Play *p = data;

	g_object_unref(p->self);
	g_clear_pointer(&p->bytes, g_bytes_unref);
	g_free(p->dir);
	g_free(p);
}

/* On a worker: the sound into a directory only this user can enter. */
static void
play_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Play *p = data;
	g_autofree gchar *path = NULL;
	GError *error = NULL;
	gsize size = 0;
	const gchar *bytes = g_bytes_get_data(p->bytes, &size);

	(void)source;
	(void)cancellable;
	p->dir = lattice_file_make_private_dir("lattice-play", &error);
	if (p->dir != NULL)
	{
		path = g_build_filename(p->dir, "sound", NULL);
		if (!g_file_set_contents_full(path, bytes, (gssize)size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
		{
			lattice_file_wipe_dir(p->dir);
			g_clear_pointer(&p->dir, g_free);
		}
	}
	if (p->dir != NULL)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_play_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Play *p = g_task_get_task_data(G_TASK(result));
	LatticeLrgBackend *self = p->self;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	(void)source;
	(void)user_data;
	self->cleanups--;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		if (self->app != NULL && self->voice != NULL && self->voice->turn == p->turn)
		{
			stop_playing(self);
			lattice_lrg_set_status(self, error->message);
		}
		return;
	}
	/* stopped meanwhile, locked, or something else was asked for */
	if (self->app == NULL || self->voice == NULL || self->voice->turn != p->turn)
	{
		lattice_file_wipe_dir_async(p->dir, NULL, NULL, NULL);
		return;
	}
	path = g_build_filename(p->dir, "sound", NULL);
	self->voice->dir = g_steal_pointer(&p->dir);
	self->voice->loading = FALSE;
	lattice_voice_play_file(path, on_play_ended, self);
	lattice_lrg_wake(self);
}

static void
on_play_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Play *p = user_data;
	LatticeLrgBackend *self = p->self;
	g_autoptr(GError) error = NULL;
	g_autoptr(GTask) task = NULL;

	p->bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (self->app == NULL || self->voice == NULL || self->voice->turn != p->turn)
	{
		play_free(p);
		return;
	}
	if (p->bytes == NULL)
	{
		stop_playing(self);
		lattice_lrg_set_status(self, error->message);
		play_free(p);
		return;
	}
	task = g_task_new(NULL, NULL, on_play_written, NULL);
	g_task_set_task_data(task, p, play_free);
	self->cleanups++;
	g_task_run_in_thread(task, play_thread);
}

/* The button of a sound: plays it, or stops it. */
void
lattice_lrg_voice_toggle(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
){
	LatticeLrgVoice *v = voice_of(self);
	const gchar *mxc = lattice_timeline_item_get_media_mxc(item);
	gboolean same = g_strcmp0(v->key, lattice_timeline_cursor_key(item)) == 0 &&
	                (v->loading || lattice_voice_is_playing());
	Play *p;

	stop_playing(self);
	if (same || mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || lattice_lrg_is_locked(self))
		return;
	if (v->recorder != NULL && !v->stopped)
	{
		lattice_lrg_set_status(self, "Finish the recording first");
		return;
	}
	v->key = g_strdup(lattice_timeline_cursor_key(item));
	v->loading = TRUE;
	p = g_new0(Play, 1);
	p->self = g_object_ref(self);
	p->turn = v->turn;
	lattice_app_download_media_async(self->app, mxc, 0, 0, NULL, on_play_downloaded, p);
}

/* Goes to a share of the sound that plays; FALSE when it is not @item. */
gboolean
lattice_lrg_voice_seek(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gdouble              fraction
){
	if (g_strcmp0(voice_of(self)->key, lattice_timeline_cursor_key(item)) != 0 || !lattice_voice_is_playing())
		return FALSE;
	lattice_voice_play_seek(fraction);
	return TRUE;
}

/* ── recording ────────────────────────────────────────────────────────── */

static void
drop_recording(
	LatticeLrgBackend *self
){
	LatticeLrgVoice *v = voice_of(self);
	LatticeLrgPane *pane = self->app != NULL ? lattice_lrg_pane_with(self, v->controller) : NULL;

	if (v->recorder == NULL)
		return;
	/* a worker still has it: freed when it is back */
	if (v->busy)
	{
		v->drop = TRUE;
		return;
	}
	/* closes the microphone, wipes what was not sent */
	g_clear_pointer(&v->recorder, lattice_voice_recorder_free);
	g_clear_object(&v->controller);
	v->stopped = v->drop = FALSE;
	/* its entry is back, whichever has the focus */
	if (pane != NULL)
		lattice_lrg_composer_mode_changed(pane);
}

static void
on_stopped(
	LatticeVoiceRecorder *recorder,
	const GError         *error,
	gpointer              user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	LatticeLrgVoice *v = voice_of(self);
	const gchar *broken = lattice_voice_recorder_get_broken(recorder);

	v->busy = FALSE;
	if (error != NULL && self->app != NULL)
		lattice_lrg_set_status(self, error->message);
	else if (broken != NULL && self->app != NULL && !v->drop)
	{
		g_autofree gchar *text = g_strdup_printf("The recording broke off (%s); what was said until then is kept", broken);

		lattice_lrg_set_status(self, text);
	}
	if (error != NULL || v->drop || self->app == NULL)
		drop_recording(self);
	else
	{
		v->stopped = TRUE;
		lattice_lrg_wake(self);
	}
}

static void
stop_recording(
	LatticeLrgBackend *self
){
	LatticeLrgVoice *v = voice_of(self);

	if (v->recorder == NULL || v->stopped || v->busy)
		return;
	v->busy = TRUE;
	lattice_voice_recorder_stop_async(v->recorder, on_stopped, g_object_ref(self));
}

static void
on_level(
	LatticeVoiceRecorder *recorder,
	gboolean              finished,
	gpointer              user_data
){
	(void)recorder;
	/* the longest there may be, or the microphone did not open or went away */
	if (finished)
		stop_recording(user_data);
	lattice_lrg_wake(user_data);
}

/*
 * lattice_lrg_voice_record:
 *
 * Opens the microphone: only ever from a button or a command of the
 * user's.  @source is NULL for it; tests name a generated sound.
 */
void
lattice_lrg_voice_record(
	LatticeLrgBackend *self,
	const gchar       *source
){
	LatticeLrgVoice *v = voice_of(self);

	if (v->recorder != NULL || self->pane->controller == NULL || lattice_lrg_is_locked(self))
		return;
	if (self->pane->thread_root != NULL)
	{
		lattice_lrg_set_status(self, "Send voice messages from the room, not from a thread");
		return;
	}
	/* the call is where the red light would be */
	if (lattice_lrg_call_is_shown(self->pane))
	{
		lattice_lrg_set_status(self, "Show the chat beside the call first: a recording has to be in sight");
		return;
	}
	stop_playing(self);
	v->recorder = lattice_voice_recorder_start(source, on_level, self);
	v->controller = g_object_ref(self->pane->controller);
	v->stopped = FALSE;
	lrg_canvas_set_focused_widget(self->canvas, NULL);
	lattice_lrg_composer_mode_changed(self->pane);
}

static void
on_sent(
	LatticeVoiceRecorder *recorder,
	const GError         *error,
	gpointer              user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	LatticeLrgVoice *v = voice_of(self);

	(void)recorder;
	v->busy = FALSE;
	if (error == NULL || v->drop || self->app == NULL)
	{
		LatticeLrgPane *pane = self->app != NULL ? lattice_lrg_pane_with(self, v->controller) : NULL;
		gboolean here = pane != NULL;

		/* sent off and left behind: say so when it did not go */
		if (error != NULL && self->app != NULL)
		{
			g_autofree gchar *text = g_strdup_printf("The voice message was not sent: %s", error->message);

			lattice_lrg_set_status(self, text);
		}
		drop_recording(self);
		if (error == NULL && here)
			lrg_flow_list_scroll_to_end(pane->timeline_list, TRUE);
		return;
	}
	/* kept: it can be sent again */
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) && lattice_lrg_pane_with(self, v->controller) != NULL)
		lattice_lrg_composer_ask_unverified(lattice_lrg_pane_with(self, v->controller), error->message);
	else
		lattice_lrg_set_status(self, error->message);
	lattice_lrg_wake(self);
}

gboolean
lattice_lrg_voice_send(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;
	LatticeLrgVoice *v = voice_of(self);

	/* one left behind in another room is not this room's to send */
	if (v->recorder == NULL || v->controller != pane->controller)
		return FALSE;
	if (v->stopped && !v->busy)
	{
		stop_playing(self);
		v->busy = TRUE;
		lattice_voice_recorder_send_async(v->recorder, v->controller, on_sent, g_object_ref(self));
	}
	return TRUE;
}

gboolean
lattice_lrg_voice_is_recording(
	LatticeLrgPane *pane
){
	LatticeLrgVoice *v = pane->self->voice;

	return v != NULL && v->recorder != NULL && !v->drop && v->controller == pane->controller;
}

/*
 * lattice_lrg_voice_in_sight:
 *
 * A narrow window shows one pane.  A recording that belongs to another one
 * is stopped, so that no microphone is open with nothing that says so; what
 * was said is kept there, to be sent or thrown away.
 */
void
lattice_lrg_voice_in_sight(
	LatticeLrgBackend *self
){
	if (self->voice != NULL && self->voice->recorder != NULL && !lattice_lrg_voice_is_recording(self->pane))
		stop_recording(self);
}

/*
 * lattice_lrg_voice_covered:
 *
 * A call takes the place of a pane's messages and of the bar that says that
 * something is recorded.  A recording there, or in the pane of @room_id where
 * a call is about to be, is stopped; what was said is kept for when the bar
 * is back.
 */
void
lattice_lrg_voice_covered(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	LatticeLrgPane *pane = self->voice != NULL && self->voice->recorder != NULL ? lattice_lrg_pane_with(self, self->voice->controller) : NULL;

	if (pane != NULL && (lattice_lrg_call_is_shown(pane) || (room_id != NULL && g_strcmp0(pane->room_id, room_id) == 0)))
		stop_recording(self);
}

/* Another conversation, the lock or the end: silence, microphone closed. */
void
lattice_lrg_voice_leave(
	LatticeLrgBackend *self
){
	if (self->voice == NULL)
		return;
	stop_playing(self);
	drop_recording(self);
}

void
lattice_lrg_voice_clear(
	LatticeLrgBackend *self
){
	lattice_lrg_voice_leave(self);
	/* a worker that still has the recording finds this gone: kept for it */
	if (self->voice != NULL && !self->voice->busy)
		g_clear_pointer(&self->voice, g_free);
}

/* Whether a recording or its file is still being closed. */
gboolean
lattice_lrg_voice_is_busy(
	LatticeLrgBackend *self
){
	gboolean main_context;

	(void)self;
	return lattice_voice_client_is_busy(&main_context);
}

/* Keys while recording: it takes Return, Escape and Space. */
gboolean
lattice_lrg_voice_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	LatticeLrgVoice *v = voice_of(self);
	LrgWidget *focus = lrg_canvas_get_focused_widget(self->canvas);

	/* a field that has the focus keeps its keys (the room filter), and what
	 * a call covers is not thrown away or sent by a key nobody meant for it */
	if (!lattice_lrg_voice_is_recording(self->pane) || lattice_lrg_call_is_shown(self->pane) || (focus != NULL && focus != LRG_WIDGET(self->pane->entry)))
		return FALSE;
	if (strcmp(key, "ESC") == 0)
	{
		stop_playing(self);
		drop_recording(self);
		lattice_lrg_set_status(self, "Recording discarded");
	}
	else if (strcmp(key, "RET") == 0 && !v->stopped)
		stop_recording(self);
	else if (strcmp(key, "RET") == 0)
		(void)lattice_lrg_voice_send(self->pane);
	else if (strcmp(key, "SPC") == 0 && v->stopped)
		(void)lattice_lrg_voice_bar_clicked(self, HIT_LISTEN);
	else
		return FALSE;
	return TRUE;
}

gboolean
lattice_lrg_voice_bar_clicked(
	LatticeLrgBackend *self,
	gint               id
){
	LatticeLrgVoice *v = voice_of(self);

	if (!lattice_lrg_voice_is_recording(self->pane))
		return FALSE;
	switch (id)
	{
	case HIT_DROP:
		return lattice_lrg_voice_key(self, "ESC");
	case HIT_STOP:
		stop_recording(self);
		return TRUE;
	case HIT_SEND:
		return lattice_lrg_voice_send(self->pane);
	case HIT_LISTEN:
		if (lattice_voice_is_playing())
			stop_playing(self);
		else
		{
			stop_playing(self);
			lattice_voice_play_file(lattice_voice_recorder_get_path(v->recorder), on_play_ended, self);
		}
		lattice_lrg_wake(self);
		return TRUE;
	default:
		return FALSE;
	}
}

/* In the entry's place while recording: a red light, the time, the level. */
void
lattice_lrg_voice_paint_bar(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	LatticeLrgVoice *v = voice_of(self);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor hot = lattice_lrg_color(p->highlight, 1.0);
	GrlColor soft = lattice_lrg_color(p->dim, 0.6);
	gfloat middle = y + height * 0.5f;
	gfloat left = x + 16.0f;
	gfloat right = x + width;
	g_autofree gchar *time = NULL;

	if (v->recorder == NULL)
		return;
	time = lattice_voice_format_duration(lattice_voice_recorder_get_duration(v->recorder));
	lattice_lrg_paint_sheet(self, list, x, y, width, height);
	if (!v->stopped)
	{
		gdouble pulse = self->effects.animations ? 0.6 + 0.4 * sin(self->clock * 4.0) : 1.0;
		GrlColor red = lattice_lrg_color(p->error, pulse);
		gfloat level = CLAMP((gfloat)lattice_voice_recorder_get_level(v->recorder), 0.0f, 1.0f);
		gfloat w;

		lrg_paint_list_circle(list, left + 5.0f, middle, 5.0f, &red);
		left += 20.0f;
		left += lattice_lrg_paint_label(self, list, "Recording", left, middle - 9.0f, 0.0f, 13.5f, LRG_FACE_BOLD, &fg) + 10.0f;
		left += lattice_lrg_paint_label(self, list, time, left, middle - 9.0f, 0.0f, 13.5f, LRG_FACE_MONO, &fg) + 14.0f;
		right -= 82.0f;
		w = MAX(0.0f, right - left - 10.0f);
		lrg_paint_list_rect(list, left, middle - 3.0f, w, 6.0f, 3.0f, &soft);
		lrg_paint_list_rect(list, left, middle - 3.0f, w * level, 6.0f, 3.0f, &hot);
		lattice_lrg_paint_button(view, list, LRG_ICON_TRASH, NULL, right, y + 4.0f, height - 8.0f, height - 8.0f, FALSE, HIT_DROP);
		lattice_lrg_paint_button(view, list, LRG_ICON_STOP, NULL, right + 40.0f, y + 4.0f, height - 8.0f, height - 8.0f, TRUE,
		                         HIT_STOP);
		tick(self);
		return;
	}
	{
		g_autofree guint16 *wave = NULL;
		guint n = 0;
		gint64 at = 0;
		gint64 total = 1;
		gboolean playing = lattice_voice_is_playing() && lattice_voice_play_get_position(&at, &total);

		wave = lattice_voice_recorder_get_waveform(v->recorder, &n);
		lattice_lrg_paint_button(view, list, lattice_voice_is_playing() ? LRG_ICON_STOP : LRG_ICON_PLAY, NULL, x + 4.0f, y + 4.0f,
		                         height - 8.0f, height - 8.0f, FALSE, HIT_LISTEN);
		left = x + height + 6.0f;
		left += lattice_lrg_paint_label(self, list, time, left, middle - 9.0f, 0.0f, 13.5f, LRG_FACE_MONO, &fg) + 12.0f;
		right -= 82.0f;
		if (right - left > 40.0f)
			paint_wave(list, wave, n, left, middle - 11.0f, right - left - 10.0f, 22.0f, playing ? (gdouble)at / (gdouble)total : 0.0,
			           &hot, &soft);
		lattice_lrg_paint_button(view, list, LRG_ICON_TRASH, NULL, right, y + 4.0f, height - 8.0f, height - 8.0f, FALSE, HIT_DROP);
		lattice_lrg_paint_button(view, list, LRG_ICON_ARROW_RIGHT, NULL, right + 40.0f, y + 4.0f, height - 8.0f, height - 8.0f,
		                         TRUE, HIT_SEND);
		if (lattice_voice_is_playing())
			tick(self);
	}
}

/* How far @item has played, 0 when it does not play. */
static gdouble
progress(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gboolean            *active,
	gboolean            *loading,
	gint64              *at
){
	LatticeLrgVoice *v = voice_of(self);
	gint64 total = 1;

	*active = g_strcmp0(v->key, lattice_timeline_cursor_key(item)) == 0 && v->key != NULL;
	*loading = *active && v->loading;
	*active = *active && lattice_voice_is_playing();
	if (!*active || !lattice_voice_play_get_position(at, &total))
		return 0.0;
	return (gdouble)*at / (gdouble)MAX(total, 1);
}

#else /* !LATTICE_HAVE_GST */

static void
cannot(
	LatticeLrgBackend *self
){
	lattice_lrg_set_status(self, "This lattice was built without GStreamer (GST=1): no sound");
}

void
lattice_lrg_voice_toggle(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
){
	(void)item;
	cannot(self);
}

gboolean
lattice_lrg_voice_seek(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gdouble              fraction
){
	(void)self;
	(void)item;
	(void)fraction;
	return FALSE;
}

void
lattice_lrg_voice_record(
	LatticeLrgBackend *self,
	const gchar       *source
){
	(void)source;
	cannot(self);
}

gboolean
lattice_lrg_voice_send(
	LatticeLrgPane *pane
){
	(void)pane;
	return FALSE;
}

void
lattice_lrg_voice_in_sight(
	LatticeLrgBackend *self
){
	(void)self;
}

void
lattice_lrg_voice_covered(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	(void)self;
	(void)room_id;
}

gboolean
lattice_lrg_voice_is_recording(
	LatticeLrgPane *pane
){
	(void)pane;
	return FALSE;
}

void
lattice_lrg_voice_leave(
	LatticeLrgBackend *self
){
	(void)self;
}

void
lattice_lrg_voice_clear(
	LatticeLrgBackend *self
){
	(void)self;
}

gboolean
lattice_lrg_voice_is_busy(
	LatticeLrgBackend *self
){
	(void)self;
	return FALSE;
}

gboolean
lattice_lrg_voice_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	(void)self;
	(void)key;
	return FALSE;
}

gboolean
lattice_lrg_voice_bar_clicked(
	LatticeLrgBackend *self,
	gint               id
){
	(void)self;
	(void)id;
	return FALSE;
}

void
lattice_lrg_voice_paint_bar(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	(void)view;
	(void)list;
	(void)x;
	(void)y;
	(void)width;
	(void)height;
}

static gdouble
progress(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gboolean            *active,
	gboolean            *loading,
	gint64              *at
){
	(void)self;
	(void)item;
	(void)at;
	*active = *loading = FALSE;
	return 0.0;
}

#endif /* LATTICE_HAVE_GST */

/*
 * lattice_lrg_voice_paint:
 *
 * A sound in a message: its button, its waveform with what was heard, and
 * the time.  @wave_hit gets where the waveform is, to go to a place in it.
 */
void
lattice_lrg_voice_paint(
	LatticeLrgView      *view,
	LatticeTimelineItem *item,
	LrgPaintList        *list,
	gfloat               x,
	gfloat               y,
	gfloat               width,
	const GrlColor      *ink,
	const GrlColor      *soft,
	gint                 play_hit,
	gint                 wave_hit
){
	LatticeLrgBackend *self = view->lattice;
	const guint16 *wave;
	gboolean active = FALSE;
	gboolean loading = FALSE;
	gint64 at = 0;
	guint n = 0;
	gdouble heard = progress(self, item, &active, &loading, &at);
	gboolean voice = lattice_timeline_item_get_is_voice(item);
	gfloat wide = width - 50.0f;
	gint64 length = lattice_timeline_item_get_audio_duration(item);
	g_autofree gchar *time = NULL;
	gboolean over;
	GrlColor disc = *soft;

	over = lattice_lrg_view_hit(view, x, y, 38.0f, 38.0f, play_hit, NULL);
	disc.a = over ? 110 : 70;
	lrg_paint_list_circle(list, x + 19.0f, y + 19.0f, 19.0f, &disc);
	lrg_paint_list_icon(list, active ? LRG_ICON_STOP : loading ? LRG_ICON_DOWNLOAD : LRG_ICON_PLAY, x + 10.0f, y + 10.0f, 18.0f,
	                    1.8f, ink);
	wave = lattice_timeline_item_get_waveform(item, &n);
	/* a file, unlike a voice message, can go to the player of the desktop */
	if (!voice)
	{
		gboolean on;

		wide -= 30.0f;
		on = lattice_lrg_view_hit(view, x + width - 26.0f, y, 24.0f, 24.0f, LATTICE_LRG_HIT_SOUND_OUTSIDE, NULL);
		lattice_lrg_view_tip(view, "Open in another player");
		lrg_paint_list_icon(list, LRG_ICON_UPLOAD, x + width - 21.0f, y + 5.0f, 14.0f, 1.6f, on ? ink : soft);
	}
#ifdef LATTICE_HAVE_GST
	/* how loud, while it can be heard */
	if (active)
	{
		gfloat loud = (gfloat)lattice_voice_play_get_volume();
		GrlColor rest = *soft;

		wide -= 70.0f;
		rest.a = 80;
		(void)lattice_lrg_view_hit(view, x + 58.0f + wide, y, 60.0f, 24.0f, LATTICE_LRG_HIT_SOUND_VOLUME, NULL);
		lattice_lrg_view_tip(view, "How loud");
		lrg_paint_list_rect(list, x + 58.0f + wide, y + 10.0f, 60.0f, 4.0f, 2.0f, &rest);
		lrg_paint_list_rect(list, x + 58.0f + wide, y + 10.0f, 60.0f * loud, 4.0f, 2.0f, ink);
		lrg_paint_list_circle(list, x + 58.0f + wide + 60.0f * loud, y + 12.0f, 5.0f, ink);
	}
#endif
	(void)lattice_lrg_view_hit(view, x + 50.0f, y, wide, 24.0f, wave_hit, NULL);
	paint_wave(list, wave, n, x + 50.0f, y + 1.0f, wide, 22.0f, heard, ink, soft);
	time = loading ? g_strdup("Loading\xe2\x80\xa6") : active || length > 0 ? lattice_voice_format_duration(active ? at : length)
	       : lattice_text_format_size((guint64)MAX(lattice_timeline_item_get_media_size(item), 0));
	lattice_lrg_paint_label(self, list, time, x + 50.0f, y + 25.0f, 90.0f, 11.5f, LRG_FACE_REGULAR, soft);
	if (!voice)
	{
		const gchar *name = lattice_timeline_item_get_media_filename(item);

		lattice_lrg_paint_label(self, list, name != NULL ? name : "Audio", x + 110.0f, y + 25.0f, MAX(20.0f, width - 110.0f), 11.5f,
		                        LRG_FACE_REGULAR, soft);
	}
	if (active || loading)
	{
		gint64 due = g_get_monotonic_time() + 66 * 1000;

		self->frame_due = self->frame_due == 0 ? due : MIN(self->frame_due, due);
	}
}
