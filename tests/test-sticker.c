/* test-sticker.c - sticker packs: local, MSC2545, import and search
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Packs and their images come from strangers: wrong magic bytes, oversize
 * files, absurd dimensions, paths escaping the pack and non-mxc URLs must
 * all be refused.
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

/* ── fixtures ────────────────────────────────────────────────────────── */

/* a tiny valid PNG header (IHDR only: enough for probing) */
static GByteArray *
png_bytes(
	guint32 width,
	guint32 height,
	gsize   pad_to
){
	static const guint8 magic[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	GByteArray *bytes;
	guint8 ihdr[25] = { 0, 0, 0, 13, 'I', 'H', 'D', 'R' };

	ihdr[8] = (guint8)(width >> 24);
	ihdr[9] = (guint8)(width >> 16);
	ihdr[10] = (guint8)(width >> 8);
	ihdr[11] = (guint8)width;
	ihdr[12] = (guint8)(height >> 24);
	ihdr[13] = (guint8)(height >> 16);
	ihdr[14] = (guint8)(height >> 8);
	ihdr[15] = (guint8)height;
	ihdr[16] = 8;
	ihdr[17] = 6;
	bytes = g_byte_array_new();
	g_byte_array_append(bytes, magic, sizeof magic);
	g_byte_array_append(bytes, ihdr, sizeof ihdr);
	while (bytes->len < pad_to)
	{
		guint8 zero = 0;

		g_byte_array_append(bytes, &zero, 1);
	}
	return bytes;
}

static void
write_bytes(
	const gchar *dir,
	const gchar *name,
	GByteArray  *bytes
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, (const gchar *)bytes->data, bytes->len, NULL));
}

static void
write_text(
	const gchar *dir,
	const gchar *name,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static void
write_png(
	const gchar *dir,
	const gchar *name
){
	g_autoptr(GByteArray) png = png_bytes(16, 16, 64);

	write_bytes(dir, name, png);
}

static gchar *
fresh_dir(
	const gchar *name
){
	gchar *dir = g_build_filename(g_get_tmp_dir(), "stickers", name, NULL);
#ifndef G_OS_WIN32
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", dir);

	g_assert_true(g_spawn_command_line_sync(cmd, NULL, NULL, NULL, NULL));
#endif
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	return dir;
}

static gboolean
warnings_mention(
	gchar       **warnings,
	const gchar  *needle
){
	guint i;

	for (i = 0; warnings[i] != NULL; i++)
	{
		if (strstr(warnings[i], needle) != NULL)
			return TRUE;
	}
	return FALSE;
}

/* ── validation ──────────────────────────────────────────────────────── */

static void
test_shortcodes(void)
{
	const gchar *good[] = { "blep", "cat_2", "a-b", "x+1", "v1.2", "A", NULL };
	const gchar *bad[] = { "", ":blep:", "has space", "<b>", "é", "a/b", "a\nb", NULL };
	g_autofree gchar *long_code = g_strnfill(LATTICE_STICKER_SHORTCODE_MAX + 1, 'a');
	guint i;

	for (i = 0; good[i] != NULL; i++)
		g_assert_true(lattice_sticker_validate_shortcode(good[i], NULL));
	for (i = 0; bad[i] != NULL; i++)
		g_assert_false(lattice_sticker_validate_shortcode(bad[i], NULL));
	g_assert_false(lattice_sticker_validate_shortcode(long_code, NULL));
}

static void
test_mxc_uris(void)
{
	const gchar *good[] = { "mxc://example.org/abcDEF123", "mxc://localhost:8448/a_b-c", NULL };
	const gchar *bad[] = { "http://example.org/a.png", "https://example.org/a", "file:///etc/passwd",
	                       "mxc://", "mxc://example.org", "mxc://example.org/", "mxc:///media",
	                       "mxc://ex ample.org/a", "mxc://example.org/a/../b", "mxc://example.org/a?x=1",
	                       "MXC://example.org/a", NULL };
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; good[i] != NULL; i++)
		g_assert_true(lattice_sticker_validate_mxc_uri(good[i], NULL));
	for (i = 0; bad[i] != NULL; i++)
		if (lattice_sticker_validate_mxc_uri(bad[i], NULL))
			g_error("accepted %s", bad[i]);
	g_assert_false(lattice_sticker_validate_mxc_uri("https://evil.example/track.png", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
}

/* magic bytes, not names; dimensions bounded */
static void
test_probe(void)
{
	static const guint8 gif[] = { 'G', 'I', 'F', '8', '9', 'a', 32, 0, 16, 0, 0, 0 };
	static const guint8 jpeg[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00,
	                               0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x30, 0x00, 0x40, 0x01, 0x01, 0x11, 0x00 };
	static const guint8 webp[30] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P',
	                                 'V', 'P', '8', 'X', 10, 0, 0, 0, 0, 0, 0, 0, 99, 0, 0, 49, 0, 0 };
	static const guint8 text[] = "<svg onload=alert(1)>  not an image at all";
	g_autoptr(GByteArray) png = png_bytes(20, 10, 0);
	g_autoptr(GByteArray) huge = png_bytes(100000, 1, 0);
	g_autoptr(GByteArray) zero = png_bytes(0, 10, 0);
	g_autofree gchar *mime = NULL;
	gint w;
	gint h;

	g_assert_true(lattice_sticker_probe_image_data(png->data, png->len, &mime, &w, &h, NULL));
	g_assert_cmpstr(mime, ==, "image/png");
	g_assert_cmpint(w, ==, 20);
	g_assert_cmpint(h, ==, 10);
	g_clear_pointer(&mime, g_free);
	g_assert_true(lattice_sticker_probe_image_data(gif, sizeof gif, &mime, &w, &h, NULL));
	g_assert_cmpstr(mime, ==, "image/gif");
	g_assert_cmpint(w, ==, 32);
	g_clear_pointer(&mime, g_free);
	g_assert_true(lattice_sticker_probe_image_data(jpeg, sizeof jpeg, &mime, &w, &h, NULL));
	g_assert_cmpstr(mime, ==, "image/jpeg");
	g_assert_cmpint(w, ==, 64);
	g_assert_cmpint(h, ==, 48);
	g_clear_pointer(&mime, g_free);
	g_assert_true(lattice_sticker_probe_image_data(webp, sizeof webp, &mime, &w, &h, NULL));
	g_assert_cmpstr(mime, ==, "image/webp");
	g_assert_cmpint(w, ==, 100);
	g_assert_cmpint(h, ==, 50);

	g_assert_false(lattice_sticker_probe_image_data(text, sizeof text, NULL, NULL, NULL, NULL));
	g_assert_false(lattice_sticker_probe_image_data(huge->data, huge->len, NULL, NULL, NULL, NULL));
	g_assert_false(lattice_sticker_probe_image_data(zero->data, zero->len, NULL, NULL, NULL, NULL));
	g_assert_false(lattice_sticker_probe_image_data(png->data, 10, NULL, NULL, NULL, NULL)); /* truncated */
	g_assert_false(lattice_sticker_probe_image_data(jpeg, 6, NULL, NULL, NULL, NULL));
}

/* what an Android keyboard hands over: a sticker by its size and type */
static void
test_received(void)
{
	static const guint8 gif[] = { 'G', 'I', 'F', '8', '9', 'a', 0, 2, 0, 2, 0, 0 };     /* 512 x 512 */
	static const guint8 large[] = { 'G', 'I', 'F', '8', '9', 'a', 1, 2, 16, 0, 0, 0 };  /* 513 x 16 */
	static const guint8 jpeg[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00,
	                               0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x30, 0x00, 0x40, 0x01, 0x01, 0x11, 0x00 };
	g_autoptr(GBytes) good = g_bytes_new_static(gif, sizeof gif);
	g_autoptr(GBytes) wide = g_bytes_new_static(large, sizeof large);
	g_autoptr(GBytes) photo = g_bytes_new_static(jpeg, sizeof jpeg);
	g_autoptr(GBytes) text = g_bytes_new_static("<svg/> no image at all, but some text", 37);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeSticker) sticker = lattice_sticker_new_received("/tmp/keyboard-image.gif", good, &error);

	g_assert_no_error(error);
	g_assert_nonnull(sticker);
	g_assert_cmpstr(lattice_sticker_get_path(sticker), ==, "/tmp/keyboard-image.gif");
	g_assert_cmpstr(lattice_sticker_get_mimetype(sticker), ==, "image/gif");
	g_assert_cmpint(lattice_sticker_get_width(sticker), ==, 512);
	g_assert_cmpint(lattice_sticker_get_size(sticker), ==, (gint64)sizeof gif);
	g_assert_null(lattice_sticker_get_url(sticker));

	/* pictures: attached instead */
	g_assert_null(lattice_sticker_new_received("/tmp/a.gif", wide, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);
	g_assert_null(lattice_sticker_new_received("/tmp/a.jpg", photo, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);
	g_assert_null(lattice_sticker_new_received("/tmp/a.webp", text, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
}

/* ── local packs ─────────────────────────────────────────────────────── */

static void
test_example_pack(void)
{
	g_autofree gchar *dir = g_build_filename(LATTICE_SRCDIR, "data", "stickers", "examples", "lattice-basics", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeStickerPack) pack = lattice_sticker_pack_new_from_dir(dir, 512 * 1024, &error);
	g_auto(GStrv) warnings = NULL;
	LatticeSticker *blue;
	LatticeSticker *green;

	g_assert_no_error(error);
	g_assert_cmpstr(lattice_sticker_pack_get_id(pack), ==, "lattice-basics");
	g_assert_cmpstr(lattice_sticker_pack_get_display_name(pack), ==, "Lattice basics");
	g_assert_true(g_str_has_suffix(lattice_sticker_pack_get_avatar(pack), "lattice-blue.png"));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_sticker_pack_get_stickers(pack)), ==, 2);
	warnings = lattice_sticker_pack_get_warnings(pack);
	g_assert_cmpuint(g_strv_length(warnings), ==, 0);

	blue = lattice_sticker_pack_lookup(pack, "lattice-blue");
	g_assert_nonnull(blue);
	g_assert_cmpstr(lattice_sticker_get_body(blue), ==, "a blue lattice square");
	g_assert_cmpstr(lattice_sticker_get_mimetype(blue), ==, "image/png");
	g_assert_cmpint(lattice_sticker_get_width(blue), ==, 16);
	g_assert_cmpstr(lattice_sticker_get_pack_id(blue), ==, "lattice-basics");
	g_assert_cmpint(lattice_sticker_pack_get_sticker_usage(pack, blue), ==,
	                LATTICE_STICKER_USAGE_STICKER | LATTICE_STICKER_USAGE_EMOTICON);
	green = lattice_sticker_pack_lookup(pack, "lattice-green");
	g_assert_cmpint(lattice_sticker_pack_get_sticker_usage(pack, green), ==, LATTICE_STICKER_USAGE_EMOTICON);

	/* a local pack cannot be published before its images are uploaded */
	g_assert_null(lattice_sticker_pack_to_msc2545_json(pack, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
}

/* invalid images are skipped with a reason, the rest of the pack loads */
static void
test_invalid_images(void)
{
	g_autofree gchar *root = fresh_dir("invalid");
	g_autofree gchar *dir = g_build_filename(root, "bad", NULL);
	g_autofree gchar *outside = g_build_filename(root, "outside.png", NULL);
	g_autofree gchar *link = g_build_filename(dir, "link.png", NULL);
	g_autoptr(GByteArray) big = png_bytes(16, 16, 20 * 1024);
	g_autoptr(GByteArray) wide = png_bytes(9000, 16, 64);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeStickerPack) pack = NULL;
	g_auto(GStrv) warnings = NULL;

	write_png(dir, "good.png");
	write_text(dir, "fake.png", "GIF? no: just text pretending to be a PNG");
	write_bytes(dir, "big.png", big);
	write_bytes(dir, "wide.png", wide);
	write_png(root, "outside.png");
	g_assert_cmpint(symlink(outside, link), ==, 0);
	write_text(dir, "pack.yaml",
		"display_name: \"Bad\"\n"
		"images:\n"
		"  good: { file: \"good.png\" }\n"
		"  fake: { file: \"fake.png\" }\n"
		"  big: { file: \"big.png\" }\n"
		"  wide: { file: \"wide.png\" }\n"
		"  up: { file: \"../outside.png\" }\n"
		"  abs: { file: \"/etc/passwd\" }\n"
		"  link: { file: \"link.png\" }\n"
		"  missing: { file: \"nope.png\" }\n"
		"  \"bad code\": { file: \"good.png\" }\n"
		"  nofile: { body: \"x\" }\n"
		"unknown: 1\n");

	pack = lattice_sticker_pack_new_from_dir(dir, 16 * 1024, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_sticker_pack_get_stickers(pack)), ==, 1);
	g_assert_nonnull(lattice_sticker_pack_lookup(pack, "good"));
	warnings = lattice_sticker_pack_get_warnings(pack);
	g_assert_true(warnings_mention(warnings, "fake: "));
	g_assert_true(warnings_mention(warnings, "larger than"));
	g_assert_true(warnings_mention(warnings, "dimensions"));
	g_assert_true(warnings_mention(warnings, "\"..\""));
	g_assert_true(warnings_mention(warnings, "outside"));
	g_assert_true(warnings_mention(warnings, "unknown key"));
	g_assert_cmpuint(g_strv_length(warnings), ==, 10);
}

/* a directory without pack.yaml: every image, shortcodes from file names */
static void
test_plain_dir(void)
{
	g_autofree gchar *root = fresh_dir("plain");
	g_autofree gchar *dir = g_build_filename(root, "cats", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeStickerPack) pack = NULL;

	write_png(dir, "loaf.png");
	write_png(dir, "big cat!.png");
	write_text(dir, "README.txt", "not an image");
	pack = lattice_sticker_pack_new_from_dir(dir, 512 * 1024, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_sticker_pack_get_display_name(pack), ==, "cats");
	g_assert_nonnull(lattice_sticker_pack_lookup(pack, "loaf"));
	g_assert_nonnull(lattice_sticker_pack_lookup(pack, "big_cat_"));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_sticker_pack_get_stickers(pack)), ==, 2);

	/* the directory name is the id: an invalid one is refused */
	{
		g_autofree gchar *hidden = g_build_filename(root, ".hidden", NULL);
		g_autoptr(LatticeStickerPack) none = NULL;

		write_png(hidden, "a.png");
		none = lattice_sticker_pack_new_from_dir(hidden, 512 * 1024, &error);
		g_assert_null(none);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	}
}

/* ── MSC2545 ─────────────────────────────────────────────────────────── */

static const gchar *msc_json =
	"{\"pack\":{\"display_name\":\"Room pack\",\"avatar_url\":\"mxc://example.org/avatar1\","
	"\"usage\":[\"emoticon\"],\"attribution\":\"by someone\"},"
	"\"images\":{"
	"\"wave\":{\"url\":\"mxc://example.org/wave1\",\"body\":\"waving\","
	"\"info\":{\"mimetype\":\"image/png\",\"w\":64,\"h\":64,\"size\":1234}},"
	"\"party\":{\"url\":\"mxc://example.org/party2\",\"usage\":[\"sticker\",\"emoticon\"]},"
	"\"tracker\":{\"url\":\"https://evil.example/pixel.png\"},"
	"\"nourl\":{\"body\":\"x\"},"
	"\"bad code\":{\"url\":\"mxc://example.org/x\"},"
	"\"notobj\":42"
	"}}";

static void
test_msc2545_roundtrip(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeStickerPack) pack = NULL;
	g_autoptr(LatticeStickerPack) again = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *json2 = NULL;
	g_auto(GStrv) warnings = NULL;
	LatticeSticker *wave;

	pack = lattice_sticker_pack_new_from_msc2545_json("room-pack", msc_json, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_sticker_pack_get_display_name(pack), ==, "Room pack");
	g_assert_cmpstr(lattice_sticker_pack_get_avatar(pack), ==, "mxc://example.org/avatar1");
	g_assert_cmpstr(lattice_sticker_pack_get_attribution(pack), ==, "by someone");
	g_assert_cmpint(lattice_sticker_pack_get_usage(pack), ==, LATTICE_STICKER_USAGE_EMOTICON);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_sticker_pack_get_stickers(pack)), ==, 2);
	g_assert_null(lattice_sticker_pack_lookup(pack, "tracker"));   /* non-mxc url rejected */
	g_assert_null(lattice_sticker_pack_lookup(pack, "nourl"));
	warnings = lattice_sticker_pack_get_warnings(pack);
	g_assert_cmpuint(g_strv_length(warnings), ==, 4);
	g_assert_true(warnings_mention(warnings, "mxc://"));

	wave = lattice_sticker_pack_lookup(pack, "wave");
	g_assert_cmpstr(lattice_sticker_get_url(wave), ==, "mxc://example.org/wave1");
	g_assert_cmpstr(lattice_sticker_get_body(wave), ==, "waving");
	g_assert_cmpstr(lattice_sticker_get_mimetype(wave), ==, "image/png");
	g_assert_cmpint(lattice_sticker_get_width(wave), ==, 64);
	g_assert_cmpint(lattice_sticker_get_size(wave), ==, 1234);
	g_assert_cmpint(lattice_sticker_pack_get_sticker_usage(pack, wave), ==, LATTICE_STICKER_USAGE_EMOTICON);
	g_assert_cmpint(lattice_sticker_pack_get_sticker_usage(pack, lattice_sticker_pack_lookup(pack, "party")), ==,
	                LATTICE_STICKER_USAGE_STICKER | LATTICE_STICKER_USAGE_EMOTICON);

	/* emit, parse again, emit again: identical */
	json = lattice_sticker_pack_to_msc2545_json(pack, &error);
	g_assert_no_error(error);
	again = lattice_sticker_pack_new_from_msc2545_json("room-pack", json, &error);
	g_assert_no_error(error);
	json2 = lattice_sticker_pack_to_msc2545_json(again, &error);
	g_assert_cmpstr(json, ==, json2);
	g_assert_nonnull(strstr(json, "\"avatar_url\":\"mxc://example.org/avatar1\""));
	g_assert_null(strstr(json, "evil.example"));
}

static void
test_msc2545_malformed(void)
{
	const gchar *bad[] = { "", "[]", "{", "{\"images\":[]}", "{\"pack\":{}}", "null", "\"x\"", NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeStickerPack) pack = NULL;
	g_autofree gchar *huge = NULL;
	guint i;

	for (i = 0; bad[i] != NULL; i++)
	{
		g_autoptr(LatticeStickerPack) p = lattice_sticker_pack_new_from_msc2545_json("x", bad[i], &error);

		g_assert_null(p);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
		g_clear_error(&error);
	}
	huge = g_strnfill(LATTICE_STICKER_PACK_JSON_MAX_BYTES + 1, ' ');
	pack = lattice_sticker_pack_new_from_msc2545_json("x", huge, &error);
	g_assert_null(pack);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);

	/* an http avatar is dropped, not followed */
	pack = lattice_sticker_pack_new_from_msc2545_json("x",
		"{\"pack\":{\"avatar_url\":\"http://evil.example/a.png\"},\"images\":{}}", &error);
	g_assert_no_error(error);
	g_assert_null(lattice_sticker_pack_get_avatar(pack));
	lattice_sticker_pack_set_avatar(pack, "https://evil.example/b.png");
	g_assert_null(lattice_sticker_pack_get_avatar(pack));
	g_assert_cmpstr(LATTICE_STICKER_EVENT_USER_EMOTES, ==, "im.ponies.user_emotes");
	g_assert_cmpstr(LATTICE_STICKER_EVENT_ROOM_EMOTES, ==, "im.ponies.room_emotes");
}

/* a pack built in code: duplicates refused, JSON built */
static void
test_build_pack(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeStickerPack) pack = lattice_sticker_pack_new("mine", "Mine", &error);
	g_autoptr(LatticeSticker) a = lattice_sticker_new("a", &error);
	g_autoptr(LatticeSticker) dup = lattice_sticker_new("a", &error);
	g_autofree gchar *json = NULL;

	g_assert_no_error(error);
	g_assert_null(lattice_sticker_new("no good", &error));
	g_clear_error(&error);
	g_assert_false(lattice_sticker_set_url(a, "http://x/y", &error));
	g_clear_error(&error);
	g_assert_true(lattice_sticker_set_url(a, "mxc://h/a1", &error));
	lattice_sticker_set_body(a, "line\nbreak");
	g_assert_true(lattice_sticker_pack_add_sticker(pack, a, &error));
	g_assert_false(lattice_sticker_pack_add_sticker(pack, dup, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	json = lattice_sticker_pack_to_msc2545_json(pack, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(json, "\"url\":\"mxc://h/a1\""));
	g_assert_null(lattice_sticker_pack_new("../x", NULL, &error));
}

/* ── store, import, search ───────────────────────────────────────────── */

static LatticeStickerStore *
test_store(
	const gchar *user_dir,
	const gchar *extra_dir
){
	LatticeConfig *config = lattice_config_new();
	LatticeStickerStore *store;
	const gchar *dirs[2] = { extra_dir, NULL };

	if (extra_dir != NULL)
		g_assert_true(lattice_config_set_string_list(config, "stickers.dirs", dirs, NULL));
	g_assert_true(lattice_config_set_int(config, "stickers.max_size_kb", 16, NULL));
	store = lattice_sticker_store_new(config);
	g_object_unref(config);
	lattice_sticker_store_set_user_dir(store, user_dir);
	return store;
}

static void
test_store_load(void)
{
	g_autofree gchar *root = fresh_dir("store");
	g_autofree gchar *user = g_build_filename(root, "user", NULL);
	g_autofree gchar *extra = g_build_filename(root, "extra", NULL);
	g_autofree gchar *u1 = g_build_filename(user, "cats", NULL);
	g_autofree gchar *e1 = g_build_filename(extra, "cats", NULL);
	g_autofree gchar *e2 = g_build_filename(extra, "dogs", NULL);
	g_autoptr(LatticeStickerStore) store = NULL;
	g_autoptr(LatticeStickerPack) remote = NULL;
	g_auto(GStrv) warnings = NULL;
	g_auto(GStrv) path = NULL;
	g_autoptr(GError) error = NULL;

	write_png(u1, "loaf.png");
	write_png(e1, "other.png");
	write_png(e2, "bork.png");
	store = test_store(user, extra);
	path = lattice_sticker_store_get_search_path(store);
	g_assert_cmpuint(g_strv_length(path), ==, 2);
	g_assert_cmpstr(path[0], ==, user);
	g_assert_false(lattice_sticker_store_is_loaded(store));
	lattice_sticker_store_load(store);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_sticker_store_get_packs(store)), ==, 2);
	g_assert_nonnull(lattice_sticker_pack_lookup(lattice_sticker_store_lookup_pack(store, "cats"), "loaf"));
	warnings = lattice_sticker_store_get_warnings(store);
	g_assert_true(warnings_mention(warnings, "already loaded"));

	/* Matrix packs survive a reload of local ones; ids are unique */
	remote = lattice_sticker_pack_new_from_msc2545_json("room", msc_json, &error);
	g_assert_true(lattice_sticker_store_add_pack(store, remote, &error));
	g_assert_false(lattice_sticker_store_add_pack(store, remote, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	lattice_sticker_store_load(store);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_sticker_store_get_packs(store)), ==, 3);
	g_assert_true(lattice_sticker_store_remove_pack(store, "room"));
	g_assert_false(lattice_sticker_store_remove_pack(store, "room"));
}

static void
test_import_dir(void)
{
	g_autofree gchar *root = fresh_dir("import");
	g_autofree gchar *user = g_build_filename(root, "user", NULL);
	g_autofree gchar *src = g_build_filename(root, "My Pack", NULL);
	g_autofree gchar *outside = g_build_filename(root, "secret.png", NULL);
	g_autofree gchar *link = g_build_filename(src, "sneaky.png", NULL);
	g_autoptr(LatticeStickerStore) store = test_store(user, NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *manifest = NULL;
	g_autofree gchar *text = NULL;
	LatticeStickerPack *pack;
	GStatBuf st;

	write_png(src, "one.png");
	write_text(src, "two.png", "not really");
	write_png(root, "secret.png");
	g_assert_cmpint(symlink(outside, link), ==, 0);
	write_text(src, "pack.yaml",
		"display_name: \"Quote \\\" and\\nnewline\"\n"
		"images:\n"
		"  one: { file: \"one.png\", body: \"first\" }\n"
		"  two: { file: \"two.png\" }\n"
		"  sneaky: { file: \"sneaky.png\" }\n");

	/* "My Pack" is not a valid id: one must be given */
	g_assert_null(lattice_sticker_store_import(store, src, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);

	pack = lattice_sticker_store_import(store, src, "mine", &error);
	g_assert_no_error(error);
	g_assert_nonnull(pack);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_sticker_pack_get_stickers(pack)), ==, 1);
	g_assert_cmpstr(lattice_sticker_get_body(lattice_sticker_pack_lookup(pack, "one")), ==, "first");
	g_assert_cmpstr(lattice_sticker_pack_get_display_name(pack), ==, "Quote \" and\nnewline");
	g_assert_true(lattice_sticker_store_lookup_pack(store, "mine") == pack);

	/* the copy: lattice's own names, 0600, a generated manifest */
	manifest = g_build_filename(user, "mine", "pack.yaml", NULL);
	g_assert_true(g_file_get_contents(manifest, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "one.png"));
	g_assert_null(strstr(text, "sneaky"));
	{
		g_autofree gchar *img = g_build_filename(user, "mine", "one.png", NULL);

		g_assert_cmpint(g_stat(img, &st), ==, 0);
		g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	}

	/* importing again under the same id conflicts */
	g_assert_null(lattice_sticker_store_import(store, src, "mine", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);

	/* nothing acceptable: refused, nothing left behind */
	{
		g_autofree gchar *empty = g_build_filename(root, "empty", NULL);
		g_autofree gchar *target = g_build_filename(user, "empty", NULL);
		g_autoptr(GDir) d = NULL;
		const gchar *name;

		write_text(empty, "x.png", "nope");
		g_assert_null(lattice_sticker_store_import(store, empty, NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
		g_clear_error(&error);
		g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));
		d = g_dir_open(user, 0, NULL);
		while ((name = g_dir_read_name(d)) != NULL)
			g_assert_false(g_str_has_prefix(name, ".import-"));
	}
	g_assert_null(lattice_sticker_store_import(store, "/nonexistent/pack", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
}

/* ── a minimal stored .zip, written by hand ──────────────────────────── */

static guint32
crc32_of(
	const guint8 *data,
	gsize         len
){
	guint32 crc = 0xFFFFFFFFu;
	gsize i;
	gint k;

	for (i = 0; i < len; i++)
	{
		crc ^= data[i];
		for (k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static void
put16(
	GByteArray *b,
	guint32     v
){
	guint8 x[2] = { (guint8)v, (guint8)(v >> 8) };

	g_byte_array_append(b, x, 2);
}

static void
put32(
	GByteArray *b,
	guint32     v
){
	guint8 x[4] = { (guint8)v, (guint8)(v >> 8), (guint8)(v >> 16), (guint8)(v >> 24) };

	g_byte_array_append(b, x, 4);
}

/* @names and @datas, NULL-terminated, as a stored (uncompressed) zip */
static void
write_zip(
	const gchar  *path,
	const gchar **names,
	GByteArray  **datas
){
	g_autoptr(GByteArray) zip = g_byte_array_new();
	g_autoptr(GByteArray) central = g_byte_array_new();
	guint32 offsets[16];
	guint n;
	guint i;

	for (n = 0; names[n] != NULL; n++)
	{
		guint32 crc = crc32_of(datas[n]->data, datas[n]->len);

		offsets[n] = zip->len;
		put32(zip, 0x04034b50);
		put16(zip, 20);
		put16(zip, 0);
		put16(zip, 0);
		put16(zip, 0);
		put16(zip, 0x21);
		put32(zip, crc);
		put32(zip, datas[n]->len);
		put32(zip, datas[n]->len);
		put16(zip, (guint32)strlen(names[n]));
		put16(zip, 0);
		g_byte_array_append(zip, (const guint8 *)names[n], (guint)strlen(names[n]));
		g_byte_array_append(zip, datas[n]->data, datas[n]->len);

		put32(central, 0x02014b50);
		put16(central, 20);
		put16(central, 20);
		put16(central, 0);
		put16(central, 0);
		put16(central, 0);
		put16(central, 0x21);
		put32(central, crc);
		put32(central, datas[n]->len);
		put32(central, datas[n]->len);
		put16(central, (guint32)strlen(names[n]));
		put16(central, 0);
		put16(central, 0);
		put16(central, 0);
		put16(central, 0);
		put32(central, 0);
		put32(central, offsets[n]);
		g_byte_array_append(central, (const guint8 *)names[n], (guint)strlen(names[n]));
	}
	i = zip->len;
	g_byte_array_append(zip, central->data, central->len);
	put32(zip, 0x06054b50);
	put16(zip, 0);
	put16(zip, 0);
	put16(zip, n);
	put16(zip, n);
	put32(zip, central->len);
	put32(zip, i);
	put16(zip, 0);
	g_assert_true(g_file_set_contents(path, (const gchar *)zip->data, zip->len, NULL));
}

static void
test_import_zip(void)
{
	g_autofree gchar *root = fresh_dir("zip");
	g_autofree gchar *user = g_build_filename(root, "user", NULL);
	g_autofree gchar *good = g_build_filename(root, "party.zip", NULL);
	g_autofree gchar *evil = g_build_filename(root, "evil.zip", NULL);
	g_autofree gchar *escaped = g_build_filename(root, "pwned.png", NULL);
	g_autoptr(LatticeStickerStore) store = test_store(user, NULL);
	g_autoptr(GByteArray) png = png_bytes(16, 16, 64);
	g_autoptr(GByteArray) yaml = g_byte_array_new();
	g_autoptr(GByteArray) text = g_byte_array_new();
	g_autoptr(GError) error = NULL;
	LatticeStickerPack *pack;

	if (!lattice_sticker_store_can_import_zip())
	{
		g_test_skip("built with ARCHIVE=0");
		return;
	}
	g_byte_array_append(yaml, (const guint8 *)"display_name: \"Zipped\"\nimages:\n  a: { file: \"a.png\" }\n", 53);
	g_byte_array_append(text, (const guint8 *)"hello", 5);
	{
		const gchar *names[] = { "party/pack.yaml", "party/a.png", "party/notes.txt", "__MACOSX/._a.png", NULL };
		GByteArray *datas[] = { yaml, png, text, text, NULL };

		write_zip(good, names, datas);
	}
	pack = lattice_sticker_store_import(store, good, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_sticker_pack_get_id(pack), ==, "party");
	g_assert_cmpstr(lattice_sticker_pack_get_display_name(pack), ==, "Zipped");
	g_assert_nonnull(lattice_sticker_pack_lookup(pack, "a"));

	/* traversal: refused outright, nothing written outside */
	{
		const gchar *names[] = { "../pwned.png", NULL };
		GByteArray *datas[] = { png, NULL };

		write_zip(evil, names, datas);
	}
	g_assert_null(lattice_sticker_store_import(store, evil, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_false(g_file_test(escaped, G_FILE_TEST_EXISTS));
	{
		const gchar *names[] = { "/tmp/abs.png", NULL };
		GByteArray *datas[] = { png, NULL };

		write_zip(evil, names, datas);
	}
	g_assert_null(lattice_sticker_store_import(store, evil, "evil2", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	/* an oversized entry: refused */
	{
		g_autoptr(GByteArray) big = png_bytes(16, 16, 40 * 1024);
		const gchar *names[] = { "big.png", NULL };
		GByteArray *datas[] = { big, NULL };

		write_zip(evil, names, datas);
	}
	g_assert_null(lattice_sticker_store_import(store, evil, "evil3", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);

	/* garbage that is not a zip */
	g_assert_true(g_file_set_contents(evil, "PK\x03\x04 garbage", -1, NULL));
	g_assert_null(lattice_sticker_store_import(store, evil, "evil4", &error));
	g_assert_nonnull(error);
}

static void
test_search(void)
{
	g_autofree gchar *root = fresh_dir("search");
	g_autoptr(LatticeStickerStore) store = test_store(root, NULL);
	g_autoptr(LatticeStickerPack) a = NULL;
	g_autoptr(LatticeStickerPack) b = NULL;
	g_autoptr(GListModel) hits = NULL;
	g_autoptr(GError) error = NULL;

	a = lattice_sticker_pack_new_from_msc2545_json("a",
		"{\"pack\":{\"usage\":[\"emoticon\"]},\"images\":{"
		"\"Blep\":{\"url\":\"mxc://h/1\"},\"catblep\":{\"url\":\"mxc://h/2\"},"
		"\"blob\":{\"url\":\"mxc://h/3\"},\"wave\":{\"url\":\"mxc://h/4\"}}}", &error);
	b = lattice_sticker_pack_new_from_msc2545_json("b",
		"{\"pack\":{\"usage\":[\"sticker\"]},\"images\":{"
		"\"bleppy\":{\"url\":\"mxc://h/5\"},\"superblep\":{\"url\":\"mxc://h/6\"}}}", &error);
	g_assert_no_error(error);
	g_assert_true(lattice_sticker_store_add_pack(store, a, NULL));
	g_assert_true(lattice_sticker_store_add_pack(store, b, NULL));

	/* prefix matches first (in pack order), then substrings; case-insensitive; colons ignored */
	hits = lattice_sticker_store_search(store, ":BLEP", LATTICE_STICKER_USAGE_NONE, 0);
	g_assert_cmpuint(g_list_model_get_n_items(hits), ==, 4);
	{
		const gchar *expected[] = { "Blep", "bleppy", "catblep", "superblep" };
		guint i;

		for (i = 0; i < 4; i++)
		{
			g_autoptr(LatticeSticker) s = g_list_model_get_item(hits, i);

			g_assert_cmpstr(lattice_sticker_get_shortcode(s), ==, expected[i]);
		}
	}
	g_clear_object(&hits);

	/* limit */
	hits = lattice_sticker_store_search(store, "bl", LATTICE_STICKER_USAGE_NONE, 2);
	g_assert_cmpuint(g_list_model_get_n_items(hits), ==, 2);
	g_clear_object(&hits);

	/* usage filter: only emoticons */
	hits = lattice_sticker_store_search(store, "blep", LATTICE_STICKER_USAGE_EMOTICON, 10);
	g_assert_cmpuint(g_list_model_get_n_items(hits), ==, 2);
	g_clear_object(&hits);

	/* empty query: everything up to the limit; no match: nothing */
	hits = lattice_sticker_store_search(store, "", LATTICE_STICKER_USAGE_NONE, 100);
	g_assert_cmpuint(g_list_model_get_n_items(hits), ==, 6);
	g_clear_object(&hits);
	hits = lattice_sticker_store_search(store, "zzz", LATTICE_STICKER_USAGE_NONE, 100);
	g_assert_cmpuint(g_list_model_get_n_items(hits), ==, 0);
}

/* the app makes the store lazily, from its config */
static void
test_app_store(void)
{
	g_autoptr(LatticeApp) app = lattice_app_new(NULL);
	LatticeStickerStore *store = lattice_app_get_stickers(app);

	g_assert_true(LATTICE_IS_STICKER_STORE(store));
	g_assert_true(store == lattice_app_get_stickers(app));
	g_assert_cmpint(lattice_sticker_store_get_max_image_bytes(store), ==, 512 * 1024);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/sticker/shortcodes", test_shortcodes);
	g_test_add_func("/sticker/mxc-uris", test_mxc_uris);
	g_test_add_func("/sticker/probe", test_probe);
	g_test_add_func("/sticker/received", test_received);
	g_test_add_func("/sticker/pack/example", test_example_pack);
	g_test_add_func("/sticker/pack/invalid-images", test_invalid_images);
	g_test_add_func("/sticker/pack/plain-dir", test_plain_dir);
	g_test_add_func("/sticker/pack/build", test_build_pack);
	g_test_add_func("/sticker/msc2545/roundtrip", test_msc2545_roundtrip);
	g_test_add_func("/sticker/msc2545/malformed", test_msc2545_malformed);
	g_test_add_func("/sticker/store/load", test_store_load);
	g_test_add_func("/sticker/store/import-dir", test_import_dir);
	g_test_add_func("/sticker/store/import-zip", test_import_zip);
	g_test_add_func("/sticker/store/search", test_search);
	g_test_add_func("/sticker/store/app", test_app_store);
	return g_test_run();
}
