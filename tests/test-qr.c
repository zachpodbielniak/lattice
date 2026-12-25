/* test-qr.c - QR decoding: round trips through the encoder, and hostile images
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Codes made by lattice_qr_encode() (libqrencode) are drawn into
 * grayscale pixels, wrapped as raw grayscale, PGM and PNG files, and read
 * back with lattice_qr_decode_gray() / lattice_qr_decode_image() (zbar,
 * binary mode): the payload must come back byte for byte, including NUL
 * and high bytes that a text conversion would mangle.  Garbage, truncated,
 * oversized and code-free images are refused with the right error, and
 * the GStreamer `zbar` message helper accepts QR bytes only.
 */

#include <lattice.h>
#include <string.h>

#define MODULE_PX (4)
#define QUIET     (4)

/* A Matrix-shaped binary payload: magic, version, mode, length, then raw bytes. */
static const guint8 binary_payload[] = {
	'M', 'A', 'T', 'R', 'I', 'X', 0x02, 0x00, 0x00, 0x0f,
	'$', 'f', 'l', 'o', 'w', ':', 'e', 'x', 'a', 'm', 'p', 'l', 'e', '.', 'o', 'r', 'g',
	0x00, 0xff, 0xfe, 0x80, 0x81, 0xc3, 0x28, 0xa0, 0xa1, 0xe2, 0x82, 0x28, 0x1b, 0x5b, 0x33, 0x31,
	0x6d, 0x00, 0x00, 0x7f, 0x90, 0x9f, 0xef, 0xbb, 0xbf, 0x01, 0x02, 0x03, 0x04, 0xfd, 0xfc
};

/* Skips (and says why) when this build cannot make or read codes. */
static gboolean
need_codec(void)
{
	if (!lattice_qr_is_supported())
	{
		g_test_skip("built without libqrencode (QRENCODE=0)");
		return FALSE;
	}
	if (!lattice_qr_can_decode())
	{
		g_test_skip("built without zbar (ZBAR=0)");
		return FALSE;
	}
	return TRUE;
}

/*
 * render:
 *
 * lattice_qr_encode() modules as 8-bit grayscale, MODULE_PX pixels per
 * module and a QUIET-module light border; *side gets the image side.
 */
static guint8 *
render(
	GBytes *payload,
	guint  *side
){
	g_autoptr(GBytes) modules = NULL;
	g_autoptr(GError) error = NULL;
	const guint8 *m;
	guint width;
	guint8 *px;
	guint n;
	guint x;
	guint y;

	modules = lattice_qr_encode(payload, &width, &error);
	g_assert_no_error(error);
	g_assert_nonnull(modules);
	m = g_bytes_get_data(modules, NULL);
	n = (width + 2 * QUIET) * MODULE_PX;
	px = g_malloc(n * n);
	memset(px, 255, n * n);
	for (y = 0; y < n; y++)
		for (x = 0; x < n; x++)
		{
			guint mx = x / MODULE_PX;
			guint my = y / MODULE_PX;

			if (mx >= QUIET && my >= QUIET && mx < QUIET + width && my < QUIET + width &&
			    m[(my - QUIET) * width + (mx - QUIET)] != 0)
				px[y * n + x] = 0;
		}
	*side = n;
	return px;
}

/* ── a tiny PNG writer (stored deflate blocks) ───────────────────────── */

static guint32
crc32_update(
	guint32       crc,
	const guint8 *data,
	gsize         len
){
	gsize i;
	gint k;

	crc = ~crc;
	for (i = 0; i < len; i++)
	{
		crc ^= data[i];
		for (k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static void
put_be32(
	GByteArray *out,
	guint32     v
){
	guint8 b[4];

	b[0] = (guint8)(v >> 24);
	b[1] = (guint8)(v >> 16);
	b[2] = (guint8)(v >> 8);
	b[3] = (guint8)v;
	g_byte_array_append(out, b, 4);
}

static void
put_chunk(
	GByteArray   *out,
	const gchar  *type,
	const guint8 *data,
	gsize         len
){
	guint32 crc;

	put_be32(out, (guint32)len);
	g_byte_array_append(out, (const guint8 *)type, 4);
	if (len > 0)
		g_byte_array_append(out, data, (guint)len);
	crc = crc32_update(0, (const guint8 *)type, 4);
	crc = crc32_update(crc, data, len);
	put_be32(out, crc);
}

/* An 8-bit grayscale PNG of @px (n x n), uncompressed. */
static GBytes *
make_png(
	const guint8 *px,
	guint         n
){
	static const guint8 sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	g_autoptr(GByteArray) out = g_byte_array_new();
	g_autoptr(GByteArray) raw = g_byte_array_new();
	g_autoptr(GByteArray) z = g_byte_array_new();
	guint8 ihdr[13];
	guint8 zero = 0;
	guint32 a = 1;
	guint32 b = 0;
	guint y;
	gsize i;
	gsize pos;

	/* filter byte 0 before each row */
	for (y = 0; y < n; y++)
	{
		g_byte_array_append(raw, &zero, 1);
		g_byte_array_append(raw, px + (gsize)y * n, n);
	}
	/* zlib header, stored blocks of up to 65535 bytes, Adler-32 */
	{
		guint8 hdr[2] = { 0x78, 0x01 };

		g_byte_array_append(z, hdr, 2);
	}
	for (pos = 0; pos < raw->len;)
	{
		gsize len = MIN((gsize)65535, raw->len - pos);
		guint8 bh[5];

		bh[0] = (pos + len == raw->len) ? 1 : 0;
		bh[1] = (guint8)(len & 0xff);
		bh[2] = (guint8)(len >> 8);
		bh[3] = (guint8)(~len & 0xff);
		bh[4] = (guint8)((~len >> 8) & 0xff);
		g_byte_array_append(z, bh, 5);
		g_byte_array_append(z, raw->data + pos, (guint)len);
		pos += len;
	}
	for (i = 0; i < raw->len; i++)
	{
		a = (a + raw->data[i]) % 65521u;
		b = (b + a) % 65521u;
	}
	put_be32(z, (b << 16) | a);

	g_byte_array_append(out, sig, 8);
	ihdr[0] = (guint8)(n >> 24);
	ihdr[1] = (guint8)(n >> 16);
	ihdr[2] = (guint8)(n >> 8);
	ihdr[3] = (guint8)n;
	memcpy(ihdr + 4, ihdr, 4);
	ihdr[8] = 8;   /* bit depth */
	ihdr[9] = 0;   /* grayscale */
	ihdr[10] = 0;
	ihdr[11] = 0;
	ihdr[12] = 0;
	put_chunk(out, "IHDR", ihdr, 13);
	put_chunk(out, "IDAT", z->data, z->len);
	put_chunk(out, "IEND", NULL, 0);
	return g_byte_array_free_to_bytes(g_steal_pointer(&out));
}

static GBytes *
make_pgm(
	const guint8 *px,
	guint         n,
	const gchar  *extra_header
){
	g_autoptr(GByteArray) out = g_byte_array_new();
	g_autofree gchar *hdr = NULL;

	hdr = g_strdup_printf("P5\n%s%u %u\n255\n", extra_header != NULL ? extra_header : "", n, n);
	g_byte_array_append(out, (const guint8 *)hdr, (guint)strlen(hdr));
	g_byte_array_append(out, px, n * n);
	return g_byte_array_free_to_bytes(g_steal_pointer(&out));
}

static void
assert_payload(
	GBytes       *got,
	const guint8 *want,
	gsize         want_len
){
	gsize len;
	const guint8 *data;

	g_assert_nonnull(got);
	data = g_bytes_get_data(got, &len);
	g_assert_cmpmem(data, len, want, want_len);
}

/* ── tests ───────────────────────────────────────────────────────────── */

/* Raw grayscale, a binary payload with NUL and high bytes, and a stride. */
static void
test_roundtrip_gray(void)
{
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GBytes) got = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree guint8 *px = NULL;
	g_autofree guint8 *padded = NULL;
	guint n;
	guint y;

	if (!need_codec())
		return;
	payload = g_bytes_new_static(binary_payload, sizeof binary_payload);
	px = render(payload, &n);
	got = lattice_qr_decode_gray(px, (gsize)n * n, n, n, n, &error);
	g_assert_no_error(error);
	assert_payload(got, binary_payload, sizeof binary_payload);
	g_clear_pointer(&got, g_bytes_unref);

	/* rows padded to a wider stride, as camera frames often are */
	padded = g_malloc0((gsize)(n + 13) * n);
	for (y = 0; y < n; y++)
		memcpy(padded + (gsize)y * (n + 13), px + (gsize)y * n, n);
	got = lattice_qr_decode_gray(padded, (gsize)(n + 13) * n, n, n, n + 13, &error);
	g_assert_no_error(error);
	assert_payload(got, binary_payload, sizeof binary_payload);
}

/* Every byte value survives (zbar's text conversion would not). */
static void
test_roundtrip_all_bytes(void)
{
	guint8 all[256];
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GBytes) got = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree guint8 *px = NULL;
	guint n;
	guint i;

	if (!need_codec())
		return;
	for (i = 0; i < 256; i++)
		all[i] = (guint8)(255 - i);
	payload = g_bytes_new_static(all, sizeof all);
	px = render(payload, &n);
	got = lattice_qr_decode_gray(px, (gsize)n * n, n, n, n, &error);
	g_assert_no_error(error);
	assert_payload(got, all, sizeof all);
}

/* Files: PGM (no pixbuf needed), PGM with a comment, PNG (gdk-pixbuf). */
static void
test_roundtrip_files(void)
{
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GBytes) pgm = NULL;
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GBytes) got = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree guint8 *px = NULL;
	const guint8 *d;
	gsize len;
	guint n;

	if (!need_codec())
		return;
	payload = g_bytes_new_static(binary_payload, sizeof binary_payload);
	px = render(payload, &n);

	pgm = make_pgm(px, n, "# a comment line\n");
	d = g_bytes_get_data(pgm, &len);
	got = lattice_qr_decode_image(d, len, &error);
	g_assert_no_error(error);
	assert_payload(got, binary_payload, sizeof binary_payload);
	g_clear_pointer(&got, g_bytes_unref);

	/* a camera's frame: P6, and a truncated one */
	{
		g_autoptr(GByteArray) ppm = g_byte_array_new();
		g_autofree gchar *hdr = g_strdup_printf("P6\n%u %u\n255\n", n, n);
		guint i;

		g_byte_array_append(ppm, (const guint8 *)hdr, (guint)strlen(hdr));
		for (i = 0; i < n * n; i++)
		{
			const guint8 rgb[3] = { px[i], px[i], px[i] };

			g_byte_array_append(ppm, rgb, 3);
		}
		got = lattice_qr_decode_image(ppm->data, ppm->len, &error);
		g_assert_no_error(error);
		assert_payload(got, binary_payload, sizeof binary_payload);
		g_clear_pointer(&got, g_bytes_unref);
		g_assert_null(lattice_qr_decode_image(ppm->data, ppm->len - 1, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}

	png = make_png(px, n);
	d = g_bytes_get_data(png, &len);
	got = lattice_qr_decode_image(d, len, &error);
	if (!lattice_media_can_decode())
	{
		g_assert_null(got);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
		return;
	}
	g_assert_no_error(error);
	assert_payload(got, binary_payload, sizeof binary_payload);
}

/* Hostile and useless images are refused before (or by) decoding. */
static void
test_negative(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) got = NULL;
	g_autofree guint8 *blank = NULL;
	g_autofree guint8 *noise = NULL;
	guint8 garbage[512];
	guint i;
	static const gchar *bad_pgm[] = {
		"P5\n",                        /* no header */
		"P5\n10 10\n",                 /* no maxval */
		"P5\n10 10\n255",              /* no separator */
		"P5\n10 10\n255\nshort",       /* truncated pixels */
		"P5\n0 10\n255\n",             /* zero width */
		"P5\n99999 99999\n255\n",      /* oversized */
		"P5\n5000 10\n255\n",          /* wider than the cap */
		"P5\n10 10\n65535\n",          /* 16-bit */
		"P5\n10 10\n0\n",              /* maxval zero */
		"P5\n1234567 10\n255\n",       /* too many digits */
		"P5\n-3 10\n255\n",            /* not a number */
	};

	if (!lattice_qr_can_decode())
	{
		guint8 one = 0;

		got = lattice_qr_decode_image(&one, 1, &error);
		g_assert_null(got);
		g_test_skip("built without zbar (ZBAR=0)");
		return;
	}

	/* empty and oversized inputs, before any parsing */
	g_assert_null(lattice_qr_decode_image(NULL, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_qr_decode_image(garbage, (gsize)LATTICE_QR_DECODE_MAX_BYTES + 1, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* random bytes: not a known image type */
	for (i = 0; i < sizeof garbage; i++)
		garbage[i] = (guint8)(g_test_rand_int() & 0xff);
	garbage[0] = 0x00;
	g_assert_null(lattice_qr_decode_image(garbage, sizeof garbage, &error));
	g_assert_nonnull(error);
	g_assert_true(error->domain == LATTICE_ERROR);
	g_clear_error(&error);

	/* a PNG signature with nothing behind it */
	memcpy(garbage, "\x89PNG\r\n\x1a\n", 8);
	g_assert_null(lattice_qr_decode_image(garbage, 64, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	/* malformed PGM headers */
	for (i = 0; i < G_N_ELEMENTS(bad_pgm); i++)
	{
		g_assert_null(lattice_qr_decode_image((const guint8 *)bad_pgm[i], strlen(bad_pgm[i]), &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}

	/* impossible geometry for raw frames */
	blank = g_malloc(64 * 64);
	memset(blank, 255, 64 * 64);
	g_assert_null(lattice_qr_decode_gray(blank, 64 * 64, 0, 64, 64, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_qr_decode_gray(blank, 64 * 64, 64, 64, 32, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_qr_decode_gray(blank, 64 * 63, 64, 64, 64, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_qr_decode_gray(blank, 64 * 64, LATTICE_QR_DECODE_MAX_SIDE + 1, 1, LATTICE_QR_DECODE_MAX_SIDE + 1,
	                                     &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* blank and noise: no code to find */
	got = lattice_qr_decode_gray(blank, 64 * 64, 64, 64, 64, &error);
	g_assert_null(got);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	noise = g_malloc(200 * 200);
	for (i = 0; i < 200 * 200; i++)
		noise[i] = (g_test_rand_int() & 1) ? 0 : 255;
	got = lattice_qr_decode_gray(noise, 200 * 200, 200, 200, 200, &error);
	g_assert_null(got);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
}

/* A code holding more than a verification payload ever could is refused. */
static void
test_oversized_payload(void)
{
	guint8 big[LATTICE_QR_MAX_INPUT];
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	/* the scanner helper checks the same bound */
	memset(big, 'A', sizeof big);
	bytes = g_bytes_new(big, sizeof big);
	{
		g_autoptr(GBytes) ok = lattice_qr_payload_from_scanner("QR-Code", bytes, &error);

		g_assert_no_error(error);
		g_assert_nonnull(ok);
	}
	g_clear_pointer(&bytes, g_bytes_unref);
	{
		g_autofree guint8 *bigger = g_malloc0(LATTICE_QR_MAX_INPUT + 1);
		g_autoptr(GBytes) b2 = g_bytes_new(bigger, LATTICE_QR_MAX_INPUT + 1);

		g_assert_null(lattice_qr_payload_from_scanner("QR-Code", b2, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
}

/* The GStreamer `zbar` message helper: QR bytes only. */
static void
test_scanner_message(void)
{
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GBytes) empty = NULL;
	g_autoptr(GBytes) got = NULL;
	g_autoptr(GError) error = NULL;

	bytes = g_bytes_new_static(binary_payload, sizeof binary_payload);
	got = lattice_qr_payload_from_scanner("QR-Code", bytes, &error);
	g_assert_no_error(error);
	assert_payload(got, binary_payload, sizeof binary_payload);
	/* a copy, not the scanner's buffer */
	g_assert_true(g_bytes_get_data(got, NULL) != (gconstpointer)binary_payload);

	g_assert_null(lattice_qr_payload_from_scanner("EAN-13", bytes, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_qr_payload_from_scanner(NULL, bytes, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_qr_payload_from_scanner("QR-Code", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	empty = g_bytes_new_static("", 0);
	g_assert_null(lattice_qr_payload_from_scanner("QR-Code", empty, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
}

typedef struct
{
	gboolean  done;
	GBytes   *payload;
	GError   *error;
} DecodeWait;

static void
on_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	DecodeWait *w = user_data;

	(void)source;
	w->payload = lattice_qr_decode_finish(result, &w->error);
	w->done = TRUE;
}

static void
decode_wait(
	DecodeWait *w
){
	while (!w->done)
		g_main_context_iteration(NULL, TRUE);
}

/* the frontends' forms: a file named by the user, and image bytes, read
 * and decoded on a worker thread; a missing or oversized file refused */
static void
test_decode_async(void)
{
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GBytes) pgm = NULL;
	g_autofree guint8 *px = NULL;
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "code.pgm", NULL);
	g_autofree gchar *empty = g_build_filename(g_get_tmp_dir(), "empty.png", NULL);
	DecodeWait w = { 0 };
	guint n;

	if (!need_codec())
		return;
	payload = g_bytes_new_static(binary_payload, sizeof binary_payload);
	px = render(payload, &n);
	pgm = make_pgm(px, n, NULL);
	g_assert_true(g_file_set_contents(path, g_bytes_get_data(pgm, NULL), (gssize)g_bytes_get_size(pgm), NULL));

	lattice_qr_decode_file_async(path, NULL, on_decoded, &w);
	decode_wait(&w);
	g_assert_no_error(w.error);
	assert_payload(w.payload, binary_payload, sizeof binary_payload);
	g_clear_pointer(&w.payload, g_bytes_unref);

	memset(&w, 0, sizeof w);
	lattice_qr_decode_image_async(pgm, NULL, on_decoded, &w);
	decode_wait(&w);
	g_assert_no_error(w.error);
	assert_payload(w.payload, binary_payload, sizeof binary_payload);
	g_clear_pointer(&w.payload, g_bytes_unref);

	memset(&w, 0, sizeof w);
	lattice_qr_decode_file_async("/nonexistent/code.png", NULL, on_decoded, &w);
	decode_wait(&w);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&w.error);

	g_assert_true(g_file_set_contents(empty, "", 0, NULL));
	memset(&w, 0, sizeof w);
	lattice_qr_decode_file_async(empty, NULL, on_decoded, &w);
	decode_wait(&w);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&w.error);
}

/* images decode on a worker thread, bounded like the blocking form */
static void
on_image_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	DecodeWait *w = user_data;
	guint width = 0;
	guint height = 0;

	(void)source;
	w->payload = lattice_media_decode_image_finish(result, &width, &height, &w->error);
	if (w->payload != NULL)
		g_assert_cmpuint(g_bytes_get_size(w->payload), ==, (gsize)width * height * 4);
	w->done = TRUE;
}

static void
test_media_decode_async(void)
{
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GBytes) junk = g_bytes_new_static("not an image", 12);
	g_autofree guint8 *px = NULL;
	DecodeWait w = { 0 };
	guint n;

	if (!need_codec() || !lattice_media_can_decode())
	{
		g_test_skip("no image decoder");
		return;
	}
	payload = g_bytes_new_static(binary_payload, sizeof binary_payload);
	px = render(payload, &n);
	png = make_png(px, n);
	lattice_media_decode_image_async(png, 16, 16, NULL, on_image_decoded, &w);
	decode_wait(&w);
	g_assert_no_error(w.error);
	g_assert_nonnull(w.payload);
	g_clear_pointer(&w.payload, g_bytes_unref);

	memset(&w, 0, sizeof w);
	lattice_media_decode_image_async(junk, 16, 16, NULL, on_image_decoded, &w);
	decode_wait(&w);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&w.error);
}

int
main(
	gint   argc,
	gchar *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/qr/decode-async", test_decode_async);
	g_test_add_func("/qr/media-decode-async", test_media_decode_async);
	g_test_add_func("/qr/roundtrip-gray", test_roundtrip_gray);
	g_test_add_func("/qr/roundtrip-all-bytes", test_roundtrip_all_bytes);
	g_test_add_func("/qr/roundtrip-files", test_roundtrip_files);
	g_test_add_func("/qr/negative", test_negative);
	g_test_add_func("/qr/oversized-payload", test_oversized_payload);
	g_test_add_func("/qr/scanner-message", test_scanner_message);
	return g_test_run();
}
