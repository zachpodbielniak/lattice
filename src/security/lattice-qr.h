/* lattice-qr.h - QR code module bitmaps (libqrencode, optional)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_QR_H
#define LATTICE_QR_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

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

G_END_DECLS

#endif /* LATTICE_QR_H */
