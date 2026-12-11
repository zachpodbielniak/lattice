/* lattice-when.c - "when" for send later: 30m, tomorrow 9:00, mon 18:30
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The start of a /later line names a time in the local time zone; the
 * rest is the message.  Accepted, case-insensitively:
 *
 *   30m, 2h, 1d, 1h30m      a duration from now (minutes, hours, days)
 *   18:30                   today, or tomorrow if that has passed
 *   tomorrow [HH:MM]        tomorrow at 9:00, or at the time
 *   mon..sun [HH:MM]        the next such day (never today) at 9:00, or the time
 *   YYYY-MM-DD [HH:MM]      that day at 9:00, or the time
 *   YYYY-MM-DDTHH:MM        the same, in one word
 *
 * The result must be at least a minute ahead and at most
 * LATTICE_WHEN_MAX_DAYS away.
 */

#include "lattice-when.h"
#include "core/lattice-error.h"

#include <stdio.h>
#include <string.h>

#define DEFAULT_HOUR (9)

/* "HH:MM" (H or HH) into hour and minute. */
static gboolean
parse_clock(
	const gchar *word,
	gint        *hour,
	gint        *minute
){
	gchar *end;
	gint64 h;
	gint64 m;

	if (word == NULL || !g_ascii_isdigit(*word))
		return FALSE;
	h = g_ascii_strtoll(word, &end, 10);
	if (*end != ':' || end - word > 2 || !g_ascii_isdigit(end[1]))
		return FALSE;
	m = g_ascii_strtoll(end + 1, &end, 10);
	if (*end != '\0' || h < 0 || h > 23 || m < 0 || m > 59)
		return FALSE;
	*hour = (gint)h;
	*minute = (gint)m;
	return TRUE;
}

/* "30m", "2h", "1d", "1h30m": seconds, or -1. */
static gint64
parse_duration(
	const gchar *word
){
	gint64 total = 0;
	const gchar *p = word;

	if (word == NULL || !g_ascii_isdigit(*word))
		return -1;
	while (*p != '\0')
	{
		gchar *end;
		gint64 n;

		if (!g_ascii_isdigit(*p))
			return -1;
		n = g_ascii_strtoll(p, &end, 10);
		if (end - p > 4)
			return -1;
		switch (g_ascii_tolower(*end))
		{
		case 'm':
			total += n * 60;
			break;
		case 'h':
			total += n * 3600;
			break;
		case 'd':
			total += n * 86400;
			break;
		default:
			return -1;
		}
		p = end + 1;
	}
	return total;
}

/* 1 (Monday) .. 7 (Sunday) for "mon".."sunday", else 0. */
static gint
parse_weekday(
	const gchar *word
){
	static const gchar *const names[] = { "mon", "tue", "wed", "thu", "fri", "sat", "sun" };
	static const gchar *const long_names[] = { "monday", "tuesday", "wednesday", "thursday", "friday", "saturday",
	                                           "sunday" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
		if (g_ascii_strcasecmp(word, names[i]) == 0 || g_ascii_strcasecmp(word, long_names[i]) == 0)
			return (gint)i + 1;
	return 0;
}

/* "YYYY-MM-DD" into its parts. */
static gboolean
parse_date(
	const gchar *word,
	gint        *year,
	gint        *month,
	gint        *day
){
	gint y;
	gint mo;
	gint d;
	gchar tail;

	if (word == NULL || strlen(word) != 10 || sscanf(word, "%4d-%2d-%2d%c", &y, &mo, &d, &tail) != 3)
		return FALSE;
	if (!g_date_valid_dmy((GDateDay)d, (GDateMonth)mo, (GDateYear)y))
		return FALSE;
	*year = y;
	*month = mo;
	*day = d;
	return TRUE;
}

/* @day (local midnight of it, from @now's zone) at @hour:@minute. */
static GDateTime *
at_time(
	GDateTime *day,
	gint       hour,
	gint       minute
){
	return g_date_time_new(g_date_time_get_timezone(day), g_date_time_get_year(day), g_date_time_get_month(day),
	                       g_date_time_get_day_of_month(day), hour, minute, 0);
}

/**
 * lattice_when_parse:
 * @text: what was typed after /later: a time, then the message
 * @now: the present (the local time zone is taken from it)
 * @at: (out) (transfer full) (optional): the time named
 * @rest: (out) (transfer full) (optional): the rest of @text, the
 *   message, with leading space removed
 * @error: return location for a #GError
 *
 * Reads the time at the start of a /later line.  Durations count from
 * @now; a clock time alone is today, or tomorrow once it has passed; a
 * day without a time is at 9:00.
 *
 * |[<!-- language="C" -->
 * g_autoptr(GDateTime) now = g_date_time_new_now_local ();
 * g_autoptr(GDateTime) at = NULL;
 * g_autofree gchar *message = NULL;
 *
 * if (lattice_when_parse ("tomorrow 8:30 stand-up moved to 9", now, &at, &message, &error))
 *   schedule (message, at);
 * ]|
 *
 * Returns: %TRUE when a time was read; %LATTICE_ERROR_INVALID when
 *   none, when it is less than a minute ahead or more than
 *   %LATTICE_WHEN_MAX_DAYS away
 */
gboolean
lattice_when_parse(
	const gchar  *text,
	GDateTime    *now,
	GDateTime   **at,
	gchar       **rest,
	GError      **error
){
	g_auto(GStrv) words = NULL;
	g_autoptr(GDateTime) when = NULL;
	g_autoptr(GDateTime) day = NULL;
	gint hour = DEFAULT_HOUR;
	gint minute = 0;
	guint used = 0;
	gint64 seconds;
	gint year;
	gint month;
	gint mday;
	gint weekday;
	GString *tail;
	guint n;
	guint i;

	g_return_val_if_fail(now != NULL, FALSE);
	if (at != NULL)
		*at = NULL;
	if (rest != NULL)
		*rest = NULL;
	if (text == NULL)
		text = "";
	while (g_ascii_isspace(*text))
		text++;
	words = g_strsplit_set(text, " \t", 4);
	n = g_strv_length(words);

	/* 1. the first word: a duration, a clock time, a day, a date */
	if (n > 0 && (seconds = parse_duration(words[0])) > 0)
	{
		when = g_date_time_add_seconds(now, (gdouble)seconds);
		used = 1;
	}
	else if (n > 0 && parse_clock(words[0], &hour, &minute))
	{
		when = at_time(now, hour, minute);
		if (g_date_time_compare(when, now) <= 0)
		{
			GDateTime *next = g_date_time_add_days(when, 1);

			g_date_time_unref(when);
			when = next;
		}
		used = 1;
	}
	else if (n > 0 && (g_ascii_strcasecmp(words[0], "tomorrow") == 0 || (weekday = parse_weekday(words[0])) > 0 ||
	                   parse_date(words[0], &year, &month, &mday) ||
	                   (strlen(words[0]) == 16 && words[0][10] == 'T')))
	{
		if (g_ascii_strcasecmp(words[0], "tomorrow") == 0)
			day = g_date_time_add_days(now, 1);
		else if ((weekday = parse_weekday(words[0])) > 0)
		{
			gint ahead = (weekday - g_date_time_get_day_of_week(now) + 7) % 7;

			day = g_date_time_add_days(now, ahead == 0 ? 7 : ahead);
		}
		else if (strlen(words[0]) == 16 && words[0][10] == 'T')
		{
			g_autofree gchar *date = g_strndup(words[0], 10);

			if (!parse_date(date, &year, &month, &mday) || !parse_clock(words[0] + 11, &hour, &minute))
				goto invalid;
			day = g_date_time_new(g_date_time_get_timezone(now), year, month, mday, 0, 0, 0);
		}
		else
			day = g_date_time_new(g_date_time_get_timezone(now), year, month, mday, 0, 0, 0);
		used = 1;
		/* the time after a day, if there is one */
		if (!(strlen(words[0]) == 16 && words[0][10] == 'T') && n > 1 && parse_clock(words[1], &hour, &minute))
			used = 2;
		if (day == NULL)
			goto invalid;
		when = at_time(day, hour, minute);
	}
	if (when == NULL)
		goto invalid;

	/* 2. a minute ahead at least, a year at most */
	if (g_date_time_difference(when, now) < 60 * G_TIME_SPAN_SECOND - G_TIME_SPAN_SECOND ||
	    g_date_time_difference(when, now) > (GTimeSpan)LATTICE_WHEN_MAX_DAYS * G_TIME_SPAN_DAY)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "pick a time at least a minute ahead and within a year");
		return FALSE;
	}

	/* 3. the message: what follows the words that named the time */
	tail = g_string_new(NULL);
	for (i = used; i < n; i++)
		g_string_append_printf(tail, "%s%s", tail->len > 0 ? " " : "", words[i]);
	g_strchug(tail->str);
	if (rest != NULL)
		*rest = g_string_free(tail, FALSE);
	else
		g_string_free(tail, TRUE);
	if (at != NULL)
		*at = g_steal_pointer(&when);
	return TRUE;

invalid:
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
	                    "when? 30m, 2h, 1d, 18:30, tomorrow 9:00, mon 9:00 or 2026-12-24 18:00");
	return FALSE;
}

/**
 * lattice_when_describe:
 * @at: a time
 * @now: the present
 *
 * @at as a person reads it: "today 18:30", "tomorrow 09:00", "Mon 24
 * Dec 09:00" (the year only when it is not this one).
 *
 * Returns: (transfer full): the text
 */
gchar *
lattice_when_describe(
	GDateTime *at,
	GDateTime *now
){
	g_autoptr(GDateTime) local = NULL;
	g_autoptr(GDateTime) today = NULL;
	gint days;

	g_return_val_if_fail(at != NULL && now != NULL, NULL);
	local = g_date_time_to_timezone(at, g_date_time_get_timezone(now));
	today = g_date_time_new(g_date_time_get_timezone(now), g_date_time_get_year(now), g_date_time_get_month(now),
	                        g_date_time_get_day_of_month(now), 0, 0, 0);
	days = (gint)(g_date_time_difference(local, today) / G_TIME_SPAN_DAY);
	if (g_date_time_difference(local, today) >= 0 && days == 0)
		return g_date_time_format(local, "today %H:%M");
	if (days == 1)
		return g_date_time_format(local, "tomorrow %H:%M");
	if (g_date_time_get_year(local) != g_date_time_get_year(now))
		return g_date_time_format(local, "%a %d %b %Y %H:%M");
	return g_date_time_format(local, "%a %d %b %H:%M");
}
