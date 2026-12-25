/* lattice-qr.c - QR code module bitmaps (libqrencode) and decoding (zbar), both optional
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
#include <sys/stat.h>
#include <glib/gstdio.h>

#ifdef LATTICE_HAVE_QRENCODE
#include <qrencode.h>
#endif

#ifdef LATTICE_HAVE_ZBAR
#include <zbar.h>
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

/* ── decoding (zbar) ─────────────────────────────────────────────────── */

/**
 * lattice_qr_can_decode:
 *
 * Returns: whether this build can read QR codes (zbar); encoded image
 *   files additionally need gdk-pixbuf (lattice_media_can_decode()),
 *   raw grayscale PGM files do not
 */
gboolean
lattice_qr_can_decode(void)
{
#ifdef LATTICE_HAVE_ZBAR
	return TRUE;
#else
	return FALSE;
#endif
}

/*
 * check_payload:
 *
 * A decoded payload is accepted only when it is non-empty and no longer
 * than anything lattice_qr_encode() would make (a verification code is
 * about 100 bytes); the result is a wiped-on-free copy.
 */
static GBytes *
check_payload(
	const guint8  *data,
	gsize          length,
	GError       **error
){
	if (data == NULL || length == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the QR code is empty");
		return NULL;
	}
	if (length > LATTICE_QR_MAX_INPUT)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the QR code holds too much data");
		return NULL;
	}
	return matrix_secure_bytes_new_take(g_memdup2(data, length), length);
}

/**
 * lattice_qr_decode_gray:
 * @pixels: (array length=length): 8-bit grayscale pixels, row by row
 * @length: the size of @pixels in bytes
 * @width: the image width in pixels (1 - %LATTICE_QR_DECODE_MAX_SIDE)
 * @height: the image height in pixels (1 - %LATTICE_QR_DECODE_MAX_SIDE)
 * @stride: bytes from one row to the next (at least @width)
 * @error: return location for a #GError
 *
 * Finds a QR code in a grayscale image (a camera frame, a converted
 * file) and returns its payload exactly as encoded: zbar runs in binary
 * mode with every other symbology off.  The returned bytes, and lattice's
 * working copy of the pixels, are wiped when freed.
 *
 * Fails with %LATTICE_ERROR_NOT_SUPPORTED without zbar,
 * %LATTICE_ERROR_INVALID for impossible geometry, a short buffer or an
 * oversized payload, and %LATTICE_ERROR_NOT_FOUND when the image holds no
 * readable QR code.
 *
 * Returns: (transfer full): the payload bytes, or %NULL
 */
GBytes *
lattice_qr_decode_gray(
	const guint8  *pixels,
	gsize          length,
	guint          width,
	guint          height,
	guint          stride,
	GError       **error
){
	/* geometry first: nothing is copied or scanned before it is bounded */
	if (pixels == NULL || width == 0 || height == 0 || width > LATTICE_QR_DECODE_MAX_SIDE ||
	    height > LATTICE_QR_DECODE_MAX_SIDE || stride < width ||
	    (gsize)stride * (gsize)(height - 1) + (gsize)width > length)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "the image is empty, too large or shorter than its size says");
		return NULL;
	}
#ifdef LATTICE_HAVE_ZBAR
	{
		zbar_image_scanner_t *scanner;
		zbar_image_t *image;
		const zbar_symbol_t *symbol;
		guint8 *copy;
		gsize n;
		guint y;
		GBytes *payload = NULL;

		/* zbar wants packed rows; the copy also keeps the caller's
		 * buffer out of zbar's hands */
		n = (gsize)width * (gsize)height;
		copy = g_malloc(n);
		for (y = 0; y < height; y++)
			memcpy(copy + (gsize)y * width, pixels + (gsize)y * stride, width);

		scanner = zbar_image_scanner_create();
		/* QR only, and binary: the payload is raw bytes, not text */
		zbar_image_scanner_set_config(scanner, ZBAR_NONE, ZBAR_CFG_ENABLE, 0);
		zbar_image_scanner_set_config(scanner, ZBAR_QRCODE, ZBAR_CFG_ENABLE, 1);
		zbar_image_scanner_set_config(scanner, ZBAR_QRCODE, ZBAR_CFG_BINARY, 1);
		image = zbar_image_create();
		zbar_image_set_format(image, zbar_fourcc('Y', '8', '0', '0'));
		zbar_image_set_size(image, width, height);
		zbar_image_set_data(image, copy, n, NULL);

		if (zbar_scan_image(scanner, image) > 0)
		{
			for (symbol = zbar_image_first_symbol(image); symbol != NULL; symbol = zbar_symbol_next(symbol))
			{
				if (zbar_symbol_get_type(symbol) != ZBAR_QRCODE)
					continue;
				payload = check_payload((const guint8 *)zbar_symbol_get_data(symbol),
				                        zbar_symbol_get_data_length(symbol), error);
				break;
			}
		}
		else
			symbol = NULL;
		zbar_image_destroy(image);
		zbar_image_scanner_destroy(scanner);
		matrix_secure_wipe(copy, n);
		g_free(copy);
		if (payload == NULL && symbol == NULL)
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no QR code was found in the image");
		return payload;
	}
#else
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                    "this build cannot read QR codes (built without zbar)");
	return NULL;
#endif
}

/*
 * pgm_token:
 *
 * The next whitespace-separated decimal number of a PGM header, skipping
 * '#' comments; at most 5 digits (65535), so nothing can overflow.
 */
static gboolean
pgm_token(
	const guint8 *data,
	gsize         length,
	gsize        *pos,
	guint        *value
){
	guint v = 0;
	guint digits = 0;

	while (*pos < length)
	{
		if (data[*pos] == '#')
		{
			while (*pos < length && data[*pos] != '\n')
				(*pos)++;
		}
		else if (g_ascii_isspace(data[*pos]))
			(*pos)++;
		else
			break;
	}
	while (*pos < length && g_ascii_isdigit(data[*pos]))
	{
		if (++digits > 5)
			return FALSE;
		v = v * 10 + (guint)(data[*pos] - '0');
		(*pos)++;
	}
	if (digits == 0)
		return FALSE;
	*value = v;
	return TRUE;
}

/*
 * decode_pgm:
 *
 * A binary PGM ("P5", 8-bit): header, one whitespace byte, then width x
 * height samples.  Rescaled to 0-255 when maxval is smaller.
 */
static GBytes *
decode_pgm(
	const guint8  *data,
	gsize          length,
	GError       **error
){
	gsize pos = 2;
	guint width;
	guint height;
	guint maxval;
	gsize n;
	gsize i;
	guint colors;
	guint8 *scaled;
	GBytes *payload;

	if (!pgm_token(data, length, &pos, &width) || !pgm_token(data, length, &pos, &height) ||
	    !pgm_token(data, length, &pos, &maxval) || pos >= length || !g_ascii_isspace(data[pos]))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the PGM header is malformed");
		return NULL;
	}
	pos++;
	if (maxval == 0 || maxval > 255)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "only 8-bit PGM images are read");
		return NULL;
	}
	if (width == 0 || height == 0 || width > LATTICE_QR_DECODE_MAX_SIDE || height > LATTICE_QR_DECODE_MAX_SIDE)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image is empty or too large");
		return NULL;
	}
	/* P6, a camera's frame: three bytes a pixel */
	colors = data[1] == '6' ? 3 : 1;
	n = (gsize)width * (gsize)height;
	if (length - pos < n * colors)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the PGM image is truncated");
		return NULL;
	}
	if (maxval == 255 && colors == 1)
		return lattice_qr_decode_gray(data + pos, n, width, height, width, error);
	scaled = g_malloc(n);
	for (i = 0; i < n; i++)
	{
		const guint8 *px = data + pos + i * colors;
		/* ITU-R BT.601 luma, as below */
		guint lum = colors == 1 ? px[0] : (px[0] * 299u + px[1] * 587u + px[2] * 114u) / 1000u;

		scaled[i] = (guint8)(MIN(lum, maxval) * 255u / maxval);
	}
	payload = lattice_qr_decode_gray(scaled, n, width, height, width, error);
	matrix_secure_wipe(scaled, n);
	g_free(scaled);
	return payload;
}

/**
 * lattice_qr_decode_image:
 * @data: (array length=length): an image file from the user (a photo or
 *   screenshot of the other side's code)
 * @length: the size of @data in bytes (at most
 *   %LATTICE_QR_DECODE_MAX_BYTES)
 * @error: return location for a #GError
 *
 * Reads the QR code in an image file and returns its binary payload, for
 * lattice_verification_session_scan_qr().  A binary PGM ("P5", 8-bit
 * grayscale) is read directly; PNG, JPEG, GIF and WebP go through
 * lattice_media_decode_image() (gdk-pixbuf; the type is sniffed from magic
 * bytes, the size bounded before decoding, decoded at most
 * %LATTICE_QR_DECODE_MAX_SIDE pixels wide), are flattened onto white and
 * converted to grayscale.
 *
 * Fails with %LATTICE_ERROR_NOT_SUPPORTED without zbar (or, for encoded
 * formats, without gdk-pixbuf), %LATTICE_ERROR_INVALID for an empty,
 * oversized, malformed or unknown file and %LATTICE_ERROR_NOT_FOUND when
 * no code can be read.
 *
 * Returns: (transfer full): the payload bytes (wiped when freed), or %NULL
 */
GBytes *
lattice_qr_decode_image(
	const guint8  *data,
	gsize          length,
	GError       **error
){
	g_autoptr(GBytes) encoded = NULL;
	g_autoptr(GBytes) rgba = NULL;
	const guint8 *px;
	guint8 *gray;
	guint width = 0;
	guint height = 0;
	gsize n;
	gsize i;
	GBytes *payload;

	if (data == NULL || length == 0 || length > LATTICE_QR_DECODE_MAX_BYTES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image is empty or too large");
		return NULL;
	}
	if (!lattice_qr_can_decode())
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "this build cannot read QR codes (built without zbar)");
		return NULL;
	}
	if (length >= 3 && data[0] == 'P' && (data[1] == '5' || data[1] == '6') && g_ascii_isspace(data[2]))
		return decode_pgm(data, length, error);

	/* every other format: the bounded display decoder, then luminance */
	encoded = g_bytes_new_static(data, length);
	rgba = lattice_media_decode_image(encoded, LATTICE_QR_DECODE_MAX_SIDE, LATTICE_QR_DECODE_MAX_SIDE,
	                                  &width, &height, error);
	if (rgba == NULL)
		return NULL;
	n = (gsize)width * (gsize)height;
	if (g_bytes_get_size(rgba) < n * 4)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the decoded image is truncated");
		return NULL;
	}
	px = g_bytes_get_data(rgba, NULL);
	gray = g_malloc(n);
	for (i = 0; i < n; i++)
	{
		guint lum;
		guint a;

		/* ITU-R BT.601 luma, composited over white (transparent = light) */
		lum = ((guint)px[i * 4] * 299u + (guint)px[i * 4 + 1] * 587u + (guint)px[i * 4 + 2] * 114u) / 1000u;
		a = px[i * 4 + 3];
		gray[i] = (guint8)((lum * a + 255u * (255u - a)) / 255u);
	}
	payload = lattice_qr_decode_gray(gray, n, width, height, width, error);
	matrix_secure_wipe(gray, n);
	g_free(gray);
	return payload;
}

/**
 * lattice_qr_payload_from_scanner:
 * @symbol_type: (nullable): the symbology a scanner reported (the `type`
 *   field of a GStreamer `zbar` element's "barcode" message)
 * @symbol_bytes: (nullable): the raw symbol data (its `symbol-bytes`
 *   field, present since GStreamer 1.24; the element must run with
 *   `binary=true`)
 * @error: return location for a #GError
 *
 * Checks what a scanner outside liblattice read: it must be a QR code
 * ("QR-Code") and carry a payload of a plausible size.  The text `symbol`
 * field is never used: without binary mode it is a lossy text conversion
 * of the bytes.  Frontends pull the two fields out of the message and
 * hand the result to lattice_verification_session_scan_qr().
 *
 * Fails with %LATTICE_ERROR_INVALID for another symbology, missing bytes
 * or an empty or oversized payload.
 *
 * Returns: (transfer full): a copy of the payload (wiped when freed), or
 *   %NULL
 */
GBytes *
lattice_qr_payload_from_scanner(
	const gchar  *symbol_type,
	GBytes       *symbol_bytes,
	GError      **error
){
	const guint8 *data;
	gsize length;

	if (g_strcmp0(symbol_type, "QR-Code") != 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the scanner did not read a QR code");
		return NULL;
	}
	if (symbol_bytes == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "the scanner reported no raw bytes (it needs binary mode)");
		return NULL;
	}
	data = g_bytes_get_data(symbol_bytes, &length);
	return check_payload(data, length, error);
}

/* ── reading a code off the main loop ───────────────────────────────── */

/* a worker thread: @data is a GBytes (the image) or a path (a file) */
static void
decode_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_autoptr(GBytes) owned = NULL;
	g_autofree gchar *contents = NULL;
	GError *error = NULL;
	GBytes *payload;
	gsize len = 0;

	(void)source;
	(void)cancellable;
	if (g_task_get_source_tag(task) == lattice_qr_decode_file_async)
	{
		GStatBuf st;

		/* bounded before it is read */
		if (g_stat(data, &st) != 0 || !S_ISREG(st.st_mode))
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "No such image file");
			return;
		}
		if (st.st_size <= 0 || st.st_size > LATTICE_QR_DECODE_MAX_BYTES)
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                        "That file is empty or too large for a QR code image");
			return;
		}
		if (!g_file_get_contents(data, &contents, &len, &error))
		{
			g_task_return_error(task, error);
			return;
		}
		payload = lattice_qr_decode_image((const guint8 *)contents, len, &error);
	}
	else
	{
		const guint8 *bytes = g_bytes_get_data(data, &len);

		payload = lattice_qr_decode_image(bytes, len, &error);
	}
	if (payload == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, payload, (GDestroyNotify)g_bytes_unref);
}

/**
 * lattice_qr_decode_image_async:
 * @data: an image file's bytes from the user
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the payload
 * @user_data: data for @callback
 *
 * lattice_qr_decode_image() on a worker thread (decoding and reading the
 * code are CPU work a frontend never does on its UI thread).
 */
void
lattice_qr_decode_image_async(
	GBytes              *data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(data != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_qr_decode_image_async);
	g_task_set_task_data(task, g_bytes_ref(data), (GDestroyNotify)g_bytes_unref);
	g_task_run_in_thread(task, decode_thread);
}

/**
 * lattice_qr_decode_file_async:
 * @path: an image file the user named
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the payload
 * @user_data: data for @callback
 *
 * The file checked (a regular file of at most
 * %LATTICE_QR_DECODE_MAX_BYTES), read and decoded on a worker thread.
 * Besides lattice_qr_decode_image()'s errors: %LATTICE_ERROR_NOT_FOUND for
 * no such file, %LATTICE_ERROR_INVALID for an empty or oversized one.
 */
void
lattice_qr_decode_file_async(
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(path != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_qr_decode_file_async);
	g_task_set_task_data(task, g_strdup(path), g_free);
	g_task_run_in_thread(task, decode_thread);
}

/**
 * lattice_qr_decode_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full): the payload bytes (wiped when freed), or %NULL
 */
GBytes *
lattice_qr_decode_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
