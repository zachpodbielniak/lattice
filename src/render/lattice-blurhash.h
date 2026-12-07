/* lattice-blurhash.h - BlurHash placeholders for media
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_BLURHASH_H
#define LATTICE_BLURHASH_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_BLURHASH_MAX_DECODE_SIZE:
 *
 * Largest width or height lattice_blurhash_decode() renders.  A
 * placeholder is a blur; decode it small and let the toolkit scale it.
 */
#define LATTICE_BLURHASH_MAX_DECODE_SIZE (512)

/**
 * LATTICE_BLURHASH_MAX_ENCODE_SIZE:
 *
 * Largest width or height lattice_blurhash_encode() accepts.  Encode a
 * thumbnail, not the original image.
 */
#define LATTICE_BLURHASH_MAX_ENCODE_SIZE (1024)

gboolean
lattice_blurhash_is_valid(
	const gchar *hash
);

GBytes *
lattice_blurhash_decode(
	const gchar  *hash,
	guint         width,
	guint         height,
	gdouble       punch,
	GError      **error
);

gboolean
lattice_blurhash_get_average_color(
	const gchar *hash,
	guint8      *red,
	guint8      *green,
	guint8      *blue
);

gchar *
lattice_blurhash_encode(
	const guint8  *pixels,
	gsize          length,
	guint          width,
	guint          height,
	guint          rowstride,
	guint          n_channels,
	guint          x_components,
	guint          y_components,
	GError       **error
);

G_END_DECLS

#endif /* LATTICE_BLURHASH_H */
