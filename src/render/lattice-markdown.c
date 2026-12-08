/* lattice-markdown.c - composer Markdown to Matrix formatted_body
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the user typed is parsed as CommonMark by libcmark and written
 * back out as the HTML subset Matrix clients understand, by our own walk
 * over the tree rather than cmark's HTML renderer, because the walk has
 * to decide three things cmark cannot:
 *
 *   - raw HTML in the input is *text*: "<b>hi</b>" typed in the composer
 *     is sent as the escaped characters, never as markup (cmark's safe
 *     mode would drop it; we keep what the user wrote, visibly);
 *   - `@user:server` and `#alias:server` in text become matrix.to links;
 *   - link and image targets are held to the same allowlist the inbound
 *     sanitizer applies, so lattice never sends what it would refuse to
 *     display (no `javascript:` links, images only from `mxc://`).
 *
 * `~~text~~` inside one text run becomes <del> (CommonMark has no
 * strikethrough and libcmark is not the GFM fork).
 *
 * When the input has no formatting at all, there is no formatted_body:
 * plain text is sent as plain text.
 */

#include "lattice.h"

#include <cmark.h>
#include <string.h>

typedef struct
{
	GString  *html;
	GString  *plain;      /* the text as plain text, for the "no formatting" test */
	gboolean  formatted;  /* anything beyond text and line breaks was written */
	guint     in_link;
	GHashTable *names;    /* user id -> display name for pills, or NULL */
	GPtrArray  *mentions; /* user ids linked, in order, no repeats, or NULL */
} Md;

static void
escape_html(
	GString     *out,
	const gchar *text,
	gssize       len
){
	const gchar *p;
	const gchar *end;

	if (len < 0)
		len = (gssize)strlen(text);
	end = text + len;
	for (p = text; p < end; p++)
	{
		switch (*p)
		{
		case '&':
			g_string_append(out, "&amp;");
			break;
		case '<':
			g_string_append(out, "&lt;");
			break;
		case '>':
			g_string_append(out, "&gt;");
			break;
		case '"':
			g_string_append(out, "&quot;");
			break;
		case '\'':
			g_string_append(out, "&#39;");
			break;
		default:
			g_string_append_c(out, *p);
		}
	}
}

/* ── mentions ────────────────────────────────────────────────────────── */

static gboolean
is_localpart_char(
	gchar c
){
	return g_ascii_isalnum(c) || c == '.' || c == '_' || c == '=' || c == '-' || c == '/' || c == '+';
}

static gboolean
is_server_char(
	gchar c
){
	return g_ascii_isalnum(c) || c == '.' || c == '-' || c == ':' || c == '[' || c == ']';
}

/*
 * mention_length:
 *
 * At '@' or '#' (and before @end): the length of a Matrix user id or
 * room alias starting here ("@alice:example.org", "#room:example.org:8448"),
 * or 0.  Trailing dots, dashes and colons are left to the sentence.  The
 * scan never passes @end and copies nothing, so text full of '@' stays
 * linear.
 */
static gsize
mention_length(
	const gchar *p,
	const gchar *end
){
	const gchar *q;
	const gchar *server;
	const gchar *s;
	gboolean has_alnum;

	q = p + 1;
	while (q < end && is_localpart_char(*q))
		q++;
	if (q == p + 1 || q >= end || *q != ':')
		return 0;
	server = ++q;
	while (q < end && is_server_char(*q))
		q++;
	while (q > server && (q[-1] == '.' || q[-1] == '-' || q[-1] == ':'))
		q--;
	has_alnum = FALSE;
	for (s = server; s < q; s++)
		has_alnum = has_alnum || g_ascii_isalnum(*s);
	if (!has_alnum)
		return 0;
	return (gsize)(q - p);
}

static gboolean
mention_can_start(
	const gchar *text,
	const gchar *p
){
	gchar before;

	if (p == text)
		return TRUE;
	before = p[-1];
	return g_ascii_isspace(before) || before == '(' || before == '[' || before == '{' ||
	       before == '"' || before == '\'' || before == '<' || before == ',';
}

/*
 * emit_mention:
 *
 * A matrix.to link for a user id or room alias.  A user the caller named
 * (lattice_markdown_render_mentions()) is linked with the display name
 * as its text (a pill, as other clients draw it) and recorded for
 * m.mentions.
 */
static void
emit_mention(
	Md          *md,
	const gchar *id,
	gsize        len
){
	g_autofree gchar *raw = g_strndup(id, len);
	g_autofree gchar *escaped = g_uri_escape_string(raw, "@:#!", FALSE);
	const gchar *name;
	guint i;

	name = (md->names != NULL && raw[0] == '@') ? g_hash_table_lookup(md->names, raw) : NULL;
	g_string_append(md->html, "<a href=\"https://matrix.to/#/");
	escape_html(md->html, escaped, -1);
	g_string_append(md->html, "\">");
	if (name != NULL && *name != '\0')
		escape_html(md->html, name, -1);
	else
		escape_html(md->html, id, (gssize)len);
	g_string_append(md->html, "</a>");
	md->formatted = TRUE;
	if (md->mentions != NULL && raw[0] == '@')
	{
		for (i = 0; i < md->mentions->len; i++)
			if (strcmp(md->mentions->pdata[i], raw) == 0)
				return;
		g_ptr_array_add(md->mentions, g_steal_pointer(&raw));
	}
}

/*
 * emit_text_segment:
 *
 * One piece of a text node with no strikethrough in it: escaped, with
 * mentions turned into links (not inside a link already).
 */
static void
emit_text_segment(
	Md          *md,
	const gchar *text,
	gsize        len
){
	const gchar *p;
	const gchar *end;
	const gchar *flushed;

	p = text;
	end = text + len;
	flushed = text;
	while (p < end)
	{
		gsize n;

		if (md->in_link == 0 && (*p == '@' || *p == '#') && mention_can_start(text, p))
		{
			n = mention_length(p, end);
			if (n > 0)
			{
				escape_html(md->html, flushed, p - flushed);
				emit_mention(md, p, n);
				p += n;
				flushed = p;
				continue;
			}
		}
		p++;
	}
	escape_html(md->html, flushed, end - flushed);
}

/*
 * emit_text:
 *
 * A text node: "~~" pairs become <del>, the rest goes through
 * emit_text_segment().  An unpaired "~~" stays literal.
 */
static void
emit_text(
	Md          *md,
	const gchar *text
){
	const gchar *p;

	g_string_append(md->plain, text);
	p = text;
	for (;;)
	{
		const gchar *open;
		const gchar *close;

		open = strstr(p, "~~");
		close = (open != NULL) ? strstr(open + 2, "~~") : NULL;
		if (open == NULL || close == NULL || close == open + 2)
		{
			emit_text_segment(md, p, strlen(p));
			return;
		}
		emit_text_segment(md, p, open - p);
		g_string_append(md->html, "<del>");
		emit_text_segment(md, open + 2, close - (open + 2));
		g_string_append(md->html, "</del>");
		md->formatted = TRUE;
		p = close + 2;
	}
}

/* ── the walk ────────────────────────────────────────────────────────── */

/* All text below @node, for an image's alt text. */
static gchar *
flatten(
	cmark_node *node
){
	GString *out;
	cmark_iter *iter;
	cmark_event_type ev;

	out = g_string_new(NULL);
	iter = cmark_iter_new(node);
	while ((ev = cmark_iter_next(iter)) != CMARK_EVENT_DONE)
	{
		cmark_node *cur;
		const gchar *lit;

		cur = cmark_iter_get_node(iter);
		if (ev != CMARK_EVENT_ENTER)
			continue;
		lit = cmark_node_get_literal(cur);
		if (lit != NULL && (cmark_node_get_type(cur) == CMARK_NODE_TEXT || cmark_node_get_type(cur) == CMARK_NODE_CODE))
			g_string_append(out, lit);
	}
	cmark_iter_free(iter);
	return g_string_free(out, FALSE);
}

/* A paragraph in a tight list item is written without <p>. */
static gboolean
paragraph_is_tight(
	cmark_node *para
){
	cmark_node *item;
	cmark_node *list;

	item = cmark_node_parent(para);
	if (item == NULL || cmark_node_get_type(item) != CMARK_NODE_ITEM)
		return FALSE;
	list = cmark_node_parent(item);
	return list != NULL && cmark_node_get_list_tight(list);
}

/* mxc://server/id with conservative characters; mirrors the sanitizer. */
static gboolean
is_mxc(
	const gchar *url
){
	const gchar *p;
	const gchar *slash;

	if (url == NULL || !g_str_has_prefix(url, "mxc://"))
		return FALSE;
	slash = strchr(url + 6, '/');
	if (slash == NULL || slash == url + 6 || slash[1] == '\0')
		return FALSE;
	for (p = url + 6; p < slash; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != ':' && *p != '[' && *p != ']')
			return FALSE;
	}
	for (p = slash + 1; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-')
			return FALSE;
	}
	return TRUE;
}

/* The language of a fenced block, only if it is a plain identifier. */
static gchar *
code_language(
	const gchar *info
){
	const gchar *p;
	gsize n;

	if (info == NULL)
		return NULL;
	n = 0;
	while (info[n] != '\0' && !g_ascii_isspace(info[n]))
		n++;
	if (n == 0 || n > 32)
		return NULL;
	for (p = info; p < info + n; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '_' && *p != '+' && *p != '#' && *p != '.' && *p != '-')
			return NULL;
	}
	return g_strndup(info, n);
}

static void
enter_node(
	Md          *md,
	cmark_iter  *iter,
	cmark_node  *node,
	gboolean     single_paragraph
){
	switch (cmark_node_get_type(node))
	{
	case CMARK_NODE_PARAGRAPH:
		if (!single_paragraph && !paragraph_is_tight(node))
		{
			g_string_append(md->html, "<p>");
			md->formatted = TRUE;
		}
		if (cmark_node_previous(node) != NULL)
			g_string_append_c(md->plain, '\n');
		break;
	case CMARK_NODE_BLOCK_QUOTE:
		g_string_append(md->html, "<blockquote>");
		md->formatted = TRUE;
		break;
	case CMARK_NODE_LIST:
		if (cmark_node_get_list_type(node) == CMARK_ORDERED_LIST)
		{
			if (cmark_node_get_list_start(node) != 1)
				g_string_append_printf(md->html, "<ol start=\"%d\">", cmark_node_get_list_start(node));
			else
				g_string_append(md->html, "<ol>");
		}
		else
			g_string_append(md->html, "<ul>");
		md->formatted = TRUE;
		break;
	case CMARK_NODE_ITEM:
		g_string_append(md->html, "<li>");
		break;
	case CMARK_NODE_HEADING:
		g_string_append_printf(md->html, "<h%d>", cmark_node_get_heading_level(node));
		md->formatted = TRUE;
		break;
	case CMARK_NODE_CODE_BLOCK:
	{
		g_autofree gchar *lang = code_language(cmark_node_get_fence_info(node));

		if (lang != NULL)
			g_string_append_printf(md->html, "<pre><code class=\"language-%s\">", lang);
		else
			g_string_append(md->html, "<pre><code>");
		escape_html(md->html, cmark_node_get_literal(node), -1);
		g_string_append(md->html, "</code></pre>");
		md->formatted = TRUE;
		break;
	}
	case CMARK_NODE_HTML_BLOCK:
	case CMARK_NODE_HTML_INLINE:
	{
		/* typed HTML is shown as typed, never interpreted */
		const gchar *lit;
		g_auto(GStrv) lines = NULL;
		guint i;

		lit = cmark_node_get_literal(node);
		if (lit == NULL)
			break;
		g_string_append(md->plain, lit);
		lines = g_strsplit(lit, "\n", -1);
		for (i = 0; lines[i] != NULL; i++)
		{
			if (i > 0 && (lines[i][0] != '\0' || lines[i + 1] != NULL))
				g_string_append(md->html, "<br>");
			escape_html(md->html, lines[i], -1);
		}
		break;
	}
	case CMARK_NODE_THEMATIC_BREAK:
		g_string_append(md->html, "<hr>");
		md->formatted = TRUE;
		break;
	case CMARK_NODE_TEXT:
		emit_text(md, cmark_node_get_literal(node));
		break;
	case CMARK_NODE_SOFTBREAK:
		g_string_append(md->html, "<br>");
		g_string_append_c(md->plain, '\n');
		break;
	case CMARK_NODE_LINEBREAK:
		g_string_append(md->html, "<br>");
		g_string_append_c(md->plain, '\n');
		md->formatted = TRUE;
		break;
	case CMARK_NODE_CODE:
		g_string_append(md->html, "<code>");
		escape_html(md->html, cmark_node_get_literal(node), -1);
		g_string_append(md->html, "</code>");
		md->formatted = TRUE;
		break;
	case CMARK_NODE_EMPH:
		g_string_append(md->html, "<em>");
		md->formatted = TRUE;
		break;
	case CMARK_NODE_STRONG:
		g_string_append(md->html, "<strong>");
		md->formatted = TRUE;
		break;
	case CMARK_NODE_LINK:
	{
		const gchar *url;

		url = cmark_node_get_url(node);
		md->formatted = TRUE;
		if (url != NULL && lattice_html_link_is_allowed(url))
		{
			g_string_append(md->html, "<a href=\"");
			escape_html(md->html, url, -1);
			g_string_append(md->html, "\">");
			md->in_link++;
		}
		break;
	}
	case CMARK_NODE_IMAGE:
	{
		const gchar *url;

		url = cmark_node_get_url(node);
		md->formatted = TRUE;
		if (is_mxc(url))
		{
			g_autofree gchar *alt = flatten(node);

			g_string_append(md->html, "<img src=\"");
			escape_html(md->html, url, -1);
			g_string_append(md->html, "\" alt=\"");
			escape_html(md->html, alt, -1);
			g_string_append(md->html, "\">");
			/* the alt text is written; skip the children */
			cmark_iter_reset(iter, node, CMARK_EVENT_EXIT);
		}
		/* any other image: its alt text is rendered as plain text */
		break;
	}
	default:
		break;
	}
}

static void
exit_node(
	Md          *md,
	cmark_node  *node,
	gboolean     single_paragraph
){
	switch (cmark_node_get_type(node))
	{
	case CMARK_NODE_PARAGRAPH:
		if (!single_paragraph && !paragraph_is_tight(node))
			g_string_append(md->html, "</p>");
		break;
	case CMARK_NODE_BLOCK_QUOTE:
		g_string_append(md->html, "</blockquote>");
		break;
	case CMARK_NODE_LIST:
		g_string_append(md->html, (cmark_node_get_list_type(node) == CMARK_ORDERED_LIST) ? "</ol>" : "</ul>");
		break;
	case CMARK_NODE_ITEM:
		g_string_append(md->html, "</li>");
		break;
	case CMARK_NODE_HEADING:
		g_string_append_printf(md->html, "</h%d>", cmark_node_get_heading_level(node));
		break;
	case CMARK_NODE_EMPH:
		g_string_append(md->html, "</em>");
		break;
	case CMARK_NODE_STRONG:
		g_string_append(md->html, "</strong>");
		break;
	case CMARK_NODE_LINK:
	{
		const gchar *url;

		url = cmark_node_get_url(node);
		if (url != NULL && lattice_html_link_is_allowed(url))
		{
			g_string_append(md->html, "</a>");
			md->in_link--;
		}
		break;
	}
	default:
		break;
	}
}

static gboolean
render_full(
	const gchar  *markdown,
	GHashTable   *names,
	GPtrArray    *mentions,
	gchar       **body,
	gchar       **formatted_body
);

/**
 * lattice_markdown_render:
 * @markdown: what the user typed in the composer
 * @body: (out) (transfer full) (optional): the plain `body` to send
 *   (the text as typed, invalid UTF-8 repaired)
 * @formatted_body: (out) (transfer full) (optional) (nullable): the
 *   `formatted_body` (format %LATTICE_MARKDOWN_FORMAT), or %NULL when the
 *   text has no formatting
 *
 * Renders composer Markdown (CommonMark plus `~~strikethrough~~`) into the
 * Matrix HTML subset.  Raw HTML in the input is escaped and sent as text;
 * `@user:server` and `#alias:server` become `https://matrix.to/#/`
 * links; links keep only the schemes the inbound sanitizer allows and
 * images only `mxc://` sources (others become their alt text).  Text
 * longer than %LATTICE_MARKDOWN_MAX_INPUT is sent unrendered.
 *
 * Returns: %TRUE if there is a @formatted_body
 */
gboolean
lattice_markdown_render(
	const gchar  *markdown,
	gchar       **body,
	gchar       **formatted_body
){
	return render_full(markdown, NULL, NULL, body, formatted_body);
}

/**
 * lattice_markdown_render_mentions:
 * @markdown: what the user typed in the composer
 * @names: (nullable) (element-type utf8 utf8): user id -> display name of
 *   the room's members
 * @body: (out) (transfer full) (optional): the plain `body`
 * @formatted_body: (out) (transfer full) (optional) (nullable): the
 *   `formatted_body`, or %NULL when the text has no formatting
 * @mentions: (out) (transfer full) (optional) (array zero-terminated=1):
 *   the user ids mentioned (for `m.mentions.user_ids`), in order, each
 *   once
 *
 * lattice_markdown_render() with pills: a `@user:server` the room knows
 * is linked with its display name as the text, and every user id that
 * became a link is listed in @mentions.  Ids inside code are not
 * mentions.
 *
 * Returns: %TRUE if there is a @formatted_body
 */
gboolean
lattice_markdown_render_mentions(
	const gchar  *markdown,
	GHashTable   *names,
	gchar       **body,
	gchar       **formatted_body,
	gchar      ***mentions
){
	GPtrArray *found;
	gboolean result;

	found = g_ptr_array_new_with_free_func(g_free);
	result = render_full(markdown, names, found, body, formatted_body);
	if (mentions != NULL)
	{
		g_ptr_array_add(found, NULL);
		*mentions = (gchar **)g_ptr_array_steal(found, NULL);
	}
	g_ptr_array_unref(found);
	return result;
}

/**
 * lattice_markdown_next_mention:
 * @text: composer text (UTF-8)
 * @from: byte offset to start at
 * @start: (out): byte offset of the id
 * @end: (out): byte offset just past it
 *
 * The next `@user:server` or `#alias:server` in @text at or after @from,
 * exactly as the renderer links them (so a composer can draw the pills
 * that will be sent).
 *
 * Returns: %TRUE when one was found
 */
gboolean
lattice_markdown_next_mention(
	const gchar *text,
	gsize        from,
	gsize       *start,
	gsize       *end
){
	const gchar *p;
	const gchar *stop;
	gsize len;

	if (text == NULL)
		return FALSE;
	len = strlen(text);
	if (from >= len)
		return FALSE;
	stop = text + len;
	for (p = text + from; p < stop; p++)
	{
		gsize n;

		if ((*p == '@' || *p == '#') && mention_can_start(text, p) && (n = mention_length(p, stop)) > 0)
		{
			*start = (gsize)(p - text);
			*end = *start + n;
			return TRUE;
		}
	}
	return FALSE;
}

static gboolean
render_full(
	const gchar  *markdown,
	GHashTable   *names,
	GPtrArray    *mentions,
	gchar       **body,
	gchar       **formatted_body
){
	g_autofree gchar *valid = NULL;
	g_autofree gchar *trimmed = NULL;
	cmark_node *doc;
	cmark_iter *iter;
	cmark_event_type ev;
	cmark_node *first;
	gboolean single_paragraph;
	Md md;
	gboolean result;

	if (body != NULL)
		*body = NULL;
	if (formatted_body != NULL)
		*formatted_body = NULL;
	valid = g_utf8_make_valid((markdown != NULL) ? markdown : "", -1);
	if (body != NULL)
		*body = g_strdup(valid);
	if (strlen(valid) > LATTICE_MARKDOWN_MAX_INPUT)
		return FALSE;

	doc = cmark_parse_document(valid, strlen(valid), CMARK_OPT_DEFAULT | CMARK_OPT_VALIDATE_UTF8);
	cmark_consolidate_text_nodes(doc);
	first = cmark_node_first_child(doc);
	single_paragraph = (first != NULL && cmark_node_next(first) == NULL &&
	                    cmark_node_get_type(first) == CMARK_NODE_PARAGRAPH);

	memset(&md, 0, sizeof md);
	md.names = names;
	md.mentions = mentions;
	md.html = g_string_new(NULL);
	md.plain = g_string_new(NULL);
	iter = cmark_iter_new(doc);
	while ((ev = cmark_iter_next(iter)) != CMARK_EVENT_DONE)
	{
		cmark_node *node;

		node = cmark_iter_get_node(iter);
		if (ev == CMARK_EVENT_ENTER)
			enter_node(&md, iter, node, single_paragraph);
		else
			exit_node(&md, node, single_paragraph);
	}
	cmark_iter_free(iter);
	cmark_node_free(doc);

	/*
	 * Plain text stays plain: nothing but text and soft line breaks, and
	 * the text reads back exactly as typed (an escaped "1\." reads back
	 * differently, so it is sent formatted).  Typed HTML alone reads back
	 * as typed and goes out as a plain body, which no client interprets.
	 */
	trimmed = g_strstrip(g_strdup(valid));
	if (!md.formatted && strcmp(md.plain->str, trimmed) == 0)
		result = FALSE;
	else
		result = TRUE;
	if (result && formatted_body != NULL)
		*formatted_body = g_strdup(md.html->str);
	g_string_free(md.html, TRUE);
	g_string_free(md.plain, TRUE);
	return result;
}

/**
 * lattice_markdown_to_html:
 * @markdown: what the user typed in the composer
 *
 * The `formatted_body` half of lattice_markdown_render().
 *
 * Returns: (transfer full) (nullable): the HTML, or %NULL when the text
 *   has no formatting
 */
gchar *
lattice_markdown_to_html(
	const gchar *markdown
){
	gchar *html;

	html = NULL;
	lattice_markdown_render(markdown, NULL, &html);
	return html;
}
