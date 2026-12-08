/* lattice-qr.c - QR code module bitmaps (libqrencode, optional)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A QR verification payload (matrix-glib's MatrixQrCode, binary) becomes
 * a square bitmap of modules here, so both frontends draw the same thing:
 * GTK with GtkSnapshot rectangles, the terminal with half blocks.  The
 * encoder is libqrencode (QRENCODE=1, auto-detected at build time); a
 * build without it reports %LATTICE_ERROR_NOT_SUPPORTED and frontends fall
 * back to emoji comparison.  The payload carries a shared secret: the
 * bitmap is wiped when freed and never written anywhere.
 */

#include "lattice.h"
#include "matrix-glib.h"

#include <string.h>

#ifdef LATTICE_HAVE_QRENCODE
#include <qrencode.h>
#endif

/**
 * lattice_qr_is_supported:
 *
 * Returns: whether this build can draw QR codes (libqrencode)
 */
gboolean
lattice_qr_is_supported(void)
{
#ifdef LATTICE_HAVE_QRENCODE
	return TRUE;
#else
	return FALSE;
#endif
}

/**
 * lattice_qr_encode:
 * @data: the payload (at most %LATTICE_QR_MAX_INPUT bytes; binary is fine)
 * @width: (out): the side of the square, in modules
 * @error: return location for a #GError
 *
 * Encodes @data as a QR code (byte mode, error correction level M) and
 * returns its modules row by row, one byte each: 1 for a dark module, 0
 * for a light one.  Draw it with a quiet zone of four light modules on
 * every side.  The returned bytes are wiped when freed.
 *
 * Fails with %LATTICE_ERROR_NOT_SUPPORTED without libqrencode and with
 * %LATTICE_ERROR_INVALID for an empty or oversized payload.
 *
 * Returns: (transfer full): @width x @width module bytes, or %NULL
 */
GBytes *
lattice_qr_encode(
	GBytes  *data,
	guint   *width,
	GError **error
){
	gsize len;

	g_return_val_if_fail(data != NULL, NULL);
	g_return_val_if_fail(width != NULL, NULL);
	*width = 0;
	len = g_bytes_get_size(data);
	if (len == 0 || len > LATTICE_QR_MAX_INPUT)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the QR payload is empty or too long");
		return NULL;
	}
#ifdef LATTICE_HAVE_QRENCODE
	{
		QRcode *code;
		guint8 *modules;
		gsize n;
		gsize i;

		code = QRcode_encodeData((gint)len, g_bytes_get_data(data, NULL), 0, QR_ECLEVEL_M);
		if (code == NULL || code->width <= 0)
		{
			if (code != NULL)
				QRcode_free(code);
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the QR code could not be made");
			return NULL;
		}
		n = (gsize)code->width * (gsize)code->width;
		modules = g_malloc(n);
		/* bit 0 of each libqrencode byte is the module colour */
		for (i = 0; i < n; i++)
			modules[i] = (code->data[i] & 1) ? 1 : 0;
		*width = (guint)code->width;
		/* the encoder's copy carries the same secret */
		matrix_secure_wipe(code->data, n);
		QRcode_free(code);
		return matrix_secure_bytes_new_take(modules, n);
	}
#else
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                    "this build cannot draw QR codes (built without libqrencode)");
	return NULL;
#endif
}
