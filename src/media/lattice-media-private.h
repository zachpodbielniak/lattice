/* lattice-media-private.h - reading and preparing a local file for upload
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MEDIA_PRIVATE_H
#define LATTICE_MEDIA_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-media-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

/*
 * LatticeMediaUpload:
 *
 * A file ready to upload: its bytes (metadata stripped when asked, maybe
 * downscaled), the sniffed type, and for images the dimensions and a
 * BlurHash (when gdk-pixbuf is available).
 */
typedef struct
{
	GBytes   *data;
	gchar    *mimetype;
	gchar    *filename;
	gboolean  is_image;
	guint     width;
	guint     height;
	gchar    *blurhash;
	gboolean  stripped;
	gboolean  compressed;
} LatticeMediaUpload;

G_GNUC_INTERNAL void
lattice_media_upload_free(
	LatticeMediaUpload *upload
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeMediaUpload, lattice_media_upload_free)

G_GNUC_INTERNAL void
lattice_media_prepare_async(
	const gchar         *path,
	gboolean             strip_metadata,
	gboolean             compress_images,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL void
lattice_media_prepare_emoji_async(
	const gchar         *path,
	gboolean             strip_metadata,
	gsize                max_bytes,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL LatticeMediaUpload *
lattice_media_prepare_finish(
	GAsyncResult  *result,
	GError       **error
);

G_GNUC_INTERNAL LatticeMediaUpload *
lattice_media_prepare_sync(
	const gchar   *path,
	gboolean       strip_metadata,
	gboolean       compress_images,
	GCancellable  *cancellable,
	GError       **error
);

#ifdef __ANDROID__
/* lattice-animation.c */
G_GNUC_INTERNAL GBytes *
lattice_media_decode_still_android(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	gint64   max_pixels,
	guint   *width,
	guint   *height,
	GError **error
);
#endif

G_END_DECLS

#endif /* LATTICE_MEDIA_PRIVATE_H */
