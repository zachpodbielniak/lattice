/* lattice-gtk-audio.c - audio files played in the chat
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An audio message that is not a voice message (lattice-gtk-voice.c has
 * those) gets a card that plays it where it is:
 *
 *   [>]  standup-recording.wav              [pop out] [player] [save]
 *        1.2 MB · 0:20
 *        [==========o-------------------]  0:07 / 0:20
 *
 * Play downloads the file (lattice_app_download_media_async(): off the
 * main loop, decrypted for an encrypted room) and plays it through
 * GtkMediaFile (GStreamer when GTK has it); the slider seeks, the time
 * follows.  Pop out moves it into a small window of its own (the
 * same bar, and the volume), where it keeps playing whatever the
 * transcript does; closing that window pauses it.  (Not
 * GtkMediaControls: given a stream already playing, it sets its slider
 * before it knows the length, the value is clamped to its default
 * range, and it seeks there.)  The player button
 * hands the file to the external player (media.video.external_player,
 * the same as videos: lattice_gtk_player_open_external()).
 *
 * The transcript recycles rows, so the playing state is not the card's:
 * it lives in an AudioSession per message (in the backend), which every
 * card made for that message shows.  An audio file playing in the chat
 * pauses when its card goes (scrolled far away, the room closed); one in
 * its own window keeps playing.
 */

#include "lattice-gtk-private.h"

#include <string.h>

#define AUDIO_CARD_WIDTH (420)

/* how long after the user moves the slider lattice leaves it alone */
#define SLIDER_HANDS_OFF_US (G_USEC_PER_SEC / 2)

typedef enum
{
	WANT_NOTHING,
	WANT_PLAY,
	WANT_POP_OUT,
	WANT_EXTERNAL
} Want;

typedef struct _AudioSession AudioSession;

typedef struct
{
	AudioSession *session;    /* ref */
	GtkWidget    *root;       /* the card or the window it is in (compared, never used) */
	gboolean      is_card;
	GtkWidget    *play;
	GtkWidget    *scale;
	GtkWidget    *time;
	GtkWidget    *volume;     /* the window's, or NULL */
	gboolean      updating;   /* values set by lattice, not the user */
	gint64        moved_at;   /* when the user last moved the slider (monotonic us) */
} Bar;

struct _AudioSession
{
	gint                 ref;
	LatticeGtkBackend   *backend;
	gchar               *key;          /* the event id (or the local echo's transaction id) */
	LatticeTimelineItem *item;         /* ref: name, mxc, size, length */
	GBytes              *bytes;        /* the file, once downloaded */
	GtkMediaStream      *stream;       /* playing it, once downloaded */
	GCancellable        *cancellable;
	gboolean             loading;
	Want                 want;         /* what the download is for */
	GtkWidget           *card;         /* the card showing it now, or NULL */
	GtkWidget           *window;       /* its own window, or NULL */
	GPtrArray           *bars;         /* Bar*: the card's, the window's */
};

static void bar_refresh(Bar *bar);

static AudioSession *
session_ref(
	AudioSession *s
){
	s->ref++;
	return s;
}

static void
session_unref(
	gpointer data
){
	AudioSession *s = data;

	if (--s->ref > 0)
		return;
	if (s->cancellable != NULL)
		g_cancellable_cancel(s->cancellable);
	g_clear_object(&s->cancellable);
	if (s->stream != NULL)
	{
		g_signal_handlers_disconnect_by_data(s->stream, s);
		gtk_media_stream_pause(s->stream);
	}
	g_clear_object(&s->stream);
	g_clear_pointer(&s->bytes, g_bytes_unref);
	g_clear_object(&s->item);
	g_ptr_array_unref(s->bars);
	g_free(s->key);
	g_free(s);
}

static const gchar *
session_name(
	AudioSession *s
){
	const gchar *name = lattice_timeline_item_get_media_filename(s->item);

	if (name == NULL || *name == '\0')
		name = lattice_timeline_item_get_body(s->item);
	return name != NULL && *name != '\0' ? name : "Audio";
}

/* the length in ms: the stream's once it knows, else what the sender said */
static gint64
session_length_ms(
	AudioSession *s
){
	if (s->stream != NULL && gtk_media_stream_get_duration(s->stream) > 0)
		return gtk_media_stream_get_duration(s->stream) / 1000;
	return lattice_timeline_item_get_audio_duration(s->item);
}

/* whether the file cannot be played; the user is told */
static gboolean
session_failed(
	AudioSession *s
){
	return lattice_gtk_media_stream_failed(s->backend, s->stream, lattice_timeline_item_get_media_mxc(s->item),
	                                       session_name(s));
}

static gboolean
session_playing(
	AudioSession *s
){
	return s->stream != NULL && gtk_media_stream_get_playing(s->stream);
}

/* ── the bar: play, the slider, the time ─────────────────────────────── */

static void
bar_refresh(
	Bar *bar
){
	AudioSession *s = bar->session;
	gint64 length = session_length_ms(s);
	gint64 position = s->stream != NULL ? gtk_media_stream_get_timestamp(s->stream) / 1000 : 0;
	g_autofree gchar *at = NULL;
	g_autofree gchar *all = NULL;
	g_autofree gchar *text = NULL;
	gboolean seekable = s->stream != NULL && gtk_media_stream_is_seekable(s->stream) && length > 0;

	if (s->stream != NULL && gtk_media_stream_get_ended(s->stream))
		position = length;
	gtk_button_set_icon_name(GTK_BUTTON(bar->play), session_playing(s) ? "media-playback-pause-symbolic"
	                                                                  : "media-playback-start-symbolic");
	gtk_widget_set_tooltip_text(bar->play, s->loading ? "Loading\xe2\x80\xa6"
	                                       : session_playing(s) ? "Pause (Space)" : "Play (Space)");
	gtk_widget_set_sensitive(bar->play, !s->loading);
	gtk_widget_set_sensitive(bar->scale, seekable);
	at = lattice_voice_format_duration(position);
	all = length > 0 ? lattice_voice_format_duration(length) : g_strdup("-:--");
	text = g_strdup_printf("%s / %s", at, all);
	gtk_label_set_text(GTK_LABEL(bar->time), text);
	/* the slider follows, unless the user just moved it */
	if (g_get_monotonic_time() - bar->moved_at < SLIDER_HANDS_OFF_US)
		return;
	bar->updating = TRUE;
	gtk_range_set_range(GTK_RANGE(bar->scale), 0.0, MAX((gdouble)length / 1000.0, 1.0));
	gtk_range_set_value(GTK_RANGE(bar->scale), (gdouble)position / 1000.0);
	if (bar->volume != NULL && s->stream != NULL)
		gtk_range_set_value(GTK_RANGE(bar->volume), gtk_media_stream_get_volume(s->stream));
	bar->updating = FALSE;
}

static void
session_changed(
	AudioSession *s
){
	guint i;

	for (i = 0; i < s->bars->len; i++)
		bar_refresh(g_ptr_array_index(s->bars, i));
}

static void
on_stream_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	AudioSession *s = user_data;

	(void)object;
	if (g_strcmp0(g_param_spec_get_name(pspec), "error") == 0)
		(void)session_failed(s);
	session_changed(s);
}

/* ── its own window ──────────────────────────────────────────────────── */

static Bar *bar_new(AudioSession *s, GtkWidget *root, gboolean is_card);

static gboolean
on_window_close(
	GtkWindow *window,
	gpointer   user_data
){
	AudioSession *s = user_data;

	(void)window;
	if (s->stream != NULL)
		gtk_media_stream_pause(s->stream);
	return FALSE;
}

/* the window goes (closed, or lattice quitting); its bar keeps the
 * session alive until then */
static void
on_window_destroy(
	GtkWidget *window,
	gpointer   user_data
){
	AudioSession *s = user_data;

	if (s->window == window)
		s->window = NULL;
}

static void
on_volume_changed(
	GtkRange *range,
	gpointer  user_data
){
	Bar *bar = user_data;

	if (!bar->updating && bar->session->stream != NULL)
		gtk_media_stream_set_volume(bar->session->stream, gtk_range_get_value(range));
}

static void
pop_out(
	AudioSession *s
){
	GtkWidget *box;
	GtkWidget *name;
	GtkWidget *row;
	GtkWidget *sound;
	Bar *bar;

	/* no window of its own while the app lock is closed */
	if (lattice_gtk_is_locked(s->backend))
		return;
	if (s->window != NULL)
	{
		gtk_window_present(GTK_WINDOW(s->window));
		return;
	}
	s->window = gtk_window_new();
	gtk_window_set_application(GTK_WINDOW(s->window), GTK_APPLICATION(s->backend->adw_app));
	gtk_window_set_title(GTK_WINDOW(s->window), session_name(s));
	gtk_window_set_default_size(GTK_WINDOW(s->window), 460, -1);
	gtk_window_set_titlebar(GTK_WINDOW(s->window), gtk_header_bar_new());
	bar = bar_new(s, s->window, FALSE);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_add_css_class(box, "lattice-audio-window");
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	name = gtk_label_new(session_name(s));
	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
	gtk_widget_add_css_class(name, "heading");
	gtk_box_append(GTK_BOX(box), name);
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_box_append(GTK_BOX(row), bar->play);
	gtk_box_append(GTK_BOX(row), bar->scale);
	gtk_box_append(GTK_BOX(row), bar->time);
	gtk_box_append(GTK_BOX(box), row);
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	sound = gtk_image_new_from_icon_name("audio-volume-high-symbolic");
	gtk_widget_set_tooltip_text(sound, "Volume");
	gtk_box_append(GTK_BOX(row), sound);
	bar->volume = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 0.05);
	gtk_scale_set_draw_value(GTK_SCALE(bar->volume), FALSE);
	gtk_widget_set_hexpand(bar->volume, TRUE);
	gtk_widget_add_css_class(bar->volume, "lattice-audio-volume");
	gtk_range_set_value(GTK_RANGE(bar->volume), s->stream != NULL ? gtk_media_stream_get_volume(s->stream) : 1.0);
	g_signal_connect(bar->volume, "value-changed", G_CALLBACK(on_volume_changed), bar);
	gtk_box_append(GTK_BOX(row), bar->volume);
	gtk_box_append(GTK_BOX(box), row);
	gtk_window_set_child(GTK_WINDOW(s->window), box);
	g_signal_connect(s->window, "close-request", G_CALLBACK(on_window_close), s);
	g_signal_connect(s->window, "destroy", G_CALLBACK(on_window_destroy), s);
	gtk_window_present(GTK_WINDOW(s->window));
	if (s->stream != NULL && !gtk_media_stream_get_playing(s->stream))
		gtk_media_stream_play(s->stream);
	session_changed(s);
}

/* ── loading, and what it was for ────────────────────────────────────── */

static void
session_do(
	AudioSession *s,
	Want          want
){
	switch (want)
	{
	case WANT_PLAY:
		if (session_failed(s))
			break;
		if (gtk_media_stream_get_ended(s->stream))
			gtk_media_stream_seek(s->stream, 0);
		gtk_media_stream_play(s->stream);
		break;
	case WANT_POP_OUT:
		if (!session_failed(s))
			pop_out(s);
		break;
	case WANT_EXTERNAL:
		gtk_media_stream_pause(s->stream);
		lattice_gtk_player_open_external(s->backend, s->bytes, session_name(s));
		break;
	case WANT_NOTHING:
	default:
		break;
	}
	session_changed(s);
}

static void
on_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AudioSession *s = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GInputStream) input = NULL;
	Want want = s->want;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	s->loading = FALSE;
	s->want = WANT_NOTHING;
	/* a "sound" that is a list of addresses would make the player fetch them */
	if (bytes != NULL && !lattice_media_check_playable(bytes, &error))
		g_clear_pointer(&bytes, g_bytes_unref);
	if (bytes == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_autofree gchar *text = g_strdup_printf("Could not load %s: %s", session_name(s), error->message);

			lattice_gtk_toast(s->backend, text);
			session_changed(s);
		}
		session_unref(s);
		return;
	}
	s->bytes = g_bytes_ref(bytes);
	input = g_memory_input_stream_new_from_bytes(bytes);
	s->stream = gtk_media_file_new_for_input_stream(input);
	g_signal_connect(s->stream, "notify", G_CALLBACK(on_stream_notify), s);
	session_do(s, want);
	session_unref(s);
}

/* @want now, or once the file is in */
static void
session_want(
	AudioSession *s,
	Want          want
){
	const gchar *mxc = lattice_timeline_item_get_media_mxc(s->item);

	if (s->stream != NULL)
	{
		session_do(s, want);
		return;
	}
	s->want = want;
	if (s->loading || mxc == NULL)
		return;
	s->loading = TRUE;
	g_clear_object(&s->cancellable);
	s->cancellable = g_cancellable_new();
	lattice_app_download_media_async(s->backend->app, mxc, 0, 0, s->cancellable, on_bytes, session_ref(s));
	session_changed(s);
}

/* Play / Pause */
static void
session_toggle(
	AudioSession *s
){
	if (session_playing(s))
	{
		gtk_media_stream_pause(s->stream);
		session_changed(s);
		return;
	}
	session_want(s, WANT_PLAY);
}

/* ── the card ────────────────────────────────────────────────────────── */

static void
on_play_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Bar *bar = user_data;

	(void)button;
	session_toggle(bar->session);
}

static void
on_scale_changed(
	GtkRange *range,
	gpointer  user_data
){
	Bar *bar = user_data;
	AudioSession *s = bar->session;

	if (bar->updating || s->stream == NULL || !gtk_media_stream_is_seekable(s->stream))
		return;
	bar->moved_at = g_get_monotonic_time();
	gtk_media_stream_seek(s->stream, (gint64)(gtk_range_get_value(range) * G_USEC_PER_SEC));
}

static void
on_pop_out_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Bar *bar = user_data;

	(void)button;
	session_want(bar->session, WANT_POP_OUT);
}

static void
on_external_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Bar *bar = user_data;

	(void)button;
	session_want(bar->session, WANT_EXTERNAL);
}

static void
on_save_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Bar *bar = user_data;

	(void)button;
	lattice_gtk_media_save(bar->session->backend, bar->session->item);
}

/* Space on the card: play or pause */
static gboolean
on_card_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	(void)controller;
	(void)keycode;
	if (keyval != GDK_KEY_space || (state & (GDK_CONTROL_MASK | GDK_ALT_MASK)) != 0)
		return FALSE;
	session_toggle(((Bar *)user_data)->session);
	return TRUE;
}

/* a bar's widget went: the card (scrolled far away, the room closed: a
 * card playing in the chat pauses, one in its own window plays on), or
 * the window */
static void
bar_free(
	gpointer data
){
	Bar *bar = data;
	AudioSession *s = bar->session;

	g_ptr_array_remove(s->bars, bar);
	if (bar->is_card && s->card == bar->root)
	{
		s->card = NULL;
		if (s->window == NULL && session_playing(s))
			gtk_media_stream_pause(s->stream);
	}
	session_unref(s);
	g_free(bar);
}

/* play, the slider, the time: placed by the caller, freed with @root */
static Bar *
bar_new(
	AudioSession *s,
	GtkWidget    *root,
	gboolean      is_card
){
	Bar *bar = g_new0(Bar, 1);

	bar->session = session_ref(s);
	bar->root = root;
	bar->is_card = is_card;
	bar->play = gtk_button_new_from_icon_name("media-playback-start-symbolic");
	gtk_widget_add_css_class(bar->play, "circular");
	gtk_widget_add_css_class(bar->play, "suggested-action");
	gtk_widget_add_css_class(bar->play, "lattice-audio-play");
	gtk_widget_set_valign(bar->play, GTK_ALIGN_CENTER);
	g_signal_connect(bar->play, "clicked", G_CALLBACK(on_play_clicked), bar);
	bar->scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 1.0);
	gtk_scale_set_draw_value(GTK_SCALE(bar->scale), FALSE);
	gtk_widget_set_hexpand(bar->scale, TRUE);
	gtk_widget_set_tooltip_text(bar->scale, "Seek");
	gtk_widget_add_css_class(bar->scale, "lattice-audio-position");
	g_signal_connect(bar->scale, "value-changed", G_CALLBACK(on_scale_changed), bar);
	bar->time = gtk_label_new(NULL);
	gtk_widget_add_css_class(bar->time, "lattice-meta");
	gtk_widget_add_css_class(bar->time, "numeric");
	gtk_widget_set_valign(bar->time, GTK_ALIGN_CENTER);
	g_object_set_data_full(G_OBJECT(root), "lattice-audio-bar", bar, bar_free);
	g_ptr_array_add(s->bars, bar);
	return bar;
}

static GtkWidget *
icon_button(
	const gchar *icon,
	const gchar *tip,
	GCallback    callback,
	Bar         *bar
){
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "circular");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(button, tip);
	g_signal_connect(button, "clicked", callback, bar);
	return button;
}

static AudioSession *
session_for(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
	const gchar *id = lattice_timeline_item_get_event_id(item) != NULL ? lattice_timeline_item_get_event_id(item)
	                                                                   : lattice_timeline_item_get_txn_id(item);
	g_autofree gchar *key = g_strdup(id != NULL ? id : lattice_timeline_item_get_media_mxc(item));
	AudioSession *s;

	if (self->audio_sessions == NULL)
		self->audio_sessions = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, session_unref);
	s = g_hash_table_lookup(self->audio_sessions, key);
	if (s != NULL)
	{
		/* the newest row (an edit, a send that went through) */
		g_set_object(&s->item, item);
		return s;
	}
	s = g_new0(AudioSession, 1);
	s->ref = 1;
	s->backend = self;
	s->key = g_steal_pointer(&key);
	s->item = g_object_ref(item);
	s->bars = g_ptr_array_new();
	g_hash_table_insert(self->audio_sessions, s->key, s);
	return s;
}

/*
 * lattice_gtk_audio_card:
 *
 * The player card of an audio message that is not a voice message.
 */
GtkWidget *
lattice_gtk_audio_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	AudioSession *s;
	GtkWidget *card;
	GtkWidget *top;
	GtkWidget *what;
	GtkWidget *actions;
	GtkWidget *text;
	GtkWidget *name;
	GtkWidget *bottom;
	GtkEventController *key;
	Bar *bar;
	g_autofree gchar *size = NULL;
	g_autofree gchar *meta = NULL;
	g_autoptr(LatticeExternalPlayer) player = NULL;

	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return NULL;
	s = session_for(chat->backend, item);
	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_add_css_class(card, "lattice-file-card");
	gtk_widget_add_css_class(card, "lattice-audio-card");
	gtk_widget_set_halign(card, GTK_ALIGN_START);
	gtk_widget_set_focusable(card, TRUE);
	bar = bar_new(s, card, TRUE);

	/* one line; where that leaves too little of the name (a phone) the
	 * actions go below it */
	top = adw_wrap_box_new();
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(top), 10);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(top), 4);
	adw_wrap_box_set_wrap_policy(ADW_WRAP_BOX(top), ADW_WRAP_MINIMUM);
	what = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_set_hexpand(what, TRUE);
	gtk_box_append(GTK_BOX(what), bar->play);
	actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_set_halign(actions, GTK_ALIGN_END);

	text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_hexpand(text, TRUE);
	gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
	name = gtk_label_new(session_name(s));
	gtk_label_set_xalign(GTK_LABEL(name), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_width_chars(GTK_LABEL(name), 12);
	gtk_label_set_max_width_chars(GTK_LABEL(name), 30);
	gtk_widget_add_css_class(name, "lattice-file-name");
	gtk_box_append(GTK_BOX(text), name);
	size = lattice_text_format_size(lattice_timeline_item_get_media_size(item));
	if (lattice_timeline_item_get_audio_duration(item) > 0)
	{
		g_autofree gchar *length = lattice_voice_format_duration(lattice_timeline_item_get_audio_duration(item));

		meta = g_strdup_printf("%s \xc2\xb7 %s", size, length);
	}
	else
		meta = g_strdup(size);
	{
		GtkWidget *label = gtk_label_new(meta);

		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(label, "lattice-meta");
		gtk_box_append(GTK_BOX(text), label);
	}
	gtk_box_append(GTK_BOX(what), text);
	adw_wrap_box_append(ADW_WRAP_BOX(top), what);
	gtk_box_append(GTK_BOX(actions), icon_button("window-new-symbolic", "Pop out: keeps playing in a window of its own",
	                                             G_CALLBACK(on_pop_out_clicked), bar));
	player = lattice_gtk_video_player(chat->backend, NULL);
	if (player != NULL)
	{
		g_autofree gchar *player_name = lattice_external_player_describe(player);
		g_autofree gchar *tip = g_strdup_printf("Open in %s", player_name);

		gtk_box_append(GTK_BOX(actions), icon_button("video-display-symbolic", tip, G_CALLBACK(on_external_clicked), bar));
	}
	gtk_box_append(GTK_BOX(actions), icon_button("folder-download-symbolic", "Save as\xe2\x80\xa6",
	                                             G_CALLBACK(on_save_clicked), bar));
	adw_wrap_box_append(ADW_WRAP_BOX(top), actions);
	gtk_box_append(GTK_BOX(card), top);

	bottom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_box_append(GTK_BOX(bottom), bar->scale);
	gtk_box_append(GTK_BOX(bottom), bar->time);
	gtk_box_append(GTK_BOX(card), bottom);

	key = gtk_event_controller_key_new();
	g_signal_connect(key, "key-pressed", G_CALLBACK(on_card_key), bar);
	gtk_widget_add_controller(card, key);

	s->card = card;
	bar_refresh(bar);
	/* 420 wide when there is room, narrower in a narrow pane */
	return lattice_gtk_size_bin_new(card, MIN(AUDIO_CARD_WIDTH, LATTICE_GTK_MEDIA_MIN_W), AUDIO_CARD_WIDTH, 0.0);
}

/**
 * lattice_gtk_audio_clear:
 * @self: the backend
 *
 * Every audio file stops and is forgotten (signing out, quitting).
 */
void
lattice_gtk_audio_clear(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;

	if (self->audio_sessions == NULL)
		return;
	g_hash_table_iter_init(&it, self->audio_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		AudioSession *s = value;

		if (s->stream != NULL)
			gtk_media_stream_pause(s->stream);
		if (s->window != NULL)
			gtk_window_destroy(GTK_WINDOW(s->window));
	}
	g_clear_pointer(&self->audio_sessions, g_hash_table_unref);
}

/*
 * lattice_gtk_audio_pause_inline:
 *
 * The window is being hidden: what plays in its cards pauses; a file in a
 * window of its own plays on.
 */
void
lattice_gtk_audio_pause_inline(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;

	if (self->audio_sessions == NULL)
		return;
	g_hash_table_iter_init(&it, self->audio_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		AudioSession *s = value;

		if (s->window == NULL && session_playing(s))
			gtk_media_stream_pause(s->stream);
	}
}

/* ── for make gui-smoke ──────────────────────────────────────────────── */

/*
 * lattice_gtk_audio_smoke:
 *
 * @what: "play" (the first card shown), "seek SECONDS", "pop-out",
 * "pause"; then describes that session: "card yes|no, loaded yes|no,
 * playing yes|no, at S s of L s, seekable yes|no, window yes|no".
 * Returns NULL when no audio card is shown.
 */
gchar *
lattice_gtk_audio_smoke(
	LatticeGtkBackend *self,
	const gchar       *what
){
	GHashTableIter it;
	gpointer value;
	AudioSession *s = NULL;

	if (self->audio_sessions == NULL)
		return NULL;
	g_hash_table_iter_init(&it, self->audio_sessions);
	while (s == NULL && g_hash_table_iter_next(&it, NULL, &value))
		if (((AudioSession *)value)->card != NULL || ((AudioSession *)value)->window != NULL)
			s = value;
	if (s == NULL)
		return NULL;
	if (g_strcmp0(what, "play") == 0 && !session_playing(s))
		session_want(s, WANT_PLAY);
	else if (g_strcmp0(what, "pause") == 0 && session_playing(s))
		session_toggle(s);
	else if (g_strcmp0(what, "pop-out") == 0)
		session_want(s, WANT_POP_OUT);
	else if (what != NULL && g_str_has_prefix(what, "seek ") && s->stream != NULL)
		gtk_media_stream_seek(s->stream, (gint64)(g_ascii_strtod(what + 5, NULL) * G_USEC_PER_SEC));
	return g_strdup_printf("card %s, loaded %s, playing %s, at %" G_GINT64_FORMAT " s of %" G_GINT64_FORMAT
	                       " s, seekable %s, window %s",
	                       s->card != NULL ? "yes" : "no", s->stream != NULL ? "yes" : "no",
	                       session_playing(s) ? "yes" : "no",
	                       s->stream != NULL ? gtk_media_stream_get_timestamp(s->stream) / G_USEC_PER_SEC : 0,
	                       session_length_ms(s) / 1000,
	                       s->stream != NULL && gtk_media_stream_is_seekable(s->stream) ? "yes" : "no",
	                       s->window != NULL ? "yes" : "no");
}
