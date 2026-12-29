/* lattice-sticker.h - one sticker or custom emoji
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_STICKER_H
#define LATTICE_STICKER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

/**
 * LATTICE_STICKER_SHORTCODE_MAX:
 *
 * Longest shortcode accepted, in bytes.
 */
#define LATTICE_STICKER_SHORTCODE_MAX (100)

/**
 * LATTICE_STICKER_MAX_DIMENSION:
 *
 * Largest width or height a sticker image may declare; larger images are
 * refused before anything decodes them.
 */
#define LATTICE_STICKER_MAX_DIMENSION (4096)

/**
 * LATTICE_STICKER_RECEIVED_MAX_DIMENSION:
 *
 * The longest side of a picture that lattice_sticker_new_received() takes
 * for a sticker: 512 pixels, the size sticker apps make.
 */
#define LATTICE_STICKER_RECEIVED_MAX_DIMENSION (512)

/**
 * LatticeStickerUsage:
 * @LATTICE_STICKER_USAGE_NONE: no usage (inherit the pack's)
 * @LATTICE_STICKER_USAGE_EMOTICON: inline custom emoji in a message
 * @LATTICE_STICKER_USAGE_STICKER: sent as an `m.sticker` event
 *
 * How an image may be used (MSC2545 `usage`).
 */
typedef enum /*< flags >*/
{
	LATTICE_STICKER_USAGE_NONE     = 0,
	LATTICE_STICKER_USAGE_EMOTICON = 1 << 0,
	LATTICE_STICKER_USAGE_STICKER  = 1 << 1
} LatticeStickerUsage;

GType
lattice_sticker_usage_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_STICKER_USAGE (lattice_sticker_usage_get_type ())

#define LATTICE_TYPE_STICKER (lattice_sticker_get_type ())

G_DECLARE_FINAL_TYPE(LatticeSticker, lattice_sticker, LATTICE, STICKER, GObject)

gchar *
lattice_sticker_suggest_shortcode(
	const gchar *filename
);

gboolean
lattice_sticker_validate_shortcode(
	const gchar  *shortcode,
	GError      **error
);

gboolean
lattice_sticker_validate_mxc_uri(
	const gchar  *uri,
	GError      **error
);

gboolean
lattice_sticker_probe_image_data(
	const guint8  *data,
	gsize          length,
	gchar        **mimetype,
	gint          *width,
	gint          *height,
	GError       **error
);

gboolean
lattice_sticker_probe_image(
	const gchar  *path,
	gint64        max_bytes,
	gchar       **mimetype,
	gint         *width,
	gint         *height,
	gint64       *size,
	GError      **error
);

LatticeSticker *
lattice_sticker_new(
	const gchar  *shortcode,
	GError      **error
);

LatticeSticker *
lattice_sticker_new_received(
	const gchar  *path,
	GBytes       *data,
	GError      **error
);

const gchar *
lattice_sticker_get_shortcode(
	LatticeSticker *self
);

const gchar *
lattice_sticker_get_body(
	LatticeSticker *self
);

void
lattice_sticker_set_body(
	LatticeSticker *self,
	const gchar    *body
);

const gchar *
lattice_sticker_get_path(
	LatticeSticker *self
);

void
lattice_sticker_set_path(
	LatticeSticker *self,
	const gchar    *path
);

const gchar *
lattice_sticker_get_url(
	LatticeSticker *self
);

gboolean
lattice_sticker_set_url(
	LatticeSticker  *self,
	const gchar     *url,
	GError         **error
);

const gchar *
lattice_sticker_get_mimetype(
	LatticeSticker *self
);

gint
lattice_sticker_get_width(
	LatticeSticker *self
);

gint
lattice_sticker_get_height(
	LatticeSticker *self
);

gint64
lattice_sticker_get_size(
	LatticeSticker *self
);

void
lattice_sticker_set_info(
	LatticeSticker *self,
	const gchar    *mimetype,
	gint            width,
	gint            height,
	gint64          size
);

LatticeStickerUsage
lattice_sticker_get_usage(
	LatticeSticker *self
);

void
lattice_sticker_set_usage(
	LatticeSticker      *self,
	LatticeStickerUsage  usage
);

const gchar *
lattice_sticker_get_pack_id(
	LatticeSticker *self
);

G_END_DECLS

#endif /* LATTICE_STICKER_H */
