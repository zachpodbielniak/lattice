/* test-feed-parse.c - RSS and Atom feeds as plain data
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice_feed_parse() on tests/fixtures/feeds: RSS 2.0 (CDATA, HTML and
 * entities made plain text, RFC 822 dates with zones, a javascript: link
 * dropped, an empty item left out, newest first), Atom (the alternate
 * link, ISO 8601 dates, content as the summary), RSS 1.0 (RDF), a feed
 * cut off in the middle (the complete items, "truncated"), a web page,
 * text that is not XML, too much text, a limit on items.
 * lattice_feed_parse_date() on its own.
 */

#include <lattice.h>
#include <json-glib/json-glib.h>
#include <string.h>

static gchar *
fixture(
	const gchar *name
){
	g_autofree gchar *path = g_build_filename(LATTICE_TEST_FIXTURES, "feeds", name, NULL);
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

/* the feed as a JSON object (freed with the parser) */
static JsonObject *
parse_ok(
	JsonParser  *parser,
	const gchar *name,
	guint        max_items
){
	g_autofree gchar *text = fixture(name);
	g_autofree gchar *json = NULL;
	g_autoptr(GError) error = NULL;

	json = lattice_feed_parse(text, -1, max_items, &error);
	g_assert_no_error(error);
	g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
	return json_node_get_object(json_parser_get_root(parser));
}

static JsonObject *
item(
	JsonObject *feed,
	guint       index
){
	return json_array_get_object_element(json_object_get_array_member(feed, "items"), index);
}

static void
test_rss2(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *feed = parse_ok(parser, "rss2.xml", 0);
	JsonObject *first;
	JsonObject *older;
	JsonObject *dangerous;

	g_assert_cmpstr(json_object_get_string_member(feed, "title"), ==, "Lattice & friends");
	g_assert_false(json_object_get_boolean_member(feed, "truncated"));
	/* the empty item is left out */
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(feed, "items")), ==, 3);
	/* newest first: 10 Dec 10:00 +0100 is 09:00 UTC */
	first = item(feed, 0);
	g_assert_cmpstr(json_object_get_string_member(first, "title"), ==, "Newest: arrive");
	g_assert_cmpstr(json_object_get_string_member(first, "link"), ==, "https://lattice.example/newest");
	g_assert_cmpint(json_object_get_int_member(first, "time"), ==, 1796893200);
	/* content:encoded stands in for a missing description, as plain text */
	g_assert_cmpstr(json_object_get_string_member(first, "summary"), ==, "Widgets, everywhere.");
	older = item(feed, 1);
	g_assert_cmpstr(json_object_get_string_member(older, "title"), ==, "Older");
	g_assert_cmpstr(json_object_get_string_member(older, "summary"), ==, "Plain text & more");
	g_assert_cmpint(json_object_get_int_member(older, "time"), ==, 1796803200);
	/* a javascript: link is dropped */
	dangerous = item(feed, 2);
	g_assert_cmpstr(json_object_get_string_member(dangerous, "title"), ==, "A dangerous link");
	g_assert_cmpstr(json_object_get_string_member(dangerous, "link"), ==, "");
}

static void
test_atom_and_rdf(void)
{
	g_autoptr(JsonParser) atom_parser = json_parser_new();
	g_autoptr(JsonParser) rdf_parser = json_parser_new();
	JsonObject *atom = parse_ok(atom_parser, "atom.xml", 0);
	JsonObject *rdf = parse_ok(rdf_parser, "rdf.xml", 0);
	JsonObject *first;

	g_assert_cmpstr(json_object_get_string_member(atom, "title"), ==, "An Atom feed");
	first = item(atom, 0);
	g_assert_cmpstr(json_object_get_string_member(first, "title"), ==, "First entry");
	/* the alternate link, not the replies one */
	g_assert_cmpstr(json_object_get_string_member(first, "link"), ==, "https://atom.example/first");
	g_assert_cmpint(json_object_get_int_member(first, "time"), ==, 1796905800);
	g_assert_cmpstr(json_object_get_string_member(item(atom, 1), "summary"), ==, "Content as the summary");
	/* a +02:00 zone */
	g_assert_cmpint(json_object_get_int_member(item(atom, 1), "time"), ==, 1796022000);

	g_assert_cmpstr(json_object_get_string_member(rdf, "title"), ==, "RSS 1.0");
	g_assert_cmpstr(json_object_get_string_member(item(rdf, 0), "link"), ==, "https://rdf.example/1");
}

static void
test_cut_and_refused(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *cut = parse_ok(parser, "cut.xml", 0);
	g_autofree gchar *page = fixture("not-a-feed.html");
	g_autofree gchar *garbage = fixture("not-xml.txt");
	g_autofree gchar *big = g_strnfill(LATTICE_FEED_MAX_BYTES + 1, 'x');
	g_autoptr(GError) error = NULL;

	/* broken off in the third item: the two complete ones */
	g_assert_true(json_object_get_boolean_member(cut, "truncated"));
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(cut, "items")), ==, 2);

	g_assert_null(lattice_feed_parse(page, -1, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_feed_parse(garbage, -1, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_feed_parse(big, -1, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_feed_parse("<rss>\xff</rss>", -1, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* the cut feed with nothing complete yet */
	g_assert_null(lattice_feed_parse("<rss><channel><item><title>Half", -1, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

static void
test_limit_and_summary_cap(void)
{
	g_autoptr(GString) many = g_string_new("<rss><channel><title>Many</title>");
	g_autoptr(GString) long_summary = g_string_new("<rss><channel><item><title>L</title><description>");
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *json = NULL;
	g_autofree gchar *long_json = NULL;
	JsonObject *feed;
	const gchar *summary;
	guint i;

	for (i = 0; i < 150; i++)
		g_string_append_printf(many, "<item><title>t%u</title></item>", i);
	g_string_append(many, "</channel></rss>");
	json = lattice_feed_parse(many->str, -1, 3, NULL);
	g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
	feed = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(feed, "items")), ==, 3);
	/* 0 means the cap */
	g_free(json);
	json = lattice_feed_parse(many->str, -1, 0, NULL);
	g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
	feed = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(feed, "items")), ==, LATTICE_FEED_MAX_ITEMS);

	for (i = 0; i < 100; i++)
		g_string_append(long_summary, "word ");
	g_string_append(long_summary, "</description></item></channel></rss>");
	long_json = lattice_feed_parse(long_summary->str, -1, 0, NULL);
	g_assert_true(json_parser_load_from_data(parser, long_json, -1, NULL));
	summary = json_object_get_string_member(item(json_node_get_object(json_parser_get_root(parser)), 0), "summary");
	g_assert_cmpuint(g_utf8_strlen(summary, -1), <=, LATTICE_FEED_SUMMARY_MAX + 1);
	g_assert_true(g_str_has_suffix(summary, "\xe2\x80\xa6"));
}

static void
test_dates(void)
{
	g_assert_cmpint(lattice_feed_parse_date("Tue, 10 Dec 2026 10:00:00 +0000"), ==, 1796896800);
	g_assert_cmpint(lattice_feed_parse_date("10 Dec 2026 10:00 GMT"), ==, 1796896800);
	g_assert_cmpint(lattice_feed_parse_date("Tue, 10 Dec 2026 05:00:00 EST"), ==, 1796896800);
	g_assert_cmpint(lattice_feed_parse_date("2026-12-10T10:00:00Z"), ==, 1796896800);
	g_assert_cmpint(lattice_feed_parse_date("2026-12-10T11:00:00+01:00"), ==, 1796896800);
	g_assert_cmpint(lattice_feed_parse_date("yesterday"), ==, 0);
	g_assert_cmpint(lattice_feed_parse_date("Tue, 40 Foo 2026 10:00:00 +0000"), ==, 0);
	g_assert_cmpint(lattice_feed_parse_date(NULL), ==, 0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/feed/rss2", test_rss2);
	g_test_add_func("/feed/atom-rdf", test_atom_and_rdf);
	g_test_add_func("/feed/cut-and-refused", test_cut_and_refused);
	g_test_add_func("/feed/limit-summary", test_limit_and_summary_cap);
	g_test_add_func("/feed/dates", test_dates);
	return g_test_run();
}
