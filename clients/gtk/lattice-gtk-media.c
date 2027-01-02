/* lattice-gtk-media.c - thumbnails, avatars, the image viewer, downloads and playback
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every byte comes from liblattice: lattice_app_download_media_async()
 * (authenticated media, encrypted attachments decrypted and checked, the
 * demo's generated images) and every image is decoded by
 * lattice_media_decode_image_async() (on a worker thread, never the UI
 * thread) at the size it is drawn, never at a
 * stranger's 20000x20000.  This file only turns RGBA into GdkTextures,
 * keeps a small cache of them and swaps them into the widgets that asked,
 * if those widgets still want them (rows are recycled).
 *
 *   thumbnails  replace the BlurHash placeholder in place; images bigger
 *               than media.auto_download_max_mb wait for a click
 *   animations  GIF, WebP and APNG in the timeline: the original (server
 *               thumbnails are still images) decoded frame by frame by
 *               lattice_media_decode_animation_async() at the size drawn,
 *               played by a LatticeGtkAnimation as ui.gif_autoplay says;
 *               an image that cannot be animated falls back to its first
 *               frame.  Cached apart from the textures, up to
 *               ANIMATION_CACHE_BYTES of decoded frames
 *   avatars     AdwAvatar custom images, 64 px
 *   viewer      a dialog with the image at up to 1600 px (SCALE_DOWN)
 *   download    a save dialog, then the original bytes to the file
 *   playback    audio and video through GtkMediaFile (GStreamer when GTK
 *               has it), from memory
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* Cache entries kept before the cache is emptied (textures are small). */
#define MEDIA_CACHE_MAX (256)

/* Decoded animation frames kept before that cache is emptied (256 MiB):
 * an animation may hold LATTICE_ANIMATION_MAX_BYTES on its own. */
#define ANIMATION_CACHE_BYTES (G_GUINT64_CONSTANT(256) * 1024 * 1024)

typedef struct
{
	LatticeGtkBackend *backend;
	GWeakRef           target;     /* GtkPicture or AdwAvatar */
	gchar             *key;        /* "mxc@WxH" */
	guint              w;
	guint              h;
	gboolean           avatar;
	GtkLabel          *problem;    /* where a picture that cannot be shown says why, or NULL */
} Load;

static void
load_free(
	Load *load
){
	g_weak_ref_clear(&load->target);
	g_free(load->key);
	g_clear_object(&load->problem);
	g_free(load);
}

static gchar *
cache_key(
	const gchar *mxc,
	guint        w,
	guint        h
){
	return g_strdup_printf("%s@%ux%u", mxc, w, h);
}

static GHashTable *
cache(
	LatticeGtkBackend *self
){
	if (self->textures == NULL)
		self->textures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	return self->textures;
}

/* How the picture @target asked for is doing. */
static void
set_load_state(
	GObject             *target,
	LatticeGtkLoadState  state
){
	g_object_set_data(target, "lattice-media-state", GINT_TO_POINTER(state));
}

/**
 * lattice_gtk_media_get_load_state:
 * @widget: a widget a picture was loaded into
 *
 * Returns: whether the picture last asked for is on its way, or failed
 */
LatticeGtkLoadState
lattice_gtk_media_get_load_state(
	GtkWidget *widget
){
	return (LatticeGtkLoadState)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget), "lattice-media-state"));
}

/* Puts @texture into @target if it still asks for @key. */
static void
apply(
	GObject     *target,
	const gchar *key,
	GdkTexture  *texture
){
	if (g_strcmp0(g_object_get_data(target, "lattice-media-key"), key) != 0)
		return;
	set_load_state(target, LATTICE_GTK_LOAD_NONE);
	if (ADW_IS_AVATAR(target))
		adw_avatar_set_custom_image(ADW_AVATAR(target), GDK_PAINTABLE(texture));
	else if (GTK_IS_PICTURE(target))
		gtk_picture_set_paintable(GTK_PICTURE(target), GDK_PAINTABLE(texture));
}

/* The decoded RGBA (from a worker thread) into a texture: no decoding here. */
static GdkTexture *
texture_from_result(
	GAsyncResult  *result,
	GError       **error
){
	g_autoptr(GBytes) rgba = NULL;
	guint width = 0;
	guint height = 0;

	rgba = lattice_media_decode_image_finish(result, &width, &height, error);
	if (rgba == NULL)
		return NULL;
	return gdk_memory_texture_new((gint)width, (gint)height, GDK_MEMORY_R8G8B8A8, rgba, (gsize)width * 4);
}

/* The picture did not arrive: its widget may ask again. */
static void
load_failed(
	Load   *load,
	GError *error
){
	g_autoptr(GObject) target = g_weak_ref_get(&load->target);

	if (error != NULL)
		g_debug("media %s: %s", load->avatar ? "avatar" : "thumbnail", error->message);
	if (target == NULL || g_strcmp0(g_object_get_data(target, "lattice-media-key"), load->key) != 0)
		return;
	set_load_state(target, LATTICE_GTK_LOAD_FAILED);
	if (load->avatar)
		lattice_gtk_accounts_avatar_failed(load->backend, GTK_WIDGET(target));
}

static void on_decoded(GObject *source, GAsyncResult *result, gpointer user_data);

/* the bytes are in: decoded on a worker thread, never the UI thread */
static void
on_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Load *load = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes == NULL)
	{
		load_failed(load, error);
		load_free(load);
		return;
	}
	lattice_media_decode_image_async(bytes, load->w, load->h, NULL, on_decoded, load);
}

static void
on_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Load *load;
	g_autoptr(GError) error = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GObject) target = NULL;

	(void)source;
	load = user_data;
	texture = texture_from_result(result, &error);
	target = g_weak_ref_get(&load->target);
	if (texture != NULL)
	{
		if (g_hash_table_size(cache(load->backend)) >= MEDIA_CACHE_MAX)
			g_hash_table_remove_all(cache(load->backend));
		g_hash_table_replace(cache(load->backend), g_strdup(load->key), g_object_ref(texture));
		if (target != NULL)
			apply(target, load->key, texture);
	}
	else
	{
		/* it arrived, but there is nothing to draw: say so, or the box
		 * looks like one that is still on its way */
		if (load->problem != NULL && error != NULL)
		{
			g_autofree gchar *line = g_strdup_printf("Cannot show it: %s", error->message);

			gtk_label_set_text(load->problem, line);
			gtk_widget_set_visible(GTK_WIDGET(load->problem), TRUE);
		}
		load_failed(load, error);
	}
	load_free(load);
}

/* Fetches @mxc at @w x @h into @target (cached), replacing what it shows:
 * the server's thumbnail, or the @original of a type servers make none of. */
static void
load_into(
	LatticeGtkBackend *self,
	GObject           *target,
	const gchar       *mxc,
	guint              w,
	guint              h,
	gboolean           avatar,
	gboolean           original,
	GtkLabel          *problem
){
	g_autofree gchar *key = NULL;
	GdkTexture *cached;
	Load *load;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || self->app == NULL)
		return;
	key = cache_key(mxc, w, h);
	g_object_set_data_full(target, "lattice-media-key", g_strdup(key), g_free);
	cached = g_hash_table_lookup(cache(self), key);
	if (cached != NULL)
	{
		apply(target, key, cached);
		return;
	}
	load = g_new0(Load, 1);
	load->backend = self;
	g_weak_ref_init(&load->target, target);
	load->key = g_steal_pointer(&key);
	load->w = w;
	load->h = h;
	load->avatar = avatar;
	load->problem = problem != NULL ? g_object_ref(problem) : NULL;
	set_load_state(target, LATTICE_GTK_LOAD_RUNNING);
	lattice_app_download_media_async(self->app, mxc, original ? 0 : w, original ? 0 : h, NULL, on_downloaded, load);
}

/* ── animated images ─────────────────────────────────────────────────── */

/**
 * lattice_gtk_media_gif_autoplay:
 * @self: the backend
 *
 * Returns: how the timeline plays animated images now: ui.gif_autoplay
 *   as lattice_media_gif_autoplay_effective() reads it, with the desktop's
 *   `gtk-enable-animations`
 */
LatticeGifAutoplay
lattice_gtk_media_gif_autoplay(
	LatticeGtkBackend *self
){
	gboolean desktop;

	desktop = TRUE;
	g_object_get(gtk_settings_get_default(), "gtk-enable-animations", &desktop, NULL);
	return lattice_media_gif_autoplay_effective(lattice_app_get_config(self->app), desktop);
}

static GHashTable *
animation_cache(
	LatticeGtkBackend *self
){
	if (self->animations == NULL)
		self->animations = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	return self->animations;
}

/* An animation on its way into a picture (or the still fallback). */
typedef struct
{
	LatticeGtkBackend  *backend;
	GWeakRef            target;       /* GtkPicture */
	GWeakRef            badge_parent; /* GtkOverlay for click mode, or empty */
	gchar              *key;          /* "mxc@anim@WxH" */
	gchar              *what;
	guint               w;
	guint               h;
	LatticeGifAutoplay  mode;
	GBytes             *bytes;        /* kept for the still fallback */
	guint               shrunk;       /* how often the size was halved to fit the budget */
} AnimLoad;

/* an animation too large at its size is tried at a half and a quarter */
#define ANIMATION_SHRINKS (2)

static void
anim_load_free(
	AnimLoad *load
){
	g_weak_ref_clear(&load->target);
	g_weak_ref_clear(&load->badge_parent);
	g_free(load->key);
	g_free(load->what);
	g_clear_pointer(&load->bytes, g_bytes_unref);
	g_free(load);
}

/* Shows @anim in @target if it still asks for @key, and starts its watch. */
static void
apply_animation(
	GObject             *target,
	const gchar         *key,
	LatticeGtkAnimation *anim,
	LatticeGifAutoplay   mode,
	GtkWidget           *badge_parent,
	const gchar         *what
){
	if (g_strcmp0(g_object_get_data(target, "lattice-media-key"), key) != 0 || !GTK_IS_PICTURE(target))
		return;
	gtk_picture_set_paintable(GTK_PICTURE(target), GDK_PAINTABLE(anim));
	lattice_gtk_animation_watch(GTK_WIDGET(target), anim, mode, badge_parent, what);
}

/* the first frame, when the frames could not be had */
static void
on_still_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AnimLoad *load = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GObject) target = NULL;

	(void)source;
	texture = texture_from_result(result, &error);
	target = g_weak_ref_get(&load->target);
	if (texture != NULL)
	{
		if (g_hash_table_size(cache(load->backend)) >= MEDIA_CACHE_MAX)
			g_hash_table_remove_all(cache(load->backend));
		g_hash_table_replace(cache(load->backend), g_strdup(load->key), g_object_ref(texture));
		if (target != NULL)
			apply(target, load->key, texture);
	}
	else if (error != NULL)
		g_debug("media animation (still): %s", error->message);
	anim_load_free(load);
}

static void
on_animation_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AnimLoad *load = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAnimation) frames = NULL;
	g_autoptr(LatticeGtkAnimation) anim = NULL;
	g_autoptr(GObject) target = NULL;
	g_autoptr(GtkWidget) badge_parent = NULL;
	guint64 bytes;

	(void)source;
	frames = lattice_media_decode_animation_finish(result, &error);
	if (frames == NULL)
	{
		GBytes *data;

		/* over the byte budget at this size (a phone draws at three times
		 * the size): softer, but it moves */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE) && load->shrunk < ANIMATION_SHRINKS)
		{
			load->shrunk++;
			lattice_media_decode_animation_async(load->bytes, MAX(1u, load->w >> load->shrunk),
			                                     MAX(1u, load->h >> load->shrunk), NULL, on_animation_decoded, load);
			return;
		}

		/* too many frames, no glycin, a format only gdk-pixbuf reads:
		 * the first frame, as before */
		g_debug("media animation: %s; showing the first frame", error != NULL ? error->message : "?");
		data = g_steal_pointer(&load->bytes);
		lattice_media_decode_image_async(data, load->w, load->h, NULL, on_still_decoded, load);
		g_bytes_unref(data);
		return;
	}

	/* the cache holds a byte budget, emptied (not trimmed) when full */
	anim = lattice_gtk_animation_new(frames);
	bytes = (guint64)lattice_animation_get_width(frames) * lattice_animation_get_height(frames) * 4 *
	        lattice_animation_get_n_frames(frames);
	if (load->backend->animation_bytes + bytes > ANIMATION_CACHE_BYTES)
	{
		g_hash_table_remove_all(animation_cache(load->backend));
		load->backend->animation_bytes = 0;
	}
	g_hash_table_replace(animation_cache(load->backend), g_strdup(load->key), g_object_ref(anim));
	load->backend->animation_bytes += bytes;

	target = g_weak_ref_get(&load->target);
	badge_parent = g_weak_ref_get(&load->badge_parent);
	if (target != NULL)
		apply_animation(target, load->key, anim, load->mode, badge_parent, load->what);
	anim_load_free(load);
}

/* the original's bytes are in: frames decoded on a worker thread */
static void
on_animation_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AnimLoad *load = user_data;
	g_autoptr(GError) error = NULL;

	load->bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (load->bytes == NULL)
	{
		if (error != NULL)
			g_debug("media animation: %s", error->message);
		anim_load_free(load);
		return;
	}
	lattice_media_decode_animation_async(load->bytes, load->w, load->h, NULL, on_animation_decoded, load);
}

/**
 * lattice_gtk_media_load_animated:
 * @self: the backend
 * @picture: a GtkPicture showing a placeholder
 * @mxc: the media (an image whose type may be animated)
 * @w: the width it is drawn at
 * @h: the height it is drawn at
 * @mode: how it plays (lattice_gtk_media_gif_autoplay(); the viewer
 *   passes LATTICE_GIF_AUTOPLAY_ALWAYS)
 * @badge_parent: (nullable): the GtkOverlay the `click` badge goes on
 * @what: (nullable): its accessible name ("Animated image" when %NULL)
 *
 * The original (a server's thumbnail of a GIF is a still image), decoded
 * frame by frame at @w x @h times the display's scale and played as
 * @mode says; one that cannot be animated shows its first frame.  The
 * caller has already checked media.auto_download_max_mb.
 */
void
lattice_gtk_media_load_animated(
	LatticeGtkBackend  *self,
	GtkWidget          *picture,
	const gchar        *mxc,
	guint               w,
	guint               h,
	LatticeGifAutoplay  mode,
	GtkWidget          *badge_parent,
	const gchar        *what
){
	g_autofree gchar *key = NULL;
	LatticeGtkAnimation *cached;
	GdkTexture *still;
	AnimLoad *load;
	gint scale;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || self->app == NULL)
		return;
	scale = MAX(1, gtk_widget_get_scale_factor(picture));
	w = MAX(1u, w) * (guint)scale;
	h = MAX(1u, h) * (guint)scale;
	key = g_strdup_printf("%s@anim@%ux%u", mxc, w, h);
	g_object_set_data_full(G_OBJECT(picture), "lattice-media-key", g_strdup(key), g_free);

	/* decoded before: an animation, or the still that stood in for one */
	cached = self->animations != NULL ? g_hash_table_lookup(self->animations, key) : NULL;
	if (cached != NULL)
	{
		apply_animation(G_OBJECT(picture), key, cached, mode, badge_parent, what);
		return;
	}
	still = g_hash_table_lookup(cache(self), key);
	if (still != NULL)
	{
		apply(G_OBJECT(picture), key, still);
		return;
	}

	load = g_new0(AnimLoad, 1);
	load->backend = self;
	g_weak_ref_init(&load->target, picture);
	g_weak_ref_init(&load->badge_parent, badge_parent);
	load->key = g_steal_pointer(&key);
	load->what = g_strdup(what);
	load->w = w;
	load->h = h;
	load->mode = mode;
	lattice_app_download_media_async(self->app, mxc, 0, 0, NULL, on_animation_downloaded, load);
}

/**
 * lattice_gtk_media_load_picture:
 * @self: the backend
 * @picture: a GtkPicture showing a placeholder
 * @mxc: the media
 * @w: the width it is drawn at
 * @h: the height it is drawn at
 *
 * Replaces @picture's placeholder with the media once it arrived.
 */
void
lattice_gtk_media_load_picture(
	LatticeGtkBackend *self,
	GtkWidget         *picture,
	const gchar       *mxc,
	guint              w,
	guint              h
){
	/* decoded at twice the size, for HiDPI */
	load_into(self, G_OBJECT(picture), mxc, w * 2, h * 2, FALSE, FALSE, NULL);
}

/**
 * lattice_gtk_media_load_message_picture:
 * @self: the backend
 * @picture: a GtkPicture showing a placeholder
 * @item: an image, sticker or video row
 * @w: the width it is drawn at
 * @h: the height it is drawn at
 * @problem: (nullable): a label over the placeholder, told why when the
 *   picture arrived and cannot be shown
 *
 * lattice_gtk_media_load_picture() for a message: a HEIC photo comes as
 * the original, because homeservers make no thumbnails of those.  The
 * caller has already checked media.auto_download_max_mb.
 */
void
lattice_gtk_media_load_message_picture(
	LatticeGtkBackend   *self,
	GtkWidget           *picture,
	LatticeTimelineItem *item,
	guint                w,
	guint                h,
	GtkLabel            *problem
){
	load_into(self, G_OBJECT(picture), lattice_timeline_item_get_media_mxc(item), w * 2, h * 2, FALSE,
	          lattice_media_is_heic(lattice_timeline_item_get_media_mimetype(item),
	                                lattice_timeline_item_get_media_filename(item)), problem);
}

/* a local file on its way into a picture */
typedef struct
{
	GWeakRef target;
	guint    size;
} FileLoad;

static void
file_load_free(
	FileLoad *load
){
	g_weak_ref_clear(&load->target);
	g_free(load);
}

static void
on_file_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	FileLoad *load = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GtkWidget) target = g_weak_ref_get(&load->target);

	(void)source;
	texture = texture_from_result(result, &error);
	if (texture != NULL && target != NULL)
		gtk_picture_set_paintable(GTK_PICTURE(target), GDK_PAINTABLE(texture));
	file_load_free(load);
}

static void
on_file_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	FileLoad *load = user_data;
	g_autoptr(GBytes) bytes = NULL;

	bytes = g_file_load_bytes_finish(G_FILE(source), result, NULL, NULL);
	if (bytes == NULL)
	{
		file_load_free(load);
		return;
	}
	lattice_media_decode_image_async(bytes, load->size, load->size, NULL, on_file_decoded, load);
}

/**
 * lattice_gtk_media_load_file_picture:
 * @picture: a GtkPicture
 * @path: a local image (a sticker pack's)
 * @size: the largest side it is decoded at
 *
 * Read and decoded off the UI thread (bounded like any image), then shown
 * if @picture is still there.
 */
void
lattice_gtk_media_load_file_picture(
	GtkWidget   *picture,
	const gchar *path,
	guint        size
){
	g_autoptr(GFile) file = g_file_new_for_path(path);
	FileLoad *load;

	load = g_new0(FileLoad, 1);
	g_weak_ref_init(&load->target, picture);
	load->size = size;
	g_file_load_bytes_async(file, NULL, on_file_read, load);
}

/**
 * lattice_gtk_media_load_avatar:
 * @self: the backend
 * @avatar: an AdwAvatar (initials until the image arrives)
 * @mxc: (nullable): the avatar, or %NULL
 *
 * Shows the avatar image when there is one (`ui.show_avatars` is the
 * caller's to check).
 */
void
lattice_gtk_media_load_avatar(
	LatticeGtkBackend *self,
	GtkWidget         *avatar,
	const gchar       *mxc
){
	load_into(self, G_OBJECT(avatar), mxc, 96, 96, TRUE, FALSE, NULL);
}

/**
 * lattice_gtk_media_auto_ok:
 * @self: the backend
 * @size: the media's size in bytes (0 when unknown)
 *
 * Returns: whether `media.auto_download_max_mb` lets it load by itself
 */
gboolean
lattice_gtk_media_auto_ok(
	LatticeGtkBackend *self,
	guint64            size
){
	gint64 max;

	max = lattice_config_get_int(lattice_app_get_config(self->app), "media.auto_download_max_mb");
	if (max <= 0)
		return FALSE;
	return size <= (guint64)max * 1024 * 1024;
}

/* ── the viewer ──────────────────────────────────────────────────────── */

/* An original on its way to the viewer. */
typedef struct
{
	GWeakRef  target;
	gboolean  animate;
	GBytes   *bytes;   /* kept while frames are tried, for the still fallback */
	void    (*done)(GtkWidget *picture, gpointer data);
	void    (*failed)(GtkWidget *picture, gboolean arrived, const gchar *why, gpointer data);
	gpointer  data;
} Original;

static void
original_free(
	Original *load
){
	g_weak_ref_clear(&load->target);
	g_clear_pointer(&load->bytes, g_bytes_unref);
	g_free(load);
}

static void
on_original_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Original *load = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GtkWidget) target = g_weak_ref_get(&load->target);

	(void)source;
	texture = texture_from_result(result, &error);
	if (texture != NULL && target != NULL)
	{
		gtk_picture_set_paintable(GTK_PICTURE(target), GDK_PAINTABLE(texture));
		if (load->done != NULL)
			load->done(target, load->data);
	}
	else if (error != NULL)
	{
		g_debug("media original: %s", error->message);
		if (target != NULL && load->failed != NULL)
			load->failed(target, TRUE, error->message, load->data);
	}
	original_free(load);
}

/* the viewer's frames: it always plays (the user opened it) */
static void
on_original_animation(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Original *load = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAnimation) frames = NULL;
	g_autoptr(LatticeGtkAnimation) anim = NULL;
	g_autoptr(GtkWidget) target = NULL;

	(void)source;
	frames = lattice_media_decode_animation_finish(result, &error);
	if (frames == NULL)
	{
		GBytes *data = g_steal_pointer(&load->bytes);

		g_debug("media original animation: %s; showing the first frame", error != NULL ? error->message : "?");
		lattice_media_decode_image_async(data, LATTICE_GTK_VIEWER_MAX_PX, LATTICE_GTK_VIEWER_MAX_PX, NULL,
		                                 on_original_decoded, load);
		g_bytes_unref(data);
		return;
	}
	target = g_weak_ref_get(&load->target);
	if (target != NULL)
	{
		anim = lattice_gtk_animation_new(frames);
		gtk_picture_set_paintable(GTK_PICTURE(target), GDK_PAINTABLE(anim));
		lattice_gtk_animation_watch(target, anim, LATTICE_GIF_AUTOPLAY_ALWAYS, NULL, "Animated image");
		if (load->done != NULL)
			load->done(target, load->data);
	}
	original_free(load);
}

/* the original's bytes are in: decoded on a worker thread */
static void
on_original(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Original *load = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes == NULL)
	{
		g_autoptr(GtkWidget) target = g_weak_ref_get(&load->target);

		if (error != NULL)
			g_debug("media original: %s", error->message);
		if (target != NULL && load->failed != NULL)
			load->failed(target, FALSE, error != NULL ? error->message : "it could not be downloaded", load->data);
		original_free(load);
		return;
	}
	if (load->animate)
	{
		load->bytes = g_bytes_ref(bytes);
		lattice_media_decode_animation_async(bytes, LATTICE_GTK_VIEWER_MAX_PX, LATTICE_GTK_VIEWER_MAX_PX, NULL,
		                                     on_original_animation, load);
		return;
	}
	lattice_media_decode_image_async(bytes, LATTICE_GTK_VIEWER_MAX_PX, LATTICE_GTK_VIEWER_MAX_PX, NULL,
	                                 on_original_decoded, load);
}

/**
 * lattice_gtk_media_can_animate:
 * @self: the backend
 * @room_id: (nullable): the room an image is shown in
 *
 * lattice_app_can_animate_in_room(), for the frontend's files.
 */
gboolean
lattice_gtk_media_can_animate(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	return lattice_app_can_animate_in_room(self->app, room_id);
}

/**
 * lattice_gtk_media_load_original:
 * @self: the backend
 * @picture: a GtkPicture
 * @mxc: the media
 * @animate: whether to try its frames first (any image: a still one is one
 *   frame); an animation plays whatever ui.gif_autoplay says: the viewer
 *   was opened on purpose
 * @done: (nullable) (scope async): called once the image is shown
 * @failed: (nullable) (scope async): called instead, with whether it
 *   arrived at all and why it cannot be shown
 * @data: for @done and @failed
 *
 * The original image (not a server thumbnail), decoded at most
 * LATTICE_GTK_VIEWER_MAX_PX on a side, for the viewer, where it is
 * zoomed.  Not cached: one is large, and the viewer is closed soon.
 */
void
lattice_gtk_media_load_original(
	LatticeGtkBackend *self,
	GtkWidget         *picture,
	const gchar       *mxc,
	gboolean           animate,
	void             (*done)(GtkWidget *picture, gpointer data),
	void             (*failed)(GtkWidget *picture, gboolean arrived, const gchar *why, gpointer data),
	gpointer           data
){
	Original *load;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || self->app == NULL)
		return;
	load = g_new0(Original, 1);
	g_weak_ref_init(&load->target, picture);
	load->animate = animate;
	load->done = done;
	load->failed = failed;
	load->data = data;
	lattice_app_download_media_async(self->app, mxc, 0, 0, NULL, on_original, load);
}

/* ── copying an image ────────────────────────────────────────────────── */

static void
on_copy_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GdkTexture) texture = NULL;

	(void)source;
	texture = texture_from_result(result, &error);
	if (texture == NULL)
	{
		g_autofree gchar *line = g_strdup_printf("Could not copy the image: %s",
		                                         error != NULL ? error->message : "it could not be read");

		lattice_gtk_toast(self, line);
		return;
	}
	lattice_gtk_media_copy_texture(self, texture);
}

static void
on_copy_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes == NULL)
	{
		g_autofree gchar *line = g_strdup_printf("Could not copy the image: %s",
		                                         error != NULL ? error->message : "it could not be downloaded");

		lattice_gtk_toast(self, line);
		return;
	}
	lattice_media_decode_image_async(bytes, LATTICE_GTK_VIEWER_MAX_PX, LATTICE_GTK_VIEWER_MAX_PX, NULL,
	                                 on_copy_decoded, self);
}

/**
 * lattice_gtk_media_copy_texture:
 * @self: the backend
 * @texture: an image
 *
 * Puts @texture on the clipboard (other programs paste it as PNG).
 */
void
lattice_gtk_media_copy_texture(
	LatticeGtkBackend *self,
	GdkTexture        *texture
){
	GdkClipboard *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(self->window));

	gdk_clipboard_set_texture(clipboard, texture);
	lattice_gtk_toast(self, "Image copied");
}

/**
 * lattice_gtk_media_copy_image:
 * @self: the backend
 * @mxc: an image's media
 *
 * Copies the original image (downloaded and decrypted, decoded on a
 * worker thread, at most LATTICE_GTK_VIEWER_MAX_PX on a side) to the
 * clipboard; a toast says when it is there.
 */
void
lattice_gtk_media_copy_image(
	LatticeGtkBackend *self,
	const gchar       *mxc
){
	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || self->app == NULL)
	{
		lattice_gtk_toast(self, "This image cannot be copied");
		return;
	}
	lattice_gtk_toast(self, "Copying the image\xe2\x80\xa6");
	lattice_app_download_media_async(self->app, mxc, 0, 0, NULL, on_copy_downloaded, self);
}

/* ── saving ──────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;
	gchar             *mxc;
	GFile             *file;     /* where to, once chosen */
} SaveData;

static void
on_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;

	(void)source;
	self = user_data;
	if (!lattice_gtk_file_deliver_finish(result, &error))
		lattice_gtk_toast(self, error->message);
	else
		lattice_gtk_toast(self, "Saved");
}

static void
on_save_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SaveData *save;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	save = user_data;
	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes == NULL)
		lattice_gtk_toast(save->backend, error->message);
	else
		lattice_gtk_file_deliver_async(save->file, bytes, NULL, on_written, save->backend);
	g_clear_object(&save->file);
	g_free(save->mxc);
	g_free(save);
}

static void
on_save_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SaveData *save = user_data;
	g_autoptr(GError) error = NULL;

	(void)source;
	save->file = lattice_gtk_file_save_finish(result, &error);
	if (save->file == NULL)
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_IO))
			lattice_gtk_toast(save->backend, error->message);
		g_free(save->mxc);
		g_free(save);
		return;
	}
	lattice_app_download_media_async(save->backend->app, save->mxc, 0, 0, NULL, on_save_bytes, save);
}

/**
 * lattice_gtk_media_save_mxc:
 * @self: the backend
 * @mxc: the media
 * @filename: (nullable): the suggested name (a stranger's: only its last
 *   path component is used)
 *
 * Asks where to save the original, then downloads it there.
 */
void
lattice_gtk_media_save_mxc(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *filename
){
	SaveData *save;
	g_autofree gchar *name = NULL;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://"))
		return;
	name = lattice_media_suggest_filename(filename, NULL);
	save = g_new0(SaveData, 1);
	save->backend = self;
	save->mxc = g_strdup(mxc);
	lattice_gtk_file_save_async(self, "Save as", name, on_save_chosen, save);
}

/**
 * lattice_gtk_media_save:
 * @self: the backend
 * @item: a media row
 *
 * Asks where to save the original (the message's file name as the
 * suggestion: plain text, a name only), then downloads it there.
 */
void
lattice_gtk_media_save(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
	g_autofree gchar *name = lattice_media_suggest_filename(lattice_timeline_item_get_media_filename(item),
	                                                        lattice_timeline_item_get_media_mimetype(item));

	lattice_gtk_media_save_mxc(self, lattice_timeline_item_get_media_mxc(item), name);
}

static void
on_toast_save(
	AdwToast *toast,
	gpointer  user_data
){
	lattice_gtk_media_save_mxc(user_data, g_object_get_data(G_OBJECT(toast), "lattice-mxc"),
	                           g_object_get_data(G_OBJECT(toast), "lattice-name"));
}

/**
 * lattice_gtk_media_stream_failed:
 * @self: the backend
 * @stream: (nullable): a stream that was to play
 * @mxc: (nullable): the file it plays, which the user can save instead
 * @filename: (nullable): the file's name
 *
 * Tells the user when @stream cannot play.  GTK keeps that to the stream:
 * without this a play button did nothing at all, on Android (whose build
 * has no player) and on a desktop without the codec.
 *
 * Returns: whether it failed
 */
gboolean
lattice_gtk_media_stream_failed(
	LatticeGtkBackend *self,
	GtkMediaStream    *stream,
	const gchar       *mxc,
	const gchar       *filename
){
	const GError *error = stream != NULL ? gtk_media_stream_get_error(stream) : NULL;
	AdwToast *toast;

	if (error == NULL)
		return FALSE;
	toast = lattice_gtk_toast_new(g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)
	                              ? "lattice cannot play this here" : error->message);
	if (mxc != NULL)
	{
		g_object_set_data_full(G_OBJECT(toast), "lattice-mxc", g_strdup(mxc), g_free);
		g_object_set_data_full(G_OBJECT(toast), "lattice-name", g_strdup(filename), g_free);
		adw_toast_set_button_label(toast, "Save");
		g_signal_connect(toast, "button-clicked", G_CALLBACK(on_toast_save), self);
	}
	adw_toast_overlay_add_toast(self->toasts, toast);
	return TRUE;
}

/**
 * lattice_gtk_media_save_clicked:
 * @self: the backend
 * @button: a button carrying "lattice-item"
 *
 * A save button's handler.
 */
void
lattice_gtk_media_save_clicked(
	LatticeGtkBackend *self,
	GtkWidget         *button
){
	LatticeTimelineItem *item = g_object_get_data(G_OBJECT(button), "lattice-item");

	if (item != NULL)
		lattice_gtk_media_save(self, item);
}

/**
 * lattice_gtk_media_clear:
 * @self: the backend
 *
 * Forgets cached textures and animations (account switch, shutdown).
 */
void
lattice_gtk_media_clear(
	LatticeGtkBackend *self
){
	g_clear_pointer(&self->textures, g_hash_table_unref);
	g_clear_pointer(&self->animations, g_hash_table_unref);
	self->animation_bytes = 0;
}
