/* lattice-lrg-media.c - pictures as textures
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * liblattice downloads (authenticated media, mxc:// only) and decodes off
 * the main loop, size-bounded; only the upload to the graphics card happens
 * here, one picture a frame at most by nature of the callbacks.  Textures
 * are kept by address and size, the longest unused given back first, and
 * all of them when the app lock closes: a locked client holds no picture.
 *
 * Moving pictures (GIF, WebP, APNG) are the original's frames, decoded by
 * the library within its limits.  One texture each, given the next frame's
 * pixels when it is due.  Painting is what asks for a frame, and only rows
 * on screen are painted, so a picture nobody sees stands still and costs
 * nothing.
 */

#include "lattice-lrg-private.h"

#include <raylib.h>
#include <string.h>

/* Textures kept at most; an avatar is 36 KiB, a large picture 2 MiB, and an
 * original in the viewer up to 23 MiB, so their size counts as well */
#define MAX_TEXTURES      (400)
#define MAX_EMOTES        (2000)  /* custom emoji, 16 KiB each, are counted by themselves */
#define MAX_TEXTURE_BYTES (G_GUINT64_CONSTANT(384) * 1024 * 1024)

/* How long a picture that did not come is left alone */
#define RETRY_US (30 * G_USEC_PER_SEC)

typedef struct
{
	GrlTexture *texture;   /* NULL while loading, or when it failed */
	guint64     bytes;
	guint64     used;
	gint64      retry_at;  /* it failed: when to try again, 0 otherwise */
	gboolean    loading;   /* asked for: stays in the table until the answer */
	gboolean    emote;
} LatticeLrgTexture;

/* Decoded frames kept at most; one animation may hold
 * LATTICE_ANIMATION_MAX_BYTES by itself */
#define MAX_ANIMATION_BYTES (G_GUINT64_CONSTANT(256) * 1024 * 1024)

/* The viewer's picture is decoded at this side at most */
#define VIEWER_SIDE (2400)

typedef struct
{
	LatticeAnimation *frames;   /* NULL while loading, or when it does not move */
	GrlTexture       *texture;
	guint             frame;
	gint64            since;    /* when @frame was shown, 0 while it stands still */
	guint64           used;
	gint64            retry_at; /* it did not come: when to try again, 0 otherwise */
} LatticeLrgAnimation;

typedef struct
{
	LatticeLrgBackend *self;
	gchar             *key;
	guint              size;
	gboolean           original;  /* not a thumbnail of the server's */
} Request;

static void
texture_free(
	gpointer data
){
	LatticeLrgTexture *t = data;

	g_clear_object(&t->texture);
	g_free(t);
}

static void
animation_free(
	gpointer data
){
	LatticeLrgAnimation *a = data;

	g_clear_object(&a->frames);
	g_clear_object(&a->texture);
	g_free(a);
}

static void
request_free(
	Request *r
){
	g_object_unref(r->self);
	g_free(r->key);
	g_free(r);
}

/* Uploads RGBA pixels; NULL without a window. */
static GrlTexture *
upload(
	GBytes *pixels,
	guint   width,
	guint   height
){
	GrlTexture *texture;
	g_autoptr(GError) error = NULL;

	if (!IsWindowReady() || pixels == NULL || width == 0 || height == 0 ||
	    g_bytes_get_size(pixels) < (gsize)width * height * 4)
		return NULL;
	texture = grl_texture_new_from_rgba_mipmaps((gint)width, (gint)height, 1, pixels, &error);
	/* drawn at another size than its own nearly always */
	if (texture != NULL)
		grl_texture_set_filter(texture, GRL_TEXTURE_FILTER_BILINEAR);
	else
		g_debug("a picture was not uploaded: %s", error != NULL ? error->message : "unknown");
	return texture;
}

/*
 * lattice_lrg_media_trim:
 *
 * Drops the textures not drawn for the longest time.  Those on their way
 * stay, so that nothing is asked for twice at once; and custom emoji have a
 * limit of their own, for a room full of them, read in the same order each
 * time, would push out the next one it needs, forever.
 */
void
lattice_lrg_media_trim(
	LatticeLrgBackend *self
){
	for (;;)
	{
		GHashTableIter iter;
		gpointer key;
		gpointer value;
		gpointer oldest[2] = { NULL, NULL };   /* a picture, an emoji */
		guint64 used[2] = { G_MAXUINT64, G_MAXUINT64 };
		guint count[2] = { 0, 0 };
		guint64 bytes = 0;

		g_hash_table_iter_init(&iter, self->textures);
		while (g_hash_table_iter_next(&iter, &key, &value))
		{
			const LatticeLrgTexture *t = value;
			guint kind = t->emote ? 1 : 0;

			if (t->loading)
				continue;
			count[kind]++;
			bytes += t->bytes;
			if (t->used < used[kind])
			{
				used[kind] = t->used;
				oldest[kind] = key;
			}
		}
		if (count[0] + count[1] <= 1)
			return;
		if (count[1] > MAX_EMOTES)
			g_hash_table_remove(self->textures, oldest[1]);
		else if (count[0] > MAX_TEXTURES)
			g_hash_table_remove(self->textures, oldest[0]);
		else if (bytes > MAX_TEXTURE_BYTES)
			g_hash_table_remove(self->textures, used[0] < used[1] ? oldest[0] : oldest[1]);
		else
			return;
	}
}

static void
on_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Request *r = user_data;
	g_autoptr(GBytes) pixels = NULL;
	g_autoptr(GError) error = NULL;
	LatticeLrgTexture *t;
	guint w = 0;
	guint h = 0;

	(void)source;
	pixels = lattice_media_decode_image_finish(result, &w, &h, &error);
	t = r->self->textures != NULL ? g_hash_table_lookup(r->self->textures, r->key) : NULL;
	if (t != NULL)
		t->loading = FALSE;
	if (t != NULL && pixels != NULL && t->texture == NULL)
	{
		t->texture = upload(pixels, w, h);
		t->bytes = (guint64)w * h * 4;
		lattice_lrg_media_trim(r->self);
		/* texts hold their emoji: they are made again with it */
		if (r->size == LATTICE_LRG_EMOTE_PIXELS)
			lattice_lrg_panes_foreach(r->self, lattice_lrg_timeline_redraw);
		lattice_lrg_wake(r->self);
	}
	else if (t != NULL && t->texture == NULL)
		t->retry_at = g_get_monotonic_time() + RETRY_US;
	request_free(r);
}

static void
on_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Request *r = user_data;
	g_autoptr(GBytes) data = NULL;
	g_autoptr(GError) error = NULL;

	data = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (data == NULL || r->self->textures == NULL)
	{
		LatticeLrgTexture *t = r->self->textures != NULL ? g_hash_table_lookup(r->self->textures, r->key) : NULL;

		if (t != NULL)
			t->loading = FALSE;
		if (t != NULL && t->texture == NULL)
			t->retry_at = g_get_monotonic_time() + RETRY_US;
		request_free(r);
		return;
	}
	lattice_media_decode_image_async(data, r->size, r->size, r->self->media_cancel, on_decoded, r);
}

/* A picture, from the server's thumbnail or the original. */
static GrlTexture *
get(
	LatticeLrgBackend *self,
	const gchar       *mxc,
	guint              size,
	gboolean           original,
	gboolean          *failed
){
	g_autofree gchar *key = NULL;
	LatticeLrgTexture *t;
	Request *r;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || self->textures == NULL || lattice_lrg_is_locked(self))
		return NULL;
	key = g_strdup_printf(original ? "%s original %u" : "%s %u", mxc, size);
	t = g_hash_table_lookup(self->textures, key);
	if (t != NULL)
	{
		if (failed != NULL)
			*failed = t->retry_at != 0;
		t->used = ++self->texture_clock;
		if (t->loading || t->retry_at == 0 || g_get_monotonic_time() < t->retry_at)
			return t->texture;
		t->retry_at = 0;
	}
	else
	{
		t = g_new0(LatticeLrgTexture, 1);
		t->used = ++self->texture_clock;
		t->emote = !original && size == LATTICE_LRG_EMOTE_PIXELS;
		g_hash_table_insert(self->textures, g_strdup(key), t);
	}
	t->loading = TRUE;
	r = g_new0(Request, 1);
	r->self = g_object_ref(self);
	r->key = g_steal_pointer(&key);
	r->size = size;
	r->original = original;
	lattice_app_download_media_async(self->app, mxc, original ? 0 : size, original ? 0 : size, self->media_cancel,
	                                 on_downloaded, r);
	return NULL;
}

/*
 * lattice_lrg_media_get:
 *
 * The picture at @mxc, no larger than @size on a side, or NULL while it is
 * on its way.  Asking is what starts it.
 */
GrlTexture *
lattice_lrg_media_get(
	LatticeLrgBackend *self,
	const gchar       *mxc,
	guint              size
){
	return get(self, mxc, size, FALSE, NULL);
}

static void
on_file_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Request *r = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) data = g_file_load_bytes_finish(G_FILE(source), result, NULL, &error);
	LatticeLrgTexture *t = r->self->textures != NULL ? g_hash_table_lookup(r->self->textures, r->key) : NULL;

	if (data != NULL && t != NULL)
	{
		lattice_media_decode_image_async(data, r->size, r->size, r->self->media_cancel, on_decoded, r);
		return;
	}
	if (t != NULL)
		t->retry_at = g_get_monotonic_time() + RETRY_US;
	request_free(r);
}

/* A sticker of a local pack: a file the pack's reader has checked. */
GrlTexture *
lattice_lrg_media_get_file(
	LatticeLrgBackend *self,
	const gchar       *path,
	guint              size
){
	g_autofree gchar *key = NULL;
	g_autoptr(GFile) file = NULL;
	LatticeLrgTexture *t;
	Request *r;

	if (path == NULL || self->textures == NULL || lattice_lrg_is_locked(self))
		return NULL;
	key = g_strdup_printf("file %s %u", path, size);
	t = g_hash_table_lookup(self->textures, key);
	if (t != NULL)
	{
		t->used = ++self->texture_clock;
		return t->texture;
	}
	t = g_new0(LatticeLrgTexture, 1);
	t->used = ++self->texture_clock;
	g_hash_table_insert(self->textures, g_strdup(key), t);
	lattice_lrg_media_trim(self);
	r = g_new0(Request, 1);
	r->self = g_object_ref(self);
	r->key = g_steal_pointer(&key);
	r->size = size;
	file = g_file_new_for_path(path);
	g_file_load_bytes_async(file, self->media_cancel, on_file_read, r);
	return NULL;
}

/* ── moving pictures ──────────────────────────────────────────────────── */

/* Gives back frames not shown for the longest time, but never @keep's. */
static void
trim_animations(
	LatticeLrgBackend   *self,
	LatticeLrgAnimation *keep
){
	for (;;)
	{
		GHashTableIter iter;
		gpointer key;
		gpointer value;
		gpointer oldest = NULL;
		guint64 used = G_MAXUINT64;
		guint64 bytes = 0;

		g_hash_table_iter_init(&iter, self->animations);
		while (g_hash_table_iter_next(&iter, &key, &value))
		{
			LatticeLrgAnimation *a = value;

			if (a->frames == NULL)
				continue;
			bytes += (guint64)lattice_animation_get_width(a->frames) * lattice_animation_get_height(a->frames) * 4 *
			         lattice_animation_get_n_frames(a->frames);
			if (a != keep && a->used < used)
			{
				used = a->used;
				oldest = key;
			}
		}
		if (bytes <= MAX_ANIMATION_BYTES || oldest == NULL)
			return;
		g_hash_table_remove(self->animations, oldest);
	}
}

static void
on_frames(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Request *r = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAnimation) frames = lattice_media_decode_animation_finish(result, &error);
	LatticeLrgAnimation *a = r->self->animations != NULL ? g_hash_table_lookup(r->self->animations, r->key) : NULL;

	(void)source;
	/* one that cannot be animated stays the still picture it is */
	if (frames == NULL)
		g_debug("not animated: %s", error->message);
	else if (a != NULL && a->frames == NULL && lattice_animation_is_animated(frames))
	{
		GBytes *first = lattice_animation_get_frame(frames, 0);

		a->frames = g_steal_pointer(&frames);
		a->texture = upload(first, lattice_animation_get_width(a->frames), lattice_animation_get_height(a->frames));
		trim_animations(r->self, a);
		lattice_lrg_wake(r->self);
	}
	request_free(r);
}

static void
on_animation_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Request *r = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) data = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);

	if (data == NULL || r->self->animations == NULL)
	{
		LatticeLrgAnimation *a = r->self->animations != NULL ? g_hash_table_lookup(r->self->animations, r->key) : NULL;

		if (a != NULL)
			a->retry_at = g_get_monotonic_time() + RETRY_US;
		request_free(r);
		return;
	}
	lattice_media_decode_animation_async(data, r->size, r->size, r->self->media_cancel, on_frames, r);
}

/* The frame of @a to draw now, NULL for one that does not move or is not there yet. */
static GrlTexture *
frame_of(
	LatticeLrgBackend   *self,
	LatticeLrgAnimation *a,
	gboolean             play,
	gboolean            *moves
){
	gint64 now = g_get_monotonic_time();
	guint64 left = 0;
	guint frame;

	a->used = ++self->texture_clock;
	if (a->frames == NULL)
		return NULL;
	*moves = TRUE;
	if (!play)
	{
		a->since = 0;
		return a->texture;
	}
	if (a->since == 0)
		a->since = now;
	frame = lattice_lrg_animation_step(a->frames, a->frame, (guint64)(now - a->since) / 1000, &left);
	if (frame != a->frame)
	{
		GBytes *pixels = lattice_animation_get_frame(a->frames, frame);

		a->frame = frame;
		if (a->texture != NULL && pixels != NULL)
		{
			g_autoptr(GrlRectangle) all = grl_rectangle_new(0.0f, 0.0f, (gfloat)lattice_animation_get_width(a->frames),
			                                                (gfloat)lattice_animation_get_height(a->frames));

			grl_texture_update_rec(a->texture, all, g_bytes_get_data(pixels, NULL));
		}
		a->since = now - ((gint64)lattice_animation_get_delay_ms(a->frames, frame) - (gint64)left) * 1000;
	}
	now += (gint64)left * 1000;
	self->frame_due = self->frame_due == 0 ? now : MIN(self->frame_due, now);
	return a->texture;
}

/*
 * lattice_lrg_media_animate:
 *
 * The frame of a moving picture to draw now, or NULL while it is on its way
 * and for one that does not move (the still picture is drawn then).  With
 * @play the frames go on; @moves says whether there is anything to play.
 */
GrlTexture *
lattice_lrg_media_animate(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *mxc,
	guint              size,
	gboolean           play,
	gboolean          *moves
){
	g_autofree gchar *key = NULL;
	LatticeLrgAnimation *a;

	*moves = FALSE;
	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || self->animations == NULL || lattice_lrg_is_locked(self) ||
	    !lattice_app_can_animate_in_room(self->app, room_id))
		return NULL;
	key = g_strdup_printf("%s %u", mxc, size);
	a = g_hash_table_lookup(self->animations, key);
	if (a == NULL || (a->retry_at != 0 && g_get_monotonic_time() >= a->retry_at))
	{
		Request *r = g_new0(Request, 1);

		if (a == NULL)
		{
			a = g_new0(LatticeLrgAnimation, 1);
			g_hash_table_insert(self->animations, g_strdup(key), a);
		}
		a->retry_at = 0;
		r->self = g_object_ref(self);
		r->key = g_steal_pointer(&key);
		r->size = size;
		lattice_app_download_media_async(self->app, mxc, 0, 0, self->media_cancel, on_animation_downloaded, r);
		return NULL;
	}
	return frame_of(self, a, play, moves);
}

/*
 * lattice_lrg_media_get_original:
 *
 * What the viewer shows: the picture as it was sent, moving when it moves.
 * @failed is set when it could not be loaded.
 */
GrlTexture *
lattice_lrg_media_get_original(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *mxc,
	const gchar       *mime,
	gboolean          *failed
){
	gboolean moves = FALSE;
	GrlTexture *texture = NULL;

	*failed = FALSE;
	/* asked for with a click: it plays whatever ui.gif_autoplay says */
	if (lattice_media_is_animatable_mime(mime))
		texture = lattice_lrg_media_animate(self, room_id, mxc, VIEWER_SIDE, TRUE, &moves);
	return moves && texture != NULL ? texture : get(self, mxc, VIEWER_SIDE, TRUE, failed);
}

/* Whether that picture was asked for already; asks for nothing. */
gboolean
lattice_lrg_media_has(
	LatticeLrgBackend *self,
	const gchar       *mxc,
	guint              size
){
	g_autofree gchar *key = g_strdup_printf("%s %u", mxc != NULL ? mxc : "", size);

	return self->textures != NULL && g_hash_table_contains(self->textures, key);
}

/* A blurhash as a small texture: what a picture shows while it loads. */
GrlTexture *
lattice_lrg_media_blurhash(
	LatticeLrgBackend *self,
	const gchar       *hash
){
	g_autofree gchar *key = NULL;
	LatticeLrgTexture *t;

	if (hash == NULL || *hash == '\0' || self->textures == NULL || lattice_lrg_is_locked(self))
		return NULL;
	key = g_strconcat("blurhash ", hash, NULL);
	t = g_hash_table_lookup(self->textures, key);
	if (t == NULL)
	{
		g_autoptr(GBytes) pixels = lattice_blurhash_decode(hash, 32, 24, 1.0, NULL);

		t = g_new0(LatticeLrgTexture, 1);
		t->texture = upload(pixels, 32, 24);
		if (t->texture != NULL)
			grl_texture_set_filter(t->texture, GRL_TEXTURE_FILTER_BILINEAR);
		g_hash_table_insert(self->textures, g_steal_pointer(&key), t);
	}
	t->used = ++self->texture_clock;
	return t->texture;
}

/* Forgets every picture and stops those on their way. */
void
lattice_lrg_media_clear(
	LatticeLrgBackend *self
){
	if (self->media_cancel != NULL)
		g_cancellable_cancel(self->media_cancel);
	g_clear_object(&self->media_cancel);
	self->media_cancel = g_cancellable_new();
	g_clear_pointer(&self->textures, g_hash_table_unref);
	self->textures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, texture_free);
	g_clear_pointer(&self->animations, g_hash_table_unref);
	self->animations = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, animation_free);
	g_clear_pointer(&self->frames, g_hash_table_unref);
	self->frame_due = 0;
}

/* ── pictures that are somebody else's to fetch ───────────────────────── */

/*
 * lattice_lrg_media_adopt:
 *
 * Decodes @bytes, which the library fetched and checked, to be drawn under
 * @key with lattice_lrg_media_adopted() until it is forgotten.
 */
void
lattice_lrg_media_adopt(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *key,
	GBytes            *bytes,
	guint              size
){
	LatticeLrgTexture *t;
	Request *r;

	if (self->textures == NULL || lattice_lrg_is_locked(self) || g_hash_table_contains(self->textures, key))
		return;
	t = g_new0(LatticeLrgTexture, 1);
	t->used = ++self->texture_clock;
	g_hash_table_insert(self->textures, g_strdup(key), t);
	r = g_new0(Request, 1);
	r->self = g_object_ref(self);
	r->key = g_strdup(key);
	r->size = size;
	lattice_media_decode_image_async(bytes, size, size, self->media_cancel, on_decoded, r);
	if (!lattice_app_can_animate_in_room(self->app, room_id))
		return;
	g_hash_table_insert(self->animations, g_strdup(key), g_new0(LatticeLrgAnimation, 1));
	r = g_new0(Request, 1);
	r->self = g_object_ref(self);
	r->key = g_strdup(key);
	r->size = size;
	lattice_media_decode_animation_async(bytes, size, size, self->media_cancel, on_frames, r);
}

/* What to draw of it now: a frame, or the still picture, or NULL. */
GrlTexture *
lattice_lrg_media_adopted(
	LatticeLrgBackend *self,
	const gchar       *key,
	gboolean           play
){
	LatticeLrgAnimation *a = self->animations != NULL ? g_hash_table_lookup(self->animations, key) : NULL;
	LatticeLrgTexture *t = self->textures != NULL ? g_hash_table_lookup(self->textures, key) : NULL;
	gboolean moves = FALSE;
	GrlTexture *frame = a != NULL ? frame_of(self, a, play, &moves) : NULL;

	if (t != NULL)
		t->used = ++self->texture_clock;
	return moves && frame != NULL ? frame : t != NULL ? t->texture : NULL;
}

/* Gives back everything adopted whose key begins with @prefix. */
void
lattice_lrg_media_forget(
	LatticeLrgBackend *self,
	const gchar       *prefix
){
	GHashTable *tables[] = { self->textures, self->animations };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(tables); i++)
	{
		GHashTableIter iter;
		gpointer key;

		if (tables[i] == NULL)
			continue;
		g_hash_table_iter_init(&iter, tables[i]);
		while (g_hash_table_iter_next(&iter, &key, NULL))
			if (g_str_has_prefix(key, prefix))
				g_hash_table_iter_remove(&iter);
	}
}

/* ── pictures that come one after another ─────────────────────────────── */

typedef struct
{
	GrlTexture *texture;
	GBytes     *shown;      /* what is in it */
	guint       width;
	guint       height;
} Frame;

static void
frame_free(
	gpointer data
){
	Frame *f = data;

	g_clear_object(&f->texture);
	g_clear_pointer(&f->shown, g_bytes_unref);
	g_free(f);
}

/*
 * lattice_lrg_media_frame:
 *
 * The newest picture of a stream (a camera, a shared screen, a video) as a
 * texture, RGBA with @stride bytes a row: the one of the picture before is
 * written over while the size stays.  A picture that is not what it says is
 * not drawn.  Returns: (transfer none) (nullable): NULL without a window.
 */
GrlTexture *
lattice_lrg_media_frame(
	LatticeLrgBackend *self,
	const gchar       *key,
	GBytes            *pixels,
	guint              width,
	guint              height,
	guint              stride
){
	Frame *f;
	g_autoptr(GBytes) packed = NULL;

	if (!lattice_lrg_frame_is_sound(g_bytes_get_size(pixels), width, height, stride, LATTICE_CALL_MAX_FRAME_SIDE) ||
	    lattice_lrg_is_locked(self))
		return NULL;
	if (self->frames == NULL)
		self->frames = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, frame_free);
	f = g_hash_table_lookup(self->frames, key);
	if (f != NULL && f->shown == pixels)
		return f->texture;
	if (!IsWindowReady())
		return NULL;
	if (stride != width * 4 || g_bytes_get_size(pixels) != (gsize)width * height * 4)
	{
		guchar *rows = g_malloc((gsize)width * height * 4);
		const guchar *from = g_bytes_get_data(pixels, NULL);
		guint y;

		for (y = 0; y < height; y++)
			memcpy(rows + (gsize)y * width * 4, from + (gsize)y * stride, (gsize)width * 4);
		packed = g_bytes_new_take(rows, (gsize)width * height * 4);
	}
	else
		packed = g_bytes_ref(pixels);
	if (f != NULL && f->texture != NULL && f->width == width && f->height == height)
	{
		GrlRectangle all;

		all.x = all.y = 0.0f;
		all.width = (gfloat)width;
		all.height = (gfloat)height;
		grl_texture_update_rec(f->texture, &all, g_bytes_get_data(packed, NULL));
	}
	else
	{
		f = g_new0(Frame, 1);
		f->texture = upload(packed, width, height);
		f->width = width;
		f->height = height;
		if (f->texture != NULL)
			grl_texture_set_filter(f->texture, GRL_TEXTURE_FILTER_BILINEAR);
		g_hash_table_insert(self->frames, g_strdup(key), f);
	}
	g_clear_pointer(&f->shown, g_bytes_unref);
	f->shown = g_bytes_ref(pixels);
	return f->texture;
}

static gboolean
begins_with(
	gpointer key,
	gpointer value,
	gpointer prefix
){
	(void)value;
	return g_str_has_prefix(key, prefix);
}

/* Gives back every such picture whose key begins with @prefix. */
void
lattice_lrg_media_frames_clear(
	LatticeLrgBackend *self,
	const gchar       *prefix
){
	if (self->frames != NULL)
		g_hash_table_foreach_remove(self->frames, begins_with, (gpointer)prefix);
}

/* ── onto the clipboard ───────────────────────────────────────────────── */

/* The largest side of a copied picture */
#define COPY_SIDE (4096)

typedef struct
{
	GBytes *pixels;
	guint   width;
	guint   height;
} Encoding;

static void
encoding_free(
	gpointer data
){
	Encoding *e = data;

	g_bytes_unref(e->pixels);
	g_free(e);
}

/* As a PNG, which every program takes; on a worker thread. */
static void
encode(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Encoding *e = data;
	Image image = { 0 };
	guchar *png;
	int size = 0;

	(void)source;
	(void)cancellable;
	/* only read by the encoder */
	image.data = (void *)g_bytes_get_data(e->pixels, NULL);
	image.width = (int)e->width;
	image.height = (int)e->height;
	image.mipmaps = 1;
	image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
	png = ExportImageToMemory(image, ".png", &size);
	if (png == NULL || size <= 0)
	{
		if (png != NULL)
			MemFree(png);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the picture could not be copied");
		return;
	}
	g_task_return_pointer(task, g_bytes_new_with_free_func(png, (gsize)size, (GDestroyNotify)MemFree, png), (GDestroyNotify)g_bytes_unref);
}

static void
on_encoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) png = g_task_propagate_pointer(G_TASK(result), &error);

	(void)source;
	if (self->app == NULL || lattice_lrg_is_locked(self))
		return;
	if (png == NULL)
		lattice_lrg_set_status(self, error->message);
	else if (self->clipboard != NULL && lrg_clipboard_reader_put(self->clipboard, "image/png", png))
		lattice_lrg_set_status(self, "Picture copied");
	else
		lattice_lrg_set_status(self, "Pictures can only be copied on Wayland; save it instead");
}

static void
on_copy_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	guint w = 0;
	guint h = 0;
	g_autoptr(GBytes) pixels = lattice_media_decode_image_finish(result, &w, &h, &error);
	Encoding *e;

	(void)source;
	if (pixels == NULL || w == 0 || h == 0 || g_bytes_get_size(pixels) < (gsize)w * h * 4)
	{
		if (self->app != NULL)
			lattice_lrg_set_status(self, error != NULL ? error->message : "This picture cannot be copied");
		return;
	}
	e = g_new0(Encoding, 1);
	e->pixels = g_steal_pointer(&pixels);
	e->width = w;
	e->height = h;
	task = g_task_new(NULL, NULL, on_encoded, g_object_ref(self));
	g_task_set_task_data(task, e, encoding_free);
	g_task_run_in_thread(task, encode);
}

static void
on_copy_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) data = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);

	if (self->app == NULL)
		return;
	if (data == NULL)
		lattice_lrg_set_status(self, error->message);
	else
		lattice_media_decode_image_async(data, COPY_SIDE, COPY_SIDE, NULL, on_copy_decoded, g_object_ref(self));
}

/*
 * lattice_lrg_media_copy:
 *
 * Puts the original of a picture on the clipboard: fetched, decoded by the
 * library like any picture of a stranger, and written anew, so what is pasted
 * elsewhere is only its pixels.
 */
void
lattice_lrg_media_copy(
	LatticeLrgBackend *self,
	const gchar       *mxc
){
	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || lattice_lrg_is_locked(self))
		return;
	lattice_lrg_set_status(self, "Copying the picture\xe2\x80\xa6");
	lattice_app_download_media_async(self->app, mxc, 0, 0, NULL, on_copy_downloaded, g_object_ref(self));
}
