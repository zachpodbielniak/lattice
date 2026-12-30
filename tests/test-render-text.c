/* test-render-text.c - links, emoji, labels, sizes, typing, run grouping
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Time zone tests set TZ; GLib re-reads it on the next local time zone
 * lookup.  Timestamps are built in UTC so they do not depend on the
 * machine's zone.
 */

#include <lattice.h>
#include <string.h>

/* Milliseconds since the epoch of a UTC wall-clock time. */
static gint64
utc_ms(
	gint y,
	gint mo,
	gint d,
	gint h,
	gint mi
){
	g_autoptr(GDateTime) dt = g_date_time_new_utc(y, mo, d, h, mi, 0);

	return g_date_time_to_unix(dt) * 1000;
}

static void
set_tz(
	const gchar *tz
){
#ifdef G_OS_WIN32
	/* no zone files there: the rule itself */
	if (strcmp(tz, "America/New_York") == 0)
		tz = "EST5EDT4,M3.2.0,M11.1.0";
	else if (strcmp(tz, "Asia/Tokyo") == 0)
		tz = "JST-9";
#endif
	g_setenv("TZ", tz, TRUE);
}

/* ── links ───────────────────────────────────────────────────────────── */

static void
check_links(
	const gchar         *text,
	const gchar * const *expected
){
	g_autoptr(GListModel) links = lattice_text_find_links(text);
	guint i;

	for (i = 0; expected[i] != NULL; i++)
	{
		g_autoptr(LatticeTextSpan) s = g_list_model_get_item(links, i);

		g_assert_nonnull(s);
		g_assert_cmpstr(lattice_text_span_get_link(s), ==, expected[i]);
		g_assert_cmpuint(lattice_text_span_get_style(s), ==, LATTICE_TEXT_STYLE_LINK);
	}
	g_assert_cmpuint(g_list_model_get_n_items(links), ==, i);
}

static void
test_find_links(void)
{
	const gchar *none[] = { NULL };
	const gchar *one[] = { "https://example.org/a", NULL };
	const gchar *paren[] = { "https://en.wikipedia.org/wiki/C_(programming_language)", NULL };
	const gchar *two[] = { "http://a.example", "https://matrix.to/#/@a:b", NULL };
	const gchar *upper[] = { "https://EXAMPLE.org", NULL };

	check_links("see https://example.org/a.", one);
	check_links("(see https://example.org/a)", one);
	check_links("https://en.wikipedia.org/wiki/C_(programming_language), ok", paren);
	check_links("http://a.example and https://matrix.to/#/@a:b!", two);
	check_links("HTTPS://EXAMPLE.org", upper);
	check_links("mxc://example.org/media is not a link", none);
	check_links("xhttps://example.org and https:// and http://", none);
	check_links("javascript:alert(1) ftp://x", none);
	check_links(NULL, none);
	check_links("\xff invalid", none);
	check_links("<https://example.org/a>", one);
}

static void
test_plain_rich_text(void)
{
	g_autoptr(LatticeRichText) rt = lattice_rich_text_new_from_plain("a <b> & https://example.org/x?q=1&r=2\nnext\x1b[0m",
	                                                                 -1, NULL);
	g_autoptr(LatticeTextSpan) span = NULL;

	g_assert_cmpstr(lattice_rich_text_get_text(rt), ==, "a <b> & https://example.org/x?q=1&r=2\nnext[0m");
	g_assert_cmpstr(lattice_rich_text_get_html(rt), ==,
	                "a &lt;b&gt; &amp; <a href=\"https://example.org/x?q=1&amp;r=2\">https://example.org/x?q=1&amp;r=2</a>"
	                "<br>next[0m");
	g_assert_cmpstr(lattice_rich_text_get_markup(rt), ==,
	                "a &lt;b&gt; &amp; <a href=\"https://example.org/x?q=1&amp;r=2\">https://example.org/x?q=1&amp;r=2</a>"
	                "\nnext[0m");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_rich_text_get_spans(rt)), ==, 1);
	span = g_list_model_get_item(lattice_rich_text_get_spans(rt), 0);
	g_assert_cmpuint(lattice_text_span_get_start(span), ==, 8);
}

/* what lattice_rich_text_new_from_plain() uses; exported, not public */
GListModel *
lattice_text_find_links_internal(
	const gchar *text,
	guint64     *steps
);

/*
 * The work a stranger's message causes grows with its length, never with
 * its square: a URL and thousands of closing brackets, URLs glued
 * together, a URL far too long to be one (which stays text).
 */
static void
test_links_linear(void)
{
	static const gchar * const tails[] = { ")", ")]}", "().", "].,", "x", "(", NULL };
	guint i;

	for (i = 0; tails[i] != NULL; i++)
	{
		GString *big = g_string_new("http://a");
		g_autoptr(GListModel) links = NULL;
		guint64 steps = 0;

		while (big->len < 64 * 1024)
			g_string_append(big, tails[i]);
		links = lattice_text_find_links_internal(big->str, &steps);
		g_assert_cmpuint(steps, <=, 4 * big->len);
		g_string_free(big, TRUE);
	}
	{
		g_autofree gchar *brackets = g_strnfill(60000, ')');
		g_autofree gchar *closed = g_strconcat("(http://a.example/b_(c)", brackets, NULL);
		g_autofree gchar *path = g_strnfill(5000, 'x');
		g_autofree gchar *longer = g_strconcat("http://a/", path, " http://b.example", NULL);
		const gchar *kept[] = { "http://a.example/b_(c)", NULL };
		const gchar *second[] = { "http://b.example", NULL };

		check_links(closed, kept);
		check_links(longer, second);
	}
}

/* ── emoji ───────────────────────────────────────────────────────────── */

static void
test_emoji_only(void)
{
	g_assert_cmpuint(lattice_text_count_emoji("\xf0\x9f\x98\x80"), ==, 1);                    /* 😀 */
	g_assert_cmpuint(lattice_text_count_emoji("\xf0\x9f\x98\x80 \xf0\x9f\x8e\x89"), ==, 2);   /* 😀 🎉 */
	g_assert_cmpuint(lattice_text_count_emoji("\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd"), ==, 1);    /* 👍🏽 */
	/* 👨‍👩‍👧 family: one ZWJ sequence */
	g_assert_cmpuint(lattice_text_count_emoji("\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7"), ==, 1);
	/* 🇺🇸🇩🇪: two flags */
	g_assert_cmpuint(lattice_text_count_emoji("\xf0\x9f\x87\xba\xf0\x9f\x87\xb8\xf0\x9f\x87\xa9\xf0\x9f\x87\xaa"), ==, 2);
	g_assert_cmpuint(lattice_text_count_emoji("1\xef\xb8\x8f\xe2\x83\xa3"), ==, 1);           /* 1️⃣ */
	g_assert_cmpuint(lattice_text_count_emoji("\xe2\x9d\xa4\xef\xb8\x8f"), ==, 1);            /* ❤️ */
	g_assert_cmpuint(lattice_text_count_emoji("hi \xf0\x9f\x98\x80"), ==, 0);
	g_assert_cmpuint(lattice_text_count_emoji("1"), ==, 0);
	g_assert_cmpuint(lattice_text_count_emoji(""), ==, 0);
	g_assert_cmpuint(lattice_text_count_emoji("   "), ==, 0);
	g_assert_cmpuint(lattice_text_count_emoji(NULL), ==, 0);
	g_assert_cmpuint(lattice_text_count_emoji("\xe2\x80\x8d"), ==, 0);
	g_assert_cmpuint(lattice_text_count_emoji("\xff"), ==, 0);
	g_assert_true(lattice_text_is_big_emoji("\xf0\x9f\x98\x80\xf0\x9f\x98\x80\xf0\x9f\x98\x80"));
	g_assert_false(lattice_text_is_big_emoji("\xf0\x9f\x98\x80\xf0\x9f\x98\x80\xf0\x9f\x98\x80"
	                                         "\xf0\x9f\x98\x80\xf0\x9f\x98\x80\xf0\x9f\x98\x80"));
	g_assert_false(lattice_text_is_big_emoji("ok"));
}

/* ── time and day labels ─────────────────────────────────────────────── */

static void
test_time_labels(void)
{
	set_tz("UTC");
	g_assert_cmpstr(lattice_time_format_from_string("12h") == LATTICE_TIME_FORMAT_12H ? "12" : "24", ==, "12");
	g_assert_true(lattice_time_format_from_string("24h") == LATTICE_TIME_FORMAT_24H);
	g_assert_true(lattice_time_format_from_string(NULL) == LATTICE_TIME_FORMAT_24H);
	g_assert_true(lattice_time_format_from_string("bogus") == LATTICE_TIME_FORMAT_24H);
	{
		g_autofree gchar *a = lattice_text_time_label(utc_ms(2026, 12, 7, 13, 5), LATTICE_TIME_FORMAT_24H);
		g_autofree gchar *b = lattice_text_time_label(utc_ms(2026, 12, 7, 13, 5), LATTICE_TIME_FORMAT_12H);
		g_autofree gchar *c = lattice_text_time_label(utc_ms(2026, 12, 7, 0, 0), LATTICE_TIME_FORMAT_12H);
		g_autofree gchar *d = lattice_text_time_label(utc_ms(2026, 12, 7, 12, 30), LATTICE_TIME_FORMAT_12H);
		g_autofree gchar *e = lattice_text_time_label(utc_ms(2026, 12, 7, 9, 7), LATTICE_TIME_FORMAT_24H);

		g_assert_cmpstr(a, ==, "13:05");
		g_assert_cmpstr(b, ==, "1:05 PM");
		g_assert_cmpstr(c, ==, "12:00 AM");
		g_assert_cmpstr(d, ==, "12:30 PM");
		g_assert_cmpstr(e, ==, "09:07");
	}
	/* the same instant reads differently in another zone */
	set_tz("America/New_York");
	{
		g_autofree gchar *ny = lattice_text_time_label(utc_ms(2026, 12, 7, 13, 5), LATTICE_TIME_FORMAT_24H);

		g_assert_cmpstr(ny, ==, "08:05");
	}
	set_tz("UTC");
}

static void
test_day_labels(void)
{
	gint64 now;

	set_tz("UTC");
	now = utc_ms(2026, 12, 7, 12, 0); /* a Monday */
	{
		g_autofree gchar *today = lattice_text_day_label(utc_ms(2026, 12, 7, 0, 30), now);
		g_autofree gchar *yesterday = lattice_text_day_label(utc_ms(2026, 12, 6, 23, 59), now);
		g_autofree gchar *friday = lattice_text_day_label(utc_ms(2026, 12, 4, 10, 0), now);
		g_autofree gchar *week = lattice_text_day_label(utc_ms(2026, 11, 30, 10, 0), now);
		g_autofree gchar *march = lattice_text_day_label(utc_ms(2026, 3, 3, 10, 0), now);
		g_autofree gchar *old = lattice_text_day_label(utc_ms(2025, 3, 3, 10, 0), now);
		g_autofree gchar *future = lattice_text_day_label(utc_ms(2026, 12, 9, 10, 0), now);

		g_assert_cmpstr(today, ==, "Today");
		g_assert_cmpstr(yesterday, ==, "Yesterday");
		g_assert_cmpstr(friday, ==, "Friday");
		g_assert_cmpstr(week, ==, "30 November");
		g_assert_cmpstr(march, ==, "3 March");
		g_assert_cmpstr(old, ==, "3 March 2025");
		g_assert_cmpstr(future, ==, "9 December");
	}

	/* across midnight in the local zone, not in UTC */
	set_tz("America/New_York"); /* UTC-5 in December */
	{
		/* 03:00 UTC on the 7th is 22:00 on the 6th in New York */
		g_autofree gchar *ny = lattice_text_day_label(utc_ms(2026, 12, 7, 3, 0), now);

		g_assert_cmpstr(ny, ==, "Yesterday");
		g_assert_false(lattice_text_same_day(utc_ms(2026, 12, 7, 3, 0), utc_ms(2026, 12, 7, 6, 0)));
		g_assert_true(lattice_text_same_day(utc_ms(2026, 12, 7, 6, 0), utc_ms(2026, 12, 8, 4, 59)));
	}
	set_tz("Asia/Tokyo"); /* UTC+9 */
	g_assert_true(lattice_text_same_day(utc_ms(2026, 12, 6, 15, 0), utc_ms(2026, 12, 7, 14, 59)));
	set_tz("UTC");
	g_assert_false(lattice_text_same_day(utc_ms(2026, 12, 6, 23, 59), utc_ms(2026, 12, 7, 0, 0)));
}

static void
test_run_grouping(void)
{
	gint64 t0;
	gboolean new_day;

	set_tz("UTC");
	t0 = utc_ms(2026, 12, 7, 10, 0);
	g_assert_true(lattice_chat_run_is_start(NULL, 0, "@a:x", t0, 0, &new_day));
	g_assert_true(new_day);
	g_assert_false(lattice_chat_run_is_start("@a:x", t0, "@a:x", t0 + 60000, 0, &new_day));
	g_assert_false(new_day);
	g_assert_false(lattice_chat_run_is_start("@a:x", t0, "@a:x", t0 + LATTICE_CHAT_RUN_GAP_MS, 0, NULL));
	g_assert_true(lattice_chat_run_is_start("@a:x", t0, "@a:x", t0 + LATTICE_CHAT_RUN_GAP_MS + 1, 0, NULL));
	g_assert_true(lattice_chat_run_is_start("@a:x", t0, "@b:x", t0 + 1000, 0, &new_day));
	g_assert_false(new_day);
	/* a custom gap */
	g_assert_true(lattice_chat_run_is_start("@a:x", t0, "@a:x", t0 + 2000, 1000, NULL));
	/* clock skew is not a gap */
	g_assert_false(lattice_chat_run_is_start("@a:x", t0, "@a:x", t0 - 60000, 0, NULL));
	/* midnight */
	g_assert_true(lattice_chat_run_is_start("@a:x", utc_ms(2026, 12, 7, 23, 59), "@a:x",
	                                        utc_ms(2026, 12, 8, 0, 1), 0, &new_day));
	g_assert_true(new_day);
	/* the same pair is one day in New York */
	set_tz("America/New_York");
	g_assert_false(lattice_chat_run_is_start("@a:x", utc_ms(2026, 12, 7, 23, 59), "@a:x",
	                                         utc_ms(2026, 12, 8, 0, 1), 0, &new_day));
	g_assert_false(new_day);
	set_tz("UTC");
}

/* ── sizes and typing ────────────────────────────────────────────────── */

static void
test_sizes(void)
{
	g_autofree gchar *zero = lattice_text_format_size(0);
	g_autofree gchar *small = lattice_text_format_size(512);
	g_autofree gchar *mb = lattice_text_format_size(1500000);

	g_assert_cmpstr(zero, ==, "0 bytes");
	g_assert_cmpstr(small, ==, "512 bytes");
	g_assert_cmpstr(mb, ==, "1.5\xc2\xa0MB");
}

static void
test_typing(void)
{
	const gchar *none[] = { NULL };
	const gchar *one[] = { "Alice", NULL };
	const gchar *two[] = { "Alice", "Bob", NULL };
	const gchar *three[] = { "Alice", "Bob", "Carol", NULL };
	const gchar *five[] = { "Alice", "Bob", "Carol", "Dan", "Eve", NULL };
	const gchar *hostile[] = { "Ev\xe2\x80\xae" "il\x1b[2J", "   ", NULL };
	const gchar *longname[] = { "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", NULL };
	g_autofree gchar *s0 = lattice_text_typing_summary(none);
	g_autofree gchar *s1 = lattice_text_typing_summary(one);
	g_autofree gchar *s2 = lattice_text_typing_summary(two);
	g_autofree gchar *s3 = lattice_text_typing_summary(three);
	g_autofree gchar *s5 = lattice_text_typing_summary(five);
	g_autofree gchar *sh = lattice_text_typing_summary(hostile);
	g_autofree gchar *sl = lattice_text_typing_summary(longname);

	g_assert_null(s0);
	g_assert_null(lattice_text_typing_summary(NULL));
	g_assert_cmpstr(s1, ==, "Alice is typing\xe2\x80\xa6");
	g_assert_cmpstr(s2, ==, "Alice and Bob are typing\xe2\x80\xa6");
	g_assert_cmpstr(s3, ==, "Alice, Bob and Carol are typing\xe2\x80\xa6");
	g_assert_cmpstr(s5, ==, "Alice, Bob and 3 others are typing\xe2\x80\xa6");
	g_assert_cmpstr(sh, ==, "Evil[2J is typing\xe2\x80\xa6");
	g_assert_cmpuint(g_utf8_strlen(sl, -1), <, 60);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/text/find-links", test_find_links);
	g_test_add_func("/text/links-linear", test_links_linear);
	g_test_add_func("/text/plain-rich-text", test_plain_rich_text);
	g_test_add_func("/text/emoji-only", test_emoji_only);
	g_test_add_func("/text/time-labels", test_time_labels);
	g_test_add_func("/text/day-labels", test_day_labels);
	g_test_add_func("/text/run-grouping", test_run_grouping);
	g_test_add_func("/text/sizes", test_sizes);
	g_test_add_func("/text/typing", test_typing);
	return g_test_run();
}
