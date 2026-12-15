/* test-tui-text.c - the terminal client's word wrap
 *
 * Copyright (C) 2026 Zach Podbielniak
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 *
 * lattice_tui_wrap() is compiled in from clients/tui/lattice-tui-text.c
 * (it is part of the binary, not liblattice), and needs no terminal.
 */

#include "lattice-tui-text.c"

#include <locale.h>

/* One wrapped line as plain text: its segments joined. */
static gchar *
line_text(
	TuiLine *line
){
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < line->segs->len; i++)
		g_string_append(out, ((TuiSeg *)g_ptr_array_index(line->segs, i))->text);
	return g_string_free(out, FALSE);
}

/* @text wrapped at @width as "line|line|...". */
static gchar *
wrapped(
	const gchar *text,
	gint         width
){
	g_autoptr(GPtrArray) segs = g_ptr_array_new();
	g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_tui_line_free);
	GString *joined = g_string_new(NULL);
	TuiSeg seg;
	guint i;

	memset(&seg, 0, sizeof seg);
	seg.text = (gchar *)text;
	g_ptr_array_add(segs, &seg);
	lattice_tui_wrap(out, segs, width, 0, 0);
	for (i = 0; i < out->len; i++)
	{
		g_autofree gchar *line = line_text(g_ptr_array_index(out, i));

		if (i > 0)
			g_string_append_c(joined, '|');
		g_string_append(joined, line);
	}
	return g_string_free(joined, FALSE);
}

/*
 * A quoted line keeps its bar on every line it wraps onto (the bug: only
 * the first had it), nested bars and a list's indent before a bar too;
 * the next hard line has its own; text with no bar wraps as before.
 */
static void
test_wrap_quote(void)
{
	g_autofree gchar *one = wrapped("\xe2\x96\x8e aaa bbb ccc ddd", 10);
	g_autofree gchar *nested = wrapped("\xe2\x96\x8e \xe2\x96\x8e aaa bbb ccc", 10);
	g_autofree gchar *listed = wrapped("  \xe2\x96\x8e aaa bbb ccc", 10);
	g_autofree gchar *then_plain = wrapped("\xe2\x96\x8e aaa bbb ccc\nplain words here", 10);
	g_autofree gchar *plain = wrapped("aaa bbb ccc ddd", 8);
	g_autofree gchar *spaces = wrapped("  aaa bbb ccc", 8);

	g_assert_cmpstr(one, ==, "\xe2\x96\x8e aaa bbb|\xe2\x96\x8e ccc ddd");
	g_assert_cmpstr(nested, ==, "\xe2\x96\x8e \xe2\x96\x8e aaa|\xe2\x96\x8e \xe2\x96\x8e bbb|\xe2\x96\x8e \xe2\x96\x8e ccc");
	g_assert_cmpstr(listed, ==, "  \xe2\x96\x8e aaa|  \xe2\x96\x8e bbb|  \xe2\x96\x8e ccc");
	g_assert_cmpstr(then_plain, ==, "\xe2\x96\x8e aaa bbb|\xe2\x96\x8e ccc|plain|words here");
	g_assert_cmpstr(plain, ==, "aaa bbb|ccc ddd");
	/* leading spaces alone are not a hang */
	g_assert_cmpstr(spaces, ==, "  aaa|bbb ccc");
}

/* the media marker's word: "GIF" for a GIF (first frame only here) */
static void
test_media_word(void)
{
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_IMAGE, "image/gif"), ==, "GIF");
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_IMAGE, "IMAGE/GIF"), ==, "GIF");
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_IMAGE, "image/png"), ==, "image");
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_IMAGE, NULL), ==, "image");
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_IMAGE, "image/gif; evil"), ==, "image");
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_VIDEO, "image/gif"), ==, "video");
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_FILE, "image/gif"), ==, "file");
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_AUDIO, NULL), ==, "audio");
	g_assert_cmpstr(lattice_tui_media_word(LATTICE_TIMELINE_ITEM_KIND_STICKER, "image/gif"), ==, "sticker");
}

int
main(
	int    argc,
	char **argv
){
	/* wcwidth() knows the bar's width only in a UTF-8 locale, as the app sets */
	setlocale(LC_ALL, "C.UTF-8");
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/tui/wrap-quote", test_wrap_quote);
	g_test_add_func("/tui/media-word", test_media_word);
	return g_test_run();
}
