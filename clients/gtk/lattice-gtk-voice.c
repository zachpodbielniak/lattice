/* lattice-gtk-voice.c - voice messages in the GTK frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only (the waveform, durations, paths and sending are
 * liblattice's; the recording pipeline is clients/lattice-voice-client.c):
 *
 *   - lattice_gtk_voice_card(): a voice row: play/pause, the waveform
 *     (bars from lattice_voice_waveform_resample(), the played part in
 *     the accent colour) and the duration.  Play downloads the recording
 *     through lattice_app_download_media_async() (decrypted in memory,
 *     authenticated media) into a GtkMediaFile.
 *   - lattice_gtk_voice_composer_button(): a microphone button (GST=1
 *     only).  The microphone opens only on that click; the bar above the
 *     composer shows a live level and the time; Stop leads to a preview
 *     (listen, the waveform, Send or Discard); Cancel and Discard wipe
 *     the recording.
 */

#include "lattice-gtk-private.h"

#ifdef LATTICE_HAVE_GST
#include "../lattice-voice-client.h"
#endif

#define BAR_STEP (4)

/* ── the waveform ────────────────────────────────────────────────────── */

typedef struct
{
	guint16 *samples;
	guint    n;
	gdouble  progress;  /* 0..1 played */
} Wave;

static void
wave_free(
	gpointer data
){
	Wave *wave = data;

	g_free(wave->samples);
	g_free(wave);
}

/* Bars, the played part in the accent colour, the rest dimmed. */
static void
draw_wave(
	GtkDrawingArea *area,
	cairo_t        *cr,
	gint            width,
	gint            height,
	gpointer        user_data
){
	Wave *wave = user_data;
	g_autofree guint16 *bars = NULL;
	GdkRGBA color;
	GdkRGBA accent;
	guint n = 0;
	guint i;

	gtk_widget_get_color(GTK_WIDGET(area), &color);
	if (!gdk_rgba_parse(&accent, "#3584e4"))
		accent = color;
	bars = lattice_voice_waveform_resample(wave->samples, wave->n, (guint)MAX(width / BAR_STEP, 1), &n);
	for (i = 0; i < MAX(n, (guint)MAX(width / BAR_STEP, 1)); i++)
	{
		gdouble level = (bars != NULL && i < n) ? (gdouble)bars[i] / LATTICE_VOICE_WAVEFORM_MAX : 0.0;
		gdouble h = MAX(2.0, level * (height - 2));
		gboolean played = (gdouble)i / (gdouble)MAX(n, 1u) < wave->progress;

		if (played)
			cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 1.0);
		else
			cairo_set_source_rgba(cr, color.red, color.green, color.blue, 0.45);
		cairo_rectangle(cr, i * BAR_STEP, (height - h) / 2.0, BAR_STEP - 1, h);
		cairo_fill(cr);
	}
}

static GtkWidget *
wave_area(
	const guint16 *samples,
	guint          n
){
	GtkWidget *area;
	Wave *wave;

	wave = g_new0(Wave, 1);
	if (samples != NULL && n > 0)
	{
		wave->samples = g_memdup2(samples, sizeof(guint16) * n);
		wave->n = n;
	}
	area = gtk_drawing_area_new();
	/* no width of its own: it fills what it is given (a drawing area's
	 * content width is its minimum, and the recording bar's would make
	 * every pane with a composer that much wider) */
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(area), 0);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(area), 28);
	gtk_widget_set_hexpand(area, TRUE);
	gtk_widget_set_valign(area, GTK_ALIGN_CENTER);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), draw_wave, wave, wave_free);
	g_object_set_data(G_OBJECT(area), "lattice-wave", wave);
	return area;
}

static void
wave_set_progress(
	GtkWidget *area,
	gdouble    progress
){
	Wave *wave = g_object_get_data(G_OBJECT(area), "lattice-wave");

	if (wave == NULL)
		return;
	wave->progress = CLAMP(progress, 0.0, 1.0);
	gtk_widget_queue_draw(area);
}

/* ── a voice row ─────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend   *backend;
	LatticeTimelineItem *item;       /* ref */
	GtkWidget           *button;     /* weak */
	GtkWidget           *wave;       /* weak */
	GtkWidget           *time;       /* weak */
	GtkMediaStream      *stream;     /* once downloaded */
	gboolean             loading;
} VoiceCard;

static void
voice_card_free(
	gpointer data
){
	VoiceCard *card = data;

	if (card->stream != NULL)
	{
		g_signal_handlers_disconnect_by_data(card->stream, card);
		gtk_media_stream_pause(card->stream);
	}
	g_clear_object(&card->stream);
	g_clear_object(&card->item);
	g_free(card);
}

/* whether the message cannot be played; the user is told */
static gboolean
voice_failed(
	VoiceCard      *card,
	GtkMediaStream *stream
){
	g_autofree gchar *name = lattice_media_suggest_filename(lattice_timeline_item_get_media_filename(card->item),
	                                                        lattice_timeline_item_get_media_mimetype(card->item));

	return lattice_gtk_media_stream_failed(card->backend, stream, lattice_timeline_item_get_media_mxc(card->item), name);
}

/* The time label and the played part follow the stream. */
static void
on_stream_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	VoiceCard *card = user_data;
	GtkMediaStream *stream = GTK_MEDIA_STREAM(object);
	gint64 duration = gtk_media_stream_get_duration(stream);
	gint64 position = gtk_media_stream_get_timestamp(stream);
	g_autofree gchar *label = NULL;

	if (card->wave == NULL)
		return;
	if (g_strcmp0(g_param_spec_get_name(pspec), "error") == 0)
		(void)voice_failed(card, stream);
	if (duration <= 0)
		duration = lattice_timeline_item_get_audio_duration(card->item) * 1000;
	wave_set_progress(card->wave, duration > 0 ? (gdouble)position / (gdouble)duration : 0.0);
	label = lattice_voice_format_duration((gtk_media_stream_get_playing(stream) || position > 0)
	                                      ? position / 1000 : lattice_timeline_item_get_audio_duration(card->item));
	gtk_label_set_text(GTK_LABEL(card->time), label);
	gtk_button_set_icon_name(GTK_BUTTON(card->button), gtk_media_stream_get_playing(stream)
	                                                   ? "media-playback-pause-symbolic"
	                                                   : "media-playback-start-symbolic");
	if (gtk_media_stream_get_ended(stream))
	{
		g_autofree gchar *full = lattice_voice_format_duration(lattice_timeline_item_get_audio_duration(card->item));

		wave_set_progress(card->wave, 0.0);
		gtk_label_set_text(GTK_LABEL(card->time), full);
	}
}

static void
on_voice_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GtkWidget *button = user_data;
	VoiceCard *card = g_object_get_data(G_OBJECT(button), "lattice-voice");
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GInputStream) input = NULL;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (card == NULL)
	{
		g_object_unref(button);
		return;
	}
	card->loading = FALSE;
	gtk_widget_set_sensitive(button, TRUE);
	/* a "voice message" that is a list of addresses would make the player
	 * fetch them */
	if (bytes != NULL && !lattice_media_check_playable(bytes, &error))
		g_clear_pointer(&bytes, g_bytes_unref);
	if (bytes == NULL)
	{
		lattice_gtk_toast(card->backend, error->message);
		g_object_unref(button);
		return;
	}
	input = g_memory_input_stream_new_from_bytes(bytes);
	card->stream = gtk_media_file_new_for_input_stream(input);
	if (voice_failed(card, card->stream))
		g_clear_object(&card->stream);
	else
	{
		g_signal_connect(card->stream, "notify", G_CALLBACK(on_stream_notify), card);
		gtk_media_stream_play(card->stream);
	}
	g_object_unref(button);
}

static void
on_voice_play(
	GtkButton *button,
	gpointer   user_data
){
	VoiceCard *card = g_object_get_data(G_OBJECT(button), "lattice-voice");

	if (card == NULL || card->loading || voice_failed(card, card->stream))
		return;
	if (card->stream != NULL)
	{
		if (gtk_media_stream_get_playing(card->stream))
			gtk_media_stream_pause(card->stream);
		else
		{
			if (gtk_media_stream_get_ended(card->stream))
				gtk_media_stream_seek(card->stream, 0);
			gtk_media_stream_play(card->stream);
		}
		return;
	}
	if (lattice_timeline_item_get_media_mxc(card->item) == NULL)
		return;
	card->loading = TRUE;
	gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
	lattice_app_download_media_async(card->backend->app, lattice_timeline_item_get_media_mxc(card->item), 0, 0, NULL,
	                                 on_voice_bytes, g_object_ref(button));
}

/* The window was hidden (ui.close_to_tray), not this row scrolled away:
 * what plays there has no button to stop it any more. */
static void
on_voice_unmap(
	GtkWidget *button,
	gpointer   user_data
){
	VoiceCard *card = user_data;
	GtkRoot *root = gtk_widget_get_root(button);

	if (card->stream != NULL && root != NULL && !gtk_widget_get_visible(GTK_WIDGET(root)))
		gtk_media_stream_pause(card->stream);
}

/*
 * lattice_gtk_voice_card:
 *
 * A voice message row: play, the waveform, the duration.
 */
GtkWidget *
lattice_gtk_voice_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	GtkWidget *box;
	VoiceCard *card;
	const guint16 *samples;
	guint n = 0;
	g_autofree gchar *time = NULL;

	box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(box, "lattice-file-card");
	gtk_widget_add_css_class(box, "lattice-voice");
	gtk_widget_set_halign(box, GTK_ALIGN_START);
	card = g_new0(VoiceCard, 1);
	card->backend = chat->backend;
	card->item = g_object_ref(item);

	card->button = gtk_button_new_from_icon_name("media-playback-start-symbolic");
	gtk_widget_add_css_class(card->button, "circular");
	gtk_widget_add_css_class(card->button, "suggested-action");
	gtk_widget_set_valign(card->button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(card->button, "Play the voice message");
	g_object_set_data_full(G_OBJECT(card->button), "lattice-voice", card, voice_card_free);
	g_signal_connect(card->button, "clicked", G_CALLBACK(on_voice_play), NULL);
	g_signal_connect(card->button, "unmap", G_CALLBACK(on_voice_unmap), card);
	gtk_box_append(GTK_BOX(box), card->button);

	samples = lattice_timeline_item_get_waveform(item, &n);
	card->wave = wave_area(samples, n);
	gtk_widget_set_hexpand(card->wave, FALSE);
	/* 240 wide when there is room, down to 50 in a narrow pane (an hour's
	 * message with large text on a phone) */
	gtk_box_append(GTK_BOX(box), lattice_gtk_size_bin_new(card->wave, 50, 240, 0.0));

	time = lattice_voice_format_duration(lattice_timeline_item_get_audio_duration(item));
	card->time = gtk_label_new(time);
	gtk_widget_add_css_class(card->time, "lattice-meta");
	gtk_widget_add_css_class(card->time, "numeric");
	gtk_widget_set_valign(card->time, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(box), card->time);
	return box;
}

/* ── recording (the composer) ────────────────────────────────────────── */

#ifdef LATTICE_HAVE_GST

/* One recording, from the microphone's click to Send or Discard.  It is for
 * the room it was started in (@target): in another room the bar is away, the
 * microphone is closed, and it waits for its room to be open again. */
typedef struct
{
	LatticeGtkChat       *chat;
	LatticeGtkTarget     *target;     /* with @recorder */
	LatticeVoiceRecorder *recorder;
	GtkWidget            *revealer;
	GtkWidget            *stack;      /* "recording" | "preview" */
	GtkWidget            *time;
	GtkWidget            *level;
	GtkWidget            *preview_box;
	GtkWidget            *preview_wave;
	GtkWidget            *preview_time;
	GtkWidget            *preview_play;
	GtkMediaStream       *preview;    /* the local recording, played back */
	guint                 tick_id;
} Recording;

static void
recording_close(
	Recording *rec
){
	if (rec->tick_id != 0)
		g_source_remove(rec->tick_id);
	rec->tick_id = 0;
	if (rec->preview != NULL)
	{
		g_signal_handlers_disconnect_by_data(rec->preview, rec);
		gtk_media_stream_pause(rec->preview);
	}
	g_clear_object(&rec->preview);
	g_clear_pointer(&rec->recorder, lattice_voice_recorder_free);
	g_clear_pointer(&rec->target, lattice_gtk_target_free);
	gtk_revealer_set_reveal_child(GTK_REVEALER(rec->revealer), FALSE);
}

static void
recording_free(
	gpointer data
){
	Recording *rec = data;

	if (rec->tick_id != 0)
		g_source_remove(rec->tick_id);
	if (rec->preview != NULL)
		g_signal_handlers_disconnect_by_data(rec->preview, rec);
	g_clear_object(&rec->preview);
	g_clear_pointer(&rec->recorder, lattice_voice_recorder_free);
	g_clear_pointer(&rec->target, lattice_gtk_target_free);
	g_free(rec);
}

static gboolean
on_tick(
	gpointer user_data
){
	Recording *rec = user_data;
	g_autofree gchar *time = NULL;

	if (rec->recorder == NULL)
	{
		rec->tick_id = 0;
		return G_SOURCE_REMOVE;
	}
	time = lattice_voice_format_duration(lattice_voice_recorder_get_duration(rec->recorder));
	gtk_label_set_text(GTK_LABEL(rec->time), time);
	gtk_level_bar_set_value(GTK_LEVEL_BAR(rec->level), lattice_voice_recorder_get_level(rec->recorder));
	return G_SOURCE_CONTINUE;
}

static void
on_preview_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Recording *rec = user_data;
	GtkMediaStream *stream = GTK_MEDIA_STREAM(object);
	gint64 duration = gtk_media_stream_get_duration(stream);

	if (duration > 0)
		wave_set_progress(rec->preview_wave, (gdouble)gtk_media_stream_get_timestamp(stream) / (gdouble)duration);
	gtk_button_set_icon_name(GTK_BUTTON(rec->preview_play), gtk_media_stream_get_playing(stream)
	                                                       ? "media-playback-pause-symbolic"
	                                                       : "media-playback-start-symbolic");
}

/* The recording ended (off the UI thread): the preview shows. */
static void
on_stopped(
	LatticeVoiceRecorder *recorder,
	const GError         *error,
	gpointer              user_data
){
	Recording *rec = user_data;
	g_autofree guint16 *wave = NULL;
	g_autofree gchar *time = NULL;
	guint n = 0;
	GtkWidget *area;
	const gchar *broken = lattice_voice_recorder_get_broken(recorder);

	if (error != NULL)
	{
		lattice_gtk_toast(rec->chat->backend, error->message);
		recording_close(rec);
		return;
	}
	if (broken != NULL)
	{
		g_autofree gchar *text = g_strdup_printf("The recording broke off (%s); what was said until then is kept", broken);

		lattice_gtk_toast(rec->chat->backend, text);
	}
	if (rec->tick_id != 0)
		g_source_remove(rec->tick_id);
	rec->tick_id = 0;
	wave = lattice_voice_recorder_get_waveform(rec->recorder, &n);
	area = wave_area(wave, n);
	if (rec->preview_wave != NULL)
		gtk_box_remove(GTK_BOX(rec->preview_box), rec->preview_wave);
	rec->preview_wave = area;
	gtk_box_insert_child_after(GTK_BOX(rec->preview_box), area, rec->preview_play);
	time = lattice_voice_format_duration(lattice_voice_recorder_get_duration(rec->recorder));
	gtk_label_set_text(GTK_LABEL(rec->preview_time), time);
	g_clear_object(&rec->preview);
	rec->preview = gtk_media_file_new_for_filename(lattice_voice_recorder_get_path(rec->recorder));
	g_signal_connect(rec->preview, "notify", G_CALLBACK(on_preview_notify), rec);
	gtk_stack_set_visible_child_name(GTK_STACK(rec->stack), "preview");
}

/* Stop: the recording ends and the preview shows (listen, send, discard). */
static void
show_preview(
	Recording *rec
){
	lattice_voice_recorder_stop_async(rec->recorder, on_stopped, rec);
}

static void
on_recorder_event(
	LatticeVoiceRecorder *recorder,
	gboolean              finished,
	gpointer              user_data
){
	Recording *rec = user_data;

	if (finished)
	{
		/* the longest recording (or the microphone failed or went away: the stop says why) */
		if (lattice_voice_recorder_get_duration(recorder) >= LATTICE_VOICE_MAX_DURATION_MS - 1000)
			lattice_gtk_toast(rec->chat->backend, "The longest voice message is 15 minutes");
		show_preview(rec);
	}
}

static void
on_mic_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	Recording *rec = g_object_get_data(G_OBJECT(button), "lattice-recording");

	if (rec == NULL || chat->controller == NULL)
		return;
	if (rec->recorder != NULL)
	{
		if (rec->target->controller != chat->controller)
			lattice_gtk_toast(chat->backend, "A voice message waits in another room: send or discard it there first");
		return;
	}
	if (chat->thread_root != NULL)
	{
		lattice_gtk_toast(chat->backend, "Send voice messages from the room, not from a thread");
		return;
	}
	rec->target = lattice_gtk_target_new(chat);
	/* the microphone opens here, on the user's click, and nowhere else */
	rec->recorder = lattice_voice_recorder_start(NULL, on_recorder_event, rec);
	gtk_label_set_text(GTK_LABEL(rec->time), "0:00");
	gtk_stack_set_visible_child_name(GTK_STACK(rec->stack), "recording");
	gtk_revealer_set_reveal_child(GTK_REVEALER(rec->revealer), TRUE);
	rec->tick_id = g_timeout_add(100, on_tick, rec);
}

static void
on_stop_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Recording *rec = user_data;

	if (rec->recorder != NULL)
		show_preview(rec);
}

static void
on_cancel_clicked(
	GtkButton *button,
	gpointer   user_data
){
	/* the recording is wiped (lattice_voice_recorder_free()) */
	recording_close(user_data);
}

static void
on_preview_play(
	GtkButton *button,
	gpointer   user_data
){
	Recording *rec = user_data;

	if (rec->preview == NULL)
		return;
	if (gtk_media_stream_get_playing(rec->preview))
		gtk_media_stream_pause(rec->preview);
	else
	{
		if (gtk_media_stream_get_ended(rec->preview))
			gtk_media_stream_seek(rec->preview, 0);
		gtk_media_stream_play(rec->preview);
	}
}

/* queued (or refused): the bar closes once it went */
static void
on_sent(
	LatticeVoiceRecorder *recorder,
	const GError         *error,
	gpointer              user_data
){
	Recording *rec = user_data;

	(void)recorder;
	if (error != NULL)
	{
		lattice_gtk_toast(rec->chat->backend, error->message);
		return;
	}
	recording_close(rec);
}

static void
on_send_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Recording *rec = user_data;

	if (rec->recorder == NULL || !lattice_gtk_target_check(rec->target))
		return;
	if (rec->preview != NULL)
		gtk_media_stream_pause(rec->preview);
	/* the file is checked on a worker thread */
	lattice_voice_recorder_send_async(rec->recorder, rec->target->controller, on_sent, rec);
}

static GtkWidget *
bar_button(
	const gchar *icon,
	const gchar *tooltip,
	const gchar *css
){
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(button, "circular");
	if (css != NULL)
		gtk_widget_add_css_class(button, css);
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(button, tooltip);
	return button;
}

#endif /* LATTICE_HAVE_GST */

/*
 * lattice_gtk_voice_composer_button:
 *
 * The microphone button for the composer's row and, above the composer
 * (appended to @outer), the recording and preview bar.  Nothing without
 * GStreamer (GST=0).
 */
void
lattice_gtk_voice_composer_button(
	LatticeGtkChat *chat,
	GtkWidget      *outer,
	GtkWidget      *row
){
#ifdef LATTICE_HAVE_GST
	Recording *rec;
	GtkWidget *mic;
	GtkWidget *bar;
	GtkWidget *box;
	GtkWidget *dot;
	GtkWidget *button;

	rec = g_new0(Recording, 1);
	rec->chat = chat;
	rec->revealer = gtk_revealer_new();
	gtk_revealer_set_transition_type(GTK_REVEALER(rec->revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
	rec->stack = gtk_stack_new();
	gtk_revealer_set_child(GTK_REVEALER(rec->revealer), rec->stack);

	/* recording: a red dot, the time, a live level, Stop and Cancel */
	bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(bar, "lattice-voice-bar");
	gtk_widget_set_margin_start(bar, 6);
	gtk_widget_set_margin_end(bar, 6);
	gtk_widget_set_margin_bottom(bar, 4);
	dot = gtk_image_new_from_icon_name("media-record-symbolic");
	gtk_widget_add_css_class(dot, "error");
	gtk_box_append(GTK_BOX(bar), dot);
	rec->time = gtk_label_new("0:00");
	gtk_widget_add_css_class(rec->time, "numeric");
	gtk_box_append(GTK_BOX(bar), rec->time);
	rec->level = gtk_level_bar_new_for_interval(0.0, 1.0);
	gtk_widget_set_hexpand(rec->level, TRUE);
	gtk_widget_set_valign(rec->level, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(bar), rec->level);
	button = bar_button("user-trash-symbolic", "Cancel the recording", "flat");
	g_signal_connect(button, "clicked", G_CALLBACK(on_cancel_clicked), rec);
	gtk_box_append(GTK_BOX(bar), button);
	button = bar_button("media-playback-stop-symbolic", "Stop recording", "destructive-action");
	g_signal_connect(button, "clicked", G_CALLBACK(on_stop_clicked), rec);
	gtk_box_append(GTK_BOX(bar), button);
	gtk_stack_add_named(GTK_STACK(rec->stack), bar, "recording");

	/* preview: listen, the waveform, the time, Discard and Send */
	box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(box, "lattice-voice-bar");
	gtk_widget_set_margin_start(box, 6);
	gtk_widget_set_margin_end(box, 6);
	gtk_widget_set_margin_bottom(box, 4);
	rec->preview_box = box;
	rec->preview_play = bar_button("media-playback-start-symbolic", "Listen", "flat");
	g_signal_connect(rec->preview_play, "clicked", G_CALLBACK(on_preview_play), rec);
	gtk_box_append(GTK_BOX(box), rec->preview_play);
	rec->preview_wave = wave_area(NULL, 0);
	gtk_box_append(GTK_BOX(box), rec->preview_wave);
	rec->preview_time = gtk_label_new("0:00");
	gtk_widget_add_css_class(rec->preview_time, "numeric");
	gtk_box_append(GTK_BOX(box), rec->preview_time);
	button = bar_button("user-trash-symbolic", "Discard", "flat");
	g_signal_connect(button, "clicked", G_CALLBACK(on_cancel_clicked), rec);
	gtk_box_append(GTK_BOX(box), button);
	button = bar_button("go-up-symbolic", "Send the voice message", "suggested-action");
	g_signal_connect(button, "clicked", G_CALLBACK(on_send_clicked), rec);
	gtk_box_append(GTK_BOX(box), button);
	gtk_stack_add_named(GTK_STACK(rec->stack), box, "preview");
	gtk_box_append(GTK_BOX(outer), rec->revealer);

	mic = gtk_button_new_from_icon_name("audio-input-microphone-symbolic");
	gtk_widget_set_tooltip_text(mic, "Record a voice message");
	gtk_widget_add_css_class(mic, "flat");
	gtk_widget_add_css_class(mic, "circular");
	gtk_widget_set_valign(mic, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(mic, 6);
	g_object_set_data_full(G_OBJECT(mic), "lattice-recording", rec, recording_free);
	g_signal_connect(mic, "clicked", G_CALLBACK(on_mic_clicked), chat);
	gtk_box_append(GTK_BOX(row), mic);
	chat->voice_button = mic;
#else
	(void)chat;
	(void)outer;
	(void)row;
#endif
}

/*
 * lattice_gtk_voice_stop_recording:
 *
 * The window is being hidden, the app locks or another room opens: the
 * microphone closes, and what was recorded so far waits in the preview
 * (listen, send, discard).
 */
void
lattice_gtk_voice_stop_recording(
	LatticeGtkChat *chat
){
#ifdef LATTICE_HAVE_GST
	Recording *rec;

	if (chat->widgets_gone || chat->voice_button == NULL)
		return;
	rec = g_object_get_data(G_OBJECT(chat->voice_button), "lattice-recording");
	if (rec == NULL)
		return;
	if (rec->preview != NULL)
		gtk_media_stream_pause(rec->preview);
	else if (rec->recorder != NULL)
		show_preview(rec);
#else
	(void)chat;
#endif
}

/**
 * lattice_gtk_voice_room_changed:
 * @chat: a pane
 *
 * The pane opened or left a room.  A recording is for the room it was
 * started in: leaving it closes the microphone, and the bar shows only while
 * that room is open here.
 */
void
lattice_gtk_voice_room_changed(
	LatticeGtkChat *chat
){
#ifdef LATTICE_HAVE_GST
	Recording *rec;
	gboolean here;

	if (chat->widgets_gone || chat->voice_button == NULL)
		return;
	rec = g_object_get_data(G_OBJECT(chat->voice_button), "lattice-recording");
	if (rec == NULL || rec->recorder == NULL)
		return;
	here = chat->composer_bound && rec->target->controller == chat->controller;
	if (!here && gtk_revealer_get_reveal_child(GTK_REVEALER(rec->revealer)))
	{
		lattice_gtk_voice_stop_recording(chat);
		lattice_gtk_target_toast(rec->target, "The voice message is not sent: it waits in its room");
	}
	gtk_revealer_set_reveal_child(GTK_REVEALER(rec->revealer), here);
#else
	(void)chat;
#endif
}
