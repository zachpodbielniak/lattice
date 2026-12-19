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
 *     mutes, Up / Down change the volume by 10 %, Left / Right seek 5 s;
 *   - pop out: the stream moves into a window of its own (resizable, with
 *     its own fullscreen button) and the dialog closes;
 *   - open in the external player (media.video.external_player): the
 *     downloaded (and decrypted) file is written to a private folder in
 *     $XDG_RUNTIME_DIR on lattice's I/O thread, handed to the player, and
 *     wiped once the player exits.
 *
 * media.video.open says what clicking a video message does: inline (this
 * dialog), popout (straight into a window) or external.  With GStreamer
 * in the build (GST=1) a video message plays in its card instead, like a
 * linked video (lattice_gtk_video_upload_card()); this dialog then plays
 * audio files opened from elsewhere, and the smoke test's clip.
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
	gchar             *filename;
	GBytes            *bytes;       /* the media, once downloaded */
	gboolean           popped;      /* moved into a window: closing does not pause */
	gboolean           pop_when_loaded;
	gboolean           external_when_loaded;
	gboolean           closed;      /* the dialog went: nothing more to switch */
} Player;

static void
player_free(
	gpointer data
){
	Player *p = data;

	g_free(p->filename);
	g_clear_pointer(&p->bytes, g_bytes_unref);
	g_free(p);
}

static void pop_out(Player *p);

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

	if (p->fullscreen != NULL || p->audio || gtk_video_get_media_stream(GTK_VIDEO(p->video)) == NULL ||
	    lattice_gtk_is_locked(p->backend))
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

/*
 * PlayerLater:
 * Fullscreen in or out, or the pop-out, asked for from inside an event
 * of a window that it destroys (a key or a double click in the
 * fullscreen window, the dialog's own buttons): done once the event is
 * handled, never under it (GTK would go on handling it on a freed
 * surface).  It holds the dialog, which owns the player.
 */
typedef enum
{
	PLAYER_LATER_TOGGLE_FULLSCREEN,
	PLAYER_LATER_LEAVE_FULLSCREEN,
	PLAYER_LATER_POP_OUT
} PlayerLaterKind;

typedef struct
{
	AdwDialog       *dialog;
	PlayerLaterKind  kind;
} PlayerLater;

static void
player_later_free(
	gpointer data
){
	PlayerLater *l = data;

	g_object_unref(l->dialog);
	g_free(l);
}

static gboolean
player_later_run(
	gpointer data
){
	PlayerLater *l = data;
	Player *p = g_object_get_data(G_OBJECT(l->dialog), "lattice-player");

	if (p == NULL || p->closed)
		return G_SOURCE_REMOVE;
	switch (l->kind)
	{
	case PLAYER_LATER_TOGGLE_FULLSCREEN:
		toggle_fullscreen(p);
		break;
	case PLAYER_LATER_LEAVE_FULLSCREEN:
		leave_fullscreen(p);
		break;
	case PLAYER_LATER_POP_OUT:
		pop_out(p);
		break;
	}
	return G_SOURCE_REMOVE;
}

static void
player_later(
	Player          *p,
	PlayerLaterKind  kind
){
	PlayerLater *l = g_new0(PlayerLater, 1);

	l->dialog = g_object_ref(p->dialog);
	l->kind = kind;
	g_idle_add_full(G_PRIORITY_DEFAULT, player_later_run, l, player_later_free);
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
		player_later(p, PLAYER_LATER_TOGGLE_FULLSCREEN);
		return TRUE;
	case GDK_KEY_Escape:
		if (p->fullscreen == NULL)
			return FALSE;   /* the dialog closes */
		player_later(p, PLAYER_LATER_LEAVE_FULLSCREEN);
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
		player_later(user_data, PLAYER_LATER_TOGGLE_FULLSCREEN);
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
	player_later(user_data, PLAYER_LATER_TOGGLE_FULLSCREEN);
}

/* The dialog goes: a fullscreen window with it, and the player. */
static void
on_dialog_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	Player *p = user_data;

	(void)dialog;
	p->closed = TRUE;
	if (p->fullscreen != NULL)
	{
		GtkWidget *window = g_steal_pointer(&p->fullscreen);

		p->full_video = NULL;
		gtk_window_destroy(GTK_WINDOW(window));
	}
	if (!p->popped && gtk_video_get_media_stream(GTK_VIDEO(p->video)) != NULL)
		gtk_media_stream_pause(gtk_video_get_media_stream(GTK_VIDEO(p->video)));
}

/* ── its own window ──────────────────────────────────────────────────── */

static void
on_window_fullscreen(
	GtkButton *button,
	gpointer   user_data
){
	GtkWindow *window = GTK_WINDOW(user_data);

	(void)button;
	if (gtk_window_is_fullscreen(window))
		gtk_window_unfullscreen(window);
	else
		gtk_window_fullscreen(window);
}

static gboolean
on_window_key(
	GtkEventControllerKey *key,
	guint                  keyval,
	guint                  code,
	GdkModifierType        mods,
	gpointer               user_data
){
	GtkWindow *window = GTK_WINDOW(user_data);
	GtkWidget *video = g_object_get_data(G_OBJECT(window), "lattice-video");
	GtkMediaStream *stream = gtk_video_get_media_stream(GTK_VIDEO(video));

	(void)key;
	(void)code;
	(void)mods;
	if (keyval == GDK_KEY_Escape && gtk_window_is_fullscreen(window))
		gtk_window_unfullscreen(window);
	else if (keyval == GDK_KEY_f || keyval == GDK_KEY_F)
		on_window_fullscreen(NULL, window);
	else if (keyval == GDK_KEY_space && stream != NULL)
		gtk_media_stream_set_playing(stream, !gtk_media_stream_get_playing(stream));
	else
		return FALSE;
	return TRUE;
}

/* the window closes: the stream stops with it */
static gboolean
on_window_close(
	GtkWindow *window,
	gpointer   user_data
){
	GtkWidget *video = g_object_get_data(G_OBJECT(window), "lattice-video");
	GtkMediaStream *stream = gtk_video_get_media_stream(GTK_VIDEO(video));

	(void)user_data;
	if (stream != NULL)
		gtk_media_stream_pause(stream);
	return FALSE;
}

/* A window of its own for @stream (resizable, F or its button: fullscreen). */
static GtkWidget *
player_window(
	LatticeGtkBackend *self,
	GtkMediaStream    *stream,
	const gchar       *title
){
	GtkWidget *window = gtk_window_new();
	GtkWidget *header = gtk_header_bar_new();
	GtkWidget *full = gtk_button_new_from_icon_name("view-fullscreen-symbolic");
	GtkWidget *video = gtk_video_new();
	GtkEventController *key = gtk_event_controller_key_new();

	gtk_window_set_application(GTK_WINDOW(window), GTK_APPLICATION(self->adw_app));
	gtk_window_set_title(GTK_WINDOW(window), title != NULL ? title : "Video");
	gtk_window_set_default_size(GTK_WINDOW(window), 960, 600);
	gtk_widget_set_tooltip_text(full, "Fullscreen (F)");
	g_signal_connect(full, "clicked", G_CALLBACK(on_window_fullscreen), window);
	gtk_header_bar_pack_end(GTK_HEADER_BAR(header), full);
	gtk_window_set_titlebar(GTK_WINDOW(window), header);
	gtk_video_set_autoplay(GTK_VIDEO(video), TRUE);
	if (stream != NULL)
		gtk_video_set_media_stream(GTK_VIDEO(video), stream);
	gtk_window_set_child(GTK_WINDOW(window), video);
	g_object_set_data(G_OBJECT(window), "lattice-video", video);
	g_signal_connect(key, "key-pressed", G_CALLBACK(on_window_key), window);
	gtk_widget_add_controller(window, key);
	g_signal_connect(window, "close-request", G_CALLBACK(on_window_close), NULL);
	gtk_window_present(GTK_WINDOW(window));
	return window;
}

/* Pop out: the stream goes to a window of its own, the dialog closes. */
static void
pop_out(
	Player *p
){
	g_autoptr(GtkMediaStream) stream = NULL;

	/* no window of its own while the app lock is closed */
	if (lattice_gtk_is_locked(p->backend))
		return;
	if (p->fullscreen != NULL)
		leave_fullscreen(p);
	if (gtk_video_get_media_stream(GTK_VIDEO(p->video)) == NULL)
	{
		/* still downloading: it pops out when it is in */
		p->pop_when_loaded = TRUE;
		return;
	}
	stream = g_object_ref(gtk_video_get_media_stream(GTK_VIDEO(p->video)));
	p->popped = TRUE;
	gtk_video_set_media_stream(GTK_VIDEO(p->video), NULL);
	player_window(p->backend, stream, p->filename);
	adw_dialog_close(p->dialog);
}

static void
on_popout_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	player_later(user_data, PLAYER_LATER_POP_OUT);
}

/* ── the external player ─────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend     *backend;
	LatticeExternalPlayer *player;
	gchar                 *dir;
	gchar                 *path;
} External;

static void
external_free(
	External *e
){
	g_object_unref(e->backend);
	g_clear_object(&e->player);
	g_free(e->dir);
	g_free(e->path);
	g_free(e);
}

/* the player exited: its private copy is wiped (on the I/O thread) */
static void
on_external_exited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	External *e = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_external_player_launch_finish(LATTICE_EXTERNAL_PLAYER(source), result, &error))
		lattice_gtk_toast(e->backend, error->message);
	lattice_file_wipe_dir_async(e->dir, NULL, NULL, NULL);
	external_free(e);
}

static void
on_external_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	External *e = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *text = NULL;

	(void)source;
	if (!lattice_file_write_finish(result, &error))
	{
		lattice_gtk_toast(e->backend, error->message);
		lattice_file_wipe_dir_async(e->dir, NULL, NULL, NULL);
		external_free(e);
		return;
	}
	name = lattice_external_player_describe(e->player);
	text = g_strdup_printf("Opening in %s", name);
	lattice_gtk_toast(e->backend, text);
	lattice_external_player_launch_async(e->player, e->path, NULL, on_external_exited, e);
}

/* a name that is only letters, digits, dots, dashes and underscores */
static gchar *
safe_name(
	const gchar *filename
){
	g_autofree gchar *base = filename != NULL ? g_path_get_basename(filename) : g_strdup("media");
	gchar *p;

	for (p = base; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != '_')
			*p = '_';
	if (base[0] == '.' || base[0] == '\0')
		return g_strconcat("media", base, NULL);
	return g_steal_pointer(&base);
}

/*
 * lattice_gtk_player_open_external:
 *
 * @bytes (a downloaded, decrypted file) to a private file in
 * $XDG_RUNTIME_DIR (written on lattice's I/O thread), then the external
 * player (media.video.external_player) on it; the copy is wiped once the
 * player exits.  Videos and audio files both come here.
 */
void
lattice_gtk_player_open_external(
	LatticeGtkBackend *self,
	GBytes            *bytes,
	const gchar       *filename
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;
	External *e;
	LatticeExternalPlayer *player = lattice_gtk_video_player(self, &error);

	if (player == NULL)
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	e = g_new0(External, 1);
	e->backend = g_object_ref(self);
	e->player = player;
	/* $XDG_RUNTIME_DIR: memory, private (0700) */
	e->dir = lattice_file_make_private_dir("lattice-play", &error);
	if (e->dir == NULL)
	{
		lattice_gtk_toast(self, error->message);
		external_free(e);
		return;
	}
	name = safe_name(filename);
	e->path = g_build_filename(e->dir, name, NULL);
	lattice_file_write_async(e->path, bytes, 0600, NULL, on_external_written, e);
}

static void
on_external_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Player *p = user_data;

	(void)button;
	if (p->bytes == NULL)
	{
		p->external_when_loaded = TRUE;
		return;
	}
	if (gtk_video_get_media_stream(GTK_VIDEO(p->video)) != NULL)
		gtk_media_stream_pause(gtk_video_get_media_stream(GTK_VIDEO(p->video)));
	lattice_gtk_player_open_external(p->backend, p->bytes, p->filename);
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
	Player *p = g_object_get_data(G_OBJECT(video), "lattice-player");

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
	if (p != NULL && gtk_widget_get_root(video) != NULL)
	{
		g_clear_pointer(&p->bytes, g_bytes_unref);
		p->bytes = g_bytes_ref(bytes);
		if (p->external_when_loaded)
		{
			p->external_when_loaded = FALSE;
			lattice_gtk_player_open_external(p->backend, p->bytes, p->filename);
			/* the player has it: this dialog is not needed */
			adw_dialog_close(p->dialog);
			g_object_unref(video);
			return;
		}
		if (p->pop_when_loaded)
		{
			p->pop_when_loaded = FALSE;
			gtk_media_stream_play(media);
			pop_out(p);
			g_object_unref(video);
			return;
		}
	}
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
	p->filename = g_strdup(filename);
	p->dialog = adw_dialog_new();
	adw_dialog_set_title(p->dialog, filename != NULL ? filename : (audio ? "Audio" : "Video"));
	adw_dialog_set_content_width(p->dialog, audio ? 420 : 800);
	adw_dialog_set_content_height(p->dialog, audio ? 160 : 560);
	g_object_set_data_full(G_OBJECT(p->dialog), "lattice-player", p, player_free);
	view = adw_toolbar_view_new();
	header = adw_header_bar_new();
	if (!audio)
	{
		GtkWidget *full = gtk_button_new_from_icon_name("view-fullscreen-symbolic");

		gtk_widget_set_tooltip_text(full, "Fullscreen (F, double click)");
		gtk_widget_add_css_class(full, "lattice-player-fullscreen-button");
		g_signal_connect(full, "clicked", G_CALLBACK(on_fullscreen_clicked), p);
		adw_header_bar_pack_end(ADW_HEADER_BAR(header), full);
		{
			GtkWidget *pop = gtk_button_new_from_icon_name("window-new-symbolic");
			g_autoptr(LatticeExternalPlayer) player = lattice_gtk_video_player(self, NULL);

			gtk_widget_set_tooltip_text(pop, "Pop out into a window of its own");
			g_signal_connect(pop, "clicked", G_CALLBACK(on_popout_clicked), p);
			adw_header_bar_pack_end(ADW_HEADER_BAR(header), pop);
			if (player != NULL)
			{
				GtkWidget *ext = gtk_button_new_from_icon_name("video-display-symbolic");
				g_autofree gchar *name = lattice_external_player_describe(player);
				g_autofree gchar *tip = g_strdup_printf("Open in %s", name);

				gtk_widget_set_tooltip_text(ext, tip);
				g_signal_connect(ext, "clicked", G_CALLBACK(on_external_clicked), p);
				adw_header_bar_pack_end(ADW_HEADER_BAR(header), ext);
			}
		}
	}
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);
	p->video = gtk_video_new();
	gtk_video_set_autoplay(GTK_VIDEO(p->video), TRUE);
	g_object_set_data(G_OBJECT(p->video), "lattice-backend", self);
	g_object_set_data(G_OBJECT(p->video), "lattice-player", p);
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
	g_autofree gchar *open = NULL;
	gboolean audio = lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_AUDIO;
	AdwDialog *dialog;
	Player *p;

	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return;
	/* a video plays as a link's does: in the chat, in a window of its
	 * own or fullscreen, with the same bar (lattice-gtk-video.c); this
	 * dialog is for audio, and for videos in a build without GStreamer */
	if (!audio && lattice_gtk_video_play_upload(self, item))
		return;
	dialog = lattice_gtk_player_open(self, lattice_timeline_item_get_media_mxc(item),
	                                 lattice_timeline_item_get_media_filename(item), audio);
	if (audio)
		return;
	/* media.video.open: straight into a window, or the external player */
	open = lattice_config_get_string(lattice_app_get_config(self->app), "media.video.open");
	p = g_object_get_data(G_OBJECT(dialog), "lattice-player");
	if (g_strcmp0(open, "popout") == 0)
		p->pop_when_loaded = TRUE;
	else if (g_strcmp0(open, "external") == 0)
		p->external_when_loaded = TRUE;
}

/*
 * lattice_gtk_player_pause_dialog:
 *
 * The window is being hidden: the player open over it pauses (a pop-out
 * window plays on).
 */
void
lattice_gtk_player_pause_dialog(
	LatticeGtkBackend *self
){
	AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
	Player *p = dialog != NULL ? g_object_get_data(G_OBJECT(dialog), "lattice-player") : NULL;

	if (p != NULL && !p->popped && gtk_video_get_media_stream(GTK_VIDEO(p->video)) != NULL)
		gtk_media_stream_pause(gtk_video_get_media_stream(GTK_VIDEO(p->video)));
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
 * What the fullscreen button does: in or out of fullscreen, once the
 * main loop is idle (never under the event that asked).
 */
void
lattice_gtk_player_fullscreen(
	AdwDialog *dialog
){
	Player *p = g_object_get_data(G_OBJECT(dialog), "lattice-player");

	if (p != NULL)
		player_later(p, PLAYER_LATER_TOGGLE_FULLSCREEN);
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
