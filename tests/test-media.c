/* test-media.c - attachment preparation: type sniffing and metadata stripping
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Photos leak where they were taken.  These tests build JPEG, PNG and
 * WebP files with EXIF (including a GPS block), XMP, IPTC, comments and
 * text chunks, and check that lattice_media_strip_metadata() removes every
 * one of them while keeping the image data byte for byte, refuses files
 * it cannot parse (so the caller never uploads the original), and that
 * type sniffing trusts magic bytes over names.
 */

#define _GNU_SOURCE
#include <lattice.h>
#include <string.h>

/* Marker strings that must not survive stripping. */
#define GPS_MARKER   "GPSLatitude=52.3676N"
#define CAMERA_MARK  "CanonEOS-SerialNo-1234"
#define XMP_MARKER   "xmp:CreatorTool=LeakyPhone"
#define IPTC_MARKER  "IPTC-City-Amsterdam"
#define COMMENT_MARK "comment: shot at home"
#define PIXELS_MARK  "ENTROPY-CODED-PIXEL-DATA"

static gboolean
has(
	GBytes      *bytes,
	const gchar *needle
){
	gsize len;
	const gchar *data;

	data = g_bytes_get_data(bytes, &len);
	if (data == NULL)
		return FALSE;
	return memmem(data, len, needle, strlen(needle)) != NULL;
}

/* ── JPEG ────────────────────────────────────────────────────────────── */

static void
jpeg_segment(
	GByteArray   *out,
	guint8        marker,
	const guint8 *payload,
	gsize         len
){
	guint8 hdr[4];

	hdr[0] = 0xFF;
	hdr[1] = marker;
	hdr[2] = (guint8)(((len + 2) >> 8) & 0xFF);
	hdr[3] = (guint8)((len + 2) & 0xFF);
	g_byte_array_append(out, hdr, 4);
	g_byte_array_append(out, payload, (guint)len);
}

/*
 * A structurally valid JPEG: JFIF, EXIF with a GPS marker, XMP, an ICC
 * profile, IPTC, a comment, the frame and scan headers, entropy data with
 * a stuffed 0xFF00 and a restart marker, and EOI.
 */
static GBytes *
make_jpeg(void)
{
	GByteArray *out;
	static const guint8 soi[] = { 0xFF, 0xD8 };
	static const guint8 jfif[] = { 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
	static const guint8 sof[] = { 8, 0, 16, 0, 32, 1, 1, 0x11, 0 };
	static const guint8 sos[] = { 1, 1, 0, 0, 63, 0 };
	static const guint8 eoi[] = { 0xFF, 0xD9 };
	g_autofree gchar *exif = g_strdup_printf("Exif%c%cMM*%s;%s", 0, 0, CAMERA_MARK, GPS_MARKER);
	g_autofree gchar *xmp = g_strdup_printf("http://ns.adobe.com/xap/1.0/%c<x:xmpmeta %s/>", 0, XMP_MARKER);
	g_autofree gchar *iptc = g_strdup_printf("Photoshop 3.0%c8BIM%s", 0, IPTC_MARKER);
	guint8 icc[40];
	guint8 entropy[64];
	gsize n;

	out = g_byte_array_new();
	g_byte_array_append(out, soi, 2);
	jpeg_segment(out, 0xE0, jfif, sizeof jfif);
	jpeg_segment(out, 0xE1, (const guint8 *)exif, 6 + strlen(exif + 6));
	jpeg_segment(out, 0xE1, (const guint8 *)xmp, 29 + strlen(xmp + 29));
	memset(icc, 0x42, sizeof icc);
	memcpy(icc, "ICC_PROFILE\0", 12);
	jpeg_segment(out, 0xE2, icc, sizeof icc);
	jpeg_segment(out, 0xED, (const guint8 *)iptc, 14 + strlen(iptc + 14));
	jpeg_segment(out, 0xFE, (const guint8 *)COMMENT_MARK, strlen(COMMENT_MARK));
	jpeg_segment(out, 0xC0, sof, sizeof sof);
	jpeg_segment(out, 0xDA, sos, sizeof sos);
	n = strlen(PIXELS_MARK);
	memcpy(entropy, PIXELS_MARK, n);
	entropy[n++] = 0xFF;   /* stuffed byte */
	entropy[n++] = 0x00;
	entropy[n++] = 0xFF;   /* a restart marker inside the scan */
	entropy[n++] = 0xD0;
	entropy[n++] = 0x12;
	g_byte_array_append(out, entropy, (guint)n);
	/* a second comment after the scan is metadata too */
	jpeg_segment(out, 0xFE, (const guint8 *)COMMENT_MARK, strlen(COMMENT_MARK));
	g_byte_array_append(out, eoi, 2);
	return g_byte_array_free_to_bytes(out);
}

static void
test_jpeg_strip(void)
{
	g_autoptr(GBytes) jpeg = make_jpeg();
	g_autoptr(GBytes) clean = NULL;
	g_autoptr(GBytes) again = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *mime = NULL;
	gboolean changed;
	guint w;
	guint h;

	g_assert_true(has(jpeg, GPS_MARKER));
	g_assert_true(lattice_media_has_metadata(jpeg, NULL));
	g_assert_true(lattice_media_probe_image(jpeg, &mime, &w, &h, &error));
	g_assert_cmpstr(mime, ==, "image/jpeg");
	g_assert_cmpuint(w, ==, 32);
	g_assert_cmpuint(h, ==, 16);

	clean = lattice_media_strip_metadata(jpeg, "image/jpeg", &changed, &error);
	g_assert_no_error(error);
	g_assert_true(changed);
	g_assert_false(has(clean, GPS_MARKER));
	g_assert_false(has(clean, CAMERA_MARK));
	g_assert_false(has(clean, "Exif"));
	g_assert_false(has(clean, XMP_MARKER));
	g_assert_false(has(clean, IPTC_MARKER));
	g_assert_false(has(clean, COMMENT_MARK));
	/* what decoding needs is kept */
	g_assert_true(has(clean, "JFIF"));
	g_assert_true(has(clean, "ICC_PROFILE"));
	g_assert_true(has(clean, PIXELS_MARK));
	g_assert_true(lattice_media_probe_image(clean, NULL, &w, &h, NULL));
	g_assert_cmpuint(w, ==, 32);
	/* idempotent */
	again = lattice_media_strip_metadata(clean, NULL, &changed, &error);
	g_assert_false(changed);
	g_assert_true(g_bytes_equal(again, clean));
	g_assert_false(lattice_media_has_metadata(clean, "image/jpeg"));
}

static void
test_jpeg_malformed(void)
{
	g_autoptr(GBytes) jpeg = make_jpeg();
	const guint8 *data;
	gsize len;
	g_autoptr(GError) error = NULL;
	static const guint8 lying[] = { 0xFF, 0xD8, 0xFF, 0xE1, 0xFF, 0xFF, 'E', 'x', 'i', 'f' };
	static const guint8 no_marker[] = { 0xFF, 0xD8, 0x00, 0x00, 0x00 };
	guint cut;

	/* a segment length past the end */
	{
		g_autoptr(GBytes) b = g_bytes_new_static(lying, sizeof lying);
		g_autoptr(GBytes) r = lattice_media_strip_metadata(b, "image/jpeg", NULL, &error);

		g_assert_null(r);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	/* garbage where a marker must be */
	{
		g_autoptr(GBytes) b = g_bytes_new_static(no_marker, sizeof no_marker);
		g_autoptr(GBytes) r = lattice_media_strip_metadata(b, "image/jpeg", NULL, &error);

		g_assert_null(r);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	/* every truncation either fails or keeps no metadata */
	data = g_bytes_get_data(jpeg, &len);
	for (cut = 0; cut < len; cut++)
	{
		g_autoptr(GBytes) b = g_bytes_new(data, cut);
		g_autoptr(GBytes) r = lattice_media_strip_metadata(b, "image/jpeg", NULL, NULL);

		if (r != NULL)
		{
			g_assert_false(has(r, GPS_MARKER));
			g_assert_false(has(r, COMMENT_MARK));
		}
	}
}

/* ── PNG ─────────────────────────────────────────────────────────────── */

static void
png_chunk(
	GByteArray  *out,
	const gchar *type,
	const void  *data,
	guint32      len
){
	guint8 be[4];
	guint32 crc;

	be[0] = (guint8)(len >> 24);
	be[1] = (guint8)(len >> 16);
	be[2] = (guint8)(len >> 8);
	be[3] = (guint8)len;
	g_byte_array_append(out, be, 4);
	g_byte_array_append(out, (const guint8 *)type, 4);
	if (len > 0)
		g_byte_array_append(out, data, len);
	crc = 0; /* not checked by the stripper; decoders would, so keep it simple */
	g_byte_array_append(out, (const guint8 *)&crc, 4);
}

static GBytes *
make_png(void)
{
	GByteArray *out;
	static const guint8 sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	static const guint8 ihdr[13] = { 0, 0, 0, 7, 0, 0, 0, 5, 8, 6, 0, 0, 0 };
	g_autofree gchar *text = g_strdup_printf("Comment%c%s", 0, COMMENT_MARK);
	g_autofree gchar *itxt = g_strdup_printf("XML:com.adobe.xmp%c%c%c%c%c%s", 0, 0, 0, 0, 0, XMP_MARKER);
	g_autofree gchar *exif = g_strdup_printf("MM*%s;%s", CAMERA_MARK, GPS_MARKER);

	out = g_byte_array_new();
	g_byte_array_append(out, sig, 8);
	png_chunk(out, "IHDR", ihdr, 13);
	png_chunk(out, "tEXt", text, (guint32)(8 + strlen(COMMENT_MARK)));
	png_chunk(out, "eXIf", exif, (guint32)strlen(exif));
	png_chunk(out, "iTXt", itxt, (guint32)(22 + strlen(XMP_MARKER)));
	png_chunk(out, "tIME", "\x07\xea\x0c\x07\x0c\x00\x00", 7);
	png_chunk(out, "pHYs", "\x00\x00\x0b\x13\x00\x00\x0b\x13\x01", 9);
	png_chunk(out, "IDAT", PIXELS_MARK, (guint32)strlen(PIXELS_MARK));
	png_chunk(out, "zTXt", "Author\0\0x", 9);
	png_chunk(out, "IEND", NULL, 0);
	g_byte_array_append(out, (const guint8 *)"TRAILING-" GPS_MARKER, 9 + strlen(GPS_MARKER));
	return g_byte_array_free_to_bytes(out);
}

static void
test_png_strip(void)
{
	g_autoptr(GBytes) png = make_png();
	g_autoptr(GBytes) clean = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *mime = NULL;
	gboolean changed;
	guint w;
	guint h;

	g_assert_true(lattice_media_probe_image(png, &mime, &w, &h, &error));
	g_assert_cmpstr(mime, ==, "image/png");
	g_assert_cmpuint(w, ==, 7);
	g_assert_cmpuint(h, ==, 5);
	clean = lattice_media_strip_metadata(png, NULL, &changed, &error);
	g_assert_no_error(error);
	g_assert_true(changed);
	g_assert_false(has(clean, GPS_MARKER));
	g_assert_false(has(clean, CAMERA_MARK));
	g_assert_false(has(clean, COMMENT_MARK));
	g_assert_false(has(clean, XMP_MARKER));
	g_assert_false(has(clean, "tIME"));
	g_assert_false(has(clean, "zTXt"));
	g_assert_false(has(clean, "TRAILING"));
	g_assert_true(has(clean, "IHDR"));
	g_assert_true(has(clean, "pHYs"));
	g_assert_true(has(clean, PIXELS_MARK));
	g_assert_true(has(clean, "IEND"));
	g_assert_false(lattice_media_has_metadata(clean, "image/png"));
}

static void
test_png_malformed(void)
{
	g_autoptr(GBytes) png = make_png();
	const guint8 *data;
	gsize len;
	g_autoptr(GError) error = NULL;
	g_autoptr(GByteArray) huge = g_byte_array_new();
	static const guint8 sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	static const guint8 big[8] = { 0x7F, 0xFF, 0xFF, 0xFF, 't', 'E', 'X', 't' };
	guint cut;

	/* a chunk claiming 2 GiB */
	g_byte_array_append(huge, sig, 8);
	g_byte_array_append(huge, big, 8);
	{
		g_autoptr(GBytes) b = g_bytes_new(huge->data, huge->len);
		g_autoptr(GBytes) r = lattice_media_strip_metadata(b, "image/png", NULL, &error);

		g_assert_null(r);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	/* truncated before IEND: refused (never "upload the original") */
	data = g_bytes_get_data(png, &len);
	for (cut = 1; cut + 12 + 9 + strlen(GPS_MARKER) < len; cut++)
	{
		g_autoptr(GBytes) b = g_bytes_new(data, cut);
		g_autoptr(GBytes) r = lattice_media_strip_metadata(b, "image/png", NULL, NULL);

		g_assert_null(r);
	}
}

/* ── WebP ────────────────────────────────────────────────────────────── */

static void
riff_chunk(
	GByteArray  *out,
	const gchar *fourcc,
	const void  *data,
	guint32      len
){
	guint8 le[4];

	le[0] = (guint8)len;
	le[1] = (guint8)(len >> 8);
	le[2] = (guint8)(len >> 16);
	le[3] = (guint8)(len >> 24);
	g_byte_array_append(out, (const guint8 *)fourcc, 4);
	g_byte_array_append(out, le, 4);
	g_byte_array_append(out, data, len);
	if (len & 1)
		g_byte_array_append(out, (const guint8 *)"\0", 1);
}

static void
test_webp_strip(void)
{
	g_autoptr(GByteArray) out = g_byte_array_new();
	g_autoptr(GBytes) webp = NULL;
	g_autoptr(GBytes) clean = NULL;
	g_autoptr(GError) error = NULL;
	guint8 vp8x[10] = { 0x0C, 0, 0, 0, 9, 0, 0, 4, 0, 0 };   /* EXIF + XMP flags, 10x5 */
	guint32 size;
	const guint8 *d;
	gboolean changed;
	guint w;
	guint h;

	g_byte_array_append(out, (const guint8 *)"RIFF\0\0\0\0WEBP", 12);
	riff_chunk(out, "VP8X", vp8x, sizeof vp8x);
	riff_chunk(out, "VP8L", PIXELS_MARK, (guint32)strlen(PIXELS_MARK));
	riff_chunk(out, "EXIF", GPS_MARKER, (guint32)strlen(GPS_MARKER));
	riff_chunk(out, "XMP ", XMP_MARKER, (guint32)strlen(XMP_MARKER));
	size = out->len - 8;
	out->data[4] = (guint8)size;
	out->data[5] = (guint8)(size >> 8);
	out->data[6] = (guint8)(size >> 16);
	out->data[7] = (guint8)(size >> 24);
	webp = g_bytes_new(out->data, out->len);

	g_assert_true(lattice_media_probe_image(webp, NULL, &w, &h, &error));
	g_assert_cmpuint(w, ==, 10);
	g_assert_cmpuint(h, ==, 5);
	clean = lattice_media_strip_metadata(webp, "image/webp", &changed, &error);
	g_assert_no_error(error);
	g_assert_true(changed);
	g_assert_false(has(clean, GPS_MARKER));
	g_assert_false(has(clean, XMP_MARKER));
	g_assert_true(has(clean, PIXELS_MARK));
	d = g_bytes_get_data(clean, NULL);
	/* the RIFF size matches and VP8X no longer announces EXIF or XMP */
	g_assert_cmpuint((guint)(d[4] | (d[5] << 8) | (d[6] << 16) | ((guint32)d[7] << 24)), ==,
	                 g_bytes_get_size(clean) - 8);
	g_assert_cmpuint(d[20] & 0x0C, ==, 0);
}

/* ── sniffing ────────────────────────────────────────────────────────── */

static void
test_sniff(void)
{
	g_autoptr(GBytes) png = make_png();
	g_autoptr(GBytes) text = g_bytes_new_static("hello, world\n", 13);
	g_autoptr(GBytes) junk = g_bytes_new_static("\x00\x01\x02\x03", 4);
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;
	g_autofree gchar *d = NULL;
	g_autoptr(GError) error = NULL;

	/* magic bytes win over the name */
	a = lattice_media_sniff_mimetype(png, "holiday.txt");
	g_assert_cmpstr(a, ==, "image/png");
	/* a name never makes something an image */
	b = lattice_media_sniff_mimetype(junk, "photo.jpg");
	g_assert_false(g_str_has_prefix(b, "image/"));
	c = lattice_media_sniff_mimetype(text, "notes.txt");
	g_assert_cmpstr(c, ==, "text/plain");
	d = lattice_media_sniff_mimetype(NULL, NULL);
	g_assert_cmpstr(d, ==, "application/octet-stream");

	/* not an image, or absurd dimensions */
	g_assert_false(lattice_media_probe_image(text, NULL, NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	{
		g_autoptr(GBytes) zero = NULL;
		GByteArray *arr = g_byte_array_new();
		static const guint8 sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
		static const guint8 ihdr[] = { 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 0, 0, 0, 0, 5 };

		g_byte_array_append(arr, sig, 8);
		g_byte_array_append(arr, ihdr, sizeof ihdr);
		zero = g_byte_array_free_to_bytes(arr);
		g_assert_false(lattice_media_probe_image(zero, NULL, NULL, NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	}

	/* other types pass through stripping untouched */
	{
		gboolean changed = TRUE;
		g_autoptr(GBytes) same = lattice_media_strip_metadata(text, "text/plain", &changed, NULL);

		g_assert_false(changed);
		g_assert_true(g_bytes_equal(same, text));
	}
}

/* What a player may be given: containers of sound and film, and nothing that
 * names other addresses, whatever is put before it. */
static void
test_playable(void)
{
	static const struct
	{
		const gchar *data;
		gsize        length;
		gboolean     playable;
	} cases[] = {
#define CASE(text, ok) { text, sizeof(text) - 1, ok }
		CASE("\0\0\0\x10" "ftypisom\0\0\0\0", TRUE),
		CASE("\x1a\x45\xdf\xa3\x01\0\0\0", TRUE),
		CASE("OggS\0\x02\0\0", TRUE),
		CASE("fLaC\0\0\0\x22", TRUE),
		CASE("RIFF\x24\0\0\0WAVEfmt ", TRUE),
		CASE("RIFF\x24\0\0\0AVI LIST", TRUE),
		CASE("FORM\0\0\0\x24" "AIFF", TRUE),
		CASE("\xff\xfb\x90\x64\0\0", TRUE),
		CASE("\xff\xf1\x50\x80\0\0", TRUE),
		CASE("ID3\x04\0\0\0\0\0\x04tagsxxxx" "\xff\xfb\x90\x64", FALSE),   /* rubbish after the tag */
		CASE("ID3\x04\0\0\0\0\0\x04tags\xff\xfb\x90\x64", TRUE),
		CASE("ID3\x04\0\0\0\0\0\x04tags\0\0\0\0\xff\xfb\x90\x64", TRUE),
		/* lists of addresses */
		CASE("#EXTM3U\n#EXTINF:1,\nhttp://127.0.0.1/a.ts\n", FALSE),
		CASE("\xef\xbb\xbf#EXTM3U\nhttp://127.0.0.1/a.ts\n", FALSE),
		CASE("<?xml version=\"1.0\"?><MPD></MPD>", FALSE),
		CASE("<SmoothStreamingMedia/>", FALSE),
		CASE("[playlist]\nFile1=http://127.0.0.1/a\n", FALSE),
		CASE("[Reference]\nRef1=http://127.0.0.1/a\n", FALSE),
		CASE("v=0\no=- 0 0 IN IP4 127.0.0.1\n", FALSE),
		CASE("http://127.0.0.1/a.mp4\n", FALSE),
		CASE("ffconcat version 1.0\nfile http://127.0.0.1/a\n", FALSE),
		CASE("RTSPtext rtsp://127.0.0.1/a", FALSE),
		CASE("ID3\x04\0\0\0\0\0\x04tags#EXTM3U\nhttp://127.0.0.1/a.ts\n", FALSE),
		CASE("ID3\x04\0\0\0\0\0\0ID3\x04\0\0\0\0\0\0#EXTM3U\n", FALSE),
		CASE("ID3\x04\0\0\x7f\x7f\x7f\x7f#EXTM3U\n", FALSE),
		/* a QuickTime movie that is an address, plain, behind another box,
		 * and one that may hide it */
		CASE("\0\0\0\x20moov\0\0\0\x18rmra\0\0\0\x10rmdarurl://xx", FALSE),
		CASE("\0\0\0\x0c" "ftypqt  \0\0\0\x18moov\0\0\0\x10rmra12345678", FALSE),
		CASE("\0\0\0\x0c" "ftypqt  \0\0\0\x20moov\0\0\0\x08udta\0\0\0\x10" "cmov12345678", FALSE),
		CASE("\0\0\0\x0c" "ftypqt  \0\0\0\x18moov\0\0\0\x10mvhd12345678", TRUE),
		CASE("\0\0\0\x0c" "ftypqt  \0\0\0\0moov\0\0\0\x10rmra12345678", FALSE),
		CASE("\0\0\0\x0c" "ftypqt  \0\0\0\x01moov\0\0\0\0\0\0\0\x20\0\0\0\x10rmra12345678", FALSE),
		CASE("#", FALSE),
		CASE("\xff", FALSE),
		CASE("RIFF", FALSE)
#undef CASE
	};
	g_autoptr(GBytes) none = g_bytes_new_static("", 0);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GBytes) bytes = g_bytes_new_static(cases[i].data, cases[i].length);
		gboolean ok = lattice_media_check_playable(bytes, &error);

		if (ok != cases[i].playable)
			g_error("case %u: %s", i, ok ? "played" : "refused");
		if (ok)
			g_assert_no_error(error);
		else
			g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
		g_clear_error(&error);
	}
	g_assert_false(lattice_media_check_playable(none, NULL));
}

static void
test_suggest_filename(void)
{
	static const struct
	{
		const gchar *filename;
		const gchar *mimetype;
		const gchar *want;
	} cases[] = {
		{ "Voice message", "audio/ogg; codecs=opus", "Voice message.ogg" },
		{ "photo.png", "image/jpeg", "photo.png" },
		{ "archive.tar.gz", "application/gzip", "archive.tar.gz" },
		{ "v1. the plan", "text/plain", "v1. the plan.txt" },
		{ "Voice message", "application/x-odd", "Voice message" },
		{ "Voice message", NULL, "Voice message" },
		{ ".profile", "text/plain", ".profile.txt" },
		/* a stranger's directory is not used */
		{ "../../.config/autostart/x.desktop", NULL, "x.desktop" },
		{ "/etc/passwd", NULL, "passwd" },
		{ "..", "image/png", "download.png" },
		{ "/", NULL, "download" },
		{ "", "video/mp4", "download.mp4" },
		{ NULL, NULL, "download" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *got = lattice_media_suggest_filename(cases[i].filename, cases[i].mimetype);

		g_assert_cmpstr(got, ==, cases[i].want);
	}
}

/* a red row over a blue one, three pixels wide: written by cwebp -lossless */
static const guint8 STILL_WEBP[] = {
	0x52, 0x49, 0x46, 0x46, 0x1e, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50, 0x56, 0x50, 0x38, 0x4c, 0x12, 0x00, 0x00,
	0x00, 0x2f, 0x02, 0x40, 0x00, 0x00, 0x0f, 0x10, 0xf3, 0xbf, 0xff, 0xf3, 0x1f, 0x0e, 0xe6, 0x20, 0xa2, 0xff, 0x11
};

/*
 * A WebP picture is drawn, not only recognised.  gdk-pixbuf reads WebP
 * through a loader of its own package: on macOS it is one that `make
 * install-deps` installs, so it has to be there; elsewhere a system
 * without it skips.
 */
static void
test_webp_decode(void)
{
	static const guint8 pixels[] = {
		255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255,
		0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255
	};
	g_autoptr(GBytes) webp = g_bytes_new_static(STILL_WEBP, sizeof(STILL_WEBP));
	g_autoptr(GBytes) rgba = NULL;
	g_autoptr(GError) error = NULL;
	guint w = 0;
	guint h = 0;

	rgba = lattice_media_decode_image(webp, 64, 64, &w, &h, &error);
#if !defined(__APPLE__) || !defined(LATTICE_TEST_PIXBUF)
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED))
	{
		g_test_skip("no WebP decoder here");
		return;
	}
#endif
	g_assert_no_error(error);
	g_assert_cmpuint(w, ==, 3);
	g_assert_cmpuint(h, ==, 2);
	g_assert_cmpmem(g_bytes_get_data(rgba, NULL), g_bytes_get_size(rgba), pixels, sizeof(pixels));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/media/jpeg-strip", test_jpeg_strip);
	g_test_add_func("/media/jpeg-malformed", test_jpeg_malformed);
	g_test_add_func("/media/png-strip", test_png_strip);
	g_test_add_func("/media/png-malformed", test_png_malformed);
	g_test_add_func("/media/webp-strip", test_webp_strip);
	g_test_add_func("/media/webp-decode", test_webp_decode);
	g_test_add_func("/media/sniff", test_sniff);
	g_test_add_func("/media/playable", test_playable);
	g_test_add_func("/media/suggest-filename", test_suggest_filename);
	return g_test_run();
}
