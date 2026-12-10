/* lattice-feed.c - RSS and Atom feeds as plain data
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the `feed` plugin (and any plugin with lattice.feed_parse()) gets
 * from a feed: its title and its newest items, each with a title, a link,
 * a time and a short plain-text summary, as JSON:
 *
 *   {"title": "...", "truncated": false,
 *    "items": [{"title": "...", "link": "https://...", "time": 1765000000,
 *               "summary": "..."}]}
 *
 * RSS 2.0, RSS 1.0 (RDF) and Atom 1.0 are read with GLib's GMarkup (no
 * XML library, no DTDs, no external entities, nothing fetched).  Elements
 * are matched by their local name, so namespaced feeds work.
 *
 * Feeds are untrusted:
 *
 *   - at most LATTICE_FEED_MAX_BYTES of valid UTF-8 are read;
 *   - summaries are made plain text (tags dropped, the common entities
 *     decoded, white space folded) and cut at LATTICE_FEED_SUMMARY_MAX
 *     characters; every text is cut at 4 KiB;
 *   - only http and https links are kept;
 *   - a feed that breaks off (the plugin HTTP cap is 64 KiB, and long
 *     feeds are cut) still gives the items that were complete, with
 *     "truncated": true; text that is not a feed at all is
 *     LATTICE_ERROR_INVALID.
 */

#include "lattice.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* the longest single text kept from a feed, in bytes */
#define FEED_TEXT_MAX (4096)

typedef enum
{
	FIELD_NONE,
	FIELD_TITLE,
	FIELD_LINK,
	FIELD_DATE,
	FIELD_SUMMARY,
	FIELD_CONTENT
} Field;

typedef struct
{
	gchar  *title;
	gchar  *link;
	gint64  time;
	gchar  *summary;
	gchar  *content;  /* Atom content / content:encoded: a fallback summary */
} Item;

typedef struct
{
	gboolean   is_feed;     /* an rss, feed or RDF root was seen */
	gchar     *title;       /* the feed's */
	GPtrArray *items;       /* Item, complete ones */
	Item      *current;     /* the item being read */
	Field      field;
	GString   *text;        /* the field's text so far */
	guint      depth;       /* element depth */
	guint      field_depth; /* the depth of the field element */
	guint      max_items;
} Parse;

static void
item_free(
	gpointer data
){
	Item *item = data;

	g_free(item->title);
	g_free(item->link);
	g_free(item->summary);
	g_free(item->content);
	g_free(item);
}

/* the local part of a (possibly prefixed) element name */
static const gchar *
local_name(
	const gchar *name
){
	const gchar *colon = strrchr(name, ':');

	return colon != NULL ? colon + 1 : name;
}

/* a link worth keeping: http or https, one line */
static gboolean
good_link(
	const gchar *link
){
	return link != NULL && (g_str_has_prefix(link, "https://") || g_str_has_prefix(link, "http://")) &&
	       strlen(link) <= 2048 && strpbrk(link, " \t\r\n") == NULL;
}

/*
 * plain_text:
 *
 * @html as plain text: tags dropped, the common entities decoded
 * (GMarkup already decoded the XML ones once; HTML inside a description
 * arrives as text with tags), runs of white space folded to one space,
 * cut at @max characters with "…".
 */
static gchar *
plain_text(
	const gchar *html,
	guint        max
){
	static const struct
	{
		const gchar *name;
		const gchar *text;
	} entities[] = {
		{ "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" }, { "&#39;", "'" },
		{ "&apos;", "'" }, { "&nbsp;", " " }, { "&hellip;", "\xe2\x80\xa6" }, { "&mdash;", "\xe2\x80\x94" },
		{ "&ndash;", "\xe2\x80\x93" },
	};
	g_autofree gchar *valid = g_utf8_make_valid(html != NULL ? html : "", -1);
	GString *out = g_string_new(NULL);
	gboolean in_tag = FALSE;
	gboolean space = FALSE;
	guint chars = 0;
	const gchar *p = valid;

	while (*p != '\0')
	{
		gunichar c = g_utf8_get_char(p);
		guint e;

		if (in_tag)
		{
			if (c == '>')
				in_tag = FALSE;
			p = g_utf8_next_char(p);
			continue;
		}
		if (c == '<')
		{
			/* a block tag (p, br, li, ...) separates words; an inline one (b, i, a) does not */
			static const gchar * const blocks[] = { "p", "br", "div", "li", "ul", "ol", "tr", "td", "th", "h1", "h2",
			                                        "h3", "h4", "h5", "h6", "blockquote", "pre", "hr", "table", NULL };
			gchar name[16];
			const gchar *q = p + 1;
			guint len = 0;

			if (*q == '/')
				q++;
			while (g_ascii_isalnum(*q) && len + 1 < sizeof(name))
				name[len++] = g_ascii_tolower(*q++);
			name[len] = '\0';
			if (g_strv_contains(blocks, name))
				space = out->len > 0;
			in_tag = TRUE;
			p++;
			continue;
		}
		if (c == '&')
		{
			for (e = 0; e < G_N_ELEMENTS(entities); e++)
			{
				gsize len = strlen(entities[e].name);

				if (strncmp(p, entities[e].name, len) == 0)
					break;
			}
			if (e < G_N_ELEMENTS(entities))
			{
				if (space)
				{
					g_string_append_c(out, ' ');
					chars++;
					space = FALSE;
				}
				g_string_append(out, entities[e].text);
				chars++;
				p += strlen(entities[e].name);
				continue;
			}
		}
		if (g_unichar_isspace(c) || g_unichar_iscntrl(c))
		{
			space = out->len > 0;
			p = g_utf8_next_char(p);
			continue;
		}
		if (chars + (space ? 1 : 0) >= max)
		{
			g_string_append(out, "\xe2\x80\xa6");  /* … */
			break;
		}
		if (space)
		{
			g_string_append_c(out, ' ');
			chars++;
			space = FALSE;
		}
		g_string_append_unichar(out, c);
		chars++;
		p = g_utf8_next_char(p);
	}
	return g_string_free(out, FALSE);
}

/* ── dates ───────────────────────────────────────────────────────────── */

/* an RFC 822 zone ("+0100", "GMT", "EST") in seconds east of UTC */
static gboolean
zone_offset(
	const gchar *zone,
	gint        *offset
){
	static const struct
	{
		const gchar *name;
		gint         hours;
	} names[] = {
		{ "UT", 0 }, { "UTC", 0 }, { "GMT", 0 }, { "Z", 0 }, { "EST", -5 }, { "EDT", -4 }, { "CST", -6 },
		{ "CDT", -5 }, { "MST", -7 }, { "MDT", -6 }, { "PST", -8 }, { "PDT", -7 },
	};
	guint i;

	if ((zone[0] == '+' || zone[0] == '-') && strlen(zone) == 5 && g_ascii_isdigit(zone[1]) &&
	    g_ascii_isdigit(zone[2]) && g_ascii_isdigit(zone[3]) && g_ascii_isdigit(zone[4]))
	{
		gint value = ((zone[1] - '0') * 10 + (zone[2] - '0')) * 3600 + ((zone[3] - '0') * 10 + (zone[4] - '0')) * 60;

		*offset = zone[0] == '-' ? -value : value;
		return TRUE;
	}
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		if (g_ascii_strcasecmp(zone, names[i].name) == 0)
		{
			*offset = names[i].hours * 3600;
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * lattice_feed_parse_date:
 * @text: a feed date: RFC 822 ("Tue, 10 Dec 2026 10:00:00 +0000", RSS)
 *   or ISO 8601 ("2026-12-10T10:00:00Z", Atom)
 *
 * Returns: seconds since 1970, or 0 when @text is not a date
 */
gint64
lattice_feed_parse_date(
	const gchar *text
){
	static const gchar * const months[] = { "jan", "feb", "mar", "apr", "may", "jun",
	                                        "jul", "aug", "sep", "oct", "nov", "dec" };
	g_autoptr(GDateTime) when = NULL;
	g_autoptr(GTimeZone) tz = NULL;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *copy = NULL;
	guint first;
	guint n;
	gint day;
	gint month = -1;
	gint year;
	gint hour = 0;
	gint minute = 0;
	gint second = 0;
	gint offset = 0;
	guint i;

	if (text == NULL)
		return 0;
	copy = g_strstrip(g_strdup(text));

	/* ISO 8601 (Atom), with a zone or as UTC */
	tz = g_time_zone_new_utc();
	when = g_date_time_new_from_iso8601(copy, tz);
	if (when != NULL)
		return g_date_time_to_unix(when);

	/* RFC 822: [Day,] DD Mon YYYY HH:MM[:SS] [zone] */
	parts = g_strsplit_set(copy, " ", -1);
	n = g_strv_length(parts);
	first = n > 0 && strchr(parts[0], ',') != NULL ? 1 : 0;
	if (n < first + 3)
		return 0;
	day = (gint)g_ascii_strtoll(parts[first], NULL, 10);
	for (i = 0; i < G_N_ELEMENTS(months); i++)
		if (g_ascii_strncasecmp(parts[first + 1], months[i], 3) == 0)
			month = (gint)i + 1;
	year = (gint)g_ascii_strtoll(parts[first + 2], NULL, 10);
	if (year < 100)
		year += year < 70 ? 2000 : 1900;
	if (n > first + 3)
	{
		g_auto(GStrv) hms = g_strsplit(parts[first + 3], ":", 3);

		hour = hms[0] != NULL ? (gint)g_ascii_strtoll(hms[0], NULL, 10) : 0;
		minute = hms[0] != NULL && hms[1] != NULL ? (gint)g_ascii_strtoll(hms[1], NULL, 10) : 0;
		second = hms[0] != NULL && hms[1] != NULL && hms[2] != NULL ? (gint)g_ascii_strtoll(hms[2], NULL, 10) : 0;
	}
	if (n > first + 4 && !zone_offset(parts[first + 4], &offset))
		offset = 0;
	if (month < 1 || day < 1 || day > 31 || year < 1970 || year > 9999 || hour > 23 || minute > 59 || second > 60)
		return 0;
	g_clear_pointer(&when, g_date_time_unref);
	when = g_date_time_new(tz, year, month, day, hour, minute, MIN(second, 59));
	if (when == NULL)
		return 0;
	return g_date_time_to_unix(when) - offset;
}

/* ── the parser ──────────────────────────────────────────────────────── */

static void
on_start(
	GMarkupParseContext  *context,
	const gchar          *element,
	const gchar         **names,
	const gchar         **values,
	gpointer              user_data,
	GError              **error
){
	Parse *parse = user_data;
	const gchar *local = local_name(element);
	guint i;

	(void)context;
	(void)error;
	parse->depth++;
	if (parse->depth == 1)
		parse->is_feed = strcmp(local, "rss") == 0 || strcmp(local, "feed") == 0 || strcmp(local, "RDF") == 0;
	if (!parse->is_feed)
		return;

	/* an item (RSS) or entry (Atom) starts */
	if ((strcmp(local, "item") == 0 || strcmp(local, "entry") == 0) && parse->current == NULL)
	{
		parse->current = g_new0(Item, 1);
		return;
	}
	if (parse->field != FIELD_NONE)
		return;

	/* Atom links are attributes: the alternate (or first) one */
	if (strcmp(local, "link") == 0 && parse->current != NULL)
	{
		const gchar *href = NULL;
		const gchar *rel = NULL;

		for (i = 0; names[i] != NULL; i++)
		{
			if (strcmp(names[i], "href") == 0)
				href = values[i];
			else if (strcmp(names[i], "rel") == 0)
				rel = values[i];
		}
		if (href != NULL)
		{
			if (good_link(href) && (parse->current->link == NULL || rel == NULL || strcmp(rel, "alternate") == 0))
			{
				g_free(parse->current->link);
				parse->current->link = g_strdup(href);
			}
			return;
		}
	}

	if (strcmp(local, "title") == 0)
		parse->field = FIELD_TITLE;
	else if (strcmp(local, "link") == 0 && parse->current != NULL)
		parse->field = FIELD_LINK;
	else if (parse->current != NULL && (strcmp(local, "pubDate") == 0 || strcmp(local, "updated") == 0 ||
	                                    strcmp(local, "published") == 0 || strcmp(local, "date") == 0))
		parse->field = FIELD_DATE;
	else if (parse->current != NULL && (strcmp(local, "description") == 0 || strcmp(local, "summary") == 0))
		parse->field = FIELD_SUMMARY;
	else if (parse->current != NULL && (strcmp(local, "content") == 0 || strcmp(local, "encoded") == 0))
		parse->field = FIELD_CONTENT;
	else
		return;
	parse->field_depth = parse->depth;
	g_string_truncate(parse->text, 0);
}

static void
on_end(
	GMarkupParseContext  *context,
	const gchar          *element,
	gpointer              user_data,
	GError              **error
){
	Parse *parse = user_data;
	const gchar *local = local_name(element);

	(void)context;
	(void)error;

	/* a field ends */
	if (parse->field != FIELD_NONE && parse->depth == parse->field_depth)
	{
		g_autofree gchar *value = g_strstrip(g_strdup(parse->text->str));
		Item *item = parse->current;

		switch (parse->field)
		{
		case FIELD_TITLE:
			if (item != NULL && item->title == NULL)
				item->title = plain_text(value, 200);
			else if (item == NULL && parse->title == NULL)
				parse->title = plain_text(value, 200);
			break;
		case FIELD_LINK:
			if (item != NULL && item->link == NULL && good_link(value))
				item->link = g_strdup(value);
			break;
		case FIELD_DATE:
			if (item != NULL && item->time == 0)
				item->time = lattice_feed_parse_date(value);
			break;
		case FIELD_SUMMARY:
			if (item != NULL && item->summary == NULL)
				item->summary = plain_text(value, LATTICE_FEED_SUMMARY_MAX);
			break;
		case FIELD_CONTENT:
			if (item != NULL && item->content == NULL)
				item->content = plain_text(value, LATTICE_FEED_SUMMARY_MAX);
			break;
		case FIELD_NONE:
		default:
			break;
		}
		parse->field = FIELD_NONE;
	}

	/* an item ends: kept when it has a title or a link */
	if (parse->current != NULL && (strcmp(local, "item") == 0 || strcmp(local, "entry") == 0) &&
	    parse->field == FIELD_NONE)
	{
		Item *item = g_steal_pointer(&parse->current);

		if ((item->title != NULL || item->link != NULL) && parse->items->len < parse->max_items)
			g_ptr_array_add(parse->items, item);
		else
			item_free(item);
	}
	parse->depth--;
}

static void
on_text(
	GMarkupParseContext  *context,
	const gchar          *text,
	gsize                 length,
	gpointer              user_data,
	GError              **error
){
	Parse *parse = user_data;

	(void)context;
	(void)error;
	if (parse->field != FIELD_NONE && parse->text->len + length <= FEED_TEXT_MAX)
		g_string_append_len(parse->text, text, (gssize)length);
}

/* newest first; items without a time keep the feed's order, last */
static gint
compare_items(
	gconstpointer a,
	gconstpointer b
){
	const Item *ia = *(const Item * const *)a;
	const Item *ib = *(const Item * const *)b;

	if (ia->time == ib->time)
		return 0;
	return ia->time > ib->time ? -1 : 1;
}

/**
 * lattice_feed_parse:
 * @text: (array length=length) (element-type guint8): an RSS or Atom
 *   document (possibly cut off)
 * @length: its length in bytes, or -1 if NUL-terminated
 * @max_items: the most items to return (0 or more than
 *   %LATTICE_FEED_MAX_ITEMS: %LATTICE_FEED_MAX_ITEMS)
 * @error: return location for a #GError, or %NULL
 *
 * Reads a feed into plain data, as JSON (the format is at the top of
 * lattice-feed.c and in docs/widgets/plugin-widgets.org): its title and
 * its items, newest first.  A document that breaks off after at least
 * one complete item gives those items with `"truncated": true`.  Text
 * over %LATTICE_FEED_MAX_BYTES, not UTF-8, not XML, or not a feed is
 * %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the JSON, or %NULL on error
 */
gchar *
lattice_feed_parse(
	const gchar  *text,
	gssize        length,
	guint         max_items,
	GError      **error
){
	static const GMarkupParser parser = { on_start, on_end, on_text, NULL, NULL };
	g_autoptr(GMarkupParseContext) context = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GError) local = NULL;
	Parse parse = { 0 };
	gboolean truncated = FALSE;
	gsize len;
	guint i;
	gchar *json;

	if (text == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no feed");
		return NULL;
	}
	len = length < 0 ? strlen(text) : (gsize)length;
	if (len > LATTICE_FEED_MAX_BYTES || !g_utf8_validate(text, (gssize)len, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a feed is UTF-8 of at most %u bytes",
		            LATTICE_FEED_MAX_BYTES);
		return NULL;
	}

	parse.items = g_ptr_array_new_with_free_func(item_free);
	parse.text = g_string_new(NULL);
	parse.max_items = max_items == 0 || max_items > LATTICE_FEED_MAX_ITEMS ? LATTICE_FEED_MAX_ITEMS : max_items;
	context = g_markup_parse_context_new(&parser, G_MARKUP_TREAT_CDATA_AS_TEXT, &parse, NULL);
	if (!g_markup_parse_context_parse(context, text, (gssize)len, &local) ||
	    !g_markup_parse_context_end_parse(context, local == NULL ? &local : NULL))
		truncated = TRUE;

	/* broken off: what was complete, if anything; else not a feed */
	if (!parse.is_feed || (truncated && parse.items->len == 0))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not an RSS or Atom feed%s%s",
		            local != NULL ? ": " : "", local != NULL ? local->message : "");
		g_free(parse.title);
		if (parse.current != NULL)
			item_free(parse.current);
		g_ptr_array_unref(parse.items);
		g_string_free(parse.text, TRUE);
		return NULL;
	}
	g_ptr_array_sort(parse.items, compare_items);

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "title");
	json_builder_add_string_value(builder, parse.title != NULL ? parse.title : "");
	json_builder_set_member_name(builder, "truncated");
	json_builder_add_boolean_value(builder, truncated);
	json_builder_set_member_name(builder, "items");
	json_builder_begin_array(builder);
	for (i = 0; i < parse.items->len; i++)
	{
		Item *item = g_ptr_array_index(parse.items, i);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "title");
		json_builder_add_string_value(builder, item->title != NULL ? item->title : item->link);
		json_builder_set_member_name(builder, "link");
		json_builder_add_string_value(builder, item->link != NULL ? item->link : "");
		json_builder_set_member_name(builder, "time");
		json_builder_add_int_value(builder, item->time);
		json_builder_set_member_name(builder, "summary");
		json_builder_add_string_value(builder, item->summary != NULL ? item->summary
		                                      : item->content != NULL ? item->content : "");
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json = json_to_string(root, FALSE);

	g_free(parse.title);
	if (parse.current != NULL)
		item_free(parse.current);
	g_ptr_array_unref(parse.items);
	g_string_free(parse.text, TRUE);
	return json;
}
