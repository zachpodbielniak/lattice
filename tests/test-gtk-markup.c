/* test-gtk-markup.c - the GTK client's check of library markup
 *
 * Copyright (C) 2026 Zach Podbielniak
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 *
 * lattice_gtk_markup_strip_links() is compiled in from
 * clients/gtk/lattice-gtk-markup.c (it is part of the binary, not
 * liblattice) and needs no GTK.  Every GTK body label, the custom-emoji
 * one included, validates its markup through it before asking Pango
 * (lattice_gtk_markup_parses()): a message whose emoji sat beside a link
 * used to fall back to plain text because <a> went to Pango unstripped.
 * Pango parses markup as GMarkup wrapped in <markup>, which is what
 * markup_ok() does here.
 */

#include "../clients/gtk/lattice-gtk-markup.c"

/* GMarkup's verdict on @text as Pango wraps it (no handlers: syntax only). */
static gboolean
markup_ok(
	const gchar *text
){
	static const GMarkupParser parser = { NULL, NULL, NULL, NULL, NULL };
	g_autoptr(GMarkupParseContext) context = NULL;
	g_autofree gchar *wrapped = NULL;
	gboolean ok;

	wrapped = g_strconcat("<markup>", text, "</markup>", NULL);
	context = g_markup_parse_context_new(&parser, 0, NULL, NULL);
	ok = g_markup_parse_context_parse(context, wrapped, -1, NULL) &&
	     g_markup_parse_context_end_parse(context, NULL);
	return ok;
}

/* Links go, their text and every other tag stay. */
static void
test_strip_links(void)
{
	/* the object character (U+FFFC) stands for a custom emoji */
	const gchar *emote = "see <a href=\"https://example.org/?a=1&amp;b=2\">the <b>docs</b></a> "
	                     "\xef\xbf\xbc and <a href=\"mxc://x/y\">two</a>";
	g_autofree gchar *plain = lattice_gtk_markup_strip_links(emote);
	g_autofree gchar *none = lattice_gtk_markup_strip_links("no links <i>here</i>");
	g_autofree gchar *empty = lattice_gtk_markup_strip_links("");

	g_assert_cmpstr(plain, ==, "see the <b>docs</b> \xef\xbf\xbc and two");
	g_assert_true(markup_ok(plain));
	g_assert_cmpstr(none, ==, "no links <i>here</i>");
	g_assert_cmpstr(empty, ==, "");
}

/* Escaped text that looks like a link is text, and is kept. */
static void
test_strip_escaped(void)
{
	const gchar *text = "&lt;a href=&quot;https://evil/&quot;&gt;click&lt;/a&gt;";
	g_autofree gchar *plain = lattice_gtk_markup_strip_links(text);

	g_assert_cmpstr(plain, ==, text);
	g_assert_true(markup_ok(plain));
}

/* Malformed input: an unclosed link refuses (the label falls back to
 * plain text); a stray </a> is dropped; other broken markup still fails
 * the parse after stripping. */
static void
test_strip_malformed(void)
{
	g_autofree gchar *unclosed = lattice_gtk_markup_strip_links("x <a href=\"https://never-closed");
	g_autofree gchar *at_end = lattice_gtk_markup_strip_links("<a href=\"");
	g_autofree gchar *stray = lattice_gtk_markup_strip_links("a</a>b");
	g_autofree gchar *broken = lattice_gtk_markup_strip_links("<a href=\"u\"><b>bold</a>");
	g_autoptr(GString) big = g_string_new(NULL);
	g_autofree gchar *big_plain = NULL;
	guint i;

	g_assert_null(unclosed);
	g_assert_null(at_end);
	g_assert_cmpstr(stray, ==, "ab");
	g_assert_nonnull(broken);
	g_assert_false(markup_ok(broken));

	/* many links in a long body: linear, and every tag goes */
	for (i = 0; i < 20000; i++)
		g_string_append(big, "<a href=\"https://e/\">l</a> ");
	big_plain = lattice_gtk_markup_strip_links(big->str);
	g_assert_nonnull(big_plain);
	g_assert_null(strstr(big_plain, "<a"));
	g_assert_cmpuint(strlen(big_plain), ==, 20000 * 2);
	g_assert_true(markup_ok(big_plain));
}

/* The link at a byte of the text a label shows: entities count as what
 * they stand for, tags as nothing, and nothing past the end is a link. */
static void
test_link_at(void)
{
	const gchar *markup = "a &amp; <a href=\"https://e.org/?a=1&amp;b=2\">b<b>o</b>&lt;</a> c";
	/* shown: "a & bo< c" */
	static const gboolean linked[] = { FALSE, FALSE, FALSE, FALSE, TRUE, TRUE, TRUE, FALSE, FALSE, FALSE };
	g_autofree gchar *none = lattice_gtk_markup_link_at("plain", 2);
	g_autofree gchar *empty = lattice_gtk_markup_link_at("", 0);
	g_autofree gchar *unclosed = lattice_gtk_markup_link_at("<a href=\"https://never-closed", 0);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(linked); i++)
	{
		g_autofree gchar *uri = lattice_gtk_markup_link_at(markup, i);

		g_assert_cmpstr(uri, ==, linked[i] ? "https://e.org/?a=1&b=2" : NULL);
	}
	g_assert_null(none);
	g_assert_null(empty);
	g_assert_null(unclosed);
}

/* What a finger held on a text selects. */
static void
test_word_at(void)
{
	static const struct
	{
		const gchar *text;
		gint         position;
		const gchar *word;
	} cases[] = {
		{ "one two three", 5, "two" },
		{ "one two three", 0, "one" },
		{ "one two three", 13, "three" },
		{ "don't stop", 2, "don't" },
		{ "ask @bob:example.org.", 8, "@bob:example.org" },
		{ "see https://e.org/a?b=1 now", 12, "https://e.org/a?b=1" },
		{ "gr\xc3\xbc\xc3\x9f dich", 1, "gr\xc3\xbc\xc3\x9f" },
		{ "a  b", 2, "" },
		{ "", 0, "" },
		{ "one", 99, "one" },
		{ "one", -1, "one" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *word = NULL;
		gint start = -1;
		gint end = -1;

		lattice_gtk_text_word_at(cases[i].text, cases[i].position, &start, &end);
		g_assert_cmpint(start, >=, 0);
		g_assert_cmpint(end, >=, start);
		g_assert_cmpint(end, <=, g_utf8_strlen(cases[i].text, -1));
		word = g_utf8_substring(cases[i].text, start, end);
		g_assert_cmpstr(word, ==, cases[i].word);
	}
}

/* Without keys and mice, and with every other bracket kept. */
static void
test_for_touch(void)
{
	static const gchar * const cases[][2] = {
		{ "Send (Enter)", "Send" },
		{ "Threads (Ctrl+T)", "Threads" },
		{ "Rooms (3 unread)", "Rooms (3 unread)" },
		{ "Click to add yours; right-click for more", "Tap to add yours; hold for more" },
		{ "Attach files", "Attach files" },
		{ "", "" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *said = lattice_gtk_text_for_touch(cases[i][0]);

		g_assert_cmpstr(said, ==, cases[i][1]);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/gtk/markup/strip-links", test_strip_links);
	g_test_add_func("/gtk/markup/strip-escaped", test_strip_escaped);
	g_test_add_func("/gtk/markup/strip-malformed", test_strip_malformed);
	g_test_add_func("/gtk/markup/link-at", test_link_at);
	g_test_add_func("/gtk/text/word-at", test_word_at);
	g_test_add_func("/gtk/text/for-touch", test_for_touch);
	return g_test_run();
}
