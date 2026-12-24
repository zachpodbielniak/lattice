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
 */

#include "lattice-lrg-private.h"

#include <raylib.h>
#include <string.h>

/* Textures kept at most; an avatar is 36 KiB, a large picture 2 MiB */
#define MAX_TEXTURES (400)

/* How long a picture that did not come is left alone */
#define RETRY_US (30 * G_USEC_PER_SEC)

typedef struct
{
	GrlTexture *texture;   /* NULL while loading, or when it failed */
	guint64     used;
	gint64      retry_at;  /* it failed: when to try again, 0 otherwise */
} LatticeLrgTexture;

typedef struct
{
	LatticeLrgBackend *self;
	gchar             *key;
	guint              size;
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
	if (texture == NULL)
		g_debug("a picture was not uploaded: %s", error != NULL ? error->message : "unknown");
	return texture;
}

/* Drops the textures not drawn for the longest time. */
void
lattice_lrg_media_trim(
	LatticeLrgBackend *self
){
	while (g_hash_table_size(self->textures) > MAX_TEXTURES)
	{
		GHashTableIter iter;
		gpointer key;
		gpointer value;
		gpointer oldest = NULL;
		guint64 used = G_MAXUINT64;

		g_hash_table_iter_init(&iter, self->textures);
		while (g_hash_table_iter_next(&iter, &key, &value))
			if (((LatticeLrgTexture *)value)->used < used)
			{
				used = ((LatticeLrgTexture *)value)->used;
				oldest = key;
			}
		g_hash_table_remove(self->textures, oldest);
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
	if (t != NULL && pixels != NULL && t->texture == NULL)
	{
		t->texture = upload(pixels, w, h);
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

		if (t != NULL && t->texture == NULL)
			t->retry_at = g_get_monotonic_time() + RETRY_US;
		request_free(r);
		return;
	}
	lattice_media_decode_image_async(data, r->size, r->size, r->self->media_cancel, on_decoded, r);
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
	g_autofree gchar *key = NULL;
	LatticeLrgTexture *t;
	Request *r;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || self->textures == NULL || lattice_lrg_is_locked(self))
		return NULL;
	key = g_strdup_printf("%s %u", mxc, size);
	t = g_hash_table_lookup(self->textures, key);
	if (t != NULL)
	{
		t->used = ++self->texture_clock;
		if (t->retry_at == 0 || g_get_monotonic_time() < t->retry_at)
			return t->texture;
		t->retry_at = 0;
	}
	else
	{
		t = g_new0(LatticeLrgTexture, 1);
		t->used = ++self->texture_clock;
		g_hash_table_insert(self->textures, g_strdup(key), t);
		lattice_lrg_media_trim(self);
	}
	r = g_new0(Request, 1);
	r->self = g_object_ref(self);
	r->key = g_steal_pointer(&key);
	r->size = size;
	lattice_app_download_media_async(self->app, mxc, size, size, self->media_cancel, on_downloaded, r);
	return NULL;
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
}
