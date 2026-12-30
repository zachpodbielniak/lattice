/* lattice-gtk-video.c - video links played in the chat
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A message that links a video (media.video.sites, found by liblattice's
 * lattice_video_link_find()) gets a card under it: the site, and once the
 * link was looked up (lattice_video_resolve_async(): yt-dlp, off the main
 * loop), the title, uploader, length and thumbnail.  Play does what
 * media.video.open says:
 *
 *   inline    plays in the card: the picture, and a control bar with
 *             play/pause, the position, the volume, the quality menu,
 *             and buttons to pop out, go fullscreen, open the external
 *             player and stop;
 *   popout    plays in a window of its own, with the same bar;
 *   external  hands it to the video player (liblattice's
 *             lattice_external_players_choose(): mpv, Clapper, ... on
 *             PATH or as a Flatpak).
 *
 * The playback is clients/lattice-video-client.c; its frames become
 * GdkTextures here (wrapping the mapped buffer, no copy).
 *
 * A video file sent to the room (m.video) gets the same card and the same
 * bar (lattice_gtk_video_upload_card()): Play downloads it through
 * liblattice (decrypted in an encrypted room) into memory, and the
 * pipeline reads it from there (giostreamsrc over a GMemoryInputStream,
 * seekable, never a file on disk); the external player gets a private
 * copy in $XDG_RUNTIME_DIR, wiped when it exits
 * (lattice_gtk_player_open_external()).  It has no quality menu (there is
 * one stream), and Download saves the file as the message menu does.
 * Stop lets go of the downloaded bytes.
 *
 * The transcript recycles rows, so a video's state is not the card's: it
 * lives in a VideoSession per message and link (in the backend), which a
 * card shows when it is bound and lets go of when it is not.  A video
 * playing inline pauses when its card scrolls away; one in its own
 * window or fullscreen keeps playing.
 */

#include "lattice-gtk-private.h"
#include "../lattice-video-client.h"

#include <string.h>


/* the card at most (16:9); a narrower pane shrinks it, keeping the shape */
#define VIDEO_CARD_WIDTH   (640)
#define VIDEO_CARD_HEIGHT  (360)
/* an uploaded file's card at most this tall (its width follows its shape) */
#define VIDEO_CARD_MAX_HEIGHT (480)
#define SEEK_STEP_NS       (G_GINT64_CONSTANT(10) * GST_SECOND_NS)
#define GST_SECOND_NS      (G_GINT64_CONSTANT(1000000000))

/* A link's video is played and downloaded with yt-dlp, which Android does
 * not have and no app may start: there the card opens the page.  The phone
 * checks of make gui-smoke draw that card too. */
static gboolean
links_play_here(void)
{
#if defined(__ANDROID__) || defined(LATTICE_GTK_IOS)
	return FALSE;
#else
	return g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_LINKS_OUT"), "1") != 0;
#endif
}

/* ── the picture: a paintable of the newest frame ────────────────────── */

#define LATTICE_TYPE_VIDEO_PAINTABLE (lattice_video_paintable_get_type())
G_DECLARE_FINAL_TYPE(LatticeVideoPaintable, lattice_video_paintable, LATTICE, VIDEO_PAINTABLE, GObject)

struct _LatticeVideoPaintable
{
	GObject     parent_instance;
	GdkTexture *texture;
};

static void lattice_video_paintable_iface_init(GdkPaintableInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeVideoPaintable, lattice_video_paintable, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(GDK_TYPE_PAINTABLE, lattice_video_paintable_iface_init))

static void
lattice_video_paintable_finalize(
	GObject *object
){
	g_clear_object(&LATTICE_VIDEO_PAINTABLE(object)->texture);
	G_OBJECT_CLASS(lattice_video_paintable_parent_class)->finalize(object);
}

static void
lattice_video_paintable_class_init(
	LatticeVideoPaintableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_video_paintable_finalize;
}

static void
lattice_video_paintable_init(
	LatticeVideoPaintable *self
){
	(void)self;
}

/* letterboxed: the frame keeps its aspect ratio on black */
static void
paintable_snapshot(
	GdkPaintable *paintable,
	GdkSnapshot  *snapshot,
	double        width,
	double        height
){
	LatticeVideoPaintable *self = LATTICE_VIDEO_PAINTABLE(paintable);
	GdkRGBA black = { 0, 0, 0, 1 };
	double tw;
	double th;
	double scale;

	gtk_snapshot_append_color(GTK_SNAPSHOT(snapshot), &black, &GRAPHENE_RECT_INIT(0, 0, width, height));
	if (self->texture == NULL)
		return;
	tw = gdk_texture_get_width(self->texture);
	th = gdk_texture_get_height(self->texture);
	if (tw <= 0 || th <= 0)
		return;
	scale = MIN(width / tw, height / th);
	gtk_snapshot_append_scaled_texture(GTK_SNAPSHOT(snapshot), self->texture, GSK_SCALING_FILTER_LINEAR,
	                                   &GRAPHENE_RECT_INIT((width - tw * scale) / 2, (height - th * scale) / 2,
	                                                       tw * scale, th * scale));
}

static double
paintable_ratio(
	GdkPaintable *paintable
){
	LatticeVideoPaintable *self = LATTICE_VIDEO_PAINTABLE(paintable);

	if (self->texture == NULL || gdk_texture_get_height(self->texture) == 0)
		return 16.0 / 9.0;
	return (double)gdk_texture_get_width(self->texture) / gdk_texture_get_height(self->texture);
}

static void
lattice_video_paintable_iface_init(
	GdkPaintableInterface *iface
){
	iface->snapshot = paintable_snapshot;
	iface->get_intrinsic_aspect_ratio = paintable_ratio;
}

#ifdef LATTICE_HAVE_GST
/* a new frame: drawn on the next paint (only GStreamer makes frames) */
static void
paintable_set_texture(
	LatticeVideoPaintable *self,
	GdkTexture            *texture
){
	gboolean resized = self->texture == NULL || texture == NULL ||
	                   gdk_texture_get_width(self->texture) != gdk_texture_get_width(texture) ||
	                   gdk_texture_get_height(self->texture) != gdk_texture_get_height(texture);

	g_set_object(&self->texture, texture);
	if (resized)
		gdk_paintable_invalidate_size(GDK_PAINTABLE(self));
	gdk_paintable_invalidate_contents(GDK_PAINTABLE(self));
}
#endif /* LATTICE_HAVE_GST */

/* ── the playback: clients/lattice-video-client.c ────────────────────── */

typedef LatticeVideoPlayback Playback;
typedef struct _VideoSession VideoSession;

static void session_changed(VideoSession *s);

/* ── sessions: a video's state, whatever row shows it ────────────────── */

typedef enum
{
	SESSION_IDLE,
	SESSION_RESOLVING,
	SESSION_READY,
	SESSION_FAILED,
	SESSION_NO_VIDEO    /* the post has none (a text post on X) */
} SessionState;

typedef enum
{
	WHERE_NONE,
	WHERE_INLINE,
	WHERE_POPOUT,
	WHERE_FULLSCREEN
} Where;

struct _VideoSession
{
	gint                ref;
	LatticeGtkBackend  *backend;
	gchar              *key;
	gchar              *url;
	gchar              *site;
	gboolean            encrypted_room;
	SessionState        state;
	LatticeVideoInfo   *info;
	LatticeVideoPaintable *paintable; /* the picture every playback draws into */
	LatticeVideoFormat *format;
	gchar              *error;
	GdkTexture         *thumbnail;
	gboolean            thumbnail_asked;
	gboolean            hidden;          /* the room's media is (media.hidden_rooms): no picture before Play */
	GCancellable       *cancellable;
	Playback           *playback;
	Where               where;
	Where               before_fullscreen;
	gboolean            play_when_ready;  /* Play pressed before the lookup finished */
	Where               want;             /* where Play goes once ready */
	GtkWidget          *card;             /* weak: the card showing it now */
	GtkWidget          *popout;           /* its window, or NULL */
	GtkWidget          *fullscreen;       /* its fullscreen window, or NULL */
	GPtrArray          *controls;         /* Controls*, the bars showing it */
	/* an uploaded file (m.video) instead of a link */
	gboolean            upload;
	LatticeTimelineItem *item;            /* the message (Download saves its file) */
	gchar              *filename;
	GBytes             *bytes;            /* the file, downloaded and decrypted (memory only) */
	gdouble             aspect;           /* width / height, as the event says (16:9 unknown) */
	guint               away_id;          /* nothing shows it: let go of in a while */
	guint               click_id;         /* a click on the picture, waiting to see if a second comes */
};

typedef struct
{
	VideoSession *session;
	GtkWidget    *root;      /* weak */
	GtkWidget    *play;
	GtkWidget    *scale;
	GtkWidget    *time;
	GtkWidget    *volume;
	GtkWidget    *volume_button;
	GtkWidget    *quality;
	GtkWidget    *spinner;
	gboolean      updating;  /* values set by lattice, not the user */
	gint64        moved_at;  /* when the user last moved the position slider (monotonic us) */
} Controls;

/* how long after the user moves the position slider lattice leaves it
 * alone (a drag is not fought by the position updates) */
#define SLIDER_HANDS_OFF_US (G_USEC_PER_SEC / 2)

/* how long a video nothing shows is kept, paused (as the libregnum
 * frontend does) */
#define AWAY_STOP_S (60)

static void card_fill(VideoSession *s);
static void session_stop(VideoSession *s);

static VideoSession *
session_ref(
	VideoSession *s
){
	s->ref++;
	return s;
}

static void
session_unref(
	gpointer data
){
	VideoSession *s = data;

	if (--s->ref > 0)
		return;
	g_clear_handle_id(&s->away_id, g_source_remove);
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL)
	{
		lattice_video_playback_stop(s->playback);
		lattice_video_playback_unref(s->playback);
	}
#endif
	if (s->cancellable != NULL)
		g_cancellable_cancel(s->cancellable);
	g_clear_object(&s->cancellable);
	g_free(s->key);
	g_free(s->url);
	g_free(s->site);
	g_clear_object(&s->info);
	g_clear_object(&s->format);
	g_free(s->error);
	g_clear_object(&s->thumbnail);
	g_clear_object(&s->paintable);
	g_clear_object(&s->item);
	g_free(s->filename);
	g_clear_pointer(&s->bytes, g_bytes_unref);
	g_ptr_array_unref(s->controls);
	g_free(s);
}

static void controls_refresh(Controls *c);

/* the state moved: every bar and the card show it */
static void
session_changed(
	VideoSession *s
){
	guint i;

	for (i = 0; i < s->controls->len; i++)
		controls_refresh(g_ptr_array_index(s->controls, i));
}

/* the session for @url under @event_id (made on first use) */
static VideoSession *
session_for(
	LatticeGtkBackend *self,
	const gchar       *event_id,
	const gchar       *url,
	gboolean           encrypted
){
	g_autofree gchar *key = g_strdup_printf("%s\n%s", event_id != NULL ? event_id : "", url);
	VideoSession *s;

	if (self->video_sessions == NULL)
		self->video_sessions = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, session_unref);
	s = g_hash_table_lookup(self->video_sessions, key);
	if (s != NULL)
		return s;
	s = g_new0(VideoSession, 1);
	s->ref = 1;
	s->backend = self;
	s->key = g_steal_pointer(&key);
	s->url = g_strdup(url);
	s->site = lattice_video_link_site_name(url);
	s->encrypted_room = encrypted;
	s->controls = g_ptr_array_new();
	s->paintable = g_object_new(LATTICE_TYPE_VIDEO_PAINTABLE, NULL);
	s->aspect = (gdouble)VIDEO_CARD_WIDTH / VIDEO_CARD_HEIGHT;
	g_hash_table_insert(self->video_sessions, s->key, s);
	return s;
}

static LatticeConfig *
session_config(
	VideoSession *s
){
	return lattice_app_get_config(s->backend->app);
}

/* ── the external player ─────────────────────────────────────────────── */

static void
on_players_found(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeGtkBackend) self = user_data;
	GListModel *found;

	(void)source;
	found = lattice_external_players_detect_finish(result, NULL);
	if (found != NULL)
	{
		g_clear_object(&self->video_players);
		self->video_players = found;
	}
	/* cards drawn before the players were known get their "Open in"
	 * button now (one not playing: a playing one keeps its bar as it is,
	 * the next it builds has the button) */
	if (self->video_sessions != NULL)
	{
		GHashTableIter it;
		gpointer value;

		g_hash_table_iter_init(&it, self->video_sessions);
		while (g_hash_table_iter_next(&it, NULL, &value))
		{
			VideoSession *s = value;

			if (s->card != NULL && s->playback == NULL)
				card_fill(s);
		}
	}
}

/*
 * lattice_gtk_video_init:
 *
 * Looks for external players (on a worker thread) as the frontend starts.
 */
void
lattice_gtk_video_init(
	LatticeGtkBackend *self
){
	lattice_external_players_detect_async(NULL, on_players_found, g_object_ref(self));
}

/*
 * lattice_gtk_video_player:
 *
 * The external player media.video.external_player picks, or NULL with
 * the reason.
 */
LatticeExternalPlayer *
lattice_gtk_video_player(
	LatticeGtkBackend  *self,
	GError            **error
){
	return lattice_external_players_choose(self->video_players, lattice_app_get_config(self->app), error);
}

/* A link for the external player, while the user is asked about the proxy. */
typedef struct
{
	LatticeGtkBackend     *backend;
	LatticeExternalPlayer *player;
	gchar                 *uri;
	guint                  start;
} Direct;

static void
direct_free(
	gpointer  data,
	GClosure *closure
){
	Direct *d = data;

	(void)closure;
	g_object_unref(d->backend);
	g_object_unref(d->player);
	g_free(d->uri);
	g_free(d);
}

/* what became of starting @player */
static void
say_opened(
	LatticeGtkBackend     *backend,
	LatticeExternalPlayer *player,
	const GError          *error
){
	g_autofree gchar *name = lattice_external_player_describe(player);
	g_autofree gchar *text = error != NULL ? g_strdup(error->message) : g_strdup_printf("Opening in %s", name);

	lattice_gtk_toast(backend, text);
}

static void
on_direct_answer(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Direct *d = user_data;
	g_autoptr(GError) error = NULL;

	(void)dialog;
	if (strcmp(response, "open") != 0)
		return;
	(void)lattice_external_player_launch_direct(d->player, d->uri, d->start, &error);
	say_opened(d->backend, d->player, error);
}

/* The player would go around matrix.proxy: only with a yes. */
static void
ask_direct(
	LatticeGtkBackend     *backend,
	LatticeExternalPlayer *player,
	const gchar           *uri,
	guint                  start,
	const gchar           *why
){
	AdwDialog *dialog = adw_alert_dialog_new("Open without your proxy?", why);
	Direct *d = g_new0(Direct, 1);

	d->backend = g_object_ref(backend);
	d->player = g_object_ref(player);
	d->uri = g_strdup(uri);
	d->start = start;
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "_Cancel", "open", "_Open Anyway", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "open", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect_data(dialog, "response", G_CALLBACK(on_direct_answer), d, direct_free, 0);
	adw_dialog_present(dialog, backend->window);
}

/* the external player on a link: a page or the stream it resolved */
static void
open_external(
	VideoSession *s
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeExternalPlayer) player = lattice_gtk_video_player(s->backend, &error);
	const gchar *uri = s->url;
	guint start = 0;

	if (player == NULL)
	{
		lattice_gtk_toast(s->backend, error->message);
		return;
	}
	if (s->upload)
	{
		/* a file: a private copy for the player, wiped when it exits */
#ifdef LATTICE_HAVE_GST
		if (s->playback != NULL && s->playback->playing)
			lattice_video_playback_set_playing(s->playback, FALSE);
#endif
		if (s->bytes != NULL)
			lattice_gtk_player_open_external(s->backend, s->bytes, s->filename);
		return;
	}
	if (!lattice_external_player_get_takes_pages(player))
	{
		/* a stream it can open: the one chosen, else the best with sound */
		if (s->format != NULL && lattice_video_format_get_audio_uri(s->format) == NULL &&
		    lattice_video_format_get_video_uri(s->format) != NULL &&
		    !g_str_has_prefix(lattice_video_format_get_video_uri(s->format), LATTICE_VIDEO_TEST_SCHEME))
			uri = lattice_video_format_get_video_uri(s->format);
		else if (s->info != NULL && lattice_video_info_get_direct_uri(s->info) != NULL)
			uri = lattice_video_info_get_direct_uri(s->info);
	}
#ifdef LATTICE_HAVE_GST
	/* the one in lattice pauses: two players at once is not what you want */
	if (s->playback != NULL && s->playback->playing)
		lattice_video_playback_set_playing(s->playback, FALSE);
#endif
	/* where it starts: where lattice's own player got to, else where the
	 * link says (?t=90), for the players that take a start time */
	if (s->playback != NULL && s->playback->position >= G_GINT64_CONSTANT(1000000000) &&
	    (s->info == NULL || !lattice_video_info_get_is_live(s->info)))
		start = (guint)MIN(s->playback->position / G_GINT64_CONSTANT(1000000000), LATTICE_VIDEO_MAX_START_S);
	else if (s->info != NULL)
		start = lattice_video_info_get_start(s->info);
	else
		start = lattice_video_link_start(s->url);
	if (!lattice_external_player_launch_at(player, uri, start, &error) &&
	    g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		ask_direct(s->backend, player, uri, start, error->message);
	else
		say_opened(s->backend, player, error);
}

/* ── where it plays ──────────────────────────────────────────────────── */

static void show_in(VideoSession *s, Where where);
static GtkWidget *controls_new(VideoSession *s, gboolean in_window);

#ifdef LATTICE_HAVE_GST
static void
on_playback_changed(
	gpointer user_data
){
	session_changed(user_data);
}

static void
on_playback_frame(
	GBytes   *pixels,
	guint     width,
	guint     height,
	guint     stride,
	gpointer  user_data
){
	VideoSession *s = user_data;
	g_autoptr(GdkTexture) texture = gdk_memory_texture_new((gint)width, (gint)height, GDK_MEMORY_R8G8B8A8, pixels, stride);

	paintable_set_texture(s->paintable, texture);
}
#endif

static void
start_playback(
	VideoSession *s,
	gint64        start
){
#ifdef LATTICE_HAVE_GST
	g_autofree gchar *proxy = lattice_config_get_string(session_config(s), "matrix.proxy");
	gdouble volume = lattice_config_get_int(session_config(s), "media.video.volume") / 100.0;
	gboolean muted = FALSE;

	if (s->playback != NULL)
	{
		volume = s->playback->volume;
		muted = s->playback->muted;
		lattice_video_playback_stop(s->playback);
		lattice_video_playback_unref(s->playback);
	}
	/* the session's picture: a new quality draws where the old one did, so
	 * no widget is rebuilt (and the last frame stays until the next) */
	s->playback = lattice_video_playback_new(s->format, s->bytes, volume, muted, proxy, start, TRUE, on_playback_changed,
	                                         on_playback_frame, s);
#else
	(void)start;
	g_free(s->error);
	s->error = g_strdup("this build of lattice plays videos only in an external player (GST=0)");
	s->state = SESSION_FAILED;
#endif
}

static GdkPaintable *
session_paintable(
	VideoSession *s
){
	return GDK_PAINTABLE(s->paintable);
}

/* a window's reference to its session, dropped with the window's
 * handler: on close-request and on a destroy alike (leave_fullscreen,
 * session_stop and show_in destroy windows without a close-request) */
static void
session_unref_closure(
	gpointer  data,
	GClosure *closure
){
	(void)closure;
	session_unref(data);
}

/* the window it plays in on its own */
static gboolean
on_popout_close(
	GtkWindow *window,
	gpointer   user_data
){
	VideoSession *s = user_data;

	(void)window;
	s->popout = NULL;
	if (s->where == WHERE_POPOUT)
	{
		/* closed: back in the card, paused */
#ifdef LATTICE_HAVE_GST
		if (s->playback != NULL)
			lattice_video_playback_set_playing(s->playback, FALSE);
#endif
		s->where = WHERE_INLINE;
		card_fill(s);
	}
	return FALSE;
}

/* the window's and fullscreen's keys */
static gboolean on_video_key(GtkEventControllerKey *key, guint keyval, guint code, GdkModifierType mods,
                             gpointer user_data);
static void on_picture_pressed(GtkGestureClick *click, gint n, gdouble x, gdouble y, gpointer user_data);

static GtkWidget *
video_picture(
	VideoSession *s
){
	GtkWidget *picture = gtk_picture_new_for_paintable(session_paintable(s));
	GtkGesture *click = gtk_gesture_click_new();

	gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_CONTAIN);
	gtk_widget_set_hexpand(picture, TRUE);
	gtk_widget_set_vexpand(picture, TRUE);
	gtk_widget_add_css_class(picture, "lattice-video-picture");
	g_signal_connect(click, "pressed", G_CALLBACK(on_picture_pressed), s);
	gtk_widget_add_controller(picture, GTK_EVENT_CONTROLLER(click));
	return picture;
}

static GtkWidget *
video_window(
	VideoSession *s,
	gboolean      fullscreen
){
	GtkWidget *window = gtk_window_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkEventController *key = gtk_event_controller_key_new();
	const gchar *title = s->info != NULL ? lattice_video_info_get_title(s->info) : NULL;

	gtk_window_set_application(GTK_WINDOW(window), GTK_APPLICATION(s->backend->adw_app));
	gtk_window_set_title(GTK_WINDOW(window), title != NULL ? title : s->filename != NULL ? s->filename : s->site);
	gtk_window_set_default_size(GTK_WINDOW(window), 960, 600);
	gtk_widget_add_css_class(window, "lattice-video-window");
	gtk_box_append(GTK_BOX(box), video_picture(s));
	gtk_box_append(GTK_BOX(box), controls_new(s, TRUE));
	gtk_window_set_child(GTK_WINDOW(window), box);
	g_signal_connect(key, "key-pressed", G_CALLBACK(on_video_key), s);
	gtk_widget_add_controller(window, key);
	if (fullscreen)
		gtk_window_fullscreen(GTK_WINDOW(window));
	return window;
}

static void
leave_fullscreen(
	VideoSession *s
){
	GtkWidget *window = g_steal_pointer(&s->fullscreen);

	if (window == NULL)
		return;
	s->where = s->before_fullscreen == WHERE_POPOUT && s->popout != NULL ? WHERE_POPOUT : WHERE_INLINE;
	gtk_window_unfullscreen(GTK_WINDOW(window));
	gtk_window_destroy(GTK_WINDOW(window));
	if (s->where == WHERE_INLINE)
		card_fill(s);
}

static gboolean
on_fullscreen_close(
	GtkWindow *window,
	gpointer   user_data
){
	VideoSession *s = user_data;

	(void)window;
	if (s->fullscreen != NULL)
	{
		s->fullscreen = NULL;
		s->where = s->before_fullscreen == WHERE_POPOUT && s->popout != NULL ? WHERE_POPOUT : WHERE_INLINE;
		if (s->where == WHERE_INLINE)
			card_fill(s);
	}
	return FALSE;
}

/* Where the picture goes: the card, a window of its own, fullscreen. */
static void
show_in(
	VideoSession *s,
	Where         where
){
	/* no window of its own while the app lock is closed */
	if ((where == WHERE_POPOUT || where == WHERE_FULLSCREEN) && lattice_gtk_is_locked(s->backend))
		return;
	switch (where)
	{
	case WHERE_POPOUT:
		if (s->fullscreen != NULL)
			leave_fullscreen(s);
		if (s->popout == NULL)
		{
			s->popout = video_window(s, FALSE);
			g_signal_connect_data(s->popout, "close-request", G_CALLBACK(on_popout_close), session_ref(s),
			                      session_unref_closure, 0);
		}
		s->where = WHERE_POPOUT;
		gtk_window_present(GTK_WINDOW(s->popout));
		card_fill(s);
		break;
	case WHERE_FULLSCREEN:
		if (s->fullscreen != NULL)
		{
			leave_fullscreen(s);
			return;
		}
		s->before_fullscreen = s->where;
		s->fullscreen = video_window(s, TRUE);
		g_signal_connect_data(s->fullscreen, "close-request", G_CALLBACK(on_fullscreen_close), session_ref(s),
		                      session_unref_closure, 0);
		s->where = WHERE_FULLSCREEN;
		gtk_window_present(GTK_WINDOW(s->fullscreen));
		card_fill(s);
		break;
	case WHERE_INLINE:
		if (s->fullscreen != NULL)
			leave_fullscreen(s);
		if (s->popout != NULL)
		{
			GtkWidget *window = g_steal_pointer(&s->popout);

			s->where = WHERE_INLINE;
			gtk_window_destroy(GTK_WINDOW(window));
		}
		s->where = WHERE_INLINE;
		card_fill(s);
		break;
	case WHERE_NONE:
	default:
		break;
	}
}

/* Stop: the pipeline goes, windows close, the card shows Play again. */
static void
session_stop(
	VideoSession *s
){
	if (s->fullscreen != NULL)
	{
		GtkWidget *w = g_steal_pointer(&s->fullscreen);

		gtk_window_destroy(GTK_WINDOW(w));
	}
	if (s->popout != NULL)
	{
		GtkWidget *w = g_steal_pointer(&s->popout);

		gtk_window_destroy(GTK_WINDOW(w));
	}
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL)
	{
		lattice_video_playback_stop(s->playback);
		g_clear_pointer(&s->playback, lattice_video_playback_unref);
	}
#endif
	s->where = WHERE_NONE;
	if (s->upload)
	{
		/* the downloaded file goes with the stop; Play fetches it again */
		g_clear_pointer(&s->bytes, g_bytes_unref);
		if (s->state == SESSION_READY)
			s->state = SESSION_IDLE;
	}
	card_fill(s);
}

/* Play, now that the video is described: where media.video.open says */
static void
play_ready(
	VideoSession *s,
	Where         where
){
	if (s->format == NULL && !s->upload)
	{
		g_autofree gchar *quality = lattice_config_get_string(session_config(s), "media.video.quality");

		s->format = g_object_ref(lattice_video_info_pick_format(s->info, quality));
	}
	/* a link that says where to start (?t=90) starts there; a file, and
	 * a live stream, from the beginning (lattice_video_info_get_start()) */
	if (s->playback == NULL)
		start_playback(s, !s->upload && s->info != NULL
		                  ? (gint64)lattice_video_info_get_start(s->info) * G_GINT64_CONSTANT(1000000000) : 0);
	if (s->state == SESSION_FAILED)
	{
		card_fill(s);
		return;
	}
	show_in(s, where);
}

/* ── looking it up ───────────────────────────────────────────────────── */

static void
on_thumbnail_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	VideoSession *s = user_data;
	g_autoptr(GBytes) rgba = NULL;
	guint w = 0;
	guint h = 0;

	(void)source;
	rgba = lattice_media_decode_image_finish(result, &w, &h, NULL);
	if (rgba != NULL)
	{
		g_clear_object(&s->thumbnail);
		s->thumbnail = gdk_memory_texture_new((gint)w, (gint)h, GDK_MEMORY_R8G8B8A8, rgba, (gsize)w * 4);
		if (s->where == WHERE_NONE)
			card_fill(s);
	}
	session_unref(s);
}

static void
on_thumbnail(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	VideoSession *s = user_data;
	g_autoptr(GBytes) bytes = NULL;

	(void)source;
	bytes = lattice_video_fetch_thumbnail_finish(result, NULL);
	if (bytes == NULL)
	{
		session_unref(s);
		return;
	}
	/* decoded off the UI thread, at the card's size */
	lattice_media_decode_image_async(bytes, VIDEO_CARD_WIDTH * 2, VIDEO_CARD_HEIGHT * 2, NULL, on_thumbnail_decoded,
	                                 s);
}

static void
on_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	VideoSession *s = user_data;
	g_autoptr(GError) error = NULL;
	LatticeVideoInfo *info;

	(void)source;
	info = lattice_video_resolve_finish(result, &error);
	g_clear_object(&s->cancellable);
	if (info == NULL)
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA))
		{
			s->state = SESSION_NO_VIDEO;
			card_fill(s);
		}
		else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			s->state = SESSION_FAILED;
			g_free(s->error);
			s->error = g_strdup(error->message);
			card_fill(s);
		}
		session_unref(s);
		return;
	}
	/* looked up again after it failed: the addresses of the last time have expired */
	g_clear_object(&s->info);
	g_clear_object(&s->format);
	s->info = info;
	s->state = SESSION_READY;
	if (!s->hidden && !s->thumbnail_asked && lattice_video_info_get_thumbnail_url(info) != NULL)
	{
		s->thumbnail_asked = TRUE;
		lattice_video_fetch_thumbnail_async(s->backend->app, info, NULL, on_thumbnail, session_ref(s));
	}
	if (s->play_when_ready)
	{
		s->play_when_ready = FALSE;
		if (s->want == WHERE_NONE)
			open_external(s);
		else
			play_ready(s, s->want);
	}
	else
		card_fill(s);
	session_unref(s);
}

/* an uploaded file is in (decrypted): Play goes on where it was asked to */
static void
on_upload_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	VideoSession *s = user_data;
	g_autoptr(GError) error = NULL;
	GBytes *bytes;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	g_clear_object(&s->cancellable);
	if (bytes == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			s->state = SESSION_FAILED;
			s->play_when_ready = FALSE;
			g_free(s->error);
			s->error = g_strdup(error->message);
			card_fill(s);
		}
		session_unref(s);
		return;
	}
	g_clear_pointer(&s->bytes, g_bytes_unref);
	s->bytes = bytes;
	s->state = SESSION_READY;
	if (s->play_when_ready)
	{
		s->play_when_ready = FALSE;
		if (s->want == WHERE_NONE)
		{
			open_external(s);
			card_fill(s);
		}
		else
			play_ready(s, s->want);
	}
	else
		card_fill(s);
	session_unref(s);
}

static void
resolve(
	VideoSession *s
){
	if (s->state == SESSION_RESOLVING || s->state == SESSION_READY)
		return;
	s->state = SESSION_RESOLVING;
	g_clear_pointer(&s->error, g_free);
	s->cancellable = g_cancellable_new();
	if (s->upload)
	{
		/* the user's click: no media.auto_download_max_mb limit, as for any file opened */
		lattice_app_download_media_async(s->backend->app, s->url, 0, 0, s->cancellable, on_upload_loaded,
		                                 session_ref(s));
		card_fill(s);
		return;
	}
	lattice_video_resolve_async(s->backend->app, s->url, s->cancellable, on_resolved, session_ref(s));
	card_fill(s);
}

/* Play: where it goes (WHERE_NONE: the external player) */
static void
session_play(
	VideoSession *s,
	Where         where
){
	/* players that read the page themselves need no lookup */
	if (where == WHERE_NONE && !s->upload)
	{
		g_autoptr(LatticeExternalPlayer) player = lattice_gtk_video_player(s->backend, NULL);

		if (player != NULL && lattice_external_player_get_takes_pages(player))
		{
			open_external(s);
			return;
		}
	}
	if (s->state != SESSION_READY)
	{
		s->play_when_ready = TRUE;
		s->want = where;
		if (s->state == SESSION_FAILED)
			s->state = SESSION_IDLE;
		if (s->state == SESSION_RESOLVING)
			card_fill(s);  /* already being looked up (for its thumbnail): now busy */
		else
			resolve(s);
		return;
	}
	if (where == WHERE_NONE)
		open_external(s);
	else
		play_ready(s, where);
}

static Where
default_where(
	VideoSession *s
){
	g_autofree gchar *open = lattice_config_get_string(session_config(s), "media.video.open");

	if (g_strcmp0(open, "popout") == 0)
		return WHERE_POPOUT;
	if (g_strcmp0(open, "external") == 0)
		return WHERE_NONE;
	return WHERE_INLINE;
}

/* ── the control bar ─────────────────────────────────────────────────── */

static void
controls_free(
	gpointer data
){
	Controls *c = data;

	g_ptr_array_remove(c->session->controls, c);
	session_unref(c->session);
	g_free(c);
}

static gchar *
time_text(
	gint64 position,
	gint64 duration
){
	g_autofree gchar *p = lattice_video_format_duration(position / G_GINT64_CONSTANT(1000000000));
	g_autofree gchar *d = lattice_video_format_duration(duration / G_GINT64_CONSTANT(1000000000));

	if (*p == '\0')
	{
		g_free(p);
		p = g_strdup("0:00");
	}
	if (*d == '\0')
		return g_steal_pointer(&p);
	return g_strdup_printf("%s / %s", p, d);
}

static void
controls_refresh(
	Controls *c
){
	VideoSession *s = c->session;
	Playback *pb = s->playback;
	gint64 duration;

	if (c->root == NULL || pb == NULL)
		return;
	c->updating = TRUE;
	gtk_button_set_icon_name(GTK_BUTTON(c->play), pb->playing ? "media-playback-pause-symbolic"
	                                                          : "media-playback-start-symbolic");
	gtk_widget_set_tooltip_text(c->play, pb->playing ? "Pause (Space)" : "Play (Space)");
	duration = pb->duration > 0 ? pb->duration
	         : (s->info != NULL ? lattice_video_info_get_duration(s->info) * G_GINT64_CONSTANT(1000000000) : 0);
	gtk_widget_set_sensitive(c->scale, duration > 0);
	if (duration > 0 && g_get_monotonic_time() - c->moved_at > SLIDER_HANDS_OFF_US)
	{
		gtk_range_set_range(GTK_RANGE(c->scale), 0, (gdouble)duration / 1e9);
		gtk_range_set_value(GTK_RANGE(c->scale), (gdouble)pb->position / 1e9);
	}
	{
		g_autofree gchar *t = time_text(pb->position, duration);

		gtk_label_set_text(GTK_LABEL(c->time), t);
	}
	gtk_widget_set_visible(c->spinner, pb->playing && (pb->buffering || !pb->prerolled) && pb->error == NULL);
	if (pb->error != NULL)
		gtk_widget_set_tooltip_text(c->time, pb->error);
	c->updating = FALSE;
}

static void
on_play_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Controls *c = user_data;

	(void)button;
#ifdef LATTICE_HAVE_GST
	if (c->session->playback != NULL)
		lattice_video_playback_set_playing(c->session->playback, !c->session->playback->playing);
#else
	(void)c;
#endif
}

static gboolean
on_scale_changed(
	GtkRange      *range,
	GtkScrollType  scroll,
	gdouble        value,
	gpointer       user_data
){
	Controls *c = user_data;

	(void)range;
	(void)scroll;
#ifdef LATTICE_HAVE_GST
	if (!c->updating && c->session->playback != NULL)
	{
		c->moved_at = g_get_monotonic_time();
		lattice_video_playback_seek(c->session->playback, (gint64)(value * 1e9));
	}
#else
	(void)c;
	(void)value;
#endif
	return FALSE;
}

/* the volume slider: applied now, remembered (media.video.volume) */
static void
on_volume_changed(
	GtkRange *range,
	gpointer  user_data
){
	Controls *c = user_data;
	gint percent = (gint)(gtk_range_get_value(range) + 0.5);
	g_autoptr(GError) error = NULL;

	if (c->updating)
		return;
#ifdef LATTICE_HAVE_GST
	if (c->session->playback != NULL)
		lattice_video_playback_set_volume(c->session->playback, percent / 100.0, FALSE);
#endif
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(c->volume_button),
	                              percent == 0 ? "audio-volume-muted-symbolic"
	                              : percent < 34 ? "audio-volume-low-symbolic"
	                              : percent < 67 ? "audio-volume-medium-symbolic" : "audio-volume-high-symbolic");
	if (lattice_config_get_int(session_config(c->session), "media.video.volume") != percent &&
	    lattice_config_set_int(session_config(c->session), "media.video.volume", percent, &error) &&
	    lattice_config_get_path(session_config(c->session)) != NULL)
		lattice_config_save_in_background(session_config(c->session));
}

/* a quality picked: the same moment, in the new quality */
static void
on_quality_selected(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Controls *c = user_data;
	VideoSession *s = c->session;
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(object));
	g_autoptr(LatticeVideoFormat) format = NULL;
	gint64 at = 0;
	gboolean playing = TRUE;

	(void)pspec;
	if (c->updating || s->info == NULL || i == GTK_INVALID_LIST_POSITION)
		return;
	format = g_list_model_get_item(lattice_video_info_get_formats(s->info), i);
	if (format == NULL || format == s->format)
		return;
	if (s->playback != NULL)
	{
		at = s->playback->position;
		playing = s->playback->playing;
	}
	g_set_object(&s->format, format);
	start_playback(s, at);
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL && !playing)
		s->playback->playing = FALSE;
#else
	(void)playing;
#endif
	/* nothing is rebuilt: this runs inside the drop-down's own click
	 * (its popover still handling the event), and every picture already
	 * shows the session's paintable, which the new stream draws into */
	session_changed(s);
}

/*
 * Later:
 * A change of where the video plays (or its stop) asked for from inside
 * an event of a widget it destroys (a bar button, a key or a double
 * click in the fullscreen or pop-out window): run once the event is
 * handled, never under it.
 */
typedef enum
{
	LATER_SHOW,
	LATER_LEAVE_FULLSCREEN,
	LATER_STOP
} LaterKind;

typedef struct
{
	VideoSession *session;
	LaterKind     kind;
	Where         where;
} Later;

static void leave_fullscreen(VideoSession *s);

static void
later_free(
	gpointer data
){
	Later *l = data;

	session_unref(l->session);
	g_free(l);
}

static gboolean
later_run(
	gpointer data
){
	Later *l = data;

	switch (l->kind)
	{
	case LATER_SHOW:
		show_in(l->session, l->where);
		break;
	case LATER_LEAVE_FULLSCREEN:
		if (l->session->fullscreen != NULL)
			leave_fullscreen(l->session);
		break;
	case LATER_STOP:
		session_stop(l->session);
		break;
	}
	return G_SOURCE_REMOVE;
}

static void
later(
	VideoSession *s,
	LaterKind     kind,
	Where         where
){
	Later *l = g_new0(Later, 1);

	l->session = session_ref(s);
	l->kind = kind;
	l->where = where;
	g_idle_add_full(G_PRIORITY_DEFAULT, later_run, l, later_free);
}

static void
on_popout_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Controls *c = user_data;

	(void)button;
	later(c->session, LATER_SHOW, c->session->where == WHERE_POPOUT ? WHERE_INLINE : WHERE_POPOUT);
}

static void
on_fullscreen_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	later(((Controls *)user_data)->session, LATER_SHOW, WHERE_FULLSCREEN);
}

static void
on_external_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	open_external(((Controls *)user_data)->session);
}

/* Download: where to, in the minibuffer (C-x C-s's video save) */
static void
on_download_clicked(
	GtkButton *button,
	gpointer   user_data
){
	VideoSession *s = ((Controls *)user_data)->session;

	(void)button;
	if (s->upload)
		lattice_gtk_media_save(s->backend, s->item);
	else if (s->backend->commands != NULL)
		lattice_commands_save_video(s->backend->commands, s->url);
}

static void
on_stop_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	later(((Controls *)user_data)->session, LATER_STOP, WHERE_NONE);
}

static GtkWidget *
icon_button(
	const gchar *icon,
	const gchar *tooltip,
	GCallback    callback,
	Controls    *c
){
	GtkWidget *b = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(b, "flat");
	gtk_widget_set_tooltip_text(b, tooltip);
	gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
	g_signal_connect(b, "clicked", callback, c);
	return b;
}

/* The bar: the position across the whole width; under it play, the
 * time, then volume, quality, pop out, fullscreen, external player,
 * download, stop.  (One row left the position slider no room beside
 * eight buttons in a card.) */
static GtkWidget *
controls_new(
	VideoSession *s,
	gboolean      in_window
){
	Controls *c = g_new0(Controls, 1);
	GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	/* play and the time on the left, the rest on the right; in a narrow
	 * pane the rest wraps onto lines of its own (no minimum the panes
	 * beside it must make room for) */
	GtkWidget *row = adw_wrap_box_new();
	GtkWidget *right = adw_wrap_box_new();
	GtkWidget *popover;
	GtkWidget *vbox;
	GtkStringList *labels;
	g_autoptr(LatticeExternalPlayer) player = lattice_gtk_video_player(s->backend, NULL);
	guint i;

	c->session = session_ref(s);
	c->root = root;
	g_object_add_weak_pointer(G_OBJECT(root), (gpointer *)&c->root);
	g_object_set_data_full(G_OBJECT(root), "lattice-video-controls", c, controls_free);
	g_ptr_array_add(s->controls, c);
	gtk_widget_add_css_class(root, "lattice-video-controls");
	gtk_widget_set_margin_start(root, 4);
	gtk_widget_set_margin_end(root, 4);

	/* the position, the whole width */
	c->scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 1);
	gtk_scale_set_draw_value(GTK_SCALE(c->scale), FALSE);
	gtk_widget_set_hexpand(c->scale, TRUE);
	gtk_widget_set_tooltip_text(c->scale, "Position (Left / Right: 10 s)");
	g_signal_connect(c->scale, "change-value", G_CALLBACK(on_scale_changed), c);
	gtk_box_append(GTK_BOX(root), c->scale);
	adw_wrap_box_set_justify(ADW_WRAP_BOX(row), ADW_JUSTIFY_SPREAD);
	/* one line is the last line: spread it too (the rest at the right end) */
	adw_wrap_box_set_justify_last_line(ADW_WRAP_BOX(row), TRUE);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(row), 2);
	adw_wrap_box_append(ADW_WRAP_BOX(row), bar);
	adw_wrap_box_append(ADW_WRAP_BOX(row), right);
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(right), 4);
	gtk_box_append(GTK_BOX(root), row);

	c->play = icon_button("media-playback-start-symbolic", "Play (Space)", G_CALLBACK(on_play_clicked), c);
	gtk_box_append(GTK_BOX(bar), c->play);
	c->time = gtk_label_new("0:00");
	gtk_widget_add_css_class(c->time, "numeric");
	gtk_widget_add_css_class(c->time, "caption");
	gtk_box_append(GTK_BOX(bar), c->time);
	c->spinner = gtk_spinner_new();
	gtk_spinner_start(GTK_SPINNER(c->spinner));
	gtk_widget_set_visible(c->spinner, FALSE);
	gtk_box_append(GTK_BOX(bar), c->spinner);

	/* the volume: a slider in a popover */
	c->volume_button = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(c->volume_button), "audio-volume-high-symbolic");
	gtk_widget_add_css_class(c->volume_button, "flat");
	gtk_widget_set_tooltip_text(c->volume_button, "Volume (Up / Down, M mutes)");
	popover = gtk_popover_new();
	vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	c->volume = gtk_scale_new_with_range(GTK_ORIENTATION_VERTICAL, 0, 100, 1);
	gtk_range_set_inverted(GTK_RANGE(c->volume), TRUE);
	gtk_widget_set_size_request(c->volume, -1, 140);
	gtk_scale_set_draw_value(GTK_SCALE(c->volume), TRUE);
	gtk_scale_set_value_pos(GTK_SCALE(c->volume), GTK_POS_BOTTOM);
	c->updating = TRUE;
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL)
		gtk_range_set_value(GTK_RANGE(c->volume), s->playback->volume * 100);
	else
#endif
		gtk_range_set_value(GTK_RANGE(c->volume),
		                    (gdouble)lattice_config_get_int(session_config(s), "media.video.volume"));
	c->updating = FALSE;
	g_signal_connect(c->volume, "value-changed", G_CALLBACK(on_volume_changed), c);
	gtk_box_append(GTK_BOX(vbox), c->volume);
	gtk_popover_set_child(GTK_POPOVER(popover), vbox);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(c->volume_button), popover);
	adw_wrap_box_append(ADW_WRAP_BOX(right), c->volume_button);

	/* the quality: the labels liblattice made ("1080p60 (Full HD)") */
	labels = gtk_string_list_new(NULL);
	for (i = 0; s->info != NULL && i < g_list_model_get_n_items(lattice_video_info_get_formats(s->info)); i++)
	{
		g_autoptr(LatticeVideoFormat) f = g_list_model_get_item(lattice_video_info_get_formats(s->info), i);

		gtk_string_list_append(labels, lattice_video_format_get_label(f));
	}
	c->quality = gtk_drop_down_new(G_LIST_MODEL(labels), NULL);
	gtk_widget_set_tooltip_text(c->quality, "Quality");
	gtk_widget_set_valign(c->quality, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(c->quality, "flat");
	for (i = 0; s->info != NULL && i < g_list_model_get_n_items(lattice_video_info_get_formats(s->info)); i++)
	{
		g_autoptr(LatticeVideoFormat) f = g_list_model_get_item(lattice_video_info_get_formats(s->info), i);

		if (f == s->format)
			gtk_drop_down_set_selected(GTK_DROP_DOWN(c->quality), i);
	}
	g_signal_connect(c->quality, "notify::selected", G_CALLBACK(on_quality_selected), c);
	/* an uploaded file has one stream: nothing to choose */
	gtk_widget_set_visible(c->quality, !s->upload);
	adw_wrap_box_append(ADW_WRAP_BOX(right), c->quality);

	adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button(s->where == WHERE_POPOUT ? "view-restore-symbolic" : "window-new-symbolic",
	                                         s->where == WHERE_POPOUT ? "Back into the chat" : "Pop out (P)",
	                                         G_CALLBACK(on_popout_clicked), c));
	adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button(s->where == WHERE_FULLSCREEN ? "view-restore-symbolic"
	                                                                       : "view-fullscreen-symbolic",
	                                         "Fullscreen (F, double click)", G_CALLBACK(on_fullscreen_clicked), c));
	if (player != NULL)
	{
		g_autofree gchar *name = lattice_external_player_describe(player);
		g_autofree gchar *tip = g_strdup_printf("Open in %s (O)", name);

		adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button("video-display-symbolic", tip, G_CALLBACK(on_external_clicked), c));
	}
	adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button("folder-download-symbolic",
	                                         s->upload ? "Download" : "Download (C-x C-s)",
	                                         G_CALLBACK(on_download_clicked), c));
	if (!in_window)
		adw_wrap_box_append(ADW_WRAP_BOX(right), icon_button("media-playback-stop-symbolic", "Stop",
		                                         G_CALLBACK(on_stop_clicked), c));
	controls_refresh(c);
	return root;
}

/* keys in the window and fullscreen */
static gboolean
on_video_key(
	GtkEventControllerKey *key,
	guint                  keyval,
	guint                  code,
	GdkModifierType        mods,
	gpointer               user_data
){
	VideoSession *s = user_data;
	Playback *pb = s->playback;

	(void)key;
	(void)code;
	(void)mods;
	switch (keyval)
	{
	case GDK_KEY_Escape:
		if (s->fullscreen != NULL)
		{
			later(s, LATER_LEAVE_FULLSCREEN, WHERE_NONE);
			return TRUE;
		}
		return FALSE;
	case GDK_KEY_f:
	case GDK_KEY_F:
		later(s, LATER_SHOW, WHERE_FULLSCREEN);
		return TRUE;
	case GDK_KEY_o:
	case GDK_KEY_O:
		open_external(s);
		return TRUE;
#ifdef LATTICE_HAVE_GST
	case GDK_KEY_space:
	case GDK_KEY_k:
		if (pb != NULL)
			lattice_video_playback_set_playing(pb, !pb->playing);
		return TRUE;
	case GDK_KEY_Left:
	case GDK_KEY_Right:
		if (pb != NULL)
			lattice_video_playback_seek(pb, pb->position + (keyval == GDK_KEY_Left ? -SEEK_STEP_NS : SEEK_STEP_NS));
		return TRUE;
	case GDK_KEY_Up:
	case GDK_KEY_Down:
		if (pb != NULL)
			lattice_video_playback_set_volume(pb, pb->volume + (keyval == GDK_KEY_Up ? 0.1 : -0.1), FALSE);
		return TRUE;
	case GDK_KEY_m:
	case GDK_KEY_M:
		if (pb != NULL)
			lattice_video_playback_set_volume(pb, pb->volume, !pb->muted);
		return TRUE;
#endif
	default:
		(void)pb;
		return FALSE;
	}
}

/* the double-click time ran out with one press: it was a click (play or pause) */
static gboolean
on_single_click(
	gpointer user_data
){
	VideoSession *s = user_data;

	s->click_id = 0;
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL && !s->playback->stopped)
		lattice_video_playback_set_playing(s->playback, !s->playback->playing);
#endif
	return G_SOURCE_REMOVE;
}

/*
 * on_picture_pressed:
 *
 * A click plays or pauses; a double click goes fullscreen (or back) and
 * leaves playing or paused as it was.  GTK reports a double click as a
 * press counted 1, then one counted 2, so the click waits out the
 * desktop's double-click time (gtk-double-click-time) before it acts, and
 * a second press in that time cancels it.  (Acting at once paused the
 * video on the way into fullscreen and played it on the way out: #458.)
 */
static void
on_picture_pressed(
	GtkGestureClick *click,
	gint             n,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	VideoSession *s = user_data;
	GtkWidget *widget = click != NULL ? gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(click)) : NULL;
	GtkSettings *settings = widget != NULL ? gtk_widget_get_settings(widget) : gtk_settings_get_default();
	gint wait_ms = 400;

	(void)x;
	(void)y;
	if (n >= 2)
	{
		g_clear_handle_id(&s->click_id, g_source_remove);
		if (n == 2)
			later(s, LATER_SHOW, WHERE_FULLSCREEN);
		return;
	}
	if (settings != NULL)
		g_object_get(settings, "gtk-double-click-time", &wait_ms, NULL);
	g_clear_handle_id(&s->click_id, g_source_remove);
	s->click_id = g_timeout_add_full(G_PRIORITY_DEFAULT, (guint)CLAMP(wait_ms, 100, 2000), on_single_click,
	                                 session_ref(s), session_unref);
}

/* ── the card ────────────────────────────────────────────────────────── */

static void
on_card_play(
	GtkButton *button,
	gpointer   user_data
){
	VideoSession *s = user_data;
	const gchar *how = g_object_get_data(G_OBJECT(button), "lattice-where");

	if (!links_play_here() && !s->upload)
	{
		g_autoptr(GtkUriLauncher) launcher = gtk_uri_launcher_new(s->url);

		gtk_uri_launcher_launch(launcher, GTK_WINDOW(s->backend->window), NULL, NULL, NULL);
	}
	else if (how == NULL)
		session_play(s, default_where(s));
	else if (strcmp(how, "popout") == 0)
		session_play(s, WHERE_POPOUT);
	else if (strcmp(how, "external") == 0)
		session_play(s, WHERE_NONE);
	else if (strcmp(how, "download") == 0)
	{
		/* an uploaded file: saved as the message menu does; a link:
		 * where to, in the minibuffer, and yt-dlp downloads it */
		if (s->upload)
			lattice_gtk_media_save(s->backend, s->item);
		else if (s->backend->commands != NULL)
			lattice_commands_save_video(s->backend->commands, s->url);
	}
	else
		session_play(s, WHERE_INLINE);
}

static GtkWidget *
card_button(
	VideoSession *s,
	const gchar  *icon,
	const gchar  *label,
	const gchar  *where
){
	GtkWidget *b = gtk_button_new();
	GtkWidget *content = adw_button_content_new();

	adw_button_content_set_icon_name(ADW_BUTTON_CONTENT(content), icon);
	adw_button_content_set_label(ADW_BUTTON_CONTENT(content), label);
	/* larger text in a phone's bubble: shorter, never a wider message */
	adw_button_content_set_can_shrink(ADW_BUTTON_CONTENT(content), TRUE);
	gtk_button_set_child(GTK_BUTTON(b), content);
	gtk_widget_add_css_class(b, "flat");
	g_object_set_data(G_OBJECT(b), "lattice-where", (gpointer)where);
	g_signal_connect(b, "clicked", G_CALLBACK(on_card_play), s);
	return b;
}

/* the heading: site, title, uploader, length */
static GtkWidget *
card_heading(
	VideoSession *s
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *site = gtk_label_new(NULL);
	const gchar *title = s->info != NULL ? lattice_video_info_get_title(s->info) : NULL;
	g_autofree gchar *line = NULL;

	if (s->upload && title == NULL)
		title = s->filename;
	gtk_label_set_text(GTK_LABEL(site), s->site != NULL ? s->site : "Video");
	gtk_widget_add_css_class(site, "caption-heading");
	gtk_widget_add_css_class(site, "dim-label");
	gtk_label_set_xalign(GTK_LABEL(site), 0);
	gtk_box_append(GTK_BOX(box), site);
	if (title != NULL)
	{
		GtkWidget *label = gtk_label_new(title);

		gtk_label_set_xalign(GTK_LABEL(label), 0);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_lines(GTK_LABEL(label), 2);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(label, "heading");
		gtk_box_append(GTK_BOX(box), label);
	}
	if (s->info != NULL)
	{
		g_autofree gchar *length = lattice_video_info_get_is_live(s->info)
		                           ? g_strdup("live") : lattice_video_format_duration(lattice_video_info_get_duration(s->info));
		const gchar *who = lattice_video_info_get_uploader(s->info);
		guint start = lattice_video_info_get_start(s->info);
		g_autofree gchar *from = start > 0 ? lattice_video_format_duration(start) : NULL;

		/* "Uploader · 4:13 · from 0:03": a link with ?t= starts there */
		line = g_strdup_printf("%s%s%s%s%s", who != NULL ? who : "", who != NULL && *length != '\0' ? " \xc2\xb7 " : "",
		                       length, from != NULL ? " \xc2\xb7 from " : "", from != NULL ? from : "");
	}
	else if (s->state == SESSION_FAILED)
		line = g_strdup(s->error != NULL ? s->error : "it could not be played");
	else if (s->state == SESSION_NO_VIDEO)
		line = g_strdup("No video in this post");
	else if (s->upload)
		line = s->item != NULL && lattice_timeline_item_get_media_size(s->item) > 0
		       ? lattice_text_format_size(lattice_timeline_item_get_media_size(s->item)) : NULL;
	else
		line = g_strdup(s->url);
	if (line != NULL && *line != '\0')
	{
		GtkWidget *label = gtk_label_new(line);

		gtk_label_set_xalign(GTK_LABEL(label), 0);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
		gtk_widget_add_css_class(label, "caption");
		if (s->state == SESSION_FAILED)
			gtk_widget_add_css_class(label, "error");
		else
			gtk_widget_add_css_class(label, "dim-label");
		gtk_box_append(GTK_BOX(box), label);
	}
	return box;
}

/* an uploaded file's BlurHash, small (GTK scales it up, blurred anyway) */
static GdkTexture *
upload_blurhash(
	const gchar *hash,
	gdouble      aspect
){
	g_autoptr(GBytes) pixels = NULL;
	guint w = 32;
	guint h = (guint)CLAMP(32.0 / aspect + 0.5, 1.0, 64.0);

	pixels = lattice_blurhash_decode(hash, w, h, 1.0, NULL);
	if (pixels == NULL)
		return NULL;
	return gdk_memory_texture_new((gint)w, (gint)h, GDK_MEMORY_R8G8B8A8, pixels, (gsize)w * 4);
}

/* The card's contents, for the state the video is in now. */
/* the picture's place: 640 x 360 when there is room, narrower (16:9
 * still) in a narrow pane, never a minimum the panes must make room for */
static GtkWidget *
video_bin(
	VideoSession *s,
	GtkWidget    *child
){
	/* a link is 16:9; an uploaded file has its own shape, no taller
	 * than VIDEO_CARD_MAX_HEIGHT (a phone's portrait video stays a card) */
	gint width = MIN(VIDEO_CARD_WIDTH, (gint)(VIDEO_CARD_MAX_HEIGHT * s->aspect + 0.5));

	return lattice_gtk_size_bin_new(child, MIN(LATTICE_GTK_MEDIA_MIN_W, width), width, 1.0 / s->aspect);
}

/* a minute without a card or a window: it stops, and an uploaded file goes */
static gboolean
on_away(
	gpointer user_data
){
	VideoSession *s = user_data;

	s->away_id = 0;
	session_stop(s);
	return G_SOURCE_REMOVE;
}

/*
 * session_away:
 *
 * No card shows the video now (scrolled away, or its room is not open).  In
 * a window of its own it plays on; else it pauses, and after a minute the
 * pipeline and a decrypted file are let go of: a file is as large as its
 * sender liked, and every one played used to stay until lattice quit.
 */
static void
session_away(
	VideoSession *s
){
	if (s->popout != NULL || s->fullscreen != NULL)
		return;
#ifdef LATTICE_HAVE_GST
	if (s->playback != NULL && s->playback->playing)
		lattice_video_playback_set_playing(s->playback, FALSE);
#endif
	if ((s->playback != NULL || s->bytes != NULL) && s->away_id == 0)
		s->away_id = g_timeout_add_seconds(AWAY_STOP_S, on_away, s);
}

static void
card_fill(
	VideoSession *s
){
	GtkWidget *card = s->card;
	GtkWidget *child;
	GtkWidget *frame;
	g_autoptr(LatticeExternalPlayer) player = NULL;

	if (card == NULL)
	{
		session_away(s);
		return;
	}
	g_clear_handle_id(&s->away_id, g_source_remove);
	while ((child = gtk_widget_get_first_child(card)) != NULL)
		gtk_box_remove(GTK_BOX(card), child);
	gtk_box_append(GTK_BOX(card), card_heading(s));
	/* nothing to play: the heading says so, no player under it */
	if (s->state == SESSION_NO_VIDEO)
		return;

	/* playing here: the picture and the bar */
	if (s->playback != NULL && s->where == WHERE_INLINE)
	{
		frame = gtk_aspect_frame_new(0.5, 0.5, (gfloat)s->aspect, FALSE);
		gtk_aspect_frame_set_child(GTK_ASPECT_FRAME(frame), video_picture(s));
		gtk_box_append(GTK_BOX(card), video_bin(s, frame));
		gtk_box_append(GTK_BOX(card), controls_new(s, FALSE));
		return;
	}
	/* playing elsewhere: say where, with a way back and the bar */
	if (s->playback != NULL && (s->where == WHERE_POPOUT || s->where == WHERE_FULLSCREEN))
	{
		GtkWidget *note = gtk_label_new(s->where == WHERE_POPOUT ? "Playing in its own window"
		                                                         : "Playing fullscreen");

		gtk_widget_add_css_class(note, "dim-label");
		gtk_box_append(GTK_BOX(card), note);
		gtk_box_append(GTK_BOX(card), controls_new(s, FALSE));
		return;
	}

	/* not playing: the thumbnail (or the site) with a big Play */
	{
		GtkWidget *overlay = gtk_overlay_new();
		GtkWidget *base;
		/* busy only once Play was pressed (a lookup for the thumbnail
		 * alone leaves Play to press) */
		gboolean busy = s->state == SESSION_RESOLVING && s->play_when_ready;
		const gchar *hash = !s->hidden && s->upload && s->item != NULL ? lattice_timeline_item_get_media_blurhash(s->item) : NULL;
		g_autoptr(GdkTexture) blur = hash != NULL ? upload_blurhash(hash, s->aspect) : NULL;
		GtkWidget *big = gtk_button_new_from_icon_name(busy ? "content-loading-symbolic" : "media-playback-start-symbolic");

		if (!s->hidden && (s->thumbnail != NULL || blur != NULL))
		{
			/* a link's thumbnail, or an uploaded file's BlurHash */
			base = gtk_picture_new_for_paintable(GDK_PAINTABLE(s->thumbnail != NULL ? s->thumbnail : blur));
			gtk_picture_set_content_fit(GTK_PICTURE(base), GTK_CONTENT_FIT_COVER);
		}
		else
		{
			base = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
			gtk_widget_add_css_class(base, "lattice-video-placeholder");
		}
		frame = gtk_aspect_frame_new(0.5, 0.5, (gfloat)s->aspect, FALSE);
		gtk_aspect_frame_set_child(GTK_ASPECT_FRAME(frame), base);
		gtk_overlay_set_child(GTK_OVERLAY(overlay), frame);
		gtk_widget_add_css_class(big, "circular");
		gtk_widget_add_css_class(big, "osd");
		gtk_widget_add_css_class(big, "lattice-video-play");
		gtk_widget_set_halign(big, GTK_ALIGN_CENTER);
		gtk_widget_set_valign(big, GTK_ALIGN_CENTER);
		gtk_widget_set_size_request(big, 64, 64);
		gtk_widget_set_sensitive(big, !busy);
		gtk_widget_set_tooltip_text(big, busy ? (s->upload ? "Downloading the video\xe2\x80\xa6"
		                                                  : "Looking the video up\xe2\x80\xa6") : "Play");
		g_signal_connect(big, "clicked", G_CALLBACK(on_card_play), s);
		gtk_overlay_add_overlay(GTK_OVERLAY(overlay), big);
		gtk_box_append(GTK_BOX(card), video_bin(s, overlay));
	}
	{
		/* the buttons wrap onto a second line in a narrow pane */
		GtkWidget *row = adw_wrap_box_new();

		if (!links_play_here() && !s->upload)
		{
			adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "adw-external-link-symbolic",
			                                                   "Open in browser", "browser"));
			gtk_box_append(GTK_BOX(card), row);
			return;
		}
		adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "media-playback-start-symbolic", "Play here", "inline"));
		adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "window-new-symbolic", "Pop out", "popout"));
		player = lattice_gtk_video_player(s->backend, NULL);
		if (player != NULL)
		{
			g_autofree gchar *name = lattice_external_player_describe(player);
			g_autofree gchar *label = g_strdup_printf("Open in %s", name);

			adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "video-display-symbolic", label, "external"));
		}
		adw_wrap_box_append(ADW_WRAP_BOX(row), card_button(s, "folder-download-symbolic", "Download", "download"));
		gtk_box_append(GTK_BOX(card), row);
	}
}

static void
on_card_gone(
	gpointer  data,
	GObject  *where_the_card_was
){
	VideoSession *s = data;

	if (s->card == (GtkWidget *)where_the_card_was)
	{
		s->card = NULL;
		session_away(s);
	}
	session_unref(s);
}

/*
 * lattice_gtk_video_card:
 *
 * The player under a message that links a video (NULL when it links
 * none, or media.video.embeds is off).  @encrypted: the room is (an
 * automatic lookup never happens there).
 */
GtkWidget *
lattice_gtk_video_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             encrypted
){
	LatticeConfig *config = lattice_app_get_config(chat->backend->app);
	g_auto(GStrv) sites = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *load = NULL;
	g_autofree gchar *thumbnails = NULL;
	VideoSession *s;
	GtkWidget *card;

	if (!lattice_config_get_boolean(config, "media.video.embeds"))
		return NULL;
	sites = lattice_config_get_string_list(config, "media.video.sites");
	url = lattice_video_link_find(lattice_timeline_item_get_body(item), (const gchar * const *)sites);
	if (url == NULL)
		return NULL;
	s = session_for(chat->backend, lattice_timeline_item_get_event_id(item), url, encrypted);
	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_add_css_class(card, "card");
	gtk_widget_add_css_class(card, "lattice-video-card");
	gtk_widget_set_halign(card, GTK_ALIGN_START);
	/* on both axes: aligned on one alone, GTK asks which width goes with
	 * the card's height, and a picture whose height follows its width
	 * has no answer (a Gtk-CRITICAL in a narrow pane) */
	gtk_widget_set_valign(card, GTK_ALIGN_START);
	gtk_widget_set_margin_top(card, 4);
	if (s->card != NULL)
		g_object_weak_unref(G_OBJECT(s->card), on_card_gone, s), session_unref(s);
	s->card = card;
	g_object_weak_ref(G_OBJECT(card), on_card_gone, session_ref(s));
	load = lattice_config_get_string(config, "media.video.load");
	thumbnails = lattice_config_get_string(config, "media.video.thumbnails");
	s->hidden = !lattice_app_get_media_shown(chat->backend->app, chat->room_id, item);
	if (s->hidden)
		;
	else if (links_play_here() && g_strcmp0(load, "automatic") == 0 && !encrypted && s->state == SESSION_IDLE)
		resolve(s);
	else if (s->state == SESSION_IDLE && !s->thumbnail_asked &&
	         (g_strcmp0(thumbnails, "always") == 0 || (g_strcmp0(thumbnails, "unencrypted") == 0 && !encrypted)))
	{
		/* the thumbnail before Play: YouTube's from its known address,
		 * other sites' with their description (a yt-dlp lookup) */
		g_autofree gchar *thumb = lattice_video_link_thumbnail_url(url);

		if (thumb != NULL)
		{
			s->thumbnail_asked = TRUE;
			lattice_video_fetch_thumbnail_url_async(chat->backend->app, thumb, NULL, on_thumbnail, session_ref(s));
		}
		else if (links_play_here())
			resolve(s);
	}
	card_fill(s);
	return card;
}

/* ── uploaded files (m.video) ────────────────────────────────────────── */

#ifdef LATTICE_HAVE_GST
/* the session for a video file sent to the room (made on first use) */
static VideoSession *
upload_session(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
	VideoSession *s = session_for(self, lattice_timeline_item_get_event_id(item),
	                              lattice_timeline_item_get_media_mxc(item), FALSE);
	guint w = lattice_timeline_item_get_media_width(item);
	guint h = lattice_timeline_item_get_media_height(item);

	if (!s->upload)
	{
		s->upload = TRUE;
		g_free(s->site);
		s->site = g_strdup("Video");
		s->filename = g_strdup(lattice_timeline_item_get_media_filename(item));
		/* its shape as the event says, within reason (a stranger's numbers) */
		if (w > 0 && h > 0)
			s->aspect = CLAMP((gdouble)w / h, 0.4, 3.0);
	}
	/* the newest copy of the message (an edit, a redaction's stand-in) */
	g_set_object(&s->item, item);
	return s;
}
#endif

/*
 * lattice_gtk_video_upload_card:
 *
 * The player for a video file sent to the room: the same card and bar
 * as a link's (see the top of this file), the file's name and size for
 * a heading, its BlurHash until it plays.  NULL when there is nothing to
 * play (no mxc:// address) or this build has no GStreamer (GST=0: the
 * row stays a picture that opens lattice_gtk_player_open()).
 */
GtkWidget *
lattice_gtk_video_upload_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
#ifdef LATTICE_HAVE_GST
	VideoSession *s;
	GtkWidget *card;

	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return NULL;
	s = upload_session(chat->backend, item);
	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_add_css_class(card, "card");
	gtk_widget_add_css_class(card, "lattice-video-card");
	gtk_widget_add_css_class(card, "lattice-video-upload");
	gtk_widget_set_halign(card, GTK_ALIGN_START);
	gtk_widget_set_valign(card, GTK_ALIGN_START);
	if (s->card != NULL)
		g_object_weak_unref(G_OBJECT(s->card), on_card_gone, s), session_unref(s);
	s->card = card;
	g_object_weak_ref(G_OBJECT(card), on_card_gone, session_ref(s));
	s->hidden = !lattice_app_get_media_shown(chat->backend->app, chat->room_id, item);
	card_fill(s);
	return card;
#else
	(void)chat;
	(void)item;
	return NULL;
#endif
}

/*
 * lattice_gtk_video_play_upload:
 *
 * Plays a video file sent to the room where media.video.open says (its
 * card's Play; the message menu and keys come here too).  FALSE when
 * this build cannot (GST=0): the caller opens the dialog player.
 */
gboolean
lattice_gtk_video_play_upload(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
#ifdef LATTICE_HAVE_GST
	VideoSession *s;

	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return FALSE;
	s = upload_session(self, item);
	session_play(s, default_where(s));
	return TRUE;
#else
	(void)self;
	(void)item;
	return FALSE;
#endif
}

/*
 * lattice_gtk_video_clear:
 *
 * Every video stops and is forgotten (signing out, quitting).
 */
void
lattice_gtk_video_clear(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
		session_stop(value);
	g_clear_pointer(&self->video_sessions, g_hash_table_unref);
}

/*
 * lattice_gtk_video_pause_inline:
 *
 * The window is being hidden: a video playing in the timeline pauses; one
 * in a window of its own plays on.
 */
void
lattice_gtk_video_pause_inline(
	LatticeGtkBackend *self
){
#ifdef LATTICE_HAVE_GST
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;

		if (s->where == WHERE_INLINE && s->playback != NULL && s->playback->playing)
			lattice_video_playback_set_playing(s->playback, FALSE);
	}
#else
	(void)self;
#endif
}

/*
 * lattice_gtk_video_play_first:
 *
 * For make gui-smoke and the screenshots: plays the first card inline,
 * of a linked video, or with @upload of a video file sent to the room
 * (the demo's own clip).
 */
gboolean
lattice_gtk_video_play_first(
	LatticeGtkBackend *self,
	gboolean           upload
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return FALSE;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;

		if (s->card != NULL && s->upload == upload)
		{
			session_play(s, WHERE_INLINE);
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * lattice_gtk_video_describe_thumbnails:
 *
 * For make gui-smoke, before Play: "thumbnails N of M" (cards whose
 * thumbnail is shown, of all cards).
 */
gchar *
lattice_gtk_video_describe_thumbnails(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;
	guint n = 0;
	guint shown = 0;

	if (self->video_sessions != NULL)
	{
		g_hash_table_iter_init(&it, self->video_sessions);
		while (g_hash_table_iter_next(&it, NULL, &value))
		{
			VideoSession *s = value;

			if (s->card == NULL || s->upload)
				continue;
			n++;
			if (s->thumbnail != NULL)
				shown++;
		}
	}
	return g_strdup_printf("thumbnails %u of %u", shown, n);
}

/*
 * lattice_gtk_video_seek_first:
 *
 * For make gui-smoke: the first playing video jumps to @seconds, the way
 * its position slider asks.
 *
 * Returns: whether a video was playing (and ready) to seek
 */
gboolean
lattice_gtk_video_seek_first(
	LatticeGtkBackend *self,
	gdouble            seconds
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return FALSE;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;
		Controls *c;

		if (s->playback == NULL || !s->playback->prerolled || s->controls->len == 0)
			continue;
		c = g_ptr_array_index(s->controls, 0);
		/* LATTICE_GUI_SMOKE_VIDEO_PAUSED: the jump is made paused (the
		 * picture must still move to it) */
#ifdef LATTICE_HAVE_GST
		if (g_getenv("LATTICE_GUI_SMOKE_VIDEO_PAUSED") != NULL && s->playback->playing)
			lattice_video_playback_set_playing(s->playback, FALSE);
#endif
		/* as a click on the slider does */
		g_signal_emit_by_name(c->scale, "change-value", GTK_SCROLL_JUMP, seconds, &(gboolean){ FALSE });
		return TRUE;
	}
	return FALSE;
}

/*
 * lattice_gtk_video_smoke_step:
 *
 * For make gui-smoke (LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN): one step on
 * the first playing video, the way the user takes it: "dbl" is a double
 * click on its picture as GTK delivers one (a press counted 1, then one
 * counted 2), "f" the f key (fullscreen, or back), "popout" and "inline"
 * the bar's buttons, "pause" and "play" a click on Play, "click" one
 * click on the picture (play or pause, once the double-click time is out).
 *
 * Returns: whether there was a video to take it
 */
gboolean
lattice_gtk_video_smoke_step(
	LatticeGtkBackend *self,
	const gchar       *step
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return FALSE;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;

		if (s->playback == NULL || !s->playback->prerolled)
			continue;
		if (strcmp(step, "dbl") == 0)
		{
			on_picture_pressed(NULL, 1, 0, 0, s);
			on_picture_pressed(NULL, 2, 0, 0, s);
		}
		else if (strcmp(step, "click") == 0)
			on_picture_pressed(NULL, 1, 0, 0, s);
		else if (strcmp(step, "f") == 0)
			later(s, LATER_SHOW, WHERE_FULLSCREEN);
		else if (strcmp(step, "popout") == 0)
			later(s, LATER_SHOW, WHERE_POPOUT);
		else if (strcmp(step, "inline") == 0)
			later(s, LATER_SHOW, WHERE_INLINE);
#ifdef LATTICE_HAVE_GST
		else if (strcmp(step, "pause") == 0 || strcmp(step, "play") == 0)
			lattice_video_playback_set_playing(s->playback, strcmp(step, "play") == 0);
#endif
		return TRUE;
	}
	return FALSE;
}

/* make gui-smoke: the drop-down a quality was picked from */
static GtkWidget *smoke_quality_dropdown;

/*
 * lattice_gtk_video_switch_quality:
 *
 * For make gui-smoke: picks another quality in the first playing video's
 * bar, through its drop-down (the path a click takes).
 *
 * Returns: (transfer full): what was picked, or %NULL
 */
gchar *
lattice_gtk_video_switch_quality(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;

	if (self->video_sessions == NULL)
		return NULL;
	g_hash_table_iter_init(&it, self->video_sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		VideoSession *s = value;
		Controls *c;
		guint now;
		guint to;
		g_autoptr(LatticeVideoFormat) format = NULL;

		/* only once it plays (a real link is looked up first) */
		if (s->playback == NULL || s->info == NULL || s->controls->len == 0 || !s->playback->prerolled)
			continue;
		c = g_ptr_array_index(s->controls, 0);
		now = gtk_drop_down_get_selected(GTK_DROP_DOWN(c->quality));
		to = now + 1 < g_list_model_get_n_items(lattice_video_info_get_formats(s->info)) ? now + 1 : 0;
		if (smoke_quality_dropdown != NULL)
			g_object_remove_weak_pointer(G_OBJECT(smoke_quality_dropdown), (gpointer *)&smoke_quality_dropdown);
		smoke_quality_dropdown = c->quality;
		g_object_add_weak_pointer(G_OBJECT(smoke_quality_dropdown), (gpointer *)&smoke_quality_dropdown);
		gtk_drop_down_set_selected(GTK_DROP_DOWN(c->quality), to);
		format = g_list_model_get_item(lattice_video_info_get_formats(s->info), to);
		return g_strdup(lattice_video_format_get_label(format));
	}
	return NULL;
}

/*
 * lattice_gtk_video_describe:
 *
 * For make gui-smoke: "videos N, playing M, frames yes|no".
 */
gchar *
lattice_gtk_video_describe(
	LatticeGtkBackend *self
){
	GHashTableIter it;
	gpointer value;
	guint n = 0;
	guint playing = 0;
	gboolean frames = FALSE;
	g_autoptr(GString) detail = g_string_new(NULL);

	if (self->video_sessions != NULL)
	{
		g_hash_table_iter_init(&it, self->video_sessions);
		while (g_hash_table_iter_next(&it, NULL, &value))
		{
			VideoSession *s = value;

			n++;
			if (s->playback != NULL && s->playback->playing)
				playing++;
			if (s->playback != NULL && s->paintable->texture != NULL)
				frames = TRUE;
#ifdef LATTICE_HAVE_GST
			/* with LATTICE_VIDEO_DEMO_URL: where a real stream got to */
			if ((g_getenv("LATTICE_VIDEO_DEMO_URL") != NULL || g_getenv("LATTICE_GUI_SMOKE_VIDEO_SEEK") != NULL ||
			     g_getenv("LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN") != NULL ||
			     g_getenv("LATTICE_GUI_SMOKE_VIDEO_START") != NULL) &&
			    s->playback != NULL)
			{
				gint64 frame;

				g_mutex_lock(&s->playback->lock);
				frame = s->playback->frame_time;
				g_mutex_unlock(&s->playback->lock);
				g_string_append_printf(detail, "; state %d, prerolled %d, buffering %d, at %.1f s of %.1f s, "
				                       "frame at %.1f s, sound at %.1f s, error %s",
				                       (gint)s->state, s->playback->prerolled, s->playback->buffering,
				                       (gdouble)s->playback->position / GST_SECOND,
				                       (gdouble)s->playback->duration / GST_SECOND,
				                       frame >= 0 ? (gdouble)frame / GST_SECOND : -1.0,
				                       s->playback->sound >= 0 ? (gdouble)s->playback->sound / GST_SECOND : -1.0,
				                       s->playback->error != NULL ? s->playback->error : "none");
				if (g_getenv("LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN") != NULL)
					g_string_append_printf(detail, ", in %s",
					                       s->where == WHERE_FULLSCREEN ? "fullscreen"
					                       : s->where == WHERE_POPOUT ? "popout"
					                       : s->where == WHERE_INLINE ? "inline" : "none");
			}
			else if (g_getenv("LATTICE_VIDEO_DEMO_URL") != NULL)
				g_string_append_printf(detail, "; state %d, no playback, error %s", (gint)s->state,
				                       s->error != NULL ? s->error : "none");
#else
			if (g_getenv("LATTICE_VIDEO_DEMO_URL") != NULL)
				g_string_append_printf(detail, "; state %d, no playback, error %s", (gint)s->state,
				                       s->error != NULL ? s->error : "none");
#endif
		}
	}
	if (smoke_quality_dropdown != NULL || g_getenv("LATTICE_GUI_SMOKE_VIDEO_QUALITY") != NULL)
		g_string_append_printf(detail, ", bar kept %s",
		                       smoke_quality_dropdown != NULL && gtk_widget_get_root(smoke_quality_dropdown) != NULL
		                       ? "yes" : "no");
	return g_strdup_printf("videos %u, playing %u, frames %s%s", n, playing, frames ? "yes" : "no", detail->str);
}
