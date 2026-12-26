/* lattice-text.c - small text helpers every frontend shares
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Decisions about text that both frontends must make the same way: which
 * part of a plain body is a link, whether a message is "just emoji" and
 * drawn large, how a timestamp and a day divider read, how big a file
 * is, who is typing.  All of it is pure and testable without a display.
 */

#include "lattice.h"
#include "render/lattice-rich-text-private.h"

#include <string.h>

#define TYPING_NAME_MAX (40)

/* ── LatticeTimeFormat ───────────────────────────────────────────────── */

static const GEnumValue time_format_values[] = {
	{ LATTICE_TIME_FORMAT_24H, "LATTICE_TIME_FORMAT_24H", "24h" },
	{ LATTICE_TIME_FORMAT_12H, "LATTICE_TIME_FORMAT_12H", "12h" },
	{ 0, NULL, NULL }
};

/**
 * lattice_time_format_get_type:
 *
 * Returns: the #GType of #LatticeTimeFormat
 */
GType
lattice_time_format_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeTimeFormat"),
		                                              time_format_values));
	return (GType)id;
}

/**
 * lattice_time_format_from_string:
 * @value: (nullable): the value of `ui.time_format`
 *
 * Returns: %LATTICE_TIME_FORMAT_12H for "12h", otherwise
 *   %LATTICE_TIME_FORMAT_24H
 */
LatticeTimeFormat
lattice_time_format_from_string(
	const gchar *value
){
	if (value != NULL && g_ascii_strcasecmp(value, "12h") == 0)
		return LATTICE_TIME_FORMAT_12H;
	return LATTICE_TIME_FORMAT_24H;
}

/* ── links ───────────────────────────────────────────────────────────── */

/* The longest URL made a link (as the HTML sanitizer's); a longer one stays text. */
#define MAX_URL_LENGTH (4096)

/*
 * url_end:
 *
 * From the start of "http(s)://", the end of the URL: up to whitespace,
 * a control character or one of <>"; then trailing sentence punctuation
 * is given back, and a closing bracket only when it is unbalanced inside
 * the URL ("(see https://x/a_(b))" keeps the inner pair).  The brackets
 * are counted once, on the way there, and the count follows what is given
 * back, so the cost is the URL's length however it ends.  @steps counts
 * the characters looked at.
 */
static const gchar *
url_end(
	const gchar *start,
	guint64     *steps
){
	static const gchar opening[] = "([{";
	static const gchar closing[] = ")]}";
	gint balance[3] = { 0, 0, 0 };
	const gchar *p;
	const gchar *end;

	for (p = start; *p != '\0'; p = g_utf8_next_char(p))
	{
		const gchar *at;
		gunichar c;

		(*steps)++;
		c = g_utf8_get_char(p);
		if (g_unichar_isspace(c) || c < 0x20 || c == '<' || c == '>' || c == '"' || c == 0x7f)
			break;
		if (c >= 0x80)
			continue;
		if ((at = strchr(opening, (gint)c)) != NULL)
			balance[at - opening]++;
		else if ((at = strchr(closing, (gint)c)) != NULL)
			balance[at - closing]--;
	}
	end = p;
	while (end > start)
	{
		const gchar *prev;
		const gchar *at;
		gunichar c;

		(*steps)++;
		prev = g_utf8_prev_char(end);
		c = g_utf8_get_char(prev);
		if (c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?' || c == '\'' ||
		    c == '*' || c == '_' || c == 0x2026)
		{
			end = prev;
			continue;
		}
		at = (c < 0x80) ? strchr(closing, (gint)c) : NULL;
		if (at == NULL || balance[at - closing] >= 0)
			break;
		balance[at - closing]++;
		end = prev;
	}
	return end;
}

/**
 * lattice_text_find_links:
 * @text: plain text (valid UTF-8)
 *
 * Finds `http://` and `https://` URLs (scheme case-insensitive, starting
 * at a word boundary, with at least one host character).  `matrix.to`
 * permalinks are ordinary https links.  `mxc://` URIs are never linked:
 * media is only reached through the authenticated media path.  A URL of
 * more than 4096 bytes stays text.
 *
 * Returns: (transfer full): a #GListModel of #LatticeTextSpan with
 *   %LATTICE_TEXT_STYLE_LINK and the URL as the link, in text order
 */
GListModel *
lattice_text_find_links(
	const gchar *text
){
	guint64 steps = 0;

	return lattice_text_find_links_internal(text, &steps);
}

/* lattice_text_find_links(), adding the characters it looked at to @steps. */
GListModel *
lattice_text_find_links_internal(
	const gchar *text,
	guint64     *steps
){
	GListStore *store;
	const gchar *p;

	store = g_list_store_new(LATTICE_TYPE_TEXT_SPAN);
	if (text == NULL || !g_utf8_validate(text, -1, NULL))
		return G_LIST_MODEL(store);
	p = text;
	while (*p != '\0')
	{
		gsize skip;

		skip = 0;
		(*steps)++;
		if (g_ascii_strncasecmp(p, "https://", 8) == 0)
			skip = 8;
		else if (g_ascii_strncasecmp(p, "http://", 7) == 0)
			skip = 7;
		if (skip > 0 && (p == text || !g_ascii_isalnum(p[-1])) && g_ascii_isalnum(p[skip]))
		{
			const gchar *end;
			g_autofree gchar *url = NULL;
			LatticeTextSpan *span;

			end = url_end(p, steps);
			if (end - p > MAX_URL_LENGTH)
			{
				p = end;
				continue;
			}
			if ((gsize)(end - p) > skip)
			{
				url = g_strndup(p, end - p);
				/* the scheme is written lowercase so frontends compare simply */
				memcpy(url, (skip == 8) ? "https://" : "http://", skip);
				span = lattice_text_span_new((guint)(p - text), (guint)(end - text), LATTICE_TEXT_STYLE_LINK,
				                             NULL, NULL, url);
				g_list_store_append(store, span);
				g_object_unref(span);
				p = end;
				continue;
			}
		}
		p = g_utf8_next_char(p);
	}
	return G_LIST_MODEL(store);
}

/* ── emoji-only messages ─────────────────────────────────────────────── */

static gboolean
is_regional_indicator(
	gunichar c
){
	return c >= 0x1f1e6 && c <= 0x1f1ff;
}

static gboolean
is_component(
	gunichar c
){
	return c == 0x200d || c == 0xfe0f || c == 0xfe0e || c == 0x20e3 ||
	       (c >= 0x1f3fb && c <= 0x1f3ff) || (c >= 0xe0020 && c <= 0xe007f);
}

/*
 * is_emoji_base:
 *
 * Code points that start an emoji: the pictographic blocks plus the
 * scattered older symbols that have an emoji presentation.  A range table
 * rather than the full emoji data: it only has to tell "only emoji" from
 * "has words in it", and an occasional dingbat counting as emoji is
 * harmless (it is drawn large, nothing else).
 */
static gboolean
is_emoji_base(
	gunichar c
){
	static const gunichar singles[] = {
		0x00a9, 0x00ae, 0x203c, 0x2049, 0x2122, 0x2139, 0x21a9, 0x21aa, 0x24c2,
		0x25aa, 0x25ab, 0x25b6, 0x25c0, 0x2934, 0x2935, 0x3030, 0x303d, 0x3297, 0x3299
	};
	guint i;

	if (c >= 0x1f000 && c <= 0x1faff)
		return !(c >= 0x1f3fb && c <= 0x1f3ff);
	if ((c >= 0x2600 && c <= 0x27bf) || (c >= 0x2300 && c <= 0x23ff) || (c >= 0x2b00 && c <= 0x2bff) ||
	    (c >= 0x2194 && c <= 0x2199) || (c >= 0x25fb && c <= 0x25fe))
		return TRUE;
	for (i = 0; i < G_N_ELEMENTS(singles); i++)
	{
		if (c == singles[i])
			return TRUE;
	}
	return FALSE;
}

/**
 * lattice_text_count_emoji:
 * @text: (nullable): a message body
 *
 * Counts the emoji in @text if it consists of nothing but emoji and
 * whitespace.  A ZWJ sequence, a flag (two regional indicators), a keycap
 * and a skin-toned emoji each count as one.
 *
 * Returns: the number of emoji, or 0 if @text holds anything else (or
 *   nothing)
 */
guint
lattice_text_count_emoji(
	const gchar *text
){
	const gchar *p;
	guint count;
	gboolean after_zwj;
	gboolean open_flag;

	if (text == NULL || !g_utf8_validate(text, -1, NULL))
		return 0;
	count = 0;
	after_zwj = FALSE;
	open_flag = FALSE;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c;

		c = g_utf8_get_char(p);
		if (g_unichar_isspace(c))
		{
			after_zwj = FALSE;
			open_flag = FALSE;
			continue;
		}
		/* keycap: [0-9#*] FE0F? 20E3 */
		if ((c >= '0' && c <= '9') || c == '#' || c == '*')
		{
			const gchar *q;

			q = g_utf8_next_char(p);
			if (g_utf8_get_char(q) == 0xfe0f)
				q = g_utf8_next_char(q);
			if (g_utf8_get_char(q) != 0x20e3)
				return 0;
			count++;
			p = q;
			after_zwj = FALSE;
			continue;
		}
		if (is_component(c))
		{
			/* a component with nothing to attach to is not an emoji */
			if (count == 0)
				return 0;
			after_zwj = (c == 0x200d);
			continue;
		}
		if (is_regional_indicator(c))
		{
			if (open_flag)
				open_flag = FALSE;
			else
			{
				open_flag = TRUE;
				count++;
			}
			continue;
		}
		if (!is_emoji_base(c))
			return 0;
		if (!after_zwj)
			count++;
		after_zwj = FALSE;
		open_flag = FALSE;
	}
	return count;
}

/**
 * lattice_text_is_big_emoji:
 * @text: (nullable): a message body
 *
 * Returns: %TRUE if @text is 1 to %LATTICE_TEXT_BIG_EMOJI_MAX emoji and
 *   nothing else, and should be drawn large
 */
gboolean
lattice_text_is_big_emoji(
	const gchar *text
){
	guint n;

	n = lattice_text_count_emoji(text);
	return n >= 1 && n <= LATTICE_TEXT_BIG_EMOJI_MAX;
}

/* ── time and day labels ─────────────────────────────────────────────── */

static GDateTime *
local_from_ms(
	gint64 ms
){
	return g_date_time_new_from_unix_local_usec(ms * 1000);
}

/**
 * lattice_text_time_label:
 * @timestamp_ms: milliseconds since the epoch (`origin_server_ts`)
 * @format: 24 or 12 hour clock
 *
 * The time of day in the local time zone: "15:04" or "3:04 PM".
 *
 * Returns: (transfer full): the label
 */
gchar *
lattice_text_time_label(
	gint64             timestamp_ms,
	LatticeTimeFormat  format
){
	g_autoptr(GDateTime) when = local_from_ms(timestamp_ms);

	if (when == NULL)
		return g_strdup("");
	if (format == LATTICE_TIME_FORMAT_12H)
	{
		gint hour;
		gint h12;

		/* built by hand: %p is locale-dependent and empty in some locales */
		hour = g_date_time_get_hour(when);
		h12 = hour % 12;
		if (h12 == 0)
			h12 = 12;
		return g_strdup_printf("%d:%02d %s", h12, g_date_time_get_minute(when), (hour < 12) ? "AM" : "PM");
	}
	return g_strdup_printf("%02d:%02d", g_date_time_get_hour(when), g_date_time_get_minute(when));
}

static GDate *
local_date(
	GDateTime *dt
){
	return g_date_new_dmy((GDateDay)g_date_time_get_day_of_month(dt), (GDateMonth)g_date_time_get_month(dt),
	                      (GDateYear)g_date_time_get_year(dt));
}

/**
 * lattice_text_same_day:
 * @a_ms: milliseconds since the epoch
 * @b_ms: milliseconds since the epoch
 *
 * Returns: %TRUE if both fall on the same calendar day in the local time
 *   zone
 */
gboolean
lattice_text_same_day(
	gint64 a_ms,
	gint64 b_ms
){
	g_autoptr(GDateTime) a = local_from_ms(a_ms);
	g_autoptr(GDateTime) b = local_from_ms(b_ms);

	if (a == NULL || b == NULL)
		return FALSE;
	return g_date_time_get_year(a) == g_date_time_get_year(b) &&
	       g_date_time_get_day_of_year(a) == g_date_time_get_day_of_year(b);
}

/**
 * lattice_text_day_label:
 * @timestamp_ms: milliseconds since the epoch
 * @now_ms: the current time in milliseconds, or 0 for the clock
 *
 * The label of a day divider, by calendar day in the local time zone:
 * "Today", "Yesterday", the weekday name within the last week,
 * "3 December" earlier this year and "3 December 2025" before that.  A
 * timestamp in the future (clock skew) gets its date.
 *
 * Returns: (transfer full): the label
 */
gchar *
lattice_text_day_label(
	gint64 timestamp_ms,
	gint64 now_ms
){
	g_autoptr(GDateTime) when = NULL;
	g_autoptr(GDateTime) now = NULL;
	GDate *dw;
	GDate *dn;
	gint days;
	gchar *label;

	when = local_from_ms(timestamp_ms);
	now = (now_ms > 0) ? local_from_ms(now_ms) : g_date_time_new_now_local();
	if (when == NULL || now == NULL)
		return g_strdup("");
	dw = local_date(when);
	dn = local_date(now);
	days = g_date_days_between(dw, dn);
	g_date_free(dw);
	g_date_free(dn);

	if (days == 0)
		return g_strdup("Today");
	if (days == 1)
		return g_strdup("Yesterday");
	if (days > 1 && days < 7)
		return g_date_time_format(when, "%A");
	/* "%-d", not "%e": GLib pads %e with U+2007 */
	if (g_date_time_get_year(when) == g_date_time_get_year(now))
		label = g_date_time_format(when, "%-d %B");
	else
		label = g_date_time_format(when, "%-d %B %Y");
	return (label != NULL) ? label : g_strdup("");
}

/* ── sizes and typing ────────────────────────────────────────────────── */

/**
 * lattice_text_format_size:
 * @bytes: a size in bytes
 *
 * A human-readable size in SI units ("512 bytes", "1.2 MB"), as GNOME
 * shows them.
 *
 * Returns: (transfer full): the label
 */
gchar *
lattice_text_format_size(
	guint64 bytes
){
	return g_format_size(bytes);
}

/* A display name as it may appear in a summary: no controls, bounded. */
static gchar *
short_name(
	const gchar *name
){
	g_autofree gchar *valid = NULL;
	g_autofree gchar *clean = NULL;
	gchar *stripped;

	valid = g_utf8_make_valid(name, -1);
	clean = lattice_rich_strip_controls(valid, -1);
	stripped = g_strstrip(clean);
	if (g_utf8_strlen(stripped, -1) > TYPING_NAME_MAX)
	{
		g_autofree gchar *cut = g_utf8_substring(stripped, 0, TYPING_NAME_MAX - 1);

		return g_strconcat(cut, "\xe2\x80\xa6", NULL);
	}
	return g_strdup(stripped);
}

/**
 * lattice_text_typing_summary:
 * @names: (nullable) (array zero-terminated=1): display names of the
 *   people typing, own user excluded
 *
 * "Alice is typing…", "Alice and Bob are typing…", "Alice, Bob and
 * Carol are typing…", "Alice, Bob and 3 others are typing…".  Names are
 * stripped of control characters and shortened; the result is plain
 * text and must still be escaped for markup.
 *
 * Returns: (transfer full) (nullable): the summary, or %NULL when nobody
 *   is typing
 */
gchar *
lattice_text_typing_summary(
	const gchar * const *names
){
	g_autoptr(GPtrArray) list = NULL;
	guint n;
	guint i;

	if (names == NULL)
		return NULL;
	list = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; names[i] != NULL; i++)
	{
		gchar *name;

		name = short_name(names[i]);
		if (*name == '\0')
		{
			g_free(name);
			continue;
		}
		g_ptr_array_add(list, name);
	}
	n = list->len;
	if (n == 0)
		return NULL;
	if (n == 1)
		return g_strdup_printf("%s is typing\xe2\x80\xa6", (gchar *)list->pdata[0]);
	if (n == 2)
		return g_strdup_printf("%s and %s are typing\xe2\x80\xa6", (gchar *)list->pdata[0],
		                       (gchar *)list->pdata[1]);
	if (n == 3)
		return g_strdup_printf("%s, %s and %s are typing\xe2\x80\xa6", (gchar *)list->pdata[0],
		                       (gchar *)list->pdata[1], (gchar *)list->pdata[2]);
	return g_strdup_printf("%s, %s and %u others are typing\xe2\x80\xa6", (gchar *)list->pdata[0],
	                       (gchar *)list->pdata[1], n - 2);
}

/* ── room list and sender helpers ────────────────────────────────────── */

/**
 * lattice_text_activity_label:
 * @timestamp_ms: milliseconds since the epoch, or 0 for "never"
 * @now_ms: the current time in milliseconds, or 0 for the clock
 * @format: the clock style for today's times
 *
 * The short time a room list shows beside a room: the time of day for
 * activity today ("15:04"), otherwise the day label
 * (lattice_text_day_label(): "Yesterday", a weekday, a date).  Both
 * frontends use this, so a room reads the same in each.
 *
 * Returns: (transfer full): the label, empty for no activity
 */
gchar *
lattice_text_activity_label(
	gint64             timestamp_ms,
	gint64             now_ms,
	LatticeTimeFormat  format
){
	gint64 now;

	if (timestamp_ms <= 0)
		return g_strdup("");
	now = (now_ms > 0) ? now_ms : g_get_real_time() / 1000;
	if (lattice_text_same_day(timestamp_ms, now))
		return lattice_text_time_label(timestamp_ms, format);
	return lattice_text_day_label(timestamp_ms, now);
}

/**
 * lattice_text_sender_hue:
 * @user_id: (nullable): a Matrix user id
 *
 * A stable colour slot for a sender's name, 0 to
 * %LATTICE_TEXT_SENDER_HUES - 1, from a hash of the user id (not the
 * display name, which anyone can change to imitate someone).  The GTK
 * frontend maps the slot to a CSS class, the terminal to a colour pair, so
 * one person has one colour in both.
 *
 * Returns: the colour slot
 */
guint
lattice_text_sender_hue(
	const gchar *user_id
){
	guint32 hash;
	const guchar *p;

	if (user_id == NULL)
		return 0;
	/* FNV-1a: stable across runs and builds, unlike g_str_hash() */
	hash = 2166136261u;
	for (p = (const guchar *)user_id; *p != '\0'; p++)
	{
		hash ^= *p;
		hash *= 16777619u;
	}
	return hash % LATTICE_TEXT_SENDER_HUES;
}

/**
 * lattice_text_relative_label:
 * @timestamp_s: a time, in seconds since 1970
 * @now_s: now, in seconds since 1970
 *
 * A short relative time for widget rows: "now", "5 min ago", "3 h ago",
 * "yesterday", "4 days ago", then the date ("12 Mar", "12 Mar 2025"); in
 * the future "in 5 min", "in 3 h", "tomorrow", "in 4 days".
 *
 * Returns: (transfer full): the label
 */
gchar *
lattice_text_relative_label(
	gint64 timestamp_s,
	gint64 now_s
){
	gint64 d = now_s - timestamp_s;
	gboolean future = d < 0;
	gint64 a = future ? -d : d;

	if (a < 60)
		return g_strdup("now");
	if (a < 3600)
		return g_strdup_printf(future ? "in %" G_GINT64_FORMAT " min" : "%" G_GINT64_FORMAT " min ago", a / 60);
	if (a < 86400)
		return g_strdup_printf(future ? "in %" G_GINT64_FORMAT " h" : "%" G_GINT64_FORMAT " h ago", a / 3600);
	if (a < 2 * 86400)
		return g_strdup(future ? "tomorrow" : "yesterday");
	if (a < 7 * 86400)
		return g_strdup_printf(future ? "in %" G_GINT64_FORMAT " days" : "%" G_GINT64_FORMAT " days ago", a / 86400);
	{
		g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(timestamp_s);
		g_autoptr(GDateTime) now = g_date_time_new_from_unix_local(now_s);

		if (when == NULL || now == NULL)
			return g_strdup("");
		if (g_date_time_get_year(when) == g_date_time_get_year(now))
			return g_date_time_format(when, "%-d %b");
		return g_date_time_format(when, "%-d %b %Y");
	}
}
