/* lattice-org.c - composer org markup to Matrix formatted_body
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the user typed is read as a chat-sized subset of org-mode and
 * built into a cmark node tree, which lattice-markdown.c's walk writes
 * out as the Matrix HTML subset.  Sharing the walk means org gets the
 * same guarantees Markdown has: typed HTML is text, `@user:server` and
 * `#alias:server` become matrix.to links (pills when the room knows the
 * user), links keep only the schemes the inbound sanitizer allows and
 * images only `mxc://` sources, and text with no formatting is sent as
 * plain text.
 *
 * Blocks (line based):
 *
 *   * Heading .. ****** Heading       <h1> .. <h6> (column 0, 1-6 stars)
 *   - item / + item / 1. item / 1)   lists, nested by indentation
 *   #+begin_src LANG .. #+end_src     code block (language class)
 *   #+begin_example .. #+end_example  code block
 *   #+begin_quote .. #+end_quote      block quote (blocks inside)
 *   : fixed width                     code block
 *   -----                             <hr> (five or more dashes)
 *   | a | b |  /  |---+---|           table (rows above the first rule
 *                                     are the header)
 *   anything else                     paragraph; lines are joined with
 *                                     line breaks, as chat expects
 *
 * Inline, with org's border rules (a marker opens after the start of
 * the text, whitespace or one of -('"{ and before a non-space; it
 * closes after a non-space and before the end, whitespace or one of
 * -.,;:!?')}"[\ ; the span crosses at most one line break):
 *
 *   *bold*  /italic/  _underline_  +strike+  =verbatim=  ~code~
 *   [[target][description]]  [[target]]  [[mxc://server/id]] (image)
 *   \\ at the end of a line            hard line break
 *
 * One deliberate difference from Emacs: /italic/ may not contain a
 * slash, so a path such as /usr/local/bin/ stays text.
 *
 * Every scan is bounded: nesting by LATTICE_ORG_MAX_DEPTH (blocks) and
 * ORG_MAX_INLINE_DEPTH (emphasis), link targets by ORG_MAX_LINK, and
 * each closer search is cached so a long line full of markers stays
 * linear.
 */

#include "lattice.h"
#include "lattice-markdown-private.h"

#include <cmark.h>
#include <string.h>

#define ORG_MAX_INLINE_DEPTH  (16)
#define ORG_MAX_COLUMNS       (64)
#define ORG_MAX_LINK          (2048)
#define ORG_MARKERS           "*/_+=~"
#define ORG_N_MARKERS         (6)

/* ── small helpers ───────────────────────────────────────────────────── */

static gboolean
is_blank(
	const gchar *line
){
	const gchar *p;

	for (p = line; *p != '\0'; p++)
		if (!g_ascii_isspace(*p))
			return FALSE;
	return TRUE;
}

/* Leading spaces and tabs of a line, in characters. */
static guint
indent_of(
	const gchar *line
){
	guint n;

	n = 0;
	while (line[n] == ' ' || line[n] == '\t')
		n++;
	return n;
}

/* The line after its indentation. */
static const gchar *
skip_indent(
	const gchar *line
){
	return line + indent_of(line);
}

/* @line with at most @n leading spaces or tabs removed. */
static const gchar *
strip_prefix(
	const gchar *line,
	guint        n
){
	guint i;

	for (i = 0; i < n && (line[i] == ' ' || line[i] == '\t'); i++)
		;
	return line + i;
}

/* A text node for @len bytes of @text; nothing for an empty run. */
static void
append_text(
	cmark_node  *parent,
	const gchar *text,
	gsize        len
){
	g_autofree gchar *copy = NULL;
	cmark_node *node;

	if (len == 0)
		return;
	copy = g_strndup(text, len);
	node = cmark_node_new(CMARK_NODE_TEXT);
	cmark_node_set_literal(node, copy);
	cmark_node_append_child(parent, node);
}

/* ── inline ──────────────────────────────────────────────────────────── */

/*
 * InlineScan:
 *
 * The state of one inline pass over @text.  The closer searches are
 * cached per marker: whether position j is a valid closer depends on j
 * alone, so the first valid closer at or after a position is reused
 * until the scan passes it.  The newline and slash positions only move
 * forward for the same reason.
 */
typedef struct
{
	const gchar *text;
	gsize        len;
	guint        depth;
	gsize        closer_from[ORG_N_MARKERS]; /* where the cached search started */
	gsize        closer_at[ORG_N_MARKERS];   /* what it found (len: none) */
	gboolean     closer_valid[ORG_N_MARKERS];
	gsize        slash_from;                 /* the next '/' at or after slash_from */
	gsize        slash_at;
	gboolean     slash_valid;
	gsize        newline_first;              /* the first '\n' at or after the cached start */
	gsize        newline_second;             /* and the one after it (len: none) */
	gboolean     newline_valid;
} InlineScan;

static void parse_inline(cmark_node *parent, const gchar *text, gsize len, guint depth);

static gboolean
is_pre(
	gchar c
){
	return g_ascii_isspace(c) || c == '-' || c == '(' || c == '\'' || c == '"' || c == '{';
}

static gboolean
is_post(
	gchar c
){
	return g_ascii_isspace(c) || strchr("-.,;:!?')}\"[\\", c) != NULL;
}

/* Whether @j (holding the marker) is a valid closing position. */
static gboolean
closes_at(
	InlineScan *s,
	gsize       j
){
	if (g_ascii_isspace(s->text[j - 1]))
		return FALSE;
	return j + 1 == s->len || is_post(s->text[j + 1]);
}

/* The first valid closer for marker @m (index @k) at or after @from, or len. */
static gsize
find_closer(
	InlineScan *s,
	guint       k,
	gchar       m,
	gsize       from
){
	gsize j;

	if (s->closer_valid[k] && s->closer_from[k] <= from && s->closer_at[k] >= from)
		return s->closer_at[k];
	for (j = from; j < s->len; j++)
		if (s->text[j] == m && closes_at(s, j))
			break;
	s->closer_valid[k] = TRUE;
	s->closer_from[k] = from;
	s->closer_at[k] = j;
	return j;
}

/* The first '/' at or after @from, or len. */
static gsize
find_slash(
	InlineScan *s,
	gsize       from
){
	const gchar *p;

	if (s->slash_valid && s->slash_from <= from && s->slash_at >= from)
		return s->slash_at;
	p = memchr(s->text + from, '/', s->len - from);
	s->slash_valid = TRUE;
	s->slash_from = from;
	s->slash_at = (p != NULL) ? (gsize)(p - s->text) : s->len;
	return s->slash_at;
}

/*
 * The second '\n' at or after @from (a span may hold one), or len.  The
 * pair found stays the answer for every later @from up to the first of
 * them, so the scans add up to about two passes over the text.
 */
static gsize
find_second_newline(
	InlineScan *s,
	gsize       from
){
	const gchar *first;
	const gchar *second;

	if (s->newline_valid && from <= s->newline_first)
		return s->newline_second;
	second = NULL;
	first = memchr(s->text + from, '\n', s->len - from);
	if (first != NULL)
		second = memchr(first + 1, '\n', s->len - (gsize)(first + 1 - s->text));
	s->newline_valid = TRUE;
	s->newline_first = (first != NULL) ? (gsize)(first - s->text) : s->len;
	s->newline_second = (second != NULL) ? (gsize)(second - s->text) : s->len;
	return s->newline_second;
}

/*
 * try_emphasis:
 *
 * At a marker: when it opens a span with a valid closer, the span's
 * node (not yet in the tree) is stored in @out and the bytes consumed
 * are returned, else 0.
 */
static gsize
try_emphasis(
	InlineScan  *s,
	cmark_node **out,
	gsize        i
){
	const gchar *text;
	gchar m;
	guint k;
	gsize j;
	cmark_node *node;

	text = s->text;
	m = text[i];
	k = (guint)(strchr(ORG_MARKERS, m) - ORG_MARKERS);

	/* opens: after the start, whitespace or -('"{; before a non-space */
	if (i > 0 && !is_pre(text[i - 1]))
		return 0;
	if (i + 1 >= s->len || g_ascii_isspace(text[i + 1]))
		return 0;

	/* closes: the first valid closer, the content at least one byte */
	j = find_closer(s, k, m, i + 2);
	if (j >= s->len)
		return 0;
	/* at most one line break inside */
	if (find_second_newline(s, i + 1) < j)
		return 0;
	/* /italic/ holds no slash: a path is not emphasis */
	if (m == '/' && find_slash(s, i + 1) < j)
		return 0;

	switch (m)
	{
	case '=':
	case '~':
	{
		g_autofree gchar *code = g_strndup(text + i + 1, j - i - 1);

		node = cmark_node_new(CMARK_NODE_CODE);
		cmark_node_set_literal(node, code);
		*out = node;
		return j + 1 - i;
	}
	case '*':
		node = cmark_node_new(CMARK_NODE_STRONG);
		break;
	case '/':
		node = cmark_node_new(CMARK_NODE_EMPH);
		break;
	case '_':
		node = cmark_node_new(CMARK_NODE_CUSTOM_INLINE);
		cmark_node_set_on_enter(node, LATTICE_MARKUP_UNDERLINE);
		break;
	default: /* '+' */
		node = cmark_node_new(CMARK_NODE_CUSTOM_INLINE);
		cmark_node_set_on_enter(node, LATTICE_MARKUP_STRIKE);
		break;
	}
	parse_inline(node, text + i + 1, j - i - 1, s->depth + 1);
	*out = node;
	return j + 1 - i;
}

/* mxc://server/id: an inline image when it is a link with no description. */
static gboolean
looks_like_mxc(
	const gchar *target
){
	return g_str_has_prefix(target, "mxc://");
}

/*
 * try_link:
 *
 * At "[[": [[target][description]] or [[target]].  The target holds no
 * brackets or line break, the description no line break; both end
 * within ORG_MAX_LINK bytes.  The node (not yet in the tree) goes to
 * @out.  Returns the bytes consumed, or 0.
 */
static gsize
try_link(
	InlineScan  *s,
	cmark_node **out,
	gsize        i
){
	const gchar *text;
	gsize limit;
	gsize t;
	gsize d;
	gsize consumed;
	gboolean has_desc;
	g_autofree gchar *target = NULL;
	cmark_node *node;

	text = s->text;
	limit = MIN(s->len, i + ORG_MAX_LINK);
	for (t = i + 2; t < limit && text[t] != ']'; t++)
		if (text[t] == '[' || text[t] == '\n')
			return 0;
	if (t >= limit || t == i + 2 || t + 1 >= s->len)
		return 0;

	d = 0;
	if (text[t + 1] == ']')
	{
		has_desc = FALSE;
		consumed = t + 2 - i;
	}
	else if (text[t + 1] == '[')
	{
		has_desc = TRUE;
		for (d = t + 2; d + 1 < limit; d++)
		{
			if (text[d] == '\n')
				return 0;
			if (text[d] == ']' && text[d + 1] == ']')
				break;
		}
		if (d + 1 >= limit || d == t + 2)
			return 0;
		consumed = d + 2 - i;
	}
	else
		return 0;

	target = g_strstrip(g_strndup(text + i + 2, t - i - 2));
	if (*target == '\0')
		return 0;

	if (!has_desc && looks_like_mxc(target))
	{
		/*
		 * An image; the walk keeps it only for a well-formed mxc://.
		 * The target is its alt text, so a malformed one is still
		 * shown as what was typed.
		 */
		node = cmark_node_new(CMARK_NODE_IMAGE);
		cmark_node_set_url(node, target);
		append_text(node, target, strlen(target));
		*out = node;
		return consumed;
	}

	node = cmark_node_new(CMARK_NODE_LINK);
	cmark_node_set_url(node, target);
	if (has_desc)
		parse_inline(node, text + t + 2, d - t - 2, s->depth + 1);
	else
		append_text(node, target, strlen(target));
	*out = node;
	return consumed;
}

/*
 * parse_inline:
 *
 * @len bytes of @text as inline org, appended to @parent: text runs,
 * line breaks, emphasis, code and links.  Past ORG_MAX_INLINE_DEPTH
 * nested spans the rest is text.
 */
static void
parse_inline(
	cmark_node  *parent,
	const gchar *text,
	gsize        len,
	guint        depth
){
	InlineScan s;
	gsize i;
	gsize flushed;

	memset(&s, 0, sizeof s);
	s.text = text;
	s.len = len;
	s.depth = depth;

	i = 0;
	flushed = 0;
	while (i < len)
	{
		gchar c;
		gsize n;

		c = text[i];
		n = 0;

		/* "\\" ending a line: a hard break */
		if (c == '\\' && i + 2 < len && text[i + 1] == '\\' && text[i + 2] == '\n')
		{
			append_text(parent, text + flushed, i - flushed);
			cmark_node_append_child(parent, cmark_node_new(CMARK_NODE_LINEBREAK));
			i += 3;
			flushed = i;
			continue;
		}
		if (c == '\n')
		{
			append_text(parent, text + flushed, i - flushed);
			cmark_node_append_child(parent, cmark_node_new(CMARK_NODE_SOFTBREAK));
			i++;
			flushed = i;
			continue;
		}
		if (depth < ORG_MAX_INLINE_DEPTH)
		{
			cmark_node *span = NULL;

			if (c == '[' && i + 1 < len && text[i + 1] == '[')
				n = try_link(&s, &span, i);
			else if (c != '\0' && strchr(ORG_MARKERS, c) != NULL)
				n = try_emphasis(&s, &span, i);
			if (n > 0)
			{
				/* the run before it, then the span */
				append_text(parent, text + flushed, i - flushed);
				cmark_node_append_child(parent, span);
				i += n;
				flushed = i;
				continue;
			}
		}
		i++;
	}
	append_text(parent, text + flushed, len - flushed);
}

/* ── blocks ──────────────────────────────────────────────────────────── */

/*
 * heading_level:
 *
 * "* Title" .. "****** Title" at column 0: the level, and the title
 * (trimmed) in @title.  Seven or more stars, or a star with no space
 * after it (that is *bold*), is not a heading.
 */
static guint
heading_level(
	const gchar  *line,
	const gchar **title
){
	guint n;

	n = 0;
	while (line[n] == '*')
		n++;
	if (n == 0 || n > 6 || (line[n] != ' ' && line[n] != '\t'))
		return 0;
	if (is_blank(line + n))
		return 0;
	*title = line + n;
	return n;
}

/* "-----" (five or more dashes, nothing else). */
static gboolean
is_rule(
	const gchar *line
){
	const gchar *p;
	guint n;

	p = skip_indent(line);
	n = 0;
	while (p[n] == '-')
		n++;
	return n >= 5 && is_blank(p + n);
}

/* ": text" or a lone ":": a fixed-width line; @content is the text. */
static gboolean
is_fixed(
	const gchar  *line,
	const gchar **content
){
	const gchar *p;

	p = skip_indent(line);
	if (p[0] != ':')
		return FALSE;
	if (p[1] == '\0')
	{
		*content = p + 1;
		return TRUE;
	}
	if (p[1] != ' ')
		return FALSE;
	*content = p + 2;
	return TRUE;
}

static gboolean
is_table_line(
	const gchar *line
){
	return *skip_indent(line) == '|';
}

/*
 * begin_block:
 *
 * "#+begin_NAME ARGS" (any case): the name, lowercased, and the
 * arguments, trimmed.
 */
static gboolean
begin_block(
	const gchar  *line,
	gchar       **name,
	gchar       **args
){
	const gchar *p;
	gsize n;

	p = skip_indent(line);
	if (g_ascii_strncasecmp(p, "#+begin_", 8) != 0)
		return FALSE;
	p += 8;
	n = 0;
	while (g_ascii_isalnum(p[n]) || p[n] == '_' || p[n] == '-')
		n++;
	if (n == 0 || (p[n] != '\0' && !g_ascii_isspace(p[n])))
		return FALSE;
	*name = g_ascii_strdown(p, (gssize)n);
	*args = g_strstrip(g_strdup(p + n));
	return TRUE;
}

/* "#+end_NAME" (any case) and nothing else. */
static gboolean
is_end_of(
	const gchar *line,
	const gchar *name
){
	const gchar *p;
	gsize n;

	p = skip_indent(line);
	if (g_ascii_strncasecmp(p, "#+end_", 6) != 0)
		return FALSE;
	p += 6;
	n = strlen(name);
	if (g_ascii_strncasecmp(p, name, n) != 0)
		return FALSE;
	return is_blank(p + n);
}

/* Whether a #+begin_ block of this name is one lattice renders. */
static gboolean
known_block(
	const gchar *name
){
	return strcmp(name, "src") == 0 || strcmp(name, "example") == 0 || strcmp(name, "quote") == 0;
}

/*
 * list_marker:
 *
 * "- x", "+ x", "1. x" or "1) x" (a lone marker too): the indentation,
 * whether it is ordered and its number, the column its content starts
 * at, and the content.  "*" bullets are not read: at column 0 they are
 * headings, and in chat an indented star is rarer than a typo.
 */
static gboolean
list_marker(
	const gchar  *line,
	guint        *indent,
	gboolean     *ordered,
	gint         *start,
	guint        *content_col,
	const gchar **content
){
	const gchar *p;
	guint ind;
	guint m;

	ind = indent_of(line);
	p = line + ind;
	if (p[0] == '-' || p[0] == '+')
	{
		m = 1;
		*ordered = FALSE;
		*start = 1;
	}
	else
	{
		m = 0;
		while (g_ascii_isdigit(p[m]) && m < 9)
			m++;
		if (m == 0 || (p[m] != '.' && p[m] != ')'))
			return FALSE;
		*ordered = TRUE;
		*start = (gint)g_ascii_strtoll(p, NULL, 10);
		m++;
	}
	if (p[m] != '\0' && p[m] != ' ' && p[m] != '\t')
		return FALSE;
	*indent = ind;
	*content_col = ind + m + 1;
	*content = (p[m] == '\0') ? p + m : skip_indent(p + m);
	return TRUE;
}

/* Whether @line starts a block other than a paragraph. */
static gboolean
starts_block(
	const gchar *line
){
	const gchar *dummy;
	g_autofree gchar *name = NULL;
	g_autofree gchar *args = NULL;
	guint u;
	gboolean b;
	gint st;

	if (heading_level(line, &dummy) > 0 || is_rule(line) || is_fixed(line, &dummy) || is_table_line(line))
		return TRUE;
	if (list_marker(line, &u, &b, &st, &u, &dummy))
		return TRUE;
	if (begin_block(line, &name, &args) && known_block(name))
		return TRUE;
	return FALSE;
}

static void parse_blocks(cmark_node *parent, gchar **lines, guint from, guint to, guint depth);

/* A paragraph of lines [@from, @to): each trimmed, joined by line breaks. */
static void
add_paragraph(
	cmark_node  *parent,
	gchar      **lines,
	guint        from,
	guint        to
){
	GString *joined;
	cmark_node *para;
	guint i;

	joined = g_string_new(NULL);
	for (i = from; i < to; i++)
	{
		g_autofree gchar *line = g_strstrip(g_strdup(lines[i]));

		if (i > from)
			g_string_append_c(joined, '\n');
		g_string_append(joined, line);
	}
	para = cmark_node_new(CMARK_NODE_PARAGRAPH);
	cmark_node_append_child(parent, para);
	parse_inline(para, joined->str, joined->len, 0);
	g_string_free(joined, TRUE);
}

/*
 * add_code:
 *
 * Lines [@from, @to) of a #+begin_src or #+begin_example block as a
 * code block: their common indentation removed and org's comma escape
 * (",*" and ",#+" at the start of a line) undone.
 */
static void
add_code(
	cmark_node   *parent,
	gchar       **lines,
	guint         from,
	guint         to,
	const gchar  *lang
){
	GString *code;
	cmark_node *node;
	guint common;
	guint i;

	common = G_MAXUINT;
	for (i = from; i < to; i++)
		if (!is_blank(lines[i]))
			common = MIN(common, indent_of(lines[i]));
	if (common == G_MAXUINT)
		common = 0;

	code = g_string_new(NULL);
	for (i = from; i < to; i++)
	{
		const gchar *l = strip_prefix(lines[i], common);

		if (l[0] == ',' && (l[1] == '*' || (l[1] == '#' && l[2] == '+')))
			l++;
		g_string_append(code, l);
		g_string_append_c(code, '\n');
	}
	node = cmark_node_new(CMARK_NODE_CODE_BLOCK);
	cmark_node_set_literal(node, code->str);
	if (lang != NULL && *lang != '\0')
		cmark_node_set_fence_info(node, lang);
	cmark_node_append_child(parent, node);
	g_string_free(code, TRUE);
}

/*
 * split_cells:
 *
 * One table row: the leading pipe and a trailing one dropped, split at
 * every pipe, each cell trimmed, at most ORG_MAX_COLUMNS kept.
 */
static GPtrArray *
split_cells(
	const gchar *line
){
	g_autofree gchar *copy = g_strstrip(g_strdup(line));
	g_auto(GStrv) parts = NULL;
	GPtrArray *cells;
	gchar *p;
	gsize n;
	guint i;

	p = copy + 1;
	n = strlen(p);
	if (n > 0 && p[n - 1] == '|')
		p[n - 1] = '\0';
	parts = g_strsplit(p, "|", ORG_MAX_COLUMNS + 1);
	cells = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; parts[i] != NULL && i < ORG_MAX_COLUMNS; i++)
		g_ptr_array_add(cells, g_strstrip(g_strdup(parts[i])));
	return cells;
}

/* A custom block carrying one of the walk's table tags. */
static cmark_node *
table_node(
	cmark_node  *parent,
	const gchar *tag
){
	cmark_node *node;

	node = cmark_node_new(CMARK_NODE_CUSTOM_BLOCK);
	cmark_node_set_on_enter(node, tag);
	cmark_node_append_child(parent, node);
	return node;
}

/* One row of @columns cells, @cell_tag each ("<th>" or "<td>"); missing cells are empty. */
static void
add_row(
	cmark_node  *section,
	GPtrArray   *cells,
	guint        columns,
	const gchar *cell_tag
){
	cmark_node *tr;
	guint c;

	tr = table_node(section, "<tr>");
	for (c = 0; c < columns; c++)
	{
		cmark_node *cell = table_node(tr, cell_tag);

		if (c < cells->len && *(const gchar *)g_ptr_array_index(cells, c) != '\0')
		{
			const gchar *text = g_ptr_array_index(cells, c);
			cmark_node *para = cmark_node_new(CMARK_NODE_PARAGRAPH);

			cmark_node_append_child(cell, para);
			parse_inline(para, text, strlen(text), 0);
		}
	}
}

/*
 * add_table:
 *
 * Table lines [@from, @to).  Rule lines ("|---+---|") are not rows.
 * As in org, the rows above the first rule (when there are any) are the
 * header.  The table is as wide as its widest row; shorter rows get
 * empty cells.  A "table" of rules alone is a paragraph.
 */
static void
add_table(
	cmark_node  *parent,
	gchar      **lines,
	guint        from,
	guint        to
){
	g_autoptr(GPtrArray) rows = NULL;
	cmark_node *table;
	cmark_node *section;
	guint header_rows;
	guint columns;
	gboolean seen_rule;
	guint i;

	/* the rows, and how many come before the first rule */
	rows = g_ptr_array_new_with_free_func((GDestroyNotify)g_ptr_array_unref);
	header_rows = 0;
	seen_rule = FALSE;
	columns = 0;
	for (i = from; i < to; i++)
	{
		const gchar *p = skip_indent(lines[i]);
		GPtrArray *cells;

		if (p[1] == '-')
		{
			if (!seen_rule)
				header_rows = rows->len;
			seen_rule = TRUE;
			continue;
		}
		cells = split_cells(lines[i]);
		columns = MAX(columns, cells->len);
		g_ptr_array_add(rows, cells);
	}
	if (rows->len == 0 || columns == 0)
	{
		add_paragraph(parent, lines, from, to);
		return;
	}

	table = table_node(parent, "<table>");
	if (header_rows > 0)
	{
		section = table_node(table, "<thead>");
		for (i = 0; i < header_rows; i++)
			add_row(section, g_ptr_array_index(rows, i), columns, "<th>");
	}
	if (rows->len > header_rows)
	{
		section = table_node(table, "<tbody>");
		for (i = header_rows; i < rows->len; i++)
			add_row(section, g_ptr_array_index(rows, i), columns, "<td>");
	}
}

/*
 * add_list:
 *
 * The list starting at @from: items with the same indentation and kind
 * (bullet or numbered), each holding its first line's content and the
 * lines indented past its marker (blank lines included when more of the
 * item follows), parsed as blocks one level deeper.  Blank lines between
 * items keep the list going and the list tight; a blank line inside an
 * item makes the list loose (its paragraphs get <p>, so they do not run
 * together).  Returns the first line after the list.
 */
static guint
add_list(
	cmark_node  *parent,
	gchar      **lines,
	guint        from,
	guint        to,
	guint        depth
){
	cmark_node *list;
	const gchar *content;
	guint indent;
	guint content_col;
	gboolean ordered;
	gint start;
	guint i;

	list_marker(lines[from], &indent, &ordered, &start, &content_col, &content);
	list = cmark_node_new(CMARK_NODE_LIST);
	cmark_node_set_list_type(list, ordered ? CMARK_ORDERED_LIST : CMARK_BULLET_LIST);
	if (ordered)
		cmark_node_set_list_start(list, start);
	cmark_node_set_list_tight(list, 1);
	cmark_node_append_child(parent, list);

	i = from;
	while (i < to)
	{
		g_autoptr(GPtrArray) sub = NULL;
		cmark_node *item;
		guint ind;
		guint col;
		gboolean ord;
		gint st;
		guint j;
		guint k;

		if (!list_marker(lines[i], &ind, &ord, &st, &col, &content) || ind != indent || ord != ordered)
			break;

		/* the item's lines, relative to its content column */
		sub = g_ptr_array_new();
		g_ptr_array_add(sub, (gpointer)content);
		for (j = i + 1; j < to; j++)
		{
			if (is_blank(lines[j]))
			{
				for (k = j; k < to && is_blank(lines[k]); k++)
					;
				if (k < to && indent_of(lines[k]) > indent)
				{
					cmark_node_set_list_tight(list, 0);
					for (; j < k; j++)
						g_ptr_array_add(sub, (gpointer)"");
					j = k - 1;
					continue;
				}
				break;
			}
			if (indent_of(lines[j]) <= indent)
				break;
			g_ptr_array_add(sub, (gpointer)strip_prefix(lines[j], col));
		}
		g_ptr_array_add(sub, NULL);

		item = cmark_node_new(CMARK_NODE_ITEM);
		cmark_node_append_child(list, item);
		parse_blocks(item, (gchar **)sub->pdata, 0, sub->len - 1, depth + 1);
		i = j;

		/* blank lines, then another item of this list: it goes on */
		for (k = i; k < to && is_blank(lines[k]); k++)
			;
		if (k < to && list_marker(lines[k], &ind, &ord, &st, &col, &content) && ind == indent && ord == ordered)
			i = k;
		else
			break;
	}
	return i;
}

/*
 * parse_blocks:
 *
 * Lines [@from, @to) as org blocks appended to @parent.  Past
 * LATTICE_ORG_MAX_DEPTH levels of lists and quotes the lines are
 * paragraphs.
 */
static void
parse_blocks(
	cmark_node  *parent,
	gchar      **lines,
	guint        from,
	guint        to,
	guint        depth
){
	guint i;

	i = from;
	while (i < to)
	{
		const gchar *line;
		const gchar *rest;
		guint level;
		guint j;

		line = lines[i];
		if (is_blank(line))
		{
			i++;
			continue;
		}

		if (depth < LATTICE_ORG_MAX_DEPTH)
		{
			g_autofree gchar *name = NULL;
			g_autofree gchar *args = NULL;

			/* #+begin_src / _example / _quote, to its #+end_ or the end */
			if (begin_block(line, &name, &args) && known_block(name))
			{
				for (j = i + 1; j < to && !is_end_of(lines[j], name); j++)
					;
				if (strcmp(name, "quote") == 0)
				{
					cmark_node *quote = cmark_node_new(CMARK_NODE_BLOCK_QUOTE);

					cmark_node_append_child(parent, quote);
					parse_blocks(quote, lines, i + 1, j, depth + 1);
				}
				else
				{
					g_autofree gchar *lang = NULL;

					if (strcmp(name, "src") == 0)
					{
						gsize n = strcspn(args, " \t");

						lang = g_strndup(args, n);
					}
					add_code(parent, lines, i + 1, j, lang);
				}
				i = (j < to) ? j + 1 : to;
				continue;
			}

			/* * Heading */
			if ((level = heading_level(line, &rest)) > 0)
			{
				g_autofree gchar *title = g_strstrip(g_strdup(rest));
				cmark_node *heading = cmark_node_new(CMARK_NODE_HEADING);

				cmark_node_set_heading_level(heading, (gint)level);
				cmark_node_append_child(parent, heading);
				parse_inline(heading, title, strlen(title), 0);
				i++;
				continue;
			}

			/* ----- */
			if (is_rule(line))
			{
				cmark_node_append_child(parent, cmark_node_new(CMARK_NODE_THEMATIC_BREAK));
				i++;
				continue;
			}

			/* : fixed width, as many lines as there are */
			if (is_fixed(line, &rest))
			{
				GString *code = g_string_new(NULL);
				cmark_node *node;

				for (j = i; j < to && is_fixed(lines[j], &rest); j++)
				{
					g_string_append(code, rest);
					g_string_append_c(code, '\n');
				}
				node = cmark_node_new(CMARK_NODE_CODE_BLOCK);
				cmark_node_set_literal(node, code->str);
				cmark_node_append_child(parent, node);
				g_string_free(code, TRUE);
				i = j;
				continue;
			}

			/* | table | */
			if (is_table_line(line))
			{
				for (j = i; j < to && is_table_line(lines[j]); j++)
					;
				add_table(parent, lines, i, j);
				i = j;
				continue;
			}

			/* - list */
			{
				guint u;
				gboolean b;
				gint st;

				if (list_marker(line, &u, &b, &st, &u, &rest))
				{
					i = add_list(parent, lines, i, to, depth);
					continue;
				}
			}
		}

		/* a paragraph: up to a blank line or the next block */
		for (j = i + 1; j < to && !is_blank(lines[j]) &&
		                (depth >= LATTICE_ORG_MAX_DEPTH || !starts_block(lines[j])); j++)
			;
		add_paragraph(parent, lines, i, j);
		i = j;
	}
}

/* The org writer for lattice_markup_render(). */
static gboolean
write_org(
	const gchar *text,
	GHashTable  *names,
	GPtrArray   *mentions,
	GString     *html,
	GString     *plain
){
	g_auto(GStrv) lines = NULL;
	cmark_node *doc;
	gboolean formatted;
	guint n;
	guint i;

	/* CRLF and CR line ends read as LF */
	lines = g_strsplit(text, "\n", -1);
	n = g_strv_length(lines);
	for (i = 0; i < n; i++)
	{
		gsize len = strlen(lines[i]);

		if (len > 0 && lines[i][len - 1] == '\r')
			lines[i][len - 1] = '\0';
	}

	doc = cmark_node_new(CMARK_NODE_DOCUMENT);
	parse_blocks(doc, lines, 0, n, 0);
	formatted = lattice_markup_walk_tree(doc, names, mentions, TRUE, FALSE, html, plain);
	cmark_node_free(doc);
	return formatted;
}

/* ── LatticeComposerSyntax ───────────────────────────────────────────── */

static const GEnumValue composer_syntax_values[] = {
	{ LATTICE_COMPOSER_SYNTAX_MARKDOWN, "LATTICE_COMPOSER_SYNTAX_MARKDOWN", "markdown" },
	{ LATTICE_COMPOSER_SYNTAX_ORG, "LATTICE_COMPOSER_SYNTAX_ORG", "org" },
	{ 0, NULL, NULL }
};

/**
 * lattice_composer_syntax_get_type:
 *
 * Returns: the #GType of #LatticeComposerSyntax
 */
GType
lattice_composer_syntax_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
	{
		GType type = g_enum_register_static(g_intern_static_string("LatticeComposerSyntax"),
		                                    composer_syntax_values);

		g_once_init_leave(&id, type);
	}
	return (GType)id;
}

/**
 * lattice_composer_syntax_from_string:
 * @name: (nullable): a `composer.syntax` value ("markdown" or "org")
 *
 * Returns: the syntax @name names; Markdown for %NULL or anything else
 */
LatticeComposerSyntax
lattice_composer_syntax_from_string(
	const gchar *name
){
	if (name != NULL && g_ascii_strcasecmp(name, "org") == 0)
		return LATTICE_COMPOSER_SYNTAX_ORG;
	return LATTICE_COMPOSER_SYNTAX_MARKDOWN;
}

/**
 * lattice_composer_syntax_to_string:
 * @syntax: a #LatticeComposerSyntax
 *
 * Returns: (transfer none): its `composer.syntax` value ("markdown" or
 *   "org")
 */
const gchar *
lattice_composer_syntax_to_string(
	LatticeComposerSyntax syntax
){
	return (syntax == LATTICE_COMPOSER_SYNTAX_ORG) ? "org" : "markdown";
}

/* ── public API ──────────────────────────────────────────────────────── */

/**
 * lattice_org_render:
 * @org: what the user typed in the composer
 * @body: (out) (transfer full) (optional): the plain `body` to send
 *   (the text as typed, invalid UTF-8 repaired)
 * @formatted_body: (out) (transfer full) (optional) (nullable): the
 *   `formatted_body` (format %LATTICE_MARKDOWN_FORMAT), or %NULL when the
 *   text has no formatting
 *
 * Renders composer org markup into the Matrix HTML subset: *bold*,
 * /italic/, _underline_, +strike+, =verbatim= and ~code~, [[links]],
 * headings, lists, #+begin_src / _example / _quote blocks, fixed-width
 * lines, rules and tables.  Raw HTML in the input is escaped and sent
 * as text; `@user:server` and `#alias:server` become
 * `https://matrix.to/#/` links; links keep only the schemes the inbound
 * sanitizer allows and images only `mxc://` sources.  Text longer than
 * %LATTICE_MARKDOWN_MAX_INPUT is sent unrendered.
 *
 * Returns: %TRUE if there is a @formatted_body
 */
gboolean
lattice_org_render(
	const gchar  *org,
	gchar       **body,
	gchar       **formatted_body
){
	return lattice_markup_render(org, write_org, NULL, NULL, body, formatted_body);
}

/**
 * lattice_org_render_mentions:
 * @org: what the user typed in the composer
 * @names: (nullable) (element-type utf8 utf8): user id -> display name of
 *   the room's members
 * @body: (out) (transfer full) (optional): the plain `body`
 * @formatted_body: (out) (transfer full) (optional) (nullable): the
 *   `formatted_body`, or %NULL when the text has no formatting
 * @mentions: (out) (transfer full) (optional) (array zero-terminated=1):
 *   the user ids mentioned (for `m.mentions.user_ids`), in order, each
 *   once
 *
 * lattice_org_render() with pills: a `@user:server` the room knows is
 * linked with its display name as the text, and every user id that
 * became a link is listed in @mentions.  Ids inside code are not
 * mentions.
 *
 * Returns: %TRUE if there is a @formatted_body
 */
gboolean
lattice_org_render_mentions(
	const gchar  *org,
	GHashTable   *names,
	gchar       **body,
	gchar       **formatted_body,
	gchar      ***mentions
){
	GPtrArray *found;
	gboolean result;

	found = g_ptr_array_new_with_free_func(g_free);
	result = lattice_markup_render(org, write_org, names, found, body, formatted_body);
	if (mentions != NULL)
	{
		g_ptr_array_add(found, NULL);
		*mentions = (gchar **)g_ptr_array_steal(found, NULL);
	}
	g_ptr_array_unref(found);
	return result;
}

/**
 * lattice_org_to_html:
 * @org: what the user typed in the composer
 *
 * The `formatted_body` half of lattice_org_render().
 *
 * Returns: (transfer full) (nullable): the HTML, or %NULL when the text
 *   has no formatting
 */
gchar *
lattice_org_to_html(
	const gchar *org
){
	gchar *html;

	html = NULL;
	lattice_org_render(org, NULL, &html);
	return html;
}
