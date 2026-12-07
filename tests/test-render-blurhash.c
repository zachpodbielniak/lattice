/* test-render-blurhash.c - BlurHash decode and encode
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The vector is the reference implementation's README example; the
 * expected pixels were computed with an independent transcription of the
 * reference algorithm.
 */

#include <lattice.h>
#include <math.h>
#include <string.h>

#define VECTOR "LEHV6nWB2yk8pyo0adR*.7kCMdnj"

static void
pixel(
	GBytes *bytes,
	guint   width,
	guint   x,
	guint   y,
	guint8  out[4]
){
	const guint8 *data;

	data = g_bytes_get_data(bytes, NULL);
	memcpy(out, data + ((gsize)y * width + x) * 4, 4);
}

static void
test_validity(void)
{
	g_assert_true(lattice_blurhash_is_valid(VECTOR));
	g_assert_true(lattice_blurhash_is_valid("00OZZy"));          /* 1x1 */
	g_assert_false(lattice_blurhash_is_valid(NULL));
	g_assert_false(lattice_blurhash_is_valid(""));
	g_assert_false(lattice_blurhash_is_valid("LEHV6"));         /* too short */
	g_assert_false(lattice_blurhash_is_valid(VECTOR "a"));       /* longer than promised */
	g_assert_false(lattice_blurhash_is_valid("LEHV6nWB2yk8pyo0adR*.7kCMdn"));
	g_assert_false(lattice_blurhash_is_valid("LEHV6nWB2yk8pyo0adR*.7kCMd!j")); /* '!' not base 83 */
	g_assert_false(lattice_blurhash_is_valid("LEHV6nWB2yk8pyo0adR*.7kCMd\xffj"));
	g_assert_false(lattice_blurhash_is_valid("~~~~~~~~~~~~~~~~~~~~~~~~~~~~"));    /* size 82 > 80 */
}

static void
test_decode_vector(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) px = lattice_blurhash_decode(VECTOR, 32, 32, 1.0, &error);
	const guint8 *data;
	gsize len;
	guint64 sum[3] = { 0, 0, 0 };
	guint8 p[4];
	guint8 r;
	guint8 g;
	guint8 b;
	guint i;

	g_assert_no_error(error);
	data = g_bytes_get_data(px, &len);
	g_assert_cmpuint(len, ==, 32 * 32 * 4);
	pixel(px, 32, 0, 0, p);
	g_assert_cmpuint(p[0], ==, 135);
	g_assert_cmpuint(p[1], ==, 164);
	g_assert_cmpuint(p[2], ==, 177);
	g_assert_cmpuint(p[3], ==, 255);
	pixel(px, 32, 16, 16, p);
	g_assert_cmpuint(p[0], ==, 158);
	g_assert_cmpuint(p[1], ==, 125);
	g_assert_cmpuint(p[2], ==, 108);
	pixel(px, 32, 31, 31, p);
	g_assert_cmpuint(p[0], ==, 133);
	g_assert_cmpuint(p[1], ==, 142);
	g_assert_cmpuint(p[2], ==, 147);

	/* the average is close to the DC colour */
	g_assert_true(lattice_blurhash_get_average_color(VECTOR, &r, &g, &b));
	g_assert_cmpuint(r, ==, 151);
	g_assert_cmpuint(g, ==, 150);
	g_assert_cmpuint(b, ==, 149);
	for (i = 0; i < 32 * 32; i++)
	{
		sum[0] += data[i * 4];
		sum[1] += data[i * 4 + 1];
		sum[2] += data[i * 4 + 2];
	}
	g_assert_cmpint(ABS((gint)(sum[0] / 1024) - r), <=, 4);
	g_assert_cmpint(ABS((gint)(sum[1] / 1024) - g), <=, 4);
	g_assert_cmpint(ABS((gint)(sum[2] / 1024) - b), <=, 4);
}

static void
test_decode_invalid(void)
{
	GError *error;
	GBytes *px;

	error = NULL;
	px = lattice_blurhash_decode("not a hash", 32, 32, 1.0, &error);
	g_assert_null(px);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	px = lattice_blurhash_decode(NULL, 32, 32, 1.0, &error);
	g_assert_null(px);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	px = lattice_blurhash_decode(VECTOR, 0, 32, 1.0, &error);
	g_assert_null(px);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	px = lattice_blurhash_decode(VECTOR, LATTICE_BLURHASH_MAX_DECODE_SIZE + 1, 8, 1.0, &error);
	g_assert_null(px);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	g_assert_false(lattice_blurhash_get_average_color("short", NULL, NULL, NULL));

	/* punch <= 0 or NaN is treated as 1 */
	px = lattice_blurhash_decode(VECTOR, 4, 4, -3.0, &error);
	g_assert_no_error(error);
	g_bytes_unref(px);
	px = lattice_blurhash_decode(VECTOR, 4, 4, NAN, &error);
	g_assert_no_error(error);
	g_bytes_unref(px);

	/* every 1..9 x 1..9 shape decodes; the largest output is bounded */
	{
		guint nx;
		guint ny;

		for (ny = 1; ny <= 9; ny++)
		{
			for (nx = 1; nx <= 9; nx++)
			{
				GString *h;
				guint k;

				h = g_string_new(NULL);
				g_string_append_c(h, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz#$%*+,-.:;=?@[]^_{|}~"
				                  [(nx - 1) + (ny - 1) * 9]);
				g_string_append(h, "~~~~~");
				for (k = 1; k < nx * ny; k++)
					g_string_append(h, "~~");
				g_assert_true(lattice_blurhash_is_valid(h->str));
				px = lattice_blurhash_decode(h->str, 8, 8, 1.0, &error);
				g_assert_no_error(error);
				g_bytes_unref(px);
				g_string_free(h, TRUE);
			}
		}
	}
}

static void
test_encode_round_trip(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) px = lattice_blurhash_decode(VECTOR, 32, 32, 1.0, &error);
	g_autofree gchar *hash = NULL;
	g_autofree gchar *flat = NULL;
	guint8 r;
	guint8 g;
	guint8 b;
	guint8 solid[4 * 4 * 3];
	gsize len;
	const guint8 *data;

	data = g_bytes_get_data(px, &len);
	hash = lattice_blurhash_encode(data, len, 32, 32, 32 * 4, 4, 4, 3, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_blurhash_is_valid(hash));
	g_assert_cmpuint(strlen(hash), ==, 28);
	g_assert_cmpint(hash[0], ==, 'L');
	g_assert_true(lattice_blurhash_get_average_color(hash, &r, &g, &b));
	g_assert_cmpint(ABS((gint)r - 151), <=, 4);
	g_assert_cmpint(ABS((gint)g - 150), <=, 4);
	g_assert_cmpint(ABS((gint)b - 149), <=, 4);

	/* a solid colour encodes to its colour with flat AC */
	memset(solid, 0, sizeof solid);
	{
		guint i;

		for (i = 0; i < 16; i++)
		{
			solid[i * 3] = 200;
			solid[i * 3 + 1] = 100;
			solid[i * 3 + 2] = 50;
		}
	}
	flat = lattice_blurhash_encode(solid, sizeof solid, 4, 4, 12, 3, 1, 1, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(strlen(flat), ==, 6);
	g_assert_true(lattice_blurhash_get_average_color(flat, &r, &g, &b));
	g_assert_cmpuint(r, ==, 200);
	g_assert_cmpuint(g, ==, 100);
	g_assert_cmpuint(b, ==, 50);
}

static void
test_encode_invalid(void)
{
	guint8 buf[16 * 16 * 4];
	GError *error;
	gchar *hash;

	memset(buf, 0x80, sizeof buf);
	error = NULL;
	/* buffer shorter than the geometry */
	hash = lattice_blurhash_encode(buf, 100, 16, 16, 64, 4, 4, 3, &error);
	g_assert_null(hash);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* bad channels, components, stride, size */
	g_assert_null(lattice_blurhash_encode(buf, sizeof buf, 16, 16, 64, 2, 4, 3, NULL));
	g_assert_null(lattice_blurhash_encode(buf, sizeof buf, 16, 16, 64, 4, 0, 3, NULL));
	g_assert_null(lattice_blurhash_encode(buf, sizeof buf, 16, 16, 64, 4, 4, 10, NULL));
	g_assert_null(lattice_blurhash_encode(buf, sizeof buf, 16, 16, 10, 4, 4, 3, NULL));
	g_assert_null(lattice_blurhash_encode(buf, sizeof buf, 0, 16, 64, 4, 4, 3, NULL));
	g_assert_null(lattice_blurhash_encode(buf, sizeof buf, LATTICE_BLURHASH_MAX_ENCODE_SIZE + 1, 1,
	                                      64, 4, 4, 3, NULL));
	g_assert_null(lattice_blurhash_encode(NULL, 0, 1, 1, 4, 4, 1, 1, NULL));
	/* a padded stride works */
	hash = lattice_blurhash_encode(buf, sizeof buf, 8, 16, 64, 4, 4, 3, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_blurhash_is_valid(hash));
	g_free(hash);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/blurhash/validity", test_validity);
	g_test_add_func("/blurhash/decode-vector", test_decode_vector);
	g_test_add_func("/blurhash/decode-invalid", test_decode_invalid);
	g_test_add_func("/blurhash/encode-round-trip", test_encode_round_trip);
	g_test_add_func("/blurhash/encode-invalid", test_encode_invalid);
	return g_test_run();
}
