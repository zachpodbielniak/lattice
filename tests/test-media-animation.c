/* test-media-animation.c - animated images decoded for display
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An animated GIF is a stranger's data handed to a multi-frame decoder.
 * These tests build GIFs here (an uncompressed LZW stream: every code is
 * one byte and a clear code comes before the table can grow, so any size
 * and frame count is easy to write) and check that
 * lattice_media_decode_animation() keeps every frame with its delay,
 * scales to the size asked for, treats a still image as one frame, and
 * refuses what it must refuse before keeping anything: empty, truncated,
 * non-image and oversized input, a giant declared size, and animations
 * over the frame or decoded-byte budget.  The asynchronous form, its
 * cancellation and lattice_media_is_animatable_mime() are covered too.
 *
 * The animated WebP and APNG below were written by Pillow 12.3.0
 * (`Image.save(..., save_all=True, duration=100, loop=0)`, 4x4, a red
 * then a blue frame; WebP lossless) and are 140 and 211 bytes.
 */

#include <lattice.h>
#include <string.h>

/* ── fixtures ────────────────────────────────────────────────────────── */

static const guint8 ANIM_WEBP[] =
	"\x52\x49\x46\x46\x84\x00\x00\x00\x57\x45\x42\x50\x56\x50\x38\x58\x0a\x00\x00\x00\x02\x00\x00\x00"
	"\x03\x00\x00\x03\x00\x00\x41\x4e\x49\x4d\x06\x00\x00\x00\x00\x00\x00\x00\x00\x00\x41\x4e\x4d\x46"
	"\x28\x00\x00\x00\x00\x00\x00\x00\x00\x00\x03\x00\x00\x03\x00\x00\x64\x00\x00\x02\x56\x50\x38\x4c"
	"\x0f\x00\x00\x00\x2f\x03\xc0\x00\x00\x07\x10\xfd\x8f\xfe\x07\x22\xa2\xff\x01\x00\x41\x4e\x4d\x46"
	"\x28\x00\x00\x00\x00\x00\x00\x00\x00\x00\x03\x00\x00\x03\x00\x00\x64\x00\x00\x00\x56\x50\x38\x4c"
	"\x0f\x00\x00\x00\x2f\x03\xc0\x00\x00\x07\x10\xd1\xff\xfe\x07\x22\xa2\xff\x01\x00";

static const guint8 ANIM_PNG[] =
	"\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x04\x00\x00\x00\x04"
	"\x08\x06\x00\x00\x00\xa9\xf1\x9e\x7e\x00\x00\x00\x08\x61\x63\x54\x4c\x00\x00\x00\x02\x00\x00\x00"
	"\x00\xf3\x8d\x93\x70\x00\x00\x00\x1a\x66\x63\x54\x4c\x00\x00\x00\x00\x00\x00\x00\x04\x00\x00\x00"
	"\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x0a\x00\x00\x57\x72\x03\xe1\x00\x00\x00\x15\x49"
	"\x44\x41\x54\x78\x9c\x63\xfc\xcf\xc0\xf0\x9f\x01\x09\x30\x31\xa0\x01\xc2\x02\x00\x83\xd1\x02\x06"
	"\x02\x90\xef\x58\x00\x00\x00\x1a\x66\x63\x54\x4c\x00\x00\x00\x01\x00\x00\x00\x04\x00\x00\x00\x04"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x0a\x00\x00\xcc\x01\xe9\x35\x00\x00\x00\x19\x66\x64"
	"\x41\x54\x00\x00\x00\x02\x78\x9c\x63\x64\x60\xf8\xff\x9f\x01\x09\x30\x31\xa0\x01\xc2\x02\x00\x81"
	"\xd3\x02\x06\x4c\xa3\x3b\x7f\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";

/* an 8x6 opaque green still PNG (Pillow) */
static const guint8 STILL_PNG[] =
	"\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x08\x00\x00\x00\x06"
	"\x08\x06\x00\x00\x00\xfe\x05\xdf\xfb\x00\x00\x00\x16\x49\x44\x41\x54\x78\x9c\x63\x64\xf8\xcf\xf0"
	"\x9f\x01\x0f\x60\xc2\x27\x39\x58\x14\x00\x00\x89\xf3\x02\x0a\x0c\x8a\xa8\xd3\x00\x00\x00\x00\x49"
	"\x45\x4e\x44\xae\x42\x60\x82";

/* palette entry i of the GIFs below: easy to recognise per frame */
static void
palette_color(
	guint   i,
	guint8 *rgb
){
	rgb[0] = (guint8)(i * 2);
	rgb[1] = (guint8)(255 - i * 2);
	rgb[2] = (guint8)i;
}

/* Appends data as GIF sub-blocks (at most 255 bytes each) and the terminator. */
static void
gif_sub_blocks(
	GByteArray   *out,
	const guint8 *data,
	gsize         len
){
	guint8 n;
	gsize off;

	for (off = 0; off < len; off += n)
	{
		n = (guint8)MIN((gsize)255, len - off);
		g_byte_array_append(out, &n, 1);
		g_byte_array_append(out, data + off, n);
	}
	n = 0;
	g_byte_array_append(out, &n, 1);
}

/*
 * A GIF89a of `frames` frames of w x h pixels, frame k filled with
 * palette entry k % 128, each shown `delay_cs` hundredths of a second,
 * looping (NETSCAPE2.0) when there is more than one frame.  screen_w x
 * screen_h is the logical screen (0: the frame size).
 */
static GBytes *
make_gif(
	guint frames,
	guint w,
	guint h,
	guint delay_cs,
	guint screen_w,
	guint screen_h
){
	GByteArray *out;
	g_autoptr(GByteArray) lzw = NULL;
	guint8 hdr[13];
	guint8 rgb[3];
	guint i;
	guint k;

	out = g_byte_array_new();

	/* header, logical screen, a 128-entry global colour table */
	memcpy(hdr, "GIF89a", 6);
	screen_w = screen_w ? screen_w : w;
	screen_h = screen_h ? screen_h : h;
	hdr[6] = (guint8)(screen_w & 0xFF);
	hdr[7] = (guint8)(screen_w >> 8);
	hdr[8] = (guint8)(screen_h & 0xFF);
	hdr[9] = (guint8)(screen_h >> 8);
	hdr[10] = 0xF6;
	hdr[11] = 0;
	hdr[12] = 0;
	g_byte_array_append(out, hdr, 13);
	for (i = 0; i < 128; i++)
	{
		palette_color(i, rgb);
		g_byte_array_append(out, rgb, 3);
	}
	if (frames > 1)
		g_byte_array_append(out, (const guint8 *)"\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00", 19);

	for (k = 0; k < frames; k++)
	{
		guint8 gce[8] = { 0x21, 0xF9, 0x04, 0x00, 0, 0, 0x00, 0x00 };
		guint8 desc[10] = { 0x2C, 0, 0, 0, 0, 0, 0, 0, 0, 0x00 };
		guint8 min_code = 7;
		guint8 code;
		gsize pixels;
		gsize p;

		gce[4] = (guint8)(delay_cs & 0xFF);
		gce[5] = (guint8)(delay_cs >> 8);
		g_byte_array_append(out, gce, 8);
		desc[5] = (guint8)(w & 0xFF);
		desc[6] = (guint8)(w >> 8);
		desc[7] = (guint8)(h & 0xFF);
		desc[8] = (guint8)(h >> 8);
		g_byte_array_append(out, desc, 10);
		g_byte_array_append(out, &min_code, 1);

		/* 8-bit codes: a clear (128) every 126 pixels keeps the table small */
		g_clear_pointer(&lzw, g_byte_array_unref);
		lzw = g_byte_array_new();
		pixels = (gsize)w * h;
		for (p = 0; p < pixels; p++)
		{
			if (p % 126 == 0)
			{
				code = 128;
				g_byte_array_append(lzw, &code, 1);
			}
			code = (guint8)(k % 128);
			g_byte_array_append(lzw, &code, 1);
		}
		code = 129;
		g_byte_array_append(lzw, &code, 1);
		gif_sub_blocks(out, lzw->data, lzw->len);
	}
	g_byte_array_append(out, (const guint8 *)"\x3b", 1);
	return g_byte_array_free_to_bytes(out);
}

static GBytes *
static_bytes(
	const guint8 *data,
	gsize         len
){
	return g_bytes_new_static(data, len);
}

/* Skips the test when this build has no animation decoder. */
static gboolean
need_decoder(void)
{
	if (!lattice_media_can_decode_animation())
	{
		g_test_skip("built without glycin (GLYCIN=0)");
		return FALSE;
	}
	return TRUE;
}

/* ── positive ────────────────────────────────────────────────────────── */

/* two frames, both kept, each with its delay and its own colour */
static void
test_gif_frames(void)
{
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(LatticeAnimation) anim = NULL;
	g_autoptr(GError) error = NULL;
	const guint8 *px;
	gsize len;
	guint8 rgb[3];

	if (!need_decoder())
		return;
	gif = make_gif(2, 4, 4, 10, 0, 0);
	anim = lattice_media_decode_animation(gif, 64, 64, &error);
	g_assert_no_error(error);
	g_assert_nonnull(anim);
	g_assert_cmpuint(lattice_animation_get_n_frames(anim), ==, 2);
	g_assert_true(lattice_animation_is_animated(anim));
	g_assert_cmpuint(lattice_animation_get_width(anim), ==, 4);
	g_assert_cmpuint(lattice_animation_get_height(anim), ==, 4);
	g_assert_cmpuint(lattice_animation_get_delay_ms(anim, 0), ==, 100);
	g_assert_cmpuint(lattice_animation_get_delay_ms(anim, 1), ==, 100);
	g_assert_cmpuint(lattice_animation_get_duration_ms(anim), ==, 200);

	/* frame 0 is palette 0, frame 1 palette 1; opaque; rows of width x 4 */
	px = g_bytes_get_data(lattice_animation_get_frame(anim, 0), &len);
	g_assert_cmpuint(len, ==, 4 * 4 * 4);
	palette_color(0, rgb);
	g_assert_cmpuint(px[0], ==, rgb[0]);
	g_assert_cmpuint(px[1], ==, rgb[1]);
	g_assert_cmpuint(px[2], ==, rgb[2]);
	g_assert_cmpuint(px[3], ==, 255);
	px = g_bytes_get_data(lattice_animation_get_frame(anim, 1), &len);
	g_assert_cmpuint(len, ==, 4 * 4 * 4);
	palette_color(1, rgb);
	g_assert_cmpuint(px[(len - 4) + 0], ==, rgb[0]);
	g_assert_cmpuint(px[(len - 4) + 1], ==, rgb[1]);
	g_assert_cmpuint(px[(len - 4) + 2], ==, rgb[2]);

	/* past the end */
	g_assert_null(lattice_animation_get_frame(anim, 2));
	g_assert_cmpuint(lattice_animation_get_delay_ms(anim, 2), ==, 0);
}

/* a one-frame GIF and a PNG are still images: one frame, no delay */
static void
test_still(void)
{
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(GBytes) png = NULL;
	g_autoptr(LatticeAnimation) a = NULL;
	g_autoptr(LatticeAnimation) b = NULL;
	g_autoptr(GError) error = NULL;

	if (!need_decoder())
		return;
	gif = make_gif(1, 3, 2, 0, 0, 0);
	a = lattice_media_decode_animation(gif, 64, 64, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_animation_get_n_frames(a), ==, 1);
	g_assert_false(lattice_animation_is_animated(a));
	g_assert_cmpuint(lattice_animation_get_delay_ms(a, 0), ==, 0);
	g_assert_cmpuint(lattice_animation_get_duration_ms(a), ==, 0);

	png = static_bytes(STILL_PNG, sizeof(STILL_PNG) - 1);
	b = lattice_media_decode_animation(png, 64, 64, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_animation_get_n_frames(b), ==, 1);
	g_assert_cmpuint(lattice_animation_get_width(b), ==, 8);
	g_assert_cmpuint(lattice_animation_get_height(b), ==, 6);
}

/* frames are scaled to fit the size asked for, keeping the aspect ratio */
static void
test_scaled(void)
{
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(LatticeAnimation) anim = NULL;
	g_autoptr(GError) error = NULL;
	const guint8 *px;
	gsize len;
	guint8 rgb[3];

	if (!need_decoder())
		return;
	gif = make_gif(3, 40, 20, 5, 0, 0);
	anim = lattice_media_decode_animation(gif, 10, 10, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_animation_get_n_frames(anim), ==, 3);
	g_assert_cmpuint(lattice_animation_get_width(anim), ==, 10);
	g_assert_cmpuint(lattice_animation_get_height(anim), ==, 5);
	px = g_bytes_get_data(lattice_animation_get_frame(anim, 2), &len);
	g_assert_cmpuint(len, ==, 10 * 5 * 4);

	/* a flat colour stays that colour through the box filter */
	palette_color(2, rgb);
	g_assert_cmpuint(px[0], ==, rgb[0]);
	g_assert_cmpuint(px[1], ==, rgb[1]);
	g_assert_cmpuint(px[2], ==, rgb[2]);
	g_assert_cmpuint(px[3], ==, 255);
}

/* animated WebP and APNG decode as animations too */
static void
test_webp_apng(void)
{
	const struct
	{
		const guint8 *data;
		gsize         len;
		const gchar  *name;
	} cases[] = {
		{ ANIM_WEBP, sizeof(ANIM_WEBP) - 1, "webp" },
		{ ANIM_PNG, sizeof(ANIM_PNG) - 1, "apng" },
	};
	guint i;

	if (!need_decoder())
		return;
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GBytes) bytes = static_bytes(cases[i].data, cases[i].len);
		g_autoptr(LatticeAnimation) anim = NULL;
		g_autoptr(GError) error = NULL;
		const guint8 *px;

		anim = lattice_media_decode_animation(bytes, 64, 64, &error);
		if (anim == NULL && g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_INVALID))
		{
			/* the distribution's glycin may ship no loader for it */
			g_test_message("%s: no glycin loader here, skipped", cases[i].name);
			continue;
		}
		g_assert_no_error(error);
		g_assert_cmpuint(lattice_animation_get_n_frames(anim), ==, 2);
		g_assert_cmpuint(lattice_animation_get_width(anim), ==, 4);
		g_assert_cmpuint(lattice_animation_get_delay_ms(anim, 0), ==, 100);

		/* red, then blue (within a step or two: glycin may colour-manage) */
		px = g_bytes_get_data(lattice_animation_get_frame(anim, 0), NULL);
		g_assert_cmpuint(px[0], >=, 250);
		g_assert_cmpuint(px[2], <=, 5);
		px = g_bytes_get_data(lattice_animation_get_frame(anim, 1), NULL);
		g_assert_cmpuint(px[0], <=, 5);
		g_assert_cmpuint(px[2], >=, 250);
	}
}

/* zero and tiny delays in an animation are raised to the floor */
static void
test_delay_floor(void)
{
	g_autoptr(GBytes) zero = NULL;
	g_autoptr(GBytes) tiny = NULL;
	g_autoptr(LatticeAnimation) a = NULL;
	g_autoptr(LatticeAnimation) b = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	if (!need_decoder())
		return;
	zero = make_gif(3, 2, 2, 0, 0, 0);
	a = lattice_media_decode_animation(zero, 64, 64, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_animation_get_n_frames(a), ==, 3);
	for (i = 0; i < 3; i++)
		g_assert_cmpuint(lattice_animation_get_delay_ms(a, i), >=, LATTICE_ANIMATION_MIN_DELAY_MS);

	tiny = make_gif(2, 2, 2, 1, 0, 0);
	b = lattice_media_decode_animation(tiny, 64, 64, &error);
	g_assert_no_error(error);
	for (i = 0; i < 2; i++)
		g_assert_cmpuint(lattice_animation_get_delay_ms(b, i), >=, LATTICE_ANIMATION_MIN_DELAY_MS);
}

/* ── refused ─────────────────────────────────────────────────────────── */

/* nothing to read, or not an image at all: refused, never decoded */
static void
test_not_images(void)
{
	static const gchar *const junk[] = {
		"",
		"GIF89a",
		"<html><img src=x onerror=alert(1)></html>",
		"<svg xmlns='http://www.w3.org/2000/svg'/>",
		("\x7f" "ELF\x02\x01\x01"),
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(junk); i++)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(junk[i], strlen(junk[i]));
		g_autoptr(GError) error = NULL;
		LatticeAnimation *anim;

		anim = lattice_media_decode_animation(bytes, 64, 64, &error);
		g_assert_null(anim);
		g_assert_nonnull(error);
		g_assert_true(error->domain == LATTICE_ERROR);
	}
}

/* truncated anywhere, or random bytes behind a GIF signature: an error, no crash */
static void
test_truncated_and_garbage(void)
{
	g_autoptr(GBytes) gif = NULL;
	gsize len;
	const guint8 *data;
	gsize cut;
	guint8 noise[4096];
	guint i;

	if (!need_decoder())
		return;
	gif = make_gif(4, 16, 16, 10, 0, 0);
	data = g_bytes_get_data(gif, &len);

	/* inside the header, the palette, the first frame's data */
	for (cut = 8; cut < len / 3; cut += 97)
	{
		g_autoptr(GBytes) part = g_bytes_new(data, cut);
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeAnimation) anim = NULL;

		anim = lattice_media_decode_animation(part, 64, 64, &error);
		g_assert_null(anim);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	}

	/* random noise after the signature */
	memcpy(noise, "GIF89a", 6);
	for (i = 6; i < sizeof(noise); i++)
		noise[i] = (guint8)g_test_rand_int_range(0, 256);
	{
		g_autoptr(GBytes) bytes = g_bytes_new(noise, sizeof(noise));
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeAnimation) anim = NULL;

		anim = lattice_media_decode_animation(bytes, 64, 64, &error);
		/* either refused, or a sane result: never a crash or a giant */
		if (anim != NULL)
		{
			g_assert_cmpuint(lattice_animation_get_width(anim), <=, 64);
			g_assert_cmpuint(lattice_animation_get_height(anim), <=, 64);
		}
		else
			g_assert_nonnull(error);
	}
}

/* a 65535 x 65535 image is refused from its header, before any frame */
static void
test_giant_declared_size(void)
{
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAnimation) anim = NULL;
	GByteArray *raw;
	guint8 *desc;

	if (!need_decoder())
		return;

	/* a 1x1 frame, then the screen and the descriptor rewritten to 65535 x 65535 */
	gif = make_gif(1, 1, 1, 0, 65535, 65535);
	raw = g_byte_array_new();
	g_byte_array_append(raw, g_bytes_get_data(gif, NULL), (guint)g_bytes_get_size(gif));
	desc = memchr(raw->data + 13 + 128 * 3, 0x2C, raw->len - 13 - 128 * 3);
	g_assert_nonnull(desc);
	desc[5] = 0xFF;
	desc[6] = 0xFF;
	desc[7] = 0xFF;
	desc[8] = 0xFF;
	g_clear_pointer(&gif, g_bytes_unref);
	gif = g_byte_array_free_to_bytes(raw);

	anim = lattice_media_decode_animation(gif, 64, 64, &error);
	g_assert_null(anim);
	g_assert_nonnull(error);
	g_assert_true(g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE) ||
	              g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_INVALID));
}

/*
 * a hostile image may kill glycin's (reused) loader process; the next
 * good image must still decode (lattice retries once on a fresh loader)
 */
static void
test_recovers_after_hostile(void)
{
	g_autoptr(GBytes) good = NULL;
	guint round;

	if (!need_decoder())
		return;
	good = make_gif(2, 4, 4, 10, 0, 0);
	for (round = 0; round < 3; round++)
	{
		g_autoptr(GBytes) bad = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeAnimation) anim = NULL;
		GByteArray *raw;
		guint8 *desc;

		/* the giant-size image of /animation/giant-declared-size */
		bad = make_gif(1, 1, 1, 0, 65535, 65535);
		raw = g_byte_array_new();
		g_byte_array_append(raw, g_bytes_get_data(bad, NULL), (guint)g_bytes_get_size(bad));
		desc = memchr(raw->data + 13 + 128 * 3, 0x2C, raw->len - 13 - 128 * 3);
		desc[5] = desc[6] = desc[7] = desc[8] = 0xFF;
		g_clear_pointer(&bad, g_bytes_unref);
		bad = g_byte_array_free_to_bytes(raw);
		g_assert_null(lattice_media_decode_animation(bad, 64, 64, &error));
		g_clear_error(&error);

		anim = lattice_media_decode_animation(good, 64, 64, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(lattice_animation_get_n_frames(anim), ==, 2);
	}
}

/* one frame over LATTICE_ANIMATION_MAX_FRAMES: refused whole */
static void
test_too_many_frames(void)
{
	g_autoptr(GBytes) ok = NULL;
	g_autoptr(GBytes) over = NULL;
	g_autoptr(LatticeAnimation) a = NULL;
	g_autoptr(LatticeAnimation) b = NULL;
	g_autoptr(GError) error = NULL;

	if (!need_decoder())
		return;
	ok = make_gif(LATTICE_ANIMATION_MAX_FRAMES, 1, 1, 2, 0, 0);
	a = lattice_media_decode_animation(ok, 64, 64, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_animation_get_n_frames(a), ==, LATTICE_ANIMATION_MAX_FRAMES);

	over = make_gif(LATTICE_ANIMATION_MAX_FRAMES + 1, 1, 1, 2, 0, 0);
	b = lattice_media_decode_animation(over, 64, 64, &error);
	g_assert_null(b);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
}

/* more decoded pixels than LATTICE_ANIMATION_MAX_BYTES: refused whole */
static void
test_too_many_bytes(void)
{
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(LatticeAnimation) anim = NULL;
	g_autoptr(GError) error = NULL;
	guint frames;

	if (!need_decoder())
		return;

	/* 1024 x 1024 RGBA is 4 MiB a frame: one frame past the budget */
	frames = (guint)(LATTICE_ANIMATION_MAX_BYTES / (1024 * 1024 * 4)) + 1;
	gif = make_gif(frames, 1024, 1024, 5, 0, 0);
	g_assert_cmpint((gint64)g_bytes_get_size(gif), <, LATTICE_MEDIA_MAX_DECODE_BYTES);
	anim = lattice_media_decode_animation(gif, 4096, 4096, &error);
	g_assert_null(anim);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
}

/* input over LATTICE_MEDIA_MAX_DECODE_BYTES is refused before it is parsed */
static void
test_input_over_cap(void)
{
	g_autoptr(GBytes) big = NULL;
	g_autoptr(GError) error = NULL;
	guint8 *data;
	gsize len;

	len = (gsize)LATTICE_MEDIA_MAX_DECODE_BYTES + 1;
	data = g_malloc0(len);
	memcpy(data, "GIF89a", 6);
	big = g_bytes_new_take(data, len);
	g_assert_null(lattice_media_decode_animation(big, 64, 64, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* ── asynchronous ────────────────────────────────────────────────────── */

typedef struct
{
	GMainLoop        *loop;
	LatticeAnimation *anim;
	GError           *error;
	gboolean          done;
} AsyncResult;

static void
on_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AsyncResult *r = user_data;

	(void)source;
	r->anim = lattice_media_decode_animation_finish(result, &r->error);
	r->done = TRUE;
	g_main_loop_quit(r->loop);
}

/* the async form answers from the main loop, later, with the same frames */
static void
test_async(void)
{
	g_autoptr(GBytes) gif = NULL;
	AsyncResult r = { 0 };

	if (!need_decoder())
		return;
	gif = make_gif(2, 4, 4, 10, 0, 0);
	r.loop = g_main_loop_new(NULL, FALSE);
	lattice_media_decode_animation_async(gif, 64, 64, NULL, on_decoded, &r);
	g_assert_false(r.done);
	g_main_loop_run(r.loop);
	g_assert_no_error(r.error);
	g_assert_cmpuint(lattice_animation_get_n_frames(r.anim), ==, 2);
	g_object_unref(r.anim);
	g_main_loop_unref(r.loop);
}

/* a cancelled request finishes with G_IO_ERROR_CANCELLED */
static void
test_async_cancelled(void)
{
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(GCancellable) cancel = NULL;
	AsyncResult r = { 0 };

	gif = make_gif(2, 4, 4, 10, 0, 0);
	cancel = g_cancellable_new();
	g_cancellable_cancel(cancel);
	r.loop = g_main_loop_new(NULL, FALSE);
	lattice_media_decode_animation_async(gif, 64, 64, cancel, on_decoded, &r);
	g_main_loop_run(r.loop);
	g_assert_null(r.anim);
	g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_error_free(r.error);
	g_main_loop_unref(r.loop);
}

/* ── the build switch and the type check ─────────────────────────────── */

/* without glycin the API says so instead of pretending */
static void
test_not_supported(void)
{
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAnimation) anim = NULL;

	if (lattice_media_can_decode_animation())
	{
		g_test_skip("built with glycin (GLYCIN=1)");
		return;
	}
	gif = make_gif(2, 4, 4, 10, 0, 0);
	anim = lattice_media_decode_animation(gif, 64, 64, &error);
	g_assert_null(anim);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
}

/* where animations play: macOS has an option per room kind, the others none */
static void
test_rooms(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	gboolean can = lattice_media_can_decode_animation();
#ifdef __APPLE__
	gboolean options = TRUE;
#else
	gboolean options = FALSE;
#endif

	g_assert_cmpint(lattice_media_can_animate_in_room(NULL, FALSE), ==, can);
	g_assert_cmpint(lattice_media_can_animate_in_room(NULL, TRUE), ==, can && !options);
	g_assert_cmpint(lattice_media_can_animate_in_room(config, FALSE), ==, can);
	g_assert_cmpint(lattice_media_can_animate_in_room(config, TRUE), ==, can && !options);

	/* each option is its own room kind's alone */
	g_assert_true(lattice_config_set_boolean(config, "media.macos.animate_encrypted", TRUE, NULL));
	g_assert_true(lattice_config_set_boolean(config, "media.macos.animate_unencrypted", FALSE, NULL));
	g_assert_cmpint(lattice_media_can_animate_in_room(config, TRUE), ==, can);
	g_assert_cmpint(lattice_media_can_animate_in_room(config, FALSE), ==, can && !options);

	/* what frontends ask: a room nobody knows counts as encrypted */
	{
		g_autoptr(LatticeConfig) defaults = lattice_config_new();
		g_autoptr(LatticeApp) app = lattice_app_new(defaults);

		g_assert_cmpint(lattice_app_can_animate_in_room(app, NULL), ==, can && !options);
		g_assert_cmpint(lattice_app_can_animate_in_room(app, "!nowhere:mock.test"), ==, can && !options);
		lattice_app_activate_demo(app);
		g_assert_cmpint(lattice_app_can_animate_in_room(app, "!nowhere:lattice.demo"), ==, can && !options);
		g_assert_nonnull(lattice_app_get_room(app, LATTICE_DEMO_ROOM_ID));
		g_assert_cmpint(lattice_app_can_animate_in_room(app, LATTICE_DEMO_ROOM_ID), ==,
		                can && !(options && lattice_room_get_encrypted(lattice_app_get_room(app, LATTICE_DEMO_ROOM_ID))));
	}
}

/* cut short or flipped at every kind of place: an error or a sane result,
 * and the next good image still decodes */
static void
test_hostile_webp_apng(void)
{
	const struct
	{
		const guint8 *data;
		gsize         len;
	} cases[] = {
		{ ANIM_WEBP, sizeof(ANIM_WEBP) - 1 },
		{ ANIM_PNG, sizeof(ANIM_PNG) - 1 },
	};
	guint i;

	if (!need_decoder())
		return;
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		gsize at;

		for (at = 12; at < cases[i].len; at += 11)
		{
			g_autofree guint8 *copy = g_memdup2(cases[i].data, cases[i].len);
			g_autoptr(GBytes) cut = g_bytes_new(cases[i].data, at);
			g_autoptr(GBytes) flipped = NULL;
			g_autoptr(LatticeAnimation) a = NULL;
			g_autoptr(LatticeAnimation) b = NULL;
			g_autoptr(GError) error_a = NULL;
			g_autoptr(GError) error_b = NULL;

			copy[at] ^= 0xff;
			flipped = g_bytes_new(copy, cases[i].len);
			a = lattice_media_decode_animation(cut, 64, 64, &error_a);
			b = lattice_media_decode_animation(flipped, 64, 64, &error_b);
			g_assert_true((a != NULL) != (error_a != NULL));
			g_assert_true((b != NULL) != (error_b != NULL));
			if (b != NULL)
				g_assert_cmpuint(lattice_animation_get_width(b), <=, 64);
		}
	}
	{
		g_autoptr(GBytes) good = make_gif(2, 4, 4, 10, 0, 0);
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeAnimation) anim = lattice_media_decode_animation(good, 64, 64, &error);

		g_assert_no_error(error);
		g_assert_cmpuint(lattice_animation_get_n_frames(anim), ==, 2);
	}
}

static void
test_animatable_mime(void)
{
	g_assert_true(lattice_media_is_animatable_mime("image/gif"));
	g_assert_true(lattice_media_is_animatable_mime("IMAGE/GIF"));
	g_assert_true(lattice_media_is_animatable_mime("image/apng"));
	/* GIF services send most GIFs as animated WebP */
	g_assert_true(lattice_media_is_animatable_mime("image/webp"));
	g_assert_true(lattice_media_is_animatable_mime("Image/WebP"));
	/* mostly screenshots: thumbnails in the timeline */
	g_assert_false(lattice_media_is_animatable_mime("image/png"));
	g_assert_false(lattice_media_is_animatable_mime("image/jpeg"));
	g_assert_false(lattice_media_is_animatable_mime("image/svg+xml"));
	g_assert_false(lattice_media_is_animatable_mime("text/html"));
	g_assert_false(lattice_media_is_animatable_mime("image/gif; x=1"));
	g_assert_false(lattice_media_is_animatable_mime(""));
	g_assert_false(lattice_media_is_animatable_mime(NULL));
}

/* the enum is registered with its nicks (the config's values) */
static void
test_autoplay_enum(void)
{
	GEnumClass *klass;

	klass = g_type_class_ref(LATTICE_TYPE_GIF_AUTOPLAY);
	g_assert_cmpstr(g_enum_get_value(klass, LATTICE_GIF_AUTOPLAY_ALWAYS)->value_nick, ==, "always");
	g_assert_cmpstr(g_enum_get_value(klass, LATTICE_GIF_AUTOPLAY_HOVER)->value_nick, ==, "hover");
	g_assert_cmpstr(g_enum_get_value(klass, LATTICE_GIF_AUTOPLAY_CLICK)->value_nick, ==, "click");
	g_assert_cmpstr(g_enum_get_value(klass, LATTICE_GIF_AUTOPLAY_NEVER)->value_nick, ==, "never");
	g_type_class_unref(klass);
}

int
main(
	int   argc,
	char *argv[]
){
	gint status;

	/* macOS: this program is its own image loader */
	if (lattice_media_run_loader(argc, argv, &status))
		return status;
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/animation/gif-frames", test_gif_frames);
	g_test_add_func("/animation/still", test_still);
	g_test_add_func("/animation/scaled", test_scaled);
	g_test_add_func("/animation/webp-apng", test_webp_apng);
	g_test_add_func("/animation/delay-floor", test_delay_floor);
	g_test_add_func("/animation/not-images", test_not_images);
	g_test_add_func("/animation/truncated-and-garbage", test_truncated_and_garbage);
	g_test_add_func("/animation/giant-declared-size", test_giant_declared_size);
	g_test_add_func("/animation/recovers-after-hostile", test_recovers_after_hostile);
	g_test_add_func("/animation/too-many-frames", test_too_many_frames);
	g_test_add_func("/animation/too-many-bytes", test_too_many_bytes);
	g_test_add_func("/animation/input-over-cap", test_input_over_cap);
	g_test_add_func("/animation/async", test_async);
	g_test_add_func("/animation/async-cancelled", test_async_cancelled);
	g_test_add_func("/animation/not-supported", test_not_supported);
	g_test_add_func("/animation/rooms", test_rooms);
	g_test_add_func("/animation/hostile-webp-apng", test_hostile_webp_apng);
	g_test_add_func("/animation/animatable-mime", test_animatable_mime);
	g_test_add_func("/animation/autoplay-enum", test_autoplay_enum);
	return g_test_run();
}
