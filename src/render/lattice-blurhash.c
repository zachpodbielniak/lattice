/* lattice-blurhash.c - BlurHash placeholders for media
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * BlurHash (https://blurha.sh, the algorithm of woltapp/blurhash) packs
 * a few DCT components of an image into a short base-83 string that
 * MSC2448 carries in `info["xyz.amorgan.blurhash"]`.  The decoder turns a
 * hash into RGBA pixels for a placeholder while the real media loads; the
 * encoder makes the hash for an upload.
 *
 * A hash arrives from a stranger, so the decoder trusts nothing: the
 * length must be exactly what the size byte promises, every character
 * must be base-83, the output size is bounded, and no value derived from
 * the hash indexes memory.
 */

#include "lattice.h"

#include <math.h>
#include <string.h>

#define MAX_HASH_LENGTH (4 + 2 * 9 * 9)

static const gchar base83_chars[] =
	"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz#$%*+,-.:;=?@[]^_{|}~";

/* ── base 83 and colour space ────────────────────────────────────────── */

static gint
base83_digit(
	gchar c
){
	const gchar *p;

	if (c == '\0')
		return -1;
	p = strchr(base83_chars, c);
	return (p != NULL) ? (gint)(p - base83_chars) : -1;
}

/* Decodes hash[start, end); the caller has validated the characters. */
static gint
decode83(
	const gchar *hash,
	guint        start,
	guint        end
){
	gint value;
	guint i;

	value = 0;
	for (i = start; i < end; i++)
		value = value * 83 + base83_digit(hash[i]);
	return value;
}

static void
encode83(
	GString *out,
	gint     value,
	guint    length
){
	guint i;

	for (i = 1; i <= length; i++)
	{
		gint digit;
		gint div;
		guint k;

		div = 1;
		for (k = 0; k < length - i; k++)
			div *= 83;
		digit = (value / div) % 83;
		g_string_append_c(out, base83_chars[digit]);
	}
}

static gdouble
srgb_to_linear(
	gint value
){
	gdouble v;

	v = value / 255.0;
	if (v <= 0.04045)
		return v / 12.92;
	return pow((v + 0.055) / 1.055, 2.4);
}

static gint
linear_to_srgb(
	gdouble value
){
	gdouble v;

	v = CLAMP(value, 0.0, 1.0);
	if (v <= 0.0031308)
		return (gint)(v * 12.92 * 255.0 + 0.5);
	return (gint)((1.055 * pow(v, 1.0 / 2.4) - 0.055) * 255.0 + 0.5);
}

static gdouble
sign_pow(
	gdouble value,
	gdouble exp
){
	return copysign(pow(fabs(value), exp), value);
}

/* ── validation ──────────────────────────────────────────────────────── */

/*
 * check_hash:
 *
 * Validates the length (looking no further than the longest possible
 * hash), the alphabet and the component count.
 */
static gboolean
check_hash(
	const gchar  *hash,
	guint        *nx,
	guint        *ny,
	GError      **error
){
	gsize len;
	gsize i;
	gint size_flag;

	if (hash == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "BlurHash is missing");
		return FALSE;
	}
	len = strnlen(hash, MAX_HASH_LENGTH + 1);
	if (len < 6 || len > MAX_HASH_LENGTH)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "BlurHash has a bad length (%" G_GSIZE_FORMAT ")",
		            len);
		return FALSE;
	}
	for (i = 0; i < len; i++)
	{
		if (base83_digit(hash[i]) < 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			            "BlurHash has a character outside base 83 at %" G_GSIZE_FORMAT, i);
			return FALSE;
		}
	}
	size_flag = base83_digit(hash[0]);
	if (size_flag > 80)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "BlurHash has too many components");
		return FALSE;
	}
	*nx = (guint)(size_flag % 9) + 1;
	*ny = (guint)(size_flag / 9) + 1;
	if (len != 4 + 2 * (gsize)(*nx) * (*ny))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "BlurHash length %" G_GSIZE_FORMAT " does not match %ux%u components", len, *nx, *ny);
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_blurhash_is_valid:
 * @hash: (nullable): a BlurHash
 *
 * Returns: %TRUE if @hash is well-formed: base-83 only, 1 to 9 components
 *   each way, and exactly as long as its size character says
 */
gboolean
lattice_blurhash_is_valid(
	const gchar *hash
){
	guint nx;
	guint ny;

	return check_hash(hash, &nx, &ny, NULL);
}

/* ── decode ──────────────────────────────────────────────────────────── */

/**
 * lattice_blurhash_decode:
 * @hash: a BlurHash; untrusted
 * @width: output width, 1 to %LATTICE_BLURHASH_MAX_DECODE_SIZE
 * @height: output height, 1 to %LATTICE_BLURHASH_MAX_DECODE_SIZE
 * @punch: contrast factor, 1.0 for none; values <= 0 mean 1.0
 * @error: return location for a #GError
 *
 * Renders a placeholder.  The pixels are RGBA, 8 bits per channel,
 * alpha 255, rows packed (stride `width * 4`).
 *
 * Returns: (transfer full) (nullable): `width * height * 4` bytes, or
 *   %NULL with %LATTICE_ERROR_INVALID for a malformed hash or a size out
 *   of range
 */
GBytes *
lattice_blurhash_decode(
	const gchar  *hash,
	guint         width,
	guint         height,
	gdouble       punch,
	GError      **error
){
	gdouble colors[81][3];
	gdouble max_value;
	guint nx;
	guint ny;
	guint i;
	guint x;
	guint y;
	guint8 *pixels;
	gdouble *cos_x;
	gdouble *cos_y;

	if (!check_hash(hash, &nx, &ny, error))
		return NULL;
	if (width == 0 || height == 0 || width > LATTICE_BLURHASH_MAX_DECODE_SIZE ||
	    height > LATTICE_BLURHASH_MAX_DECODE_SIZE)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "BlurHash size %ux%u is out of range", width,
		            height);
		return NULL;
	}
	if (!(punch > 0.0) || !isfinite(punch))
		punch = 1.0;

	/* the DC component, then the AC components scaled by the maximum */
	max_value = (decode83(hash, 1, 2) + 1) / 166.0;
	{
		gint dc;

		dc = decode83(hash, 2, 6);
		colors[0][0] = srgb_to_linear(dc >> 16);
		colors[0][1] = srgb_to_linear((dc >> 8) & 255);
		colors[0][2] = srgb_to_linear(dc & 255);
	}
	for (i = 1; i < nx * ny; i++)
	{
		gint value;
		gint qr;
		gint qg;
		gint qb;

		value = decode83(hash, 4 + i * 2, 6 + i * 2);
		qr = value / (19 * 19);
		qg = (value / 19) % 19;
		qb = value % 19;
		colors[i][0] = sign_pow((qr - 9) / 9.0, 2.0) * max_value * punch;
		colors[i][1] = sign_pow((qg - 9) / 9.0, 2.0) * max_value * punch;
		colors[i][2] = sign_pow((qb - 9) / 9.0, 2.0) * max_value * punch;
	}

	/* cosine tables: one per component and coordinate */
	cos_x = g_new(gdouble, (gsize)width * nx);
	cos_y = g_new(gdouble, (gsize)height * ny);
	for (x = 0; x < width; x++)
	{
		for (i = 0; i < nx; i++)
			cos_x[x * nx + i] = cos(G_PI * x * i / width);
	}
	for (y = 0; y < height; y++)
	{
		for (i = 0; i < ny; i++)
			cos_y[y * ny + i] = cos(G_PI * y * i / height);
	}

	pixels = g_malloc((gsize)width * height * 4);
	for (y = 0; y < height; y++)
	{
		for (x = 0; x < width; x++)
		{
			gdouble r;
			gdouble g;
			gdouble b;
			guint j;
			guint8 *px;

			r = 0.0;
			g = 0.0;
			b = 0.0;
			for (j = 0; j < ny; j++)
			{
				for (i = 0; i < nx; i++)
				{
					gdouble basis;
					guint k;

					basis = cos_x[x * nx + i] * cos_y[y * ny + j];
					k = i + j * nx;
					r += colors[k][0] * basis;
					g += colors[k][1] * basis;
					b += colors[k][2] * basis;
				}
			}
			px = pixels + ((gsize)y * width + x) * 4;
			px[0] = (guint8)CLAMP(linear_to_srgb(r), 0, 255);
			px[1] = (guint8)CLAMP(linear_to_srgb(g), 0, 255);
			px[2] = (guint8)CLAMP(linear_to_srgb(b), 0, 255);
			px[3] = 255;
		}
	}
	g_free(cos_x);
	g_free(cos_y);
	return g_bytes_new_take(pixels, (gsize)width * height * 4);
}

/**
 * lattice_blurhash_get_average_color:
 * @hash: (nullable): a BlurHash; untrusted
 * @red: (out) (optional): red, 0 to 255
 * @green: (out) (optional): green, 0 to 255
 * @blue: (out) (optional): blue, 0 to 255
 *
 * The image's average colour (the DC component), for a flat placeholder
 * where a decoded one would be too costly.
 *
 * Returns: %FALSE if @hash is malformed
 */
gboolean
lattice_blurhash_get_average_color(
	const gchar *hash,
	guint8      *red,
	guint8      *green,
	guint8      *blue
){
	guint nx;
	guint ny;
	gint dc;

	if (!check_hash(hash, &nx, &ny, NULL))
		return FALSE;
	dc = decode83(hash, 2, 6);
	if (red != NULL)
		*red = (guint8)((dc >> 16) & 255);
	if (green != NULL)
		*green = (guint8)((dc >> 8) & 255);
	if (blue != NULL)
		*blue = (guint8)(dc & 255);
	return TRUE;
}

/* ── encode ──────────────────────────────────────────────────────────── */

/**
 * lattice_blurhash_encode:
 * @pixels: (array length=length): 8-bit RGB or RGBA pixels
 * @length: size of @pixels in bytes
 * @width: image width, 1 to %LATTICE_BLURHASH_MAX_ENCODE_SIZE
 * @height: image height, 1 to %LATTICE_BLURHASH_MAX_ENCODE_SIZE
 * @rowstride: bytes per row (at least `width * n_channels`)
 * @n_channels: 3 (RGB) or 4 (RGBA; alpha is ignored)
 * @x_components: horizontal components, 1 to 9 (4 is usual)
 * @y_components: vertical components, 1 to 9 (3 is usual)
 * @error: return location for a #GError
 *
 * Computes the BlurHash of an image for an upload's
 * `xyz.amorgan.blurhash`.  Pass a thumbnail: the cost is proportional to
 * pixels times components.
 *
 * Returns: (transfer full) (nullable): the hash, or %NULL with
 *   %LATTICE_ERROR_INVALID when an argument is out of range or @pixels is
 *   too short for the geometry
 */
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
){
	gdouble factors[81][3];
	gdouble *lin;
	gdouble *cos_x;
	gdouble *cos_y;
	gdouble max_value;
	GString *out;
	guint i;
	guint j;
	guint x;
	guint y;

	if (pixels == NULL || width == 0 || height == 0 || width > LATTICE_BLURHASH_MAX_ENCODE_SIZE ||
	    height > LATTICE_BLURHASH_MAX_ENCODE_SIZE || (n_channels != 3 && n_channels != 4) ||
	    x_components < 1 || x_components > 9 || y_components < 1 || y_components > 9 ||
	    rowstride < width * n_channels)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "BlurHash encode: argument out of range");
		return NULL;
	}
	if ((gsize)rowstride * (height - 1) + (gsize)width * n_channels > length)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "BlurHash encode: pixel buffer is shorter than the geometry");
		return NULL;
	}

	/* linear light once per pixel, cosines once per coordinate */
	lin = g_new(gdouble, (gsize)width * height * 3);
	for (y = 0; y < height; y++)
	{
		for (x = 0; x < width; x++)
		{
			const guint8 *px;
			gdouble *l;

			px = pixels + (gsize)y * rowstride + (gsize)x * n_channels;
			l = lin + ((gsize)y * width + x) * 3;
			l[0] = srgb_to_linear(px[0]);
			l[1] = srgb_to_linear(px[1]);
			l[2] = srgb_to_linear(px[2]);
		}
	}
	cos_x = g_new(gdouble, (gsize)width * x_components);
	cos_y = g_new(gdouble, (gsize)height * y_components);
	for (x = 0; x < width; x++)
	{
		for (i = 0; i < x_components; i++)
			cos_x[x * x_components + i] = cos(G_PI * i * x / width);
	}
	for (y = 0; y < height; y++)
	{
		for (j = 0; j < y_components; j++)
			cos_y[y * y_components + j] = cos(G_PI * j * y / height);
	}

	for (j = 0; j < y_components; j++)
	{
		for (i = 0; i < x_components; i++)
		{
			gdouble r;
			gdouble g;
			gdouble b;
			gdouble scale;

			r = 0.0;
			g = 0.0;
			b = 0.0;
			for (y = 0; y < height; y++)
			{
				for (x = 0; x < width; x++)
				{
					gdouble basis;
					const gdouble *l;

					basis = cos_x[x * x_components + i] * cos_y[y * y_components + j];
					l = lin + ((gsize)y * width + x) * 3;
					r += basis * l[0];
					g += basis * l[1];
					b += basis * l[2];
				}
			}
			scale = ((i == 0 && j == 0) ? 1.0 : 2.0) / ((gdouble)width * height);
			factors[j * x_components + i][0] = r * scale;
			factors[j * x_components + i][1] = g * scale;
			factors[j * x_components + i][2] = b * scale;
		}
	}
	g_free(lin);
	g_free(cos_x);
	g_free(cos_y);

	out = g_string_new(NULL);
	encode83(out, (gint)((x_components - 1) + (y_components - 1) * 9), 1);

	/* the AC maximum, quantised */
	if (x_components * y_components > 1)
	{
		gdouble actual;
		gint quantised;

		actual = 0.0;
		for (i = 1; i < x_components * y_components; i++)
		{
			actual = MAX(actual, fabs(factors[i][0]));
			actual = MAX(actual, fabs(factors[i][1]));
			actual = MAX(actual, fabs(factors[i][2]));
		}
		quantised = CLAMP((gint)floor(actual * 166.0 - 0.5), 0, 82);
		max_value = (quantised + 1) / 166.0;
		encode83(out, quantised, 1);
	}
	else
	{
		max_value = 1.0;
		encode83(out, 0, 1);
	}

	/* DC as sRGB 24-bit, then every AC as 19^3 levels */
	encode83(out, (linear_to_srgb(factors[0][0]) << 16) + (linear_to_srgb(factors[0][1]) << 8) +
	              linear_to_srgb(factors[0][2]), 4);
	for (i = 1; i < x_components * y_components; i++)
	{
		gint qr;
		gint qg;
		gint qb;

		qr = CLAMP((gint)floor(sign_pow(factors[i][0] / max_value, 0.5) * 9.0 + 9.5), 0, 18);
		qg = CLAMP((gint)floor(sign_pow(factors[i][1] / max_value, 0.5) * 9.0 + 9.5), 0, 18);
		qb = CLAMP((gint)floor(sign_pow(factors[i][2] / max_value, 0.5) * 9.0 + 9.5), 0, 18);
		encode83(out, qr * 19 * 19 + qg * 19 + qb, 2);
	}
	return g_string_free(out, FALSE);
}
