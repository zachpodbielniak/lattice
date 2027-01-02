/* lattice-lrg-video.c - video: in the room, and as large as the window
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A video file of a message, and a link to a video site (media.video.sites,
 * found and looked up by liblattice), have a card that plays them: the
 * picture, and under it play, the place in it, the sound, the quality, the
 * large view, the external player and stop.  The playback is
 * clients/lattice-video-client.c, shared with GTK.
 *
 * Nothing is fetched before the user presses Play, but what media.video.load
 * and media.video.thumbnails allow for links.  A file is played from memory;
 * its bytes are let go of when it stops.  A video that is not on screen
 * pauses, and after a minute it stops; the lock stops all of them.
 *
 * What a video is doing is kept by message, not by row: rows come and go.
 */

#include "lattice-lrg-private.h"
#include "../lattice-video-client.h"

#include <math.h>
#include <string.h>

#define NS         (G_GINT64_CONSTANT(1000000000))
#define BAR        (40.0f)
#define LINE       (24.0f)
#define FORGET     (60 * G_USEC_PER_SEC)

typedef enum
{
	FILM_IDLE,
	FILM_LOADING,
	FILM_READY,
	FILM_FAILED,
	FILM_NONE        /* the page has no video */
} FilmState;

typedef struct
{
	gint                  ref;
	LatticeLrgBackend    *self;         /* not counted: the table goes first */
	gchar                *key;          /* what its textures are kept under */
	gchar                *url;          /* a page, or an mxc:// address */
	gboolean              file;         /* a message's file, not a link */
	gboolean              encrypted;
	gchar                *title;
	gchar                *site;
	gdouble               aspect;
	gint64                length;       /* seconds, 0 unknown */
	FilmState             state;
	gchar                *error;
	LatticeVideoInfo     *info;
	LatticeVideoFormat   *format;
	GBytes               *bytes;        /* the file, decrypted: in memory only */
	GCancellable         *cancel;
	gboolean              poster_asked;
	gboolean              poster_came;  /* it was given to the textures, which give the oldest back */
	gboolean              wanted;       /* Play was pressed before it was there */
	gboolean              outside;      /* and it was for the external player */
	gboolean              gone;         /* the frontend closed meanwhile */
	LatticeVideoPlayback *playback;
	GBytes               *pixels;       /* the newest picture */
	guint                 width;
	guint                 height;
	guint                 stride;
	gboolean              hidden;       /* media.hidden_rooms: nothing of it is fetched or drawn unasked */
	gboolean              seen;         /* drawn since it was last looked at */
	gint64                seen_at;
} Film;

static void
stop(
	Film *f
){
#ifdef LATTICE_HAVE_GST
	if (f->playback != NULL)
	{
		lattice_video_playback_stop(f->playback);
		g_clear_pointer(&f->playback, lattice_video_playback_unref);
	}
#endif
	g_clear_pointer(&f->pixels, g_bytes_unref);
	if (f->file)
	{
		g_clear_pointer(&f->bytes, g_bytes_unref);
		if (f->state == FILM_READY)
			f->state = FILM_IDLE;
	}
	if (!f->gone)
	{
		lattice_lrg_media_frames_clear(f->self, f->key);
		if (f->self->theatre == f)
			lattice_lrg_close_theatre(f->self);
		lattice_lrg_wake(f->self);
	}
}

static void
film_unref(
	gpointer data
){
	Film *f = data;

	if (--f->ref > 0)
		return;
	g_free(f->key);
	g_free(f->url);
	g_free(f->title);
	g_free(f->site);
	g_free(f->error);
	g_clear_object(&f->info);
	g_clear_object(&f->format);
	g_clear_pointer(&f->bytes, g_bytes_unref);
	g_clear_pointer(&f->pixels, g_bytes_unref);
	g_clear_object(&f->cancel);
	g_free(f);
}

/* Off the table: a worker may still hold it, and finds it gone. */
static void
film_drop(
	gpointer data
){
	Film *f = data;

	f->gone = TRUE;
	if (f->cancel != NULL)
		g_cancellable_cancel(f->cancel);
	stop(f);
	film_unref(f);
}

static Film *
film_ref(
	Film *f
){
	f->ref++;
	return f;
}

static void
fail(
	Film        *f,
	const gchar *why
){
	g_free(f->error);
	f->error = g_strdup(why);
	f->state = FILM_FAILED;
	f->wanted = f->outside = FALSE;
	/* nothing plays it: it is not kept */
	g_clear_pointer(&f->bytes, g_bytes_unref);
	lattice_lrg_wake(f->self);
}

/* Which video @item has: its file, or a link to one in its text; NULL without. */
static Film *
film_of(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
){
	gboolean file = lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO;
	const gchar *id = lattice_timeline_item_get_event_id(item);
	g_autofree gchar *url = NULL;
	g_autofree gchar *key = NULL;
	Film *f;

	if (file)
		url = g_strdup(lattice_timeline_item_get_media_mxc(item));
	else if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_TEXT &&
	         lattice_config_get_boolean(self->config, "media.video.embeds"))
	{
		g_auto(GStrv) sites = lattice_config_get_string_list(self->config, "media.video.sites");

		url = lattice_video_link_find(lattice_timeline_item_get_body(item), (const gchar * const *)sites);
	}
	if (url == NULL || id == NULL)
		return NULL;
	key = g_strdup_printf("film:%s %s", id, url);
	if (self->films == NULL)
		self->films = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, film_drop);
	f = g_hash_table_lookup(self->films, key);
	if (f != NULL)
		return f;
	f = g_new0(Film, 1);
	f->ref = 1;
	f->self = self;
	f->key = g_steal_pointer(&key);
	f->url = g_steal_pointer(&url);
	f->file = file;
	f->encrypted = lattice_timeline_item_get_encrypted(item);
	f->aspect = 16.0 / 9.0;
	if (file)
	{
		guint w = lattice_timeline_item_get_media_width(item);
		guint h = lattice_timeline_item_get_media_height(item);

		/* its shape as the event says, within reason: a stranger's numbers */
		if (w > 0 && h > 0)
			f->aspect = CLAMP((gdouble)w / (gdouble)h, 0.4, 3.0);
		f->title = g_strdup(lattice_timeline_item_get_media_filename(item));
		f->site = g_strdup("Video");
	}
	else
		f->site = lattice_video_link_site_name(f->url);
	f->seen_at = g_get_monotonic_time();
	g_hash_table_insert(self->films, f->key, f);
	return f;
}

/* ── the external player ──────────────────────────────────────────────── */

static void
on_outside_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_external_player_play_bytes_finish(LATTICE_EXTERNAL_PLAYER(source), result, &error) && self->app != NULL)
		lattice_lrg_set_status(self, error->message);
}

static void open_outside(Film *f);

static void
on_players(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Film *f = user_data;
	g_autoptr(GError) error = NULL;
	GListModel *found = lattice_external_players_detect_finish(result, &error);

	(void)source;
	if (!f->gone)
	{
		if (found != NULL)
		{
			g_clear_object(&f->self->players);
			f->self->players = g_object_ref(found);
			open_outside(f);
		}
		else
			lattice_lrg_set_status(f->self, error->message);
	}
	g_clear_object(&found);
	film_unref(f);
}

/* A link for the external player, while the user is asked about the proxy. */
typedef struct
{
	LatticeExternalPlayer *player;
	gchar                 *uri;
	guint                  start;
} Direct;

static void
direct_free(
	gpointer data
){
	Direct *d = data;

	g_object_unref(d->player);
	g_free(d->uri);
	g_free(d);
}

static void
on_direct(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Direct *d = user_data;
	g_autoptr(GError) error = NULL;

	if (yes && !lattice_external_player_launch_direct(d->player, d->uri, d->start, &error))
		lattice_lrg_set_status(self, error->message);
	direct_free(d);
}

/* The player that media.video.external_player names, with what it can open. */
static void
open_outside(
	Film *f
){
	LatticeLrgBackend *self = f->self;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeExternalPlayer) player = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *text = NULL;
	const gchar *uri = f->url;
	guint start = 0;

	/* which there are is looked up once, off the main loop */
	if (self->players == NULL)
	{
		lattice_external_players_detect_async(NULL, on_players, film_ref(f));
		return;
	}
	player = lattice_external_players_choose(self->players, self->config, &error);
	if (player == NULL)
	{
		lattice_lrg_set_status(self, error->message);
		return;
	}
	/* a page is enough for some players; else it is looked up, or fetched, first */
	if (f->file ? f->bytes == NULL : f->info == NULL && !lattice_external_player_get_takes_pages(player))
	{
		f->outside = TRUE;
		lattice_lrg_video_load(f);
		return;
	}
#ifdef LATTICE_HAVE_GST
	/* two players at once is not what anybody wants */
	if (f->playback != NULL && f->playback->playing)
		lattice_video_playback_set_playing(f->playback, FALSE);
#endif
	name = lattice_external_player_describe(player);
	text = g_strdup_printf("Opening in %s", name);
	lattice_lrg_set_status(self, text);
	if (f->file)
	{
		lattice_external_player_play_bytes_async(player, f->bytes, f->title, NULL, on_outside_done, g_object_ref(self));
		/* it has a copy of its own */
		if (f->playback == NULL)
		{
			g_clear_pointer(&f->bytes, g_bytes_unref);
			f->state = FILM_IDLE;
		}
		return;
	}
	if (!lattice_external_player_get_takes_pages(player))
	{
		const gchar *video = f->format != NULL && lattice_video_format_get_audio_uri(f->format) == NULL
		                     ? lattice_video_format_get_video_uri(f->format) : NULL;

		uri = video != NULL && !g_str_has_prefix(video, LATTICE_VIDEO_TEST_SCHEME) ? video
		      : lattice_video_info_get_direct_uri(f->info) != NULL ? lattice_video_info_get_direct_uri(f->info) : f->url;
	}
	/* where this one got to, else where the link says */
	if (f->playback != NULL && f->playback->position >= NS && (f->info == NULL || !lattice_video_info_get_is_live(f->info)))
		start = (guint)MIN(f->playback->position / NS, LATTICE_VIDEO_MAX_START_S);
	else
		start = f->info != NULL ? lattice_video_info_get_start(f->info) : lattice_video_link_start(f->url);
	if (lattice_external_player_launch_at(player, uri, start, &error))
		return;
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		Direct *d = g_new0(Direct, 1);

		d->player = g_object_ref(player);
		d->uri = g_strdup(uri);
		d->start = start;
		lattice_lrg_set_status(self, NULL);
		lattice_lrg_ask_text(self, "Open without your proxy?", error->message, "Open anyway", on_direct, d, direct_free);
		return;
	}
	lattice_lrg_set_status(self, error->message);
}

/* An audio file for the player of the desktop. */
typedef struct
{
	LatticeLrgBackend *self;
	gchar             *mxc;
	gchar             *name;
	gboolean           looked;    /* which players there are was asked for */
} Outside;

static void
outside_free(
	Outside *o
){
	g_object_unref(o->self);
	g_free(o->mxc);
	g_free(o->name);
	g_free(o);
}

static void outside_go(Outside *o);

static void
on_outside_players(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Outside *o = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GListModel) found = lattice_external_players_detect_finish(result, &error);

	(void)source;
	if (found != NULL && o->self->app != NULL && !lattice_lrg_is_locked(o->self))
	{
		g_set_object(&o->self->players, found);
		outside_go(o);
		return;
	}
	if (o->self->app != NULL && error != NULL)
		lattice_lrg_set_status(o->self, error->message);
	outside_free(o);
}

static void
on_outside_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Outside *o = user_data;
	LatticeLrgBackend *self = o->self;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	g_autoptr(LatticeExternalPlayer) player = NULL;

	/* what is in a room is not opened behind the lock's back */
	if (self->app != NULL && !lattice_lrg_is_locked(self))
	{
		if (bytes != NULL)
			player = lattice_external_players_choose(self->players, self->config, &error);
		if (player != NULL)
			lattice_external_player_play_bytes_async(player, bytes, o->name, NULL, on_outside_done, g_object_ref(self));
		else
			lattice_lrg_set_status(self, error->message);
	}
	outside_free(o);
}

static void
outside_go(
	Outside *o
){
	LatticeLrgBackend *self = o->self;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeExternalPlayer) player = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *text = NULL;

	if (self->players == NULL && !o->looked)
	{
		o->looked = TRUE;
		lattice_external_players_detect_async(NULL, on_outside_players, o);
		return;
	}
	/* before anything is fetched for nobody */
	player = lattice_external_players_choose(self->players, self->config, &error);
	if (player == NULL)
	{
		lattice_lrg_set_status(self, error->message);
		outside_free(o);
		return;
	}
	name = lattice_external_player_describe(player);
	text = g_strdup_printf("Opening in %s", name);
	lattice_lrg_set_status(self, text);
	lattice_app_download_media_async(self->app, o->mxc, 0, 0, NULL, on_outside_bytes, o);
}

/* Gives a room's file to the player media.video.external_player names. */
void
lattice_lrg_play_outside(
	LatticeLrgBackend *self,
	const gchar       *mxc,
	const gchar       *name
){
	Outside *o;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || lattice_lrg_is_locked(self))
		return;
	o = g_new0(Outside, 1);
	o->self = g_object_ref(self);
	o->mxc = g_strdup(mxc);
	o->name = g_strdup(name != NULL ? name : "audio");
	outside_go(o);
}

/* ── playing ──────────────────────────────────────────────────────────── */

#ifdef LATTICE_HAVE_GST
static void
on_playback_changed(
	gpointer user_data
){
	Film *f = user_data;

	if (f->playback != NULL && f->playback->error != NULL)
	{
		g_autofree gchar *why = g_strdup(f->playback->error);

		stop(f);
		fail(f, why);
		return;
	}
	lattice_lrg_wake(f->self);
}

static void
on_playback_frame(
	GBytes   *pixels,
	guint     width,
	guint     height,
	guint     stride,
	gpointer  user_data
){
	Film *f = user_data;

	g_clear_pointer(&f->pixels, g_bytes_unref);
	f->pixels = g_bytes_ref(pixels);
	f->width = width;
	f->height = height;
	f->stride = stride;
	/* the box keeps the shape the row was measured with; the picture fits into it */
	lattice_lrg_wake(f->self);
}

static void
begin(
	Film   *f,
	gint64  at,
	gboolean play
){
	LatticeLrgBackend *self = f->self;
	g_autofree gchar *proxy = lattice_config_get_string(self->config, "matrix.proxy");
	gdouble volume = (gdouble)lattice_config_get_int(self->config, "media.video.volume") / 100.0;
	gboolean muted = FALSE;

	if (f->playback != NULL)
	{
		volume = f->playback->volume;
		muted = f->playback->muted;
		lattice_video_playback_stop(f->playback);
		g_clear_pointer(&f->playback, lattice_video_playback_unref);
	}
	/* one at a time: two sounds are none */
	lattice_lrg_video_pause(self);
	/* the next frame shows it; the last one could not */
	f->seen = TRUE;
	f->playback = lattice_video_playback_new(f->format, f->bytes, volume, muted, proxy, at, play, on_playback_changed,
	                                         on_playback_frame, f);
}
#endif

/* It is there: it plays where media.video.open says. */
static void
ready(
	Film *f
){
	LatticeLrgBackend *self = f->self;
	g_autofree gchar *where = lattice_config_get_string(self->config, "media.video.open");

	f->state = FILM_READY;
	if (f->outside)
	{
		f->outside = f->wanted = FALSE;
		open_outside(f);
		return;
	}
	if (!f->wanted)
	{
		lattice_lrg_wake(self);
		return;
	}
	f->wanted = FALSE;
#ifdef LATTICE_HAVE_GST
	if (!f->file && f->format == NULL)
	{
		g_autofree gchar *quality = lattice_config_get_string(self->config, "media.video.quality");

		f->format = g_object_ref(lattice_video_info_pick_format(f->info, quality));
	}
	begin(f, f->info != NULL ? (gint64)lattice_video_info_get_start(f->info) * NS : 0, TRUE);
	/* large only for who still looks at it */
	if (strcmp(where, "popout") == 0 && g_get_monotonic_time() - f->seen_at < 2 * G_USEC_PER_SEC)
		lattice_lrg_open_theatre(self, f);
#else
	fail(f, "this lattice plays videos in an external player only (GST=0)");
#endif
	lattice_lrg_wake(self);
}

static void
on_poster(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Film *f = user_data;
	g_autoptr(GBytes) bytes = lattice_video_fetch_thumbnail_finish(result, NULL);

	(void)source;
	if (bytes != NULL && !f->gone)
	{
		lattice_lrg_media_adopt(f->self, NULL, f->key, bytes, 960);
		f->poster_came = TRUE;
	}
	film_unref(f);
}

static void
on_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Film *f = user_data;
	g_autoptr(GError) error = NULL;
	LatticeVideoInfo *info = lattice_video_resolve_finish(result, &error);

	(void)source;
	g_clear_object(&f->cancel);
	if (f->gone || f->state != FILM_LOADING)
		g_clear_object(&info);
	else if (info == NULL)
	{
		f->wanted = f->outside = FALSE;
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA))
			f->state = FILM_NONE;
		else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			f->state = FILM_IDLE;
		else
			fail(f, error->message);
		lattice_lrg_wake(f->self);
	}
	else
	{
		/* looked up again: the addresses of the last time have expired */
		g_clear_object(&f->info);
		g_clear_object(&f->format);
		f->info = info;
		f->length = lattice_video_info_get_duration(info);
		g_free(f->title);
		f->title = g_strdup(lattice_video_info_get_title(info));
		if (!f->poster_asked && !f->hidden && lattice_video_info_get_thumbnail_url(info) != NULL)
		{
			f->poster_asked = TRUE;
			lattice_video_fetch_thumbnail_async(f->self->app, info, NULL, on_poster, film_ref(f));
		}
		ready(f);
	}
	film_unref(f);
}

static void
on_file(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Film *f = user_data;
	g_autoptr(GError) error = NULL;
	GBytes *bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);

	g_clear_object(&f->cancel);
	if (f->gone || f->state != FILM_LOADING)
		g_clear_pointer(&bytes, g_bytes_unref);
	else if (bytes == NULL)
	{
		f->wanted = f->outside = FALSE;
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			f->state = FILM_IDLE;
		else
			fail(f, error->message);
	}
	else
	{
		g_clear_pointer(&f->bytes, g_bytes_unref);
		f->bytes = bytes;
		ready(f);
	}
	film_unref(f);
}

/* Looks the page up, or fetches the file; ready() goes on when it is there. */
void
lattice_lrg_video_load(
	gpointer film
){
	Film *f = film;

	if (f->state == FILM_LOADING || f->self->app == NULL || lattice_lrg_is_locked(f->self))
		return;
	if (f->state == FILM_READY)
	{
		ready(f);
		return;
	}
	g_clear_pointer(&f->error, g_free);
	f->state = FILM_LOADING;
	g_clear_object(&f->cancel);
	f->cancel = g_cancellable_new();
	if (f->file)
		lattice_app_download_media_async(f->self->app, f->url, 0, 0, f->cancel, on_file, film_ref(f));
	else
		lattice_video_resolve_async(f->self->app, f->url, f->cancel, on_resolved, film_ref(f));
	lattice_lrg_wake(f->self);
}

static void
toggle(
	Film *f
){
	g_autofree gchar *where = lattice_config_get_string(f->self->config, "media.video.open");

#ifdef LATTICE_HAVE_GST
	if (f->playback != NULL)
	{
		gboolean play = !f->playback->playing;

		if (play)
			lattice_lrg_video_pause(f->self);
		f->seen = TRUE;
		lattice_video_playback_set_playing(f->playback, play);
		return;
	}
#endif
	if (strcmp(where, "external") == 0)
	{
		open_outside(f);
		return;
	}
	f->wanted = TRUE;
	f->outside = FALSE;
	lattice_lrg_video_load(f);
}

/* Every video that plays pauses. */
void
lattice_lrg_video_pause(
	LatticeLrgBackend *self
){
	GHashTableIter iter;
	gpointer value;

	if (self->films == NULL)
		return;
	g_hash_table_iter_init(&iter, self->films);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
#ifdef LATTICE_HAVE_GST
		Film *f = value;

		if (f->playback != NULL && f->playback->playing)
			lattice_video_playback_set_playing(f->playback, FALSE);
#endif
	}
}

void
lattice_lrg_video_hush(
	LatticeLrgBackend *self
){
	GHashTableIter iter;
	gpointer value;

	lattice_lrg_video_pause(self);
	if (self->films == NULL)
		return;
	g_hash_table_iter_init(&iter, self->films);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		((Film *)value)->wanted = ((Film *)value)->outside = FALSE;
}

/* The lock, or the end: nothing plays, nothing of it is kept. */
void
lattice_lrg_video_clear(
	LatticeLrgBackend *self
){
	self->theatre = NULL;
	g_clear_pointer(&self->films, g_hash_table_unref);
	g_clear_object(&self->players);
	if (self->app != NULL && self->video_view != NULL)
		lattice_lrg_shell_relayout(self);
}

/* After a frame: what it did not show pauses, and later stops. */
void
lattice_lrg_video_settle(
	LatticeLrgBackend *self
){
	GHashTableIter iter;
	gpointer value;
	gint64 now = g_get_monotonic_time();

	if (self->films == NULL || !self->painted)
		return;
	self->painted = FALSE;
	g_hash_table_iter_init(&iter, self->films);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Film *f = value;

		if (f->seen && !self->hidden)
			f->seen_at = now;
#ifdef LATTICE_HAVE_GST
		else if (f->playback != NULL && f->playback->playing)
			lattice_video_playback_set_playing(f->playback, FALSE);
#endif
		else if ((f->playback != NULL || f->bytes != NULL) && now - f->seen_at > FORGET)
			stop(f);
		f->seen = FALSE;
	}
}

/* ── drawing ──────────────────────────────────────────────────────────── */

static gchar *
clock_text(
	gint64 ns
){
	return lattice_video_format_duration(ns / NS);
}

/*
 * poster_again:
 *
 * A poster that came once and whose texture was given back meanwhile is asked
 * for again, as it was the first time.  One that never came is not (that would
 * be a request a frame), nor one that came and could not be decoded: that one
 * keeps its place among the textures, empty.
 */
static void
poster_again(
	Film *f
){
	LatticeLrgBackend *self = f->self;
	g_autofree gchar *poster = NULL;

	if (!f->poster_came || self->textures == NULL || g_hash_table_contains(self->textures, f->key))
		return;
	f->poster_came = FALSE;
	if (f->info != NULL && lattice_video_info_get_thumbnail_url(f->info) != NULL)
	{
		lattice_video_fetch_thumbnail_async(self->app, f->info, NULL, on_poster, film_ref(f));
		return;
	}
	poster = lattice_video_link_thumbnail_url(f->url);
	if (poster != NULL)
		lattice_video_fetch_thumbnail_url_async(self->app, poster, NULL, on_poster, film_ref(f));
}

/* The bar: play, where it is, the sound, and what else can be done with it. */
static void
paint_bar(
	LatticeLrgView *view,
	LrgPaintList   *list,
	Film           *f,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	const GrlColor *ink
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	LatticeVideoPlayback *pb = f->playback;
	gfloat left = x;
	gfloat right = x + width;
	g_autofree gchar *time = NULL;

	lattice_lrg_paint_button(view, list, pb->playing ? LRG_ICON_PAUSE : LRG_ICON_PLAY, NULL, left, y + 4.0f, 32.0f, 32.0f, FALSE,
	                         LATTICE_LRG_HIT_FILM_PLAY);
	left += 38.0f;
	right -= 32.0f;
	lattice_lrg_paint_button(view, list, LRG_ICON_STOP, NULL, right, y + 4.0f, 32.0f, 32.0f, FALSE, LATTICE_LRG_HIT_FILM_STOP);
	right -= 34.0f;
	(void)lattice_lrg_paint_tool(view, list, LATTICE_LRG_GLYPH_SCREEN, right, y + 4.0f, 32.0f, LATTICE_LRG_HIT_FILM_LARGE);
	if (width > 330.0f)
	{
		right -= 34.0f;
		lattice_lrg_paint_button(view, list, LRG_ICON_ARROW_RIGHT, NULL, right, y + 4.0f, 32.0f, 32.0f, FALSE,
		                         LATTICE_LRG_HIT_FILM_OUTSIDE);
	}
	if (!f->file && width > 330.0f)
	{
		right -= 34.0f;
		lattice_lrg_paint_button(view, list, LRG_ICON_GEAR, NULL, right, y + 4.0f, 32.0f, 32.0f, FALSE, LATTICE_LRG_HIT_FILM_QUALITY);
	}
#ifdef LATTICE_HAVE_GST
	if (width > 380.0f)
	{
		GrlColor back = *ink;
		GrlColor lit = lattice_lrg_color(p->highlight, pb->muted ? 0.25 : 0.9);
		gfloat w = view == self->video_view ? 90.0f : 48.0f;

		back.a = 60;
		right -= w + 10.0f;
		(void)lattice_lrg_view_hit(view, right, y + 8.0f, w, 24.0f, LATTICE_LRG_HIT_FILM_VOLUME, NULL);
		lrg_paint_list_rect(list, right, y + 18.0f, w, 4.0f, 2.0f, &back);
		lrg_paint_list_rect(list, right, y + 18.0f, w * (gfloat)pb->volume, 4.0f, 2.0f, &lit);
	}
#endif
	if (pb->duration > 0)
	{
		g_autofree gchar *at = clock_text(pb->position);
		g_autofree gchar *all = clock_text(pb->duration);

		time = g_strdup_printf("%s / %s", at, all);
	}
	else
		time = pb->buffering || !pb->prerolled ? g_strdup("Loading\xe2\x80\xa6") : clock_text(pb->position);
	{
		gfloat w = lattice_lrg_label_width(self, time, 12.0f, LRG_FACE_MONO);

		lattice_lrg_paint_label(self, list, time, left, y + 12.0f, 0.0f, 12.0f, LRG_FACE_MONO, ink);
		left += w + 12.0f;
	}
	right -= 12.0f;
	if (pb->duration > 0 && right - left > 24.0f)
	{
		GrlColor back = *ink;
		GrlColor lit = lattice_lrg_color(p->highlight, 1.0);
		gfloat share = CLAMP((gfloat)((gdouble)pb->position / (gdouble)pb->duration), 0.0f, 1.0f);

		back.a = 60;
		(void)lattice_lrg_view_hit(view, left, y + 6.0f, right - left, 28.0f, LATTICE_LRG_HIT_FILM_SEEK, NULL);
		lrg_paint_list_rect(list, left, y + 18.0f, right - left, 4.0f, 2.0f, &back);
		lrg_paint_list_rect(list, left, y + 18.0f, (right - left) * share, 4.0f, 2.0f, &lit);
		lrg_paint_list_circle(list, left + (right - left) * share, y + 20.0f, 6.0f, &lit);
	}
}

/* The picture in its box: the newest frame, the poster, or the blur of it. */
static void
paint_picture(
	LatticeLrgView      *view,
	LrgPaintList        *list,
	Film                *f,
	LatticeTimelineItem *item,
	gfloat               x,
	gfloat               y,
	gfloat               width,
	gfloat               height,
	gfloat               radius
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	GrlColor black = lattice_lrg_color((LatticeLrgRgb){ 0, 0, 0 }, 1.0);
	GrlTexture *texture = f->pixels != NULL ? lattice_lrg_media_frame(self, f->key, f->pixels, f->width, f->height, f->stride) : NULL;

	f->seen = TRUE;
	lrg_paint_list_rect(list, x, y, width, height, radius, &black);
	/* hidden: black until the user plays it, without even the blur */
	if (texture == NULL && !f->hidden)
		poster_again(f);
	if (texture == NULL && !f->hidden)
		texture = lattice_lrg_media_adopted(self, f->key, FALSE);
	if (texture == NULL && item != NULL && f->file && !f->hidden)
		texture = lattice_lrg_media_blurhash(self, lattice_timeline_item_get_media_blurhash(item));
	if (texture != NULL)
	{
		gfloat w = (gfloat)grl_texture_get_width(texture);
		gfloat h = (gfloat)grl_texture_get_height(texture);
		gfloat fit = MIN(width / MAX(1.0f, w), height / MAX(1.0f, h));

		/* a blur has no shape of its own */
		if (f->pixels == NULL && f->file)
			lrg_paint_list_image(list, texture, NULL, x, y, width, height, radius, NULL);
		else
			lrg_paint_list_image(list, texture, NULL, x + (width - w * fit) * 0.5f, y + (height - h * fit) * 0.5f, w * fit, h * fit,
			                     radius, NULL);
	}
	(void)lattice_lrg_view_hit(view, x, y, width, height, LATTICE_LRG_HIT_FILM_PLAY, NULL);
	if (f->playback == NULL || !f->playback->playing || f->state == FILM_LOADING)
	{
		/* the button in the middle; while it loads a ring that goes round */
		gfloat cx = x + width * 0.5f;
		gfloat cy = y + height * 0.5f;
		gfloat r = MIN(30.0f, height * 0.2f);
		GrlColor disc = lattice_lrg_color(p->background[0], 0.72);
		GrlColor lit = lattice_lrg_color(p->highlight, 1.0);
		GrlColor white = lattice_lrg_color((LatticeLrgRgb){ 255, 255, 255 }, 1.0);

		lrg_paint_list_circle(list, cx, cy, r, &disc);
		if (f->state == FILM_LOADING || (f->playback != NULL && !f->playback->prerolled))
		{
			guint i;

			for (i = 0; i < 8; i++)
			{
				gdouble a = (self->effects.animations ? self->clock * 5.0 : 0.0) + (gdouble)i * G_PI / 4.0;
				GrlColor c = lattice_lrg_color(p->highlight, 0.15 + 0.85 * (gdouble)i / 7.0);

				lrg_paint_list_circle(list, cx + r * 0.6f * (gfloat)cos(a), cy + r * 0.6f * (gfloat)sin(a), 3.0f, &c);
			}
			if (self->effects.animations)
				lattice_lrg_wake(self);
		}
		else
		{
			if (self->effects.bloom)
				lrg_paint_list_shadow(list, cx - r, cy - r, r * 2.0f, r * 2.0f, r, 14.0f, 0.0f, 0.0f, 0.0f, &lit);
			lrg_paint_list_triangle(list, cx - r * 0.28f, cy - r * 0.42f, cx - r * 0.28f, cy + r * 0.42f, cx + r * 0.48f, cy, &white);
		}
	}
}

/* The poster of a page that was looked up while its media was hidden. */
static void
poster_late(
	Film *f
){
	if (f->hidden || f->poster_asked || f->info == NULL || lattice_video_info_get_thumbnail_url(f->info) == NULL)
		return;
	f->poster_asked = TRUE;
	lattice_video_fetch_thumbnail_async(f->self->app, f->info, NULL, on_poster, film_ref(f));
}

static gfloat
box_height(
	Film   *f,
	gfloat  width
){
	return roundf(MIN((gfloat)(width / f->aspect), 380.0f));
}

/* How tall @item's video is in a row @width wide, 0 for none. */
gfloat
lattice_lrg_video_height(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gfloat               width
){
	Film *f = film_of(self, item);

	if (f == NULL)
		return 0.0f;
	return box_height(f, width) + BAR + 4.0f;
}

void
lattice_lrg_video_paint(
	LatticeLrgView      *view,
	LatticeTimelineItem *item,
	LrgPaintList        *list,
	gfloat               x,
	gfloat               y,
	gfloat               width,
	const GrlColor      *ink,
	const GrlColor      *soft
){
	LatticeLrgBackend *self = view->lattice;
	Film *f = film_of(self, item);
	gfloat h;

	if (f == NULL)
		return;
	h = box_height(f, width);
	f->hidden = !lattice_app_get_media_shown(self->app, view->pane != NULL ? view->pane->room_id : NULL, item);
	poster_late(f);
	/* what may be asked for before Play is the user's to say; a file is never */
	if (!f->file && !f->hidden && f->state == FILM_IDLE && !f->poster_asked)
	{
		g_autofree gchar *load = lattice_config_get_string(self->config, "media.video.load");
		g_autofree gchar *posters = lattice_config_get_string(self->config, "media.video.thumbnails");

		f->poster_asked = TRUE;
		if (strcmp(load, "automatic") == 0 && !f->encrypted)
		{
			f->poster_asked = FALSE;
			lattice_lrg_video_load(f);
		}
		else if (strcmp(posters, "always") == 0 || (strcmp(posters, "unencrypted") == 0 && !f->encrypted))
		{
			g_autofree gchar *poster = lattice_video_link_thumbnail_url(f->url);

			if (poster != NULL)
				lattice_video_fetch_thumbnail_url_async(self->app, poster, NULL, on_poster, film_ref(f));
			else
			{
				f->poster_asked = FALSE;
				lattice_lrg_video_load(f);
			}
		}
	}
	if (self->theatre == f)
	{
		GrlColor empty = lattice_lrg_color(self->palette.dim, 0.18);

		lrg_paint_list_rect(list, x, y, width, h, 10.0f, &empty);
		lattice_lrg_paint_label(self, list, "Shown large", x + 16.0f, y + h * 0.5f - 9.0f, width - 32.0f, 13.0f, LRG_FACE_REGULAR, soft);
	}
	else
		paint_picture(view, list, f, item, x, y, width, h, 10.0f);
	y += h + 4.0f;
	if (f->playback != NULL && self->theatre != f)
	{
		paint_bar(view, list, f, x, y, width, ink);
		return;
	}
	/* before it plays: what it is, or why it does not */
	{
		g_autofree gchar *length = f->length > 0 ? lattice_video_format_duration(f->length) : NULL;
		g_autofree gchar *under = f->state == FILM_FAILED ? g_strdup(f->error)
		                          : f->state == FILM_NONE ? g_strdup("There is no video on this page")
		                          : f->state == FILM_LOADING ? g_strdup(f->file ? "Fetching it\xe2\x80\xa6" : "Looking it up\xe2\x80\xa6")
		                          : length != NULL ? g_strdup_printf("%s \xc2\xb7 %s", f->site, length) : g_strdup(f->site);
		GrlColor bad = lattice_lrg_color(self->palette.error, 1.0);

		lattice_lrg_paint_button(view, list, LRG_ICON_ARROW_RIGHT, NULL, x + width - 32.0f, y + 4.0f, 32.0f, 32.0f, FALSE,
		                         LATTICE_LRG_HIT_FILM_OUTSIDE);
		if (!f->file)
		{
			lattice_lrg_paint_button(view, list, LRG_ICON_GEAR, NULL, x + width - 66.0f, y + 4.0f, 32.0f, 32.0f, FALSE,
			                         LATTICE_LRG_HIT_FILM_QUALITY);
			width -= 34.0f;
		}
		if (f->title != NULL)
			lattice_lrg_paint_label(self, list, f->title, x, y + 2.0f, width - 40.0f, 13.5f, LRG_FACE_BOLD, ink);
		lattice_lrg_paint_label(self, list, under, x, y + (f->title != NULL ? 21.0f : 11.0f), width - 40.0f, 12.0f, LRG_FACE_REGULAR,
		                        f->state == FILM_FAILED ? &bad : soft);
	}
}

/* ── the qualities, and keeping it ────────────────────────────────────── */

static void
on_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = lattice_video_download_finish(result, &error);

	(void)source;
	if (self->app == NULL)
		return;
	if (path != NULL)
	{
		g_autofree gchar *text = g_strdup_printf("Saved to %s", path);

		lattice_lrg_set_status(self, text);
	}
	else
		lattice_lrg_set_status(self, error->message);
}

typedef struct
{
	Film  *film;
	gchar *path;
} Keep;

static void
keep_free(
	gpointer data
){
	Keep *k = data;

	film_unref(k->film);
	g_free(k->path);
	g_free(k);
}

static void
download(
	Keep *k
){
	LatticeLrgBackend *self = k->film->self;

	if (!k->film->gone)
	{
		lattice_lrg_set_status(self, "Downloading the video\xe2\x80\xa6");
		lattice_video_download_async(self->app, k->film->url, k->path, NULL, on_downloaded, g_object_ref(self));
	}
	keep_free(k);
}

static void
on_replace(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	(void)self;
	(void)yes;
	download(user_data);
}

/* A file of that name is only replaced after a question. */
static void
on_keep_looked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Keep *k = user_data;
	g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), result, NULL);

	if (k->film->gone || info == NULL)
		download(k);
	else
		lattice_lrg_ask_text(k->film->self, "Replace the file?", k->path, "Replace", on_replace, k, keep_free);
}

static void
quality_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Film *f = form->data;
	g_autoptr(GFile) file = NULL;
	Keep *k;

	if (strcmp(id, "save") != 0 || *value == '\0' || f->gone)
		return;
	k = g_new0(Keep, 1);
	k->film = film_ref(f);
	k->path = lattice_path_expand(value);
	file = g_file_new_for_path(k->path);
	lattice_lrg_close_form(form);
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, NULL, on_keep_looked, k);
}

static void
quality_fill(
	LatticeLrgForm *form
){
	Film *f = form->data;
	GListModel *formats = f->info != NULL ? lattice_video_info_get_formats(f->info) : NULL;
	guint i;

	for (i = 0; formats != NULL && i < g_list_model_get_n_items(formats); i++)
	{
		g_autoptr(LatticeVideoFormat) format = g_list_model_get_item(formats, i);
		g_autofree gchar *id = g_strdup_printf("%u", i);

		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, lattice_video_format_get_label(format), NULL,
		                           format == f->format ? "now" : NULL);
	}
	if (!f->file)
	{
		g_autofree gchar *name = lattice_video_suggest_filename(f->url);
		g_autofree gchar *path = g_strconcat("~/Downloads/", name, NULL);

		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "save", "Keep it as a file",
		                           "yt-dlp downloads it, in the quality of the preferences.", path);
	}
}

static void
quality_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Film *f = form->data;
	/* without GStreamer there is none to choose, only a file to keep */
	g_autoptr(LatticeVideoFormat) format = f->info != NULL
	                                       ? g_list_model_get_item(lattice_video_info_get_formats(f->info), (guint)atoi(id)) : NULL;

#ifdef LATTICE_HAVE_GST
	if (!f->gone && format != NULL && format != f->format)
	{
		gint64 at = f->playback != NULL ? f->playback->position : 0;
		gboolean playing = f->playback != NULL && f->playback->playing;

		g_set_object(&f->format, format);
		if (f->playback != NULL)
			begin(f, at, playing);
	}
#else
	(void)format;
#endif
	lattice_lrg_close_form(form);
}

static const LatticeLrgFormFuncs quality_funcs = { .name = "video-quality", .fill = quality_fill, .set = quality_set, .act = quality_act };

/* ── what a click does ────────────────────────────────────────────────── */

static gboolean
act(
	Film   *f,
	gint    id,
	gfloat  share
){
	LatticeLrgBackend *self = f->self;

	switch (id)
	{
	case LATTICE_LRG_HIT_FILM_PLAY:
		toggle(f);
		return TRUE;
	case LATTICE_LRG_HIT_FILM_STOP:
		stop(f);
		return TRUE;
	case LATTICE_LRG_HIT_FILM_OUTSIDE:
		open_outside(f);
		return TRUE;
	case LATTICE_LRG_HIT_FILM_LARGE:
		if (self->theatre == f)
			lattice_lrg_close_theatre(self);
		else
			lattice_lrg_open_theatre(self, f);
		return TRUE;
	case LATTICE_LRG_HIT_FILM_QUALITY:
	{
		LatticeLrgForm *form = lattice_lrg_open_form(self, &quality_funcs, "This video", film_ref(f), film_unref);

		if (form != NULL)
			form->small = TRUE;
		return TRUE;
	}
#ifdef LATTICE_HAVE_GST
	case LATTICE_LRG_HIT_FILM_SEEK:
		if (f->playback != NULL && f->playback->duration > 0)
			lattice_video_playback_seek(f->playback, (gint64)((gdouble)f->playback->duration * (gdouble)share));
		return TRUE;
	case LATTICE_LRG_HIT_FILM_VOLUME:
		if (f->playback != NULL)
		{
			lattice_video_playback_set_volume(f->playback, (gdouble)share, FALSE);
			(void)lattice_config_set_int(self->config, "media.video.volume", (gint)lroundf(share * 100.0f), NULL);
			lattice_config_save_in_background(self->config);
		}
		return TRUE;
#endif
	default:
		(void)share;
		return FALSE;
	}
}

/* A click on @item's card.  TRUE when the hit was one of a video's. */
gboolean
lattice_lrg_video_clicked(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	const LatticeLrgHit *hit
){
	Film *f = film_of(self, item);

	return f != NULL && act(f, hit->id, hit->width > 0.0f ? CLAMP((self->pointer_x - hit->x) / hit->width, 0.0f, 1.0f) : 0.0f);
}

/* ── as large as the window ───────────────────────────────────────────── */

gboolean
lattice_lrg_theatre_is_open(
	LatticeLrgBackend *self
){
	return self->theatre != NULL;
}

void
lattice_lrg_open_theatre(
	LatticeLrgBackend *self,
	gpointer           film
){
	if (lattice_lrg_is_locked(self))
		return;
	self->theatre = film;
	/* what is typed is for the video now */
	lrg_canvas_set_focused_widget(self->canvas, NULL);
	lattice_lrg_shell_relayout(self);
}

void
lattice_lrg_close_theatre(
	LatticeLrgBackend *self
){
	if (self->theatre == NULL)
		return;
	self->theatre = NULL;
	lattice_lrg_shell_relayout(self);
}

static void
theatre_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	Film *f = self->theatre;
	GrlColor black = lattice_lrg_color((LatticeLrgRgb){ 0, 0, 0 }, 0.94);
	GrlColor white = lattice_lrg_color((LatticeLrgRgb){ 255, 255, 255 }, 1.0);

	if (f == NULL)
		return;
	lrg_paint_list_rect(list, x, y, width, height, 0.0f, &black);
	paint_picture(view, list, f, NULL, x, y + 44.0f, width, MAX(20.0f, height - 44.0f - BAR - 14.0f), 0.0f);
	if (f->title != NULL)
		lattice_lrg_paint_label(self, list, f->title, x + 20.0f, y + 13.0f, width - 80.0f, 15.0f, LRG_FACE_BOLD, &white);
	lattice_lrg_paint_button(view, list, LRG_ICON_CLOSE, NULL, x + width - 44.0f, y + 6.0f, 32.0f, 32.0f, FALSE,
	                         LATTICE_LRG_HIT_FILM_LARGE);
	if (f->playback != NULL)
		paint_bar(view, list, f, x + 20.0f, y + height - BAR - 8.0f, width - 40.0f, &white);
	else if (f->error != NULL)
		lattice_lrg_paint_label(self, list, f->error, x + 20.0f, y + height - BAR + 4.0f, width - 40.0f, 13.0f, LRG_FACE_REGULAR, &white);
}

static gboolean
theatre_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	if (hit != NULL && self->theatre != NULL)
		(void)act(self->theatre, hit->id, hit->width > 0.0f ? CLAMP((lrg_ui_event_get_x(event) - hit->x) / hit->width, 0.0f, 1.0f) : 0.0f);
	/* nothing goes through to the room */
	return self->theatre != NULL || hit != NULL;
}

static const LatticeLrgViewFuncs theatre_funcs = { NULL, NULL, theatre_paint, NULL, NULL, theatre_event };

void
lattice_lrg_video_build(
	LatticeLrgBackend *self
){
	self->video_view = lattice_lrg_view_new(self, &theatre_funcs, NULL, NULL);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->video_view));
	g_object_unref(self->video_view);
	lrg_widget_set_visible(LRG_WIDGET(self->video_view), FALSE);
}

/* Keys while it is large: it takes all of them. */
gboolean
lattice_lrg_video_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	Film *f = self->theatre;
#ifdef LATTICE_HAVE_GST
	LatticeVideoPlayback *pb = f != NULL ? f->playback : NULL;
#endif

	if (f == NULL)
		return FALSE;
	if (strcmp(key, "ESC") == 0 || strcmp(key, "f") == 0 || strcmp(key, "q") == 0 || strcmp(key, "C-g") == 0)
		lattice_lrg_close_theatre(self);
	else if (strcmp(key, "SPC") == 0 || strcmp(key, "k") == 0 || strcmp(key, "RET") == 0)
		toggle(f);
#ifdef LATTICE_HAVE_GST
	else if (pb == NULL)
		return TRUE;
	else if (strcmp(key, "Left") == 0 || strcmp(key, "h") == 0)
		lattice_video_playback_seek(pb, pb->position - 10 * NS);
	else if (strcmp(key, "Right") == 0 || strcmp(key, "l") == 0)
		lattice_video_playback_seek(pb, pb->position + 10 * NS);
	else if (strcmp(key, "Up") == 0)
		lattice_video_playback_set_volume(pb, pb->volume + 0.1, FALSE);
	else if (strcmp(key, "Down") == 0)
		lattice_video_playback_set_volume(pb, pb->volume - 0.1, FALSE);
	else if (strcmp(key, "m") == 0)
		lattice_video_playback_set_volume(pb, pb->volume, !pb->muted);
#endif
	lattice_lrg_wake(self);
	return TRUE;
}

/* For tests and scripted runs: what @item's video is doing. */
gchar *
lattice_lrg_video_describe(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
){
	static const gchar *states[] = { "idle", "loading", "ready", "failed", "none" };
	Film *f = film_of(self, item);

	if (f == NULL)
		return NULL;
	return g_strdup_printf("%s%s%s%s%s", states[f->state], f->playback == NULL ? "" : f->playback->playing ? " playing" : " paused",
	                       f->pixels != NULL ? " picture" : "", f->bytes != NULL ? " bytes" : "", f->poster_came ? " poster" : "");
}

/* For scripted runs: whether some video is "playing", or "paused". */
gboolean
lattice_lrg_video_any(
	LatticeLrgBackend *self,
	const gchar       *what
){
	GHashTableIter iter;
	gpointer value;

	if (self->films == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->films);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		const Film *f = value;

		if (f->playback != NULL && f->playback->playing == (strcmp(what, "playing") == 0))
			return TRUE;
	}
	return FALSE;
}
