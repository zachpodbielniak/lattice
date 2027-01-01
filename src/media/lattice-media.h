/* lattice-media.h - preparing attachments: type sniffing, metadata stripping
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MEDIA_H
#define LATTICE_MEDIA_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_MEDIA_MAX_UPLOAD_BYTES:
 *
 * The largest file lattice reads for an upload (100 MiB, matrix-glib's
 * default upload cap).  Larger files are refused before they are read.
 */
#define LATTICE_MEDIA_MAX_UPLOAD_BYTES (G_GINT64_CONSTANT(100) * 1024 * 1024)

/**
 * LATTICE_MEDIA_COMPRESS_MAX_DIMENSION:
 *
 * With `media.compress_images`, images wider or taller than this many
 * pixels are downscaled to fit before upload.
 */
#define LATTICE_MEDIA_COMPRESS_MAX_DIMENSION (2560)

/**
 * LATTICE_MEDIA_MAX_DIMENSION:
 *
 * The largest width or height lattice_media_probe_image() accepts.
 */
#define LATTICE_MEDIA_MAX_DIMENSION (65535)

gchar *
lattice_media_sniff_mimetype(
	GBytes      *data,
	const gchar *filename
);

gboolean
lattice_media_is_heic(
	const gchar *mimetype,
	const gchar *filename
);

gchar *
lattice_media_suggest_filename(
	const gchar *filename,
	const gchar *mimetype
);

gboolean
lattice_media_probe_image(
	GBytes  *data,
	gchar  **mimetype,
	guint   *width,
	guint   *height,
	GError **error
);

GBytes *
lattice_media_strip_metadata(
	GBytes       *data,
	const gchar  *mimetype,
	gboolean     *changed,
	GError      **error
);

gboolean
lattice_media_has_metadata(
	GBytes      *data,
	const gchar *mimetype
);

gboolean
lattice_media_can_decode(void);

/**
 * LATTICE_MEDIA_MAX_DECODE_BYTES:
 * The largest encoded image lattice_media_decode_image() takes (32 MiB).
 */
#define LATTICE_MEDIA_MAX_DECODE_BYTES (G_GINT64_CONSTANT(32) * 1024 * 1024)

/**
 * LATTICE_MEDIA_MAX_DECODE_PIXELS:
 * The largest source image (width x height) lattice_media_decode_image()
 * decodes at all (64 megapixels); a bigger one is refused before decoding.
 */
#define LATTICE_MEDIA_MAX_DECODE_PIXELS (G_GINT64_CONSTANT(64) * 1000 * 1000)

/**
 * LatticeMediaHeicFunc:
 * @data: a HEIC picture from a stranger
 * @max_width: the widest the result may be, 1 to 4096
 * @max_height: the highest the result may be, 1 to 4096
 * @max_pixels: a larger picture (width x height) is refused before decoding
 * @width: (out): the result's width
 * @height: (out): the result's height
 * @error: return location for a #GError
 *
 * Decodes @data outside this process, the right way up and scaled down to
 * fit.  Called on worker threads, several at a time.
 *
 * Returns: (transfer full) (nullable): @width x @height RGBA pixels, 4 bytes
 *   each and not premultiplied, or %NULL with @error
 *
 * Since: 0.74.0
 */
typedef GBytes *(*LatticeMediaHeicFunc)(GBytes *data, guint max_width, guint max_height, gint64 max_pixels,
                                        guint *width, guint *height, GError **error);

void
lattice_media_set_heic_decoder(
	LatticeMediaHeicFunc func
);

GBytes *
lattice_media_decode_image(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	guint   *width,
	guint   *height,
	GError **error
);

void
lattice_media_decode_image_async(
	GBytes              *data,
	guint                max_width,
	guint                max_height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GBytes *
lattice_media_decode_image_finish(
	GAsyncResult  *result,
	guint         *width,
	guint         *height,
	GError       **error
);

gboolean
lattice_media_check_playable(
	GBytes  *bytes,
	GError **error
);

gboolean
lattice_media_check_upload_size(
	guint64  size,
	guint64  limit,
	GError **error
);

G_END_DECLS

#endif /* LATTICE_MEDIA_H */
