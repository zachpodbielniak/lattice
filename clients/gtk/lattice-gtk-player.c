/* lattice-gtk-player.c - playing audio and video: controls, fullscreen
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Clicking a video (or an audio file) plays it in a dialog through
 * GtkVideo and GtkMediaFile (GStreamer when GTK was built with it).
 * GtkVideo's own controls give play/pause, the position and the volume
 * (with mute; GTK shows the volume button once the stream reports that it
 * has audio).  On top of them:
 *
 *   - fullscreen: the header's button, F, or a double click on the
 *     picture.  The same stream moves into a fullscreen window (the
 *     dialog's video lets go of it meanwhile, so it plays once), and
 *     comes back on Escape, F, a double click or the window closing;
 *   - keys, in the dialog and in fullscreen: Space plays or pauses, M
 *     mutes, Up / Down change the volume by 10 %, Left / Right seek 5 s.
 */

#include "lattice-gtk-private.h"

#define VOLUME_STEP (0.1)
#define SEEK_STEP_US (5 * G_USEC_PER_SEC)

typedef struct
{
	LatticeGtkBackend *backend;
	AdwDialog         *dialog;
	GtkWidget         *video;       /* the dialog's */
	GtkWidget         *fullscreen;  /* the fullscreen window, or NULL */
	GtkWidget         *full_video;  /* its video */
	gboolean           audio;
} Player;

/* The stream playing now (in the dialog or in fullscreen), or NULL. */
static GtkMediaStream *
player_stream(
	Player *p
){
	if (p->full_video != NULL && gtk_video_get_media_stream(GTK_VIDEO(p->full_video)) != NULL)
		return gtk_video_get_media_stream(GTK_VIDEO(p->full_video));
	return gtk_video_get_media_stream(GTK_VIDEO(p->video));
}

/* ── fullscreen ──────────────────────────────────────────────────────── */

static void attach_input(Player *p, GtkWidget *widget, GtkWidget *picture_area);

/* Back to the dialog: the stream returns to its video, the window goes. */
static void
leave_fullscreen(
	Player *p
){
	g_autoptr(GtkMediaStream) stream = NULL;
	GtkWidget *window;

	if (p->fullscreen == NULL)
		return;
	stream = gtk_video_get_media_stream(GTK_VIDEO(p->full_video)) != NULL
	         ? g_object_ref(gtk_video_get_media_stream(GTK_VIDEO(p->full_video))) : NULL;
	window = g_steal_pointer(&p->fullscreen);
	p->full_video = NULL;
	if (stream != NULL)
		gtk_video_set_media_stream(GTK_VIDEO(p->video), stream);
	/* out of fullscreen before it goes, as a window manager expects */
	gtk_window_unfullscreen(GTK_WINDOW(window));
	gtk_window_destroy(GTK_WINDOW(window));
}

static gboolean
on_fullscreen_close(
	GtkWindow *window,
	gpointer   user_data
){
	Player *p = user_data;

	(void)window;
	/* closed by the window manager: the stream comes back first */
	if (p->fullscreen != NULL)
	{
		leave_fullscreen(p);
		return TRUE;
	}
	return FALSE;
}

/* The stream into a fullscreen window over the main one. */
static void
enter_fullscreen(
	Player *p
){
	g_autoptr(GtkMediaStream) stream = NULL;

	if (p->fullscreen != NULL || p->audio || gtk_video_get_media_stream(GTK_VIDEO(p->video)) == NULL)
		return;
	stream = g_object_ref(gtk_video_get_media_stream(GTK_VIDEO(p->video)));
	gtk_video_set_media_stream(GTK_VIDEO(p->video), NULL);
	p->fullscreen = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(p->fullscreen), adw_dialog_get_title(p->dialog));
	if (p->backend->window != NULL)
		gtk_window_set_transient_for(GTK_WINDOW(p->fullscreen), GTK_WINDOW(p->backend->window));
	gtk_widget_add_css_class(p->fullscreen, "lattice-player-fullscreen");
	p->full_video = gtk_video_new_for_media_stream(stream);
	gtk_window_set_child(GTK_WINDOW(p->fullscreen), p->full_video);
	attach_input(p, p->fullscreen, p->full_video);
	g_signal_connect(p->fullscreen, "close-request", G_CALLBACK(on_fullscreen_close), p);
	gtk_window_fullscreen(GTK_WINDOW(p->fullscreen));
	gtk_window_present(GTK_WINDOW(p->fullscreen));
}

static void
toggle_fullscreen(
	Player *p
){
	if (p->fullscreen != NULL)
		leave_fullscreen(p);
	else
		enter_fullscreen(p);
}

/* ── keys and clicks ─────────────────────────────────────────────────── */

/* Seeks by @delta_us, within the stream. */
static void
seek_by(
	GtkMediaStream *stream,
	gint64          delta_us
){
	gint64 to;

	if (stream == NULL || !gtk_media_stream_is_seekable(stream))
		return;
	to = gtk_media_stream_get_timestamp(stream) + delta_us;
	if (gtk_media_stream_get_duration(stream) > 0)
		to = MIN(to, gtk_media_stream_get_duration(stream));
	gtk_media_stream_seek(stream, MAX(0, to));
}

static gboolean
on_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	Player *p = user_data;
	GtkMediaStream *stream = player_stream(p);

	(void)controller;
	(void)keycode;
	if ((state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK)) != 0)
		return FALSE;
	switch (keyval)
	{
	case GDK_KEY_f:
	case GDK_KEY_F:
	case GDK_KEY_F11:
		toggle_fullscreen(p);
		return TRUE;
	case GDK_KEY_Escape:
		if (p->fullscreen == NULL)
			return FALSE;   /* the dialog closes */
		leave_fullscreen(p);
		return TRUE;
	case GDK_KEY_space:
	case GDK_KEY_k:
		if (stream != NULL)
			gtk_media_stream_set_playing(stream, !gtk_media_stream_get_playing(stream));
		return stream != NULL;
	case GDK_KEY_m:
	case GDK_KEY_M:
		if (stream != NULL)
			gtk_media_stream_set_muted(stream, !gtk_media_stream_get_muted(stream));
		return stream != NULL;
	case GDK_KEY_Up:
	case GDK_KEY_Down:
		if (stream == NULL)
			return FALSE;
		gtk_media_stream_set_volume(stream, CLAMP(gtk_media_stream_get_volume(stream) +
		                                          (keyval == GDK_KEY_Up ? VOLUME_STEP : -VOLUME_STEP), 0.0, 1.0));
		gtk_media_stream_set_muted(stream, FALSE);
		return TRUE;
	case GDK_KEY_Left:
	case GDK_KEY_Right:
		if (stream == NULL)
			return FALSE;
		seek_by(stream, keyval == GDK_KEY_Right ? SEEK_STEP_US : -SEEK_STEP_US);
		return TRUE;
	default:
		return FALSE;
	}
}

/* A double click on the picture switches fullscreen. */
static void
on_click(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)gesture;
	(void)x;
	(void)y;
	if (n_press == 2)
		toggle_fullscreen(user_data);
}

/* The keys on @widget, the double click on @picture_area. */
static void
attach_input(
	Player    *p,
	GtkWidget *widget,
	GtkWidget *picture_area
){
	GtkEventController *keys = gtk_event_controller_key_new();
	GtkGesture *click = gtk_gesture_click_new();

	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), p);
	gtk_widget_add_controller(widget, keys);
	if (!p->audio)
	{
		g_signal_connect(click, "pressed", G_CALLBACK(on_click), p);
		gtk_widget_add_controller(picture_area, GTK_EVENT_CONTROLLER(click));
	}
	else
		g_object_unref(click);
}

static void
on_fullscreen_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	toggle_fullscreen(user_data);
}

/* The dialog goes: a fullscreen window with it, and the player. */
static void
on_dialog_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	Player *p = user_data;

	(void)dialog;
	if (p->fullscreen != NULL)
	{
		GtkWidget *window = g_steal_pointer(&p->fullscreen);

		p->full_video = NULL;
		gtk_window_destroy(GTK_WINDOW(window));
	}
	if (gtk_video_get_media_stream(GTK_VIDEO(p->video)) != NULL)
		gtk_media_stream_pause(gtk_video_get_media_stream(GTK_VIDEO(p->video)));
}

/* ── loading ─────────────────────────────────────────────────────────── */

static void
on_play_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GtkWidget *video = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GInputStream) stream = NULL;
	g_autoptr(GtkMediaStream) media = NULL;
	LatticeGtkBackend *self = g_object_get_data(G_OBJECT(video), "lattice-backend");

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes == NULL)
	{
		if (self != NULL && gtk_widget_get_root(video) != NULL)
			lattice_gtk_toast(self, error->message);
		g_object_unref(video);
		return;
	}
	stream = g_memory_input_stream_new_from_bytes(bytes);
	media = gtk_media_file_new_for_input_stream(stream);
	gtk_video_set_media_stream(GTK_VIDEO(video), media);
	gtk_media_stream_play(media);
	g_object_unref(video);
}

/**
 * lattice_gtk_player_open:
 * @self: the backend
 * @mxc: the media
 * @filename: (nullable): its name, the dialog's title
 * @audio: whether it is audio (a smaller dialog, no fullscreen)
 *
 * Plays @mxc in a dialog (see the top of this file).  The download
 * respects `media.auto_download_max_mb` only for automatic loads; this
 * is the user's click.
 *
 * Returns: (transfer none): the dialog
 */
AdwDialog *
lattice_gtk_player_open(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *filename,
	gboolean           audio
){
	GtkWidget *view;
	GtkWidget *header;
	Player *p;

	p = g_new0(Player, 1);
	p->backend = self;
	p->audio = audio;
	p->dialog = adw_dialog_new();
	adw_dialog_set_title(p->dialog, filename != NULL ? filename : (audio ? "Audio" : "Video"));
	adw_dialog_set_content_width(p->dialog, audio ? 420 : 800);
	adw_dialog_set_content_height(p->dialog, audio ? 160 : 560);
	g_object_set_data_full(G_OBJECT(p->dialog), "lattice-player", p, g_free);
	view = adw_toolbar_view_new();
	header = adw_header_bar_new();
	if (!audio)
	{
		GtkWidget *full = gtk_button_new_from_icon_name("view-fullscreen-symbolic");

		gtk_widget_set_tooltip_text(full, "Fullscreen (F, double click)");
		gtk_widget_add_css_class(full, "lattice-player-fullscreen-button");
		g_signal_connect(full, "clicked", G_CALLBACK(on_fullscreen_clicked), p);
		adw_header_bar_pack_end(ADW_HEADER_BAR(header), full);
	}
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);
	p->video = gtk_video_new();
	gtk_video_set_autoplay(GTK_VIDEO(p->video), TRUE);
	g_object_set_data(G_OBJECT(p->video), "lattice-backend", self);
	attach_input(p, GTK_WIDGET(p->dialog), p->video);
	g_signal_connect(p->dialog, "closed", G_CALLBACK(on_dialog_closed), p);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), p->video);
	adw_dialog_set_child(p->dialog, view);
	adw_dialog_present(p->dialog, self->window);
	if (mxc != NULL)
		lattice_app_download_media_async(self->app, mxc, 0, 0, NULL, on_play_bytes, g_object_ref(p->video));
	return p->dialog;
}

/**
 * lattice_gtk_media_play:
 * @self: the backend
 * @item: an audio or video row
 *
 * Plays the row's media (lattice_gtk_player_open()).
 */
void
lattice_gtk_media_play(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return;
	lattice_gtk_player_open(self, lattice_timeline_item_get_media_mxc(item), lattice_timeline_item_get_media_filename(item),
	                        lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_AUDIO);
}

/* ── for make gui-smoke ──────────────────────────────────────────────── */

/**
 * lattice_gtk_player_play_stream:
 * @dialog: a dialog from lattice_gtk_player_open()
 * @stream: a stream to play in it
 *
 * What a finished download does (the smoke test has no video to fetch).
 */
void
lattice_gtk_player_play_stream(
	AdwDialog      *dialog,
	GtkMediaStream *stream
){
	Player *p = g_object_get_data(G_OBJECT(dialog), "lattice-player");

	if (p != NULL)
		gtk_video_set_media_stream(GTK_VIDEO(p->video), stream);
}

/**
 * lattice_gtk_player_fullscreen:
 * @dialog: a dialog from lattice_gtk_player_open()
 *
 * What the fullscreen button does.
 */
void
lattice_gtk_player_fullscreen(
	AdwDialog *dialog
){
	Player *p = g_object_get_data(G_OBJECT(dialog), "lattice-player");

	if (p != NULL)
		toggle_fullscreen(p);
}

/**
 * lattice_gtk_player_describe:
 * @dialog: a dialog from lattice_gtk_player_open()
 *
 * Returns: (transfer full): "fullscreen button yes|no, in fullscreen
 *   yes|no, stream in dialog|fullscreen|none"
 */
gchar *
lattice_gtk_player_describe(
	AdwDialog *dialog
){
	Player *p = g_object_get_data(G_OBJECT(dialog), "lattice-player");
	const gchar *where;

	if (p == NULL)
		return g_strdup("no player");
	if (p->full_video != NULL && gtk_video_get_media_stream(GTK_VIDEO(p->full_video)) != NULL)
		where = "fullscreen";
	else if (gtk_video_get_media_stream(GTK_VIDEO(p->video)) != NULL)
		where = "dialog";
	else
		where = "none";
	return g_strdup_printf("fullscreen button %s, in fullscreen %s, stream in %s", p->audio ? "no" : "yes",
	                       p->fullscreen != NULL ? "yes" : "no", where);
}
