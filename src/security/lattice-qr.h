/* lattice-qr.h - QR code module bitmaps (libqrencode) and decoding (zbar), both optional
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_QR_H
#define LATTICE_QR_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_QR_MAX_INPUT:
 * The longest payload lattice_qr_encode() takes, in bytes (a QR
 * verification payload is about 100).
 */
#define LATTICE_QR_MAX_INPUT (1024)

gboolean
lattice_qr_is_supported(void);

GBytes *
lattice_qr_encode(
	GBytes  *data,
	guint   *width,
	GError **error
);

/**
 * LATTICE_QR_DECODE_MAX_BYTES:
 * The largest image file lattice_qr_decode_image() reads (16 MiB).
 */
#define LATTICE_QR_DECODE_MAX_BYTES (16 * 1024 * 1024)

/**
 * LATTICE_QR_DECODE_MAX_SIDE:
 * The widest or tallest grayscale image the decoder scans, in pixels;
 * encoded images are decoded at (at most) this size, raw grayscale
 * bigger than this is refused.
 */
#define LATTICE_QR_DECODE_MAX_SIDE (4096)

gboolean
lattice_qr_can_decode(void);

GBytes *
lattice_qr_decode_image(
	const guint8  *data,
	gsize          length,
	GError       **error
);

void
lattice_qr_decode_image_async(
	GBytes              *data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_qr_decode_file_async(
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GBytes *
lattice_qr_decode_finish(
	GAsyncResult  *result,
	GError       **error
);

GBytes *
lattice_qr_decode_gray(
	const guint8  *pixels,
	gsize          length,
	guint          width,
	guint          height,
	guint          stride,
	GError       **error
);

GBytes *
lattice_qr_payload_from_scanner(
	const gchar  *symbol_type,
	GBytes       *symbol_bytes,
	GError      **error
);

G_END_DECLS

#endif /* LATTICE_QR_H */
