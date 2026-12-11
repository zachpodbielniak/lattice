/* test-when.c - lattice_when_parse(): the time at the start of /later
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every form against a fixed "now" (Thursday 10 December 2026, 14:00 UTC):
 * durations, a clock time before and after now, tomorrow, weekdays (never
 * today), dates with and without a time, the one-word form, the message
 * that follows, and the refusals (nothing, too soon, too far, nonsense).
 */

#include <lattice.h>

static GDateTime *
now_utc(void)
{
	g_autoptr(GTimeZone) utc = g_time_zone_new_utc();

	return g_date_time_new(utc, 2026, 12, 10, 14, 0, 0);
}

/* @text parsed: "YYYY-MM-DD HH:MM|rest" */
static gchar *
parsed(
	const gchar *text
){
	g_autoptr(GDateTime) now = now_utc();
	g_autoptr(GDateTime) at = NULL;
	g_autofree gchar *rest = NULL;
	g_autofree gchar *when = NULL;
	g_autoptr(GError) error = NULL;

	if (!lattice_when_parse(text, now, &at, &rest, &error))
		return g_strdup_printf("error: %s", error->message);
	when = g_date_time_format(at, "%Y-%m-%d %H:%M");
	return g_strdup_printf("%s|%s", when, rest);
}

#define PARSES(text, expected)                       \
	G_STMT_START {                                   \
		g_autofree gchar *got_ = parsed(text);       \
		g_assert_cmpstr(got_, ==, expected);         \
	} G_STMT_END

#define REFUSES(text)                                                \
	G_STMT_START {                                                   \
		g_autofree gchar *got_ = parsed(text);                       \
		if (!g_str_has_prefix(got_, "error: "))                      \
			g_error("\"%s\" should be refused, got %s", text, got_); \
	} G_STMT_END

static void
test_durations(void)
{
	PARSES("30m stand-up", "2026-12-10 14:30|stand-up");
	PARSES("2h", "2026-12-10 16:00|");
	PARSES("1d hello there", "2026-12-11 14:00|hello there");
	PARSES("1h30m  two spaces", "2026-12-10 15:30|two spaces");
	PARSES("90m", "2026-12-10 15:30|");
}

static void
test_clock(void)
{
	PARSES("18:30 dinner", "2026-12-10 18:30|dinner");
	/* passed today: tomorrow */
	PARSES("9:00 morning", "2026-12-11 09:00|morning");
	PARSES("14:00", "2026-12-11 14:00|");
}

static void
test_days(void)
{
	PARSES("tomorrow good morning", "2026-12-11 09:00|good morning");
	PARSES("tomorrow 8:30 early", "2026-12-11 08:30|early");
	PARSES("Tomorrow 18:00", "2026-12-11 18:00|");
	/* the 10th is a Thursday: thu is next week, fri tomorrow */
	PARSES("thu 9:00 weekly", "2026-12-17 09:00|weekly");
	PARSES("fri hi", "2026-12-11 09:00|hi");
	PARSES("monday 18:30 x", "2026-12-14 18:30|x");
}

static void
test_dates(void)
{
	PARSES("2026-12-24 18:00 Merry", "2026-12-24 18:00|Merry");
	PARSES("2026-12-24 Merry", "2026-12-24 09:00|Merry");
	PARSES("2026-12-24T07:15 early", "2026-12-24 07:15|early");
	PARSES("2027-01-01 0:00 new year", "2027-01-01 00:00|new year");
}

static void
test_refusals(void)
{
	REFUSES("");
	REFUSES("soon");
	REFUSES("hello 30m");
	REFUSES("0m now");
	REFUSES("400d far");
	REFUSES("2026-02-30 bad day");
	REFUSES("25:00 no");
	REFUSES("2026-12-01 past");
	REFUSES("30x weird");
}

static void
test_describe(void)
{
	g_autoptr(GDateTime) now = now_utc();
	g_autoptr(GDateTime) later = g_date_time_add_hours(now, 2);
	g_autoptr(GDateTime) tomorrow = g_date_time_add_days(now, 1);
	g_autoptr(GDateTime) next_year = g_date_time_add_days(now, 40);
	g_autofree gchar *a = lattice_when_describe(later, now);
	g_autofree gchar *b = lattice_when_describe(tomorrow, now);
	g_autofree gchar *c = lattice_when_describe(next_year, now);

	g_assert_cmpstr(a, ==, "today 16:00");
	g_assert_cmpstr(b, ==, "tomorrow 14:00");
	g_assert_true(g_str_has_suffix(c, "2027 14:00"));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/when/durations", test_durations);
	g_test_add_func("/when/clock", test_clock);
	g_test_add_func("/when/days", test_days);
	g_test_add_func("/when/dates", test_dates);
	g_test_add_func("/when/refusals", test_refusals);
	g_test_add_func("/when/describe", test_describe);
	return g_test_run();
}
