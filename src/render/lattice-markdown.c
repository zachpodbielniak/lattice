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
#include "lattice-markdown-private.h"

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
	gboolean    markdown_strike; /* "~~x~~" in text is <del> (Markdown, not org) */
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
 * A text node: with Markdown's strikethrough on, "~~" pairs become
 * <del>; the rest goes through emit_text_segment().  An unpaired "~~"
 * stays literal.  Org text (strikethrough is its own node there) is
 * written as one segment.
 */
static void
emit_text(
	Md          *md,
	const gchar *text
){
	const gchar *p;

	g_string_append(md->plain, text);
	if (!md->markdown_strike)
	{
		emit_text_segment(md, text, strlen(text));
		return;
	}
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

/*
 * A paragraph in a tight list item, or in a table cell (a custom block,
 * which only lattice-org.c builds), is written without <p>.
 */
static gboolean
paragraph_is_tight(
	cmark_node *para
){
	cmark_node *item;
	cmark_node *list;

	item = cmark_node_parent(para);
	if (item != NULL && cmark_node_get_type(item) == CMARK_NODE_CUSTOM_BLOCK)
		return TRUE;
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

/*
 * The table markup a custom block may carry (lattice-org.c's tables),
 * each with its closing tag.  Any other custom block is its children.
 */
static const struct
{
	const gchar *open;
	const gchar *close;
} custom_blocks[] = {
	{ "<table>", "</table>" }, { "<thead>", "</thead>" }, { "<tbody>", "</tbody>" },
	{ "<tr>", "</tr>" }, { "<th>", "</th>" }, { "<td>", "</td>" },
};

/* The index in custom_blocks[] of a custom block's markup, or -1. */
static gint
custom_block(
	cmark_node *node
){
	const gchar *on_enter;
	guint i;

	on_enter = cmark_node_get_on_enter(node);
	if (on_enter == NULL)
		return -1;
	for (i = 0; i < G_N_ELEMENTS(custom_blocks); i++)
		if (strcmp(on_enter, custom_blocks[i].open) == 0)
			return (gint)i;
	return -1;
}

/*
 * custom_markup:
 *
 * The opening tag of a custom inline node when it is one of the two the
 * walk writes (underline, strikethrough: org's _x_ and +x+), else NULL.
 * The tag written is the walk's own constant, never the node's string.
 */
static const gchar *
custom_markup(
	cmark_node *node
){
	const gchar *on_enter;

	on_enter = cmark_node_get_on_enter(node);
	if (on_enter == NULL)
		return NULL;
	if (strcmp(on_enter, LATTICE_MARKUP_UNDERLINE) == 0)
		return LATTICE_MARKUP_UNDERLINE;
	if (strcmp(on_enter, LATTICE_MARKUP_STRIKE) == 0)
		return LATTICE_MARKUP_STRIKE;
	return NULL;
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
	case CMARK_NODE_CUSTOM_BLOCK:
		/* the table tags only; the tag written is ours, not the node's */
		if (custom_block(node) >= 0)
		{
			g_string_append(md->html, custom_blocks[custom_block(node)].open);
			md->formatted = TRUE;
		}
		break;
	case CMARK_NODE_CUSTOM_INLINE:
		/* only the allowlisted markup; anything else is its children alone */
		if (custom_markup(node) != NULL)
		{
			g_string_append(md->html, custom_markup(node));
			md->formatted = TRUE;
		}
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
	case CMARK_NODE_CUSTOM_BLOCK:
		if (custom_block(node) >= 0)
			g_string_append(md->html, custom_blocks[custom_block(node)].close);
		break;
	case CMARK_NODE_CUSTOM_INLINE:
		if (custom_markup(node) != NULL)
			g_string_append(md->html, strcmp(custom_markup(node), LATTICE_MARKUP_UNDERLINE) == 0 ? "</u>" : "</del>");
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

/**
 * lattice_markup_walk_tree: (skip)
 * @doc: a cmark document (from cmark's parser, or built by lattice-org.c)
 * @names: (nullable): user id -> display name, for pills
 * @mentions: (nullable): user ids linked are appended here
 * @inline_ok: a lone paragraph is written without its <p> (a message of
 *   one line, a table cell)
 * @markdown_strike: "~~x~~" in text nodes is strikethrough (Markdown)
 * @html: the HTML is appended here
 * @plain: (nullable): the text as plain text is appended here
 *
 * Writes @doc as the Matrix HTML subset.  @doc is not freed.
 *
 * Returns: whether anything beyond text and line breaks was written
 */
gboolean
lattice_markup_walk_tree(
	cmark_node  *doc,
	GHashTable  *names,
	GPtrArray   *mentions,
	gboolean     inline_ok,
	gboolean     markdown_strike,
	GString     *html,
	GString     *plain
){
	cmark_iter *iter;
	cmark_event_type ev;
	cmark_node *first;
	gboolean single_paragraph;
	Md md;

	first = cmark_node_first_child(doc);
	single_paragraph = (inline_ok && first != NULL && cmark_node_next(first) == NULL &&
	                    cmark_node_get_type(first) == CMARK_NODE_PARAGRAPH);

	memset(&md, 0, sizeof md);
	md.names = names;
	md.mentions = mentions;
	md.markdown_strike = markdown_strike;
	md.html = html;
	md.plain = (plain != NULL) ? plain : g_string_new(NULL);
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
	if (plain == NULL)
		g_string_free(md.plain, TRUE);
	return md.formatted;
}

/*
 * render_cmark:
 *
 * @text (valid UTF-8) through cmark into @html.  With @inline, a lone
 * paragraph is written without its <p> (a message of one line, a table
 * cell).  Returns whether anything beyond text and line breaks was
 * written; @plain (optional) gets the text as plain text.
 */
static gboolean
render_cmark(
	const gchar *text,
	GHashTable  *names,
	GPtrArray   *mentions,
	gboolean     inline_ok,
	GString     *html,
	GString     *plain
){
	cmark_node *doc;
	gboolean formatted;

	doc = cmark_parse_document(text, strlen(text), CMARK_OPT_DEFAULT | CMARK_OPT_VALIDATE_UTF8);
	cmark_consolidate_text_nodes(doc);
	formatted = lattice_markup_walk_tree(doc, names, mentions, inline_ok, TRUE, html, plain);
	cmark_node_free(doc);
	return formatted;
}

/* ── GFM pipe tables ─────────────────────────────────────────────────── */

#define TABLE_MAX_COLUMNS  (64)

/*
 * split_row:
 *
 * The cells of one table line: outer whitespace and one leading and one
 * trailing pipe dropped, split at every pipe not escaped with a
 * backslash ("\|" stays in the cell as "|", as GitHub has it), each cell
 * trimmed.  Returns NULL past TABLE_MAX_COLUMNS cells.
 */
static GPtrArray *
split_row(
	const gchar *line,
	gsize        len
){
	g_autofree gchar *copy = g_strndup(line, len);
	GPtrArray *cells = g_ptr_array_new_with_free_func(g_free);
	GString *cell = g_string_new(NULL);
	gchar *p;
	gchar *end;

	g_strstrip(copy);
	p = copy;
	end = copy + strlen(copy);
	if (*p == '|')
		p++;
	if (end > p && end[-1] == '|' && !(end - 1 > p && end[-2] == '\\'))
		end--;
	for (; p < end; p++)
	{
		if (*p == '\\' && p + 1 < end && p[1] == '|')
		{
			g_string_append_c(cell, '|');
			p++;
			continue;
		}
		if (*p == '|')
		{
			g_ptr_array_add(cells, g_strstrip(g_string_free(cell, FALSE)));
			cell = g_string_new(NULL);
			continue;
		}
		g_string_append_c(cell, *p);
	}
	g_ptr_array_add(cells, g_strstrip(g_string_free(cell, FALSE)));
	if (cells->len > TABLE_MAX_COLUMNS)
	{
		g_ptr_array_unref(cells);
		return NULL;
	}
	return cells;
}

/* A delimiter row: cells of "-" (three or fewer are fine) with optional ":" at either end. */
static gboolean
is_delimiter_row(
	const gchar *line,
	gsize        len,
	guint        columns
){
	g_autoptr(GPtrArray) cells = NULL;
	guint i;

	if (memchr(line, '|', len) == NULL && columns > 1)
		return FALSE;
	if (memchr(line, '-', len) == NULL)
		return FALSE;
	cells = split_row(line, len);
	if (cells == NULL || cells->len != columns)
		return FALSE;
	for (i = 0; i < cells->len; i++)
	{
		const gchar *c = g_ptr_array_index(cells, i);
		gsize n = strlen(c);
		gsize k;

		if (n > 0 && c[0] == ':')
		{
			c++;
			n--;
		}
		if (n > 0 && c[n - 1] == ':')
			n--;
		if (n == 0)
			return FALSE;
		for (k = 0; k < n; k++)
			if (c[k] != '-')
				return FALSE;
	}
	return TRUE;
}

/* Leading spaces of a line (a tab counts four). */
static guint
line_indent(
	const gchar *line,
	gsize        len
){
	guint n = 0;
	gsize i;

	for (i = 0; i < len && (line[i] == ' ' || line[i] == '\t'); i++)
		n += (line[i] == '\t') ? 4 : 1;
	return n;
}

/* A fence opener or closer: three or more ` or ~ after at most three spaces. */
static gchar
fence_char(
	const gchar *line,
	gsize        len
){
	gsize i = 0;

	while (i < len && i < 3 && line[i] == ' ')
		i++;
	if (i + 3 <= len && (line[i] == '`' || line[i] == '~') && line[i + 1] == line[i] && line[i + 2] == line[i])
		return line[i];
	return '\0';
}

static gboolean
line_is_blank(
	const gchar *line,
	gsize        len
){
	gsize i;

	for (i = 0; i < len; i++)
		if (!g_ascii_isspace(line[i]))
			return FALSE;
	return TRUE;
}

/* One cell, rendered inline (bold, code, links, pills), or as escaped text. */
static void
render_cell(
	GString     *html,
	const gchar *cell,
	GHashTable  *names,
	GPtrArray   *mentions
){
	cmark_node *doc;
	cmark_node *first;
	gboolean is_inline;

	if (*cell == '\0')
		return;
	/* a cell is inline only: one that cmark reads as a block ("1.", "# x") is text */
	doc = cmark_parse_document(cell, strlen(cell), CMARK_OPT_DEFAULT | CMARK_OPT_VALIDATE_UTF8);
	first = cmark_node_first_child(doc);
	is_inline = (first != NULL && cmark_node_next(first) == NULL &&
	             cmark_node_get_type(first) == CMARK_NODE_PARAGRAPH);
	cmark_node_free(doc);
	if (is_inline)
		render_cmark(cell, names, mentions, TRUE, html, NULL);
	else
	{
		g_autofree gchar *escaped = g_markup_escape_text(cell, -1);

		g_string_append(html, escaped);
	}
}

/* The rows [@first, @last) of @lines as a <table>: the first row is the header. */
static void
render_table(
	GString     *html,
	gchar      **lines,
	guint        first,
	guint        last,
	guint        columns,
	GHashTable  *names,
	GPtrArray   *mentions
){
	guint r;
	guint c;

	g_string_append(html, "<table><thead><tr>");
	{
		g_autoptr(GPtrArray) head = split_row(lines[first], strlen(lines[first]));

		for (c = 0; c < columns; c++)
		{
			g_string_append(html, "<th>");
			render_cell(html, g_ptr_array_index(head, c), names, mentions);
			g_string_append(html, "</th>");
		}
	}
	g_string_append(html, "</tr></thead>");
	if (last > first + 2)
		g_string_append(html, "<tbody>");
	for (r = first + 2; r < last; r++)
	{
		g_autoptr(GPtrArray) row = split_row(lines[r], strlen(lines[r]));

		g_string_append(html, "<tr>");
		/* GitHub's rule: missing cells are empty, extra cells are dropped */
		for (c = 0; c < columns; c++)
		{
			g_string_append(html, "<td>");
			if (row != NULL && c < row->len)
				render_cell(html, g_ptr_array_index(row, c), names, mentions);
			g_string_append(html, "</td>");
		}
		g_string_append(html, "</tr>");
	}
	if (last > first + 2)
		g_string_append(html, "</tbody>");
	g_string_append(html, "</table>");
}

/*
 * render_with_tables:
 *
 * cmark has no tables (they are GitHub's extension), so they are found
 * here first: a line with cells, then a delimiter row with as many
 * ("| --- | :-: |"), then rows until a blank line or a line without a
 * pipe.  Lines in a fenced or indented code block are never a table.
 * The text between tables goes through cmark as before.  Returns FALSE,
 * writing nothing, when @text has no table.
 */
static gboolean
render_with_tables(
	const gchar *text,
	GHashTable  *names,
	GPtrArray   *mentions,
	GString     *html
){
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint n = g_strv_length(lines);
	GString *pending = g_string_new(NULL);
	gboolean found = FALSE;
	gchar fence = '\0';
	guint i = 0;

	while (i < n)
	{
		gsize len = strlen(lines[i]);
		g_autoptr(GPtrArray) head = NULL;
		guint end;

		/* fenced code: inside it nothing is a table */
		if (fence != '\0')
		{
			if (fence_char(lines[i], len) == fence)
				fence = '\0';
		}
		else if ((fence = fence_char(lines[i], len)) != '\0')
			;
		else if (i + 1 < n && line_indent(lines[i], len) < 4 && memchr(lines[i], '|', len) != NULL &&
		         (head = split_row(lines[i], len)) != NULL &&
		         is_delimiter_row(lines[i + 1], strlen(lines[i + 1]), head->len))
		{
			/* the text before it, then the table */
			if (pending->len > 0)
			{
				render_cmark(pending->str, names, mentions, FALSE, html, NULL);
				g_string_truncate(pending, 0);
			}
			for (end = i + 2; end < n; end++)
			{
				gsize l = strlen(lines[end]);

				if (line_is_blank(lines[end], l) || memchr(lines[end], '|', l) == NULL)
					break;
			}
			render_table(html, lines, i, end, head->len, names, mentions);
			found = TRUE;
			i = end;
			continue;
		}
		g_string_append(pending, lines[i]);
		g_string_append_c(pending, '\n');
		i++;
	}
	if (found && pending->len > 0 && !line_is_blank(pending->str, pending->len))
		render_cmark(pending->str, names, mentions, FALSE, html, NULL);
	g_string_free(pending, TRUE);
	if (!found)
		g_string_truncate(html, 0);
	return found;
}

/* The Markdown writer: tables first (cmark has none), else cmark. */
static gboolean
write_markdown(
	const gchar *text,
	GHashTable  *names,
	GPtrArray   *mentions,
	GString     *html,
	GString     *plain
){
	/* a table is always formatting; its rows' mentions are found in order */
	if (render_with_tables(text, names, mentions, html))
		return TRUE;
	return render_cmark(text, names, mentions, TRUE, html, plain);
}

/**
 * lattice_markup_render: (skip)
 * @text: (nullable): what the user typed in the composer
 * @writer: the syntax's renderer
 * @names: (nullable): user id -> display name, for pills
 * @mentions: (nullable): user ids linked are appended here
 * @body: (out) (optional): the plain body (the text as typed, invalid
 *   UTF-8 repaired)
 * @formatted_body: (out) (optional) (nullable): the HTML, or %NULL
 *
 * What every composer syntax shares around its @writer: invalid UTF-8
 * is repaired, text over %LATTICE_MARKDOWN_MAX_INPUT goes out unrendered,
 * and text that reads back exactly as typed with nothing but text and
 * line breaks stays plain (no formatted_body).
 *
 * Returns: %TRUE if there is a @formatted_body
 */
gboolean
lattice_markup_render(
	const gchar          *text,
	LatticeMarkupWriter   writer,
	GHashTable           *names,
	GPtrArray            *mentions,
	gchar               **body,
	gchar               **formatted_body
){
	g_autofree gchar *valid = NULL;
	g_autofree gchar *trimmed = NULL;
	GString *html;
	GString *plain;
	gboolean formatted;
	gboolean result;

	if (body != NULL)
		*body = NULL;
	if (formatted_body != NULL)
		*formatted_body = NULL;
	valid = g_utf8_make_valid((text != NULL) ? text : "", -1);
	if (body != NULL)
		*body = g_strdup(valid);
	if (strlen(valid) > LATTICE_MARKDOWN_MAX_INPUT)
		return FALSE;

	html = g_string_new(NULL);
	plain = g_string_new(NULL);
	formatted = writer(valid, names, mentions, html, plain);

	/*
	 * Plain text stays plain: nothing but text and soft line breaks, and
	 * the text reads back exactly as typed (an escaped "1\." reads back
	 * differently, so it is sent formatted).  Typed HTML alone reads back
	 * as typed and goes out as a plain body, which no client interprets.
	 */
	trimmed = g_strstrip(g_strdup(valid));
	if (!formatted && strcmp(plain->str, trimmed) == 0)
		result = FALSE;
	else
		result = TRUE;
	if (result && formatted_body != NULL)
		*formatted_body = g_strdup(html->str);
	g_string_free(html, TRUE);
	g_string_free(plain, TRUE);
	return result;
}

static gboolean
render_full(
	const gchar  *markdown,
	GHashTable   *names,
	GPtrArray    *mentions,
	gchar       **body,
	gchar       **formatted_body
){
	return lattice_markup_render(markdown, write_markdown, names, mentions, body, formatted_body);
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
