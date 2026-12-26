/* lattice-message-format.c - a message's text as plain text, Markdown or org; permalinks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * "Copy text as" (plain text, Markdown, org) and "Share" (a matrix.to
 * permalink).
 *
 * Markdown and org are written from a message's formatted_body *after*
 * the sanitizer (lattice_html_sanitize()): balanced HTML with only the
 * elements and attributes the Matrix specification recommends, a
 * reply's fallback already gone.  It is read into a small tree (a
 * tolerant tokenizer: no HTML library) and written out again:
 *
 *   element        Markdown                 org
 *   b, strong      **x**                    *x*
 *   i, em          *x*                      /x/
 *   u              x                        _x_
 *   del, s, strike ~~x~~                    +x+
 *   code           `x`                      ~x~ (=x= if it has a ~)
 *   pre            ```lang ... ```          #+begin_src lang ... #+end_src
 *   h1..h6         # .. ######              * .. ******
 *   blockquote     > lines                  #+begin_quote ... #+end_quote
 *   ul, ol, li     - x / 1. x (nested)      - x / 1. x (nested)
 *   a              [x](href), <href>        [[href][x]], [[href]]
 *   hr             ---                      -----
 *   table          | a | b | + | --- |      | a | b | + |---+---|
 *   sup, sub       x                        ^{x}, _{x}
 *   img (emote)    its shortcode            its shortcode
 *
 * The tree is as deep as the sanitizer lets HTML nest (it flattens
 * deeper nesting), and capped here again (MAX_DEPTH), so the walk's
 * recursion is bounded.  Only text comes out: nothing is run, fetched or
 * parsed by anyone else.
 */

#include "lattice.h"

#include <string.h>

#define MAX_DEPTH (64)

/* ── LatticeCopyFormat ───────────────────────────────────────────────── */

static const GEnumValue copy_format_values[] = {
	{ LATTICE_COPY_FORMAT_PLAIN, "LATTICE_COPY_FORMAT_PLAIN", "plain" },
	{ LATTICE_COPY_FORMAT_MARKDOWN, "LATTICE_COPY_FORMAT_MARKDOWN", "markdown" },
	{ LATTICE_COPY_FORMAT_ORG, "LATTICE_COPY_FORMAT_ORG", "org" },
	{ 0, NULL, NULL }
};

/**
 * lattice_copy_format_get_type:
 *
 * Returns: the #GType of #LatticeCopyFormat
 */
GType
lattice_copy_format_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCopyFormat"),
		                                              copy_format_values));
	return (GType)id;
}

/* ── the tree ────────────────────────────────────────────────────────── */

typedef struct _Node Node;

struct _Node
{
	gchar     *tag;       /* lower case; NULL for text */
	gchar     *text;      /* a text node's text (entities decoded) */
	gchar     *href;
	gchar     *klass;
	gchar     *alt;
	gint       start;     /* <ol start>, 1 by default */
	GPtrArray *children;  /* Node* */
	Node      *parent;
	guint      depth;
};

static void
node_free(
	gpointer data
){
	Node *n = data;

	g_free(n->tag);
	g_free(n->text);
	g_free(n->href);
	g_free(n->klass);
	g_free(n->alt);
	if (n->children != NULL)
		g_ptr_array_unref(n->children);
	g_free(n);
}

static Node *
node_new(
	Node        *parent,
	const gchar *tag
){
	Node *n = g_new0(Node, 1);

	n->tag = g_strdup(tag);
	n->start = 1;
	n->children = g_ptr_array_new_with_free_func(node_free);
	n->parent = parent;
	n->depth = parent != NULL ? parent->depth + 1 : 0;
	if (parent != NULL)
		g_ptr_array_add(parent->children, n);
	return n;
}

/* @s[0..len) with &entities; decoded (the sanitizer's few, and numeric
 * ones); a stray & is kept */
static gchar *
decode_entities(
	const gchar *s,
	gsize        len
){
	GString *out = g_string_sized_new(len);
	gsize i = 0;

	while (i < len)
	{
		static const struct
		{
			const gchar *name;
			const gchar *text;
		} named[] = {
			{ "amp;", "&" }, { "lt;", "<" }, { "gt;", ">" }, { "quot;", "\"" },
			{ "apos;", "'" }, { "nbsp;", " " },
		};
		gboolean done = FALSE;
		guint k;

		if (s[i] != '&')
		{
			g_string_append_c(out, s[i++]);
			continue;
		}
		for (k = 0; k < G_N_ELEMENTS(named) && !done; k++)
		{
			gsize l = strlen(named[k].name);

			if (i + 1 + l <= len && strncmp(s + i + 1, named[k].name, l) == 0)
			{
				g_string_append(out, named[k].text);
				i += 1 + l;
				done = TRUE;
			}
		}
		if (!done && i + 2 < len && s[i + 1] == '#')
		{
			gchar *end = NULL;
			gboolean hex = s[i + 2] == 'x' || s[i + 2] == 'X';
			guint64 cp = g_ascii_strtoull(s + i + (hex ? 3 : 2), &end, hex ? 16 : 10);

			if (end != NULL && end < s + len && *end == ';' && end > s + i + (hex ? 3 : 2) && cp > 0 &&
			    cp <= 0x10FFFF && g_unichar_validate((gunichar)cp))
			{
				g_string_append_unichar(out, (gunichar)cp);
				i = (gsize)(end - s) + 1;
				done = TRUE;
			}
		}
		if (!done)
			g_string_append_c(out, s[i++]);
	}
	return g_string_free(out, FALSE);
}

static gboolean
is_void(
	const gchar *tag
){
	return strcmp(tag, "br") == 0 || strcmp(tag, "hr") == 0 || strcmp(tag, "img") == 0;
}

/* one tag's attributes (between its name and its '>'): the few used */
static void
read_attributes(
	Node        *n,
	const gchar *p,
	const gchar *end
){
	while (p < end)
	{
		const gchar *name;
		gsize name_len;
		const gchar *value = NULL;
		gsize value_len = 0;

		while (p < end && (g_ascii_isspace(*p) || *p == '/'))
			p++;
		name = p;
		while (p < end && !g_ascii_isspace(*p) && *p != '=' && *p != '/')
			p++;
		name_len = (gsize)(p - name);
		if (name_len == 0)
			break;
		if (p < end && *p == '=')
		{
			p++;
			if (p < end && (*p == '"' || *p == '\''))
			{
				gchar quote = *p++;

				value = p;
				while (p < end && *p != quote)
					p++;
				value_len = (gsize)(p - value);
				if (p < end)
					p++;
			}
			else
			{
				value = p;
				while (p < end && !g_ascii_isspace(*p))
					p++;
				value_len = (gsize)(p - value);
			}
		}
		if (value == NULL)
			continue;
		if (name_len == 4 && g_ascii_strncasecmp(name, "href", 4) == 0)
			n->href = decode_entities(value, value_len);
		else if (name_len == 5 && g_ascii_strncasecmp(name, "class", 5) == 0)
			n->klass = decode_entities(value, value_len);
		else if (name_len == 3 && g_ascii_strncasecmp(name, "alt", 3) == 0)
			n->alt = decode_entities(value, value_len);
		else if (name_len == 5 && g_ascii_strncasecmp(name, "title", 5) == 0 && n->alt == NULL)
			n->alt = decode_entities(value, value_len);
		else if (name_len == 5 && g_ascii_strncasecmp(name, "start", 5) == 0)
		{
			g_autofree gchar *v = g_strndup(value, value_len);
			gint64 start = g_ascii_strtoll(v, NULL, 10);

			n->start = (gint)CLAMP(start, 0, 1000000);
		}
	}
}

/* The sanitized HTML as a tree (an end tag closes the nearest open
 * element of its name; anything unmatched is ignored). */
static Node *
parse(
	const gchar *html
){
	Node *root = node_new(NULL, "root");
	Node *cur = root;
	const gchar *p = html != NULL ? html : "";

	while (*p != '\0')
	{
		const gchar *close;

		if (*p != '<' || (close = strchr(p, '>')) == NULL)
		{
			const gchar *next = strchr(p + 1, '<');
			gsize len = next != NULL ? (gsize)(next - p) : strlen(p);
			Node *t = node_new(cur, NULL);

			t->text = decode_entities(p, len);
			p += len;
			continue;
		}
		if (p[1] == '/')
		{
			g_autofree gchar *name = NULL;
			const gchar *q = p + 2;
			Node *open;

			while (q < close && g_ascii_isalnum(*q))
				q++;
			name = g_ascii_strdown(p + 2, q - (p + 2));
			for (open = cur; open != NULL && open != root; open = open->parent)
				if (open->tag != NULL && strcmp(open->tag, name) == 0)
				{
					cur = open->parent;
					break;
				}
		}
		else
		{
			const gchar *q = p + 1;
			g_autofree gchar *name = NULL;
			Node *n;

			while (q < close && g_ascii_isalnum(*q))
				q++;
			if (q > p + 1)
			{
				name = g_ascii_strdown(p + 1, q - (p + 1));
				n = node_new(cur, name);
				read_attributes(n, q, close);
				if (!is_void(name) && close[-1] != '/' && n->depth < MAX_DEPTH)
					cur = n;
			}
		}
		p = close + 1;
	}
	return root;
}

/* all the text under @n, as it is (a code block's content) */
static void
raw_text(
	Node    *n,
	GString *out
){
	guint i;

	if (n->tag == NULL)
	{
		g_string_append(out, n->text);
		return;
	}
	if (strcmp(n->tag, "br") == 0)
		g_string_append_c(out, '\n');
	for (i = 0; i < n->children->len; i++)
		raw_text(g_ptr_array_index(n->children, i), out);
}

/* ── writing ─────────────────────────────────────────────────────────── */

typedef struct
{
	gboolean org;
} Writer;

static void write_node(Writer *w, Node *n, GString *out);

/* an element that is a block of its own (its neighbours' white space is
 * layout, not a space in the text) */
static gboolean
is_block(
	Node *n
){
	static const gchar *blocks[] = {
		"p", "div", "ul", "ol", "li", "pre", "blockquote", "h1", "h2", "h3", "h4", "h5", "h6", "table", "thead",
		"tbody", "tfoot", "tr", "td", "th", "hr", "details", "summary", "caption",
	};
	guint i;

	if (n == NULL || n->tag == NULL)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(blocks); i++)
		if (strcmp(n->tag, blocks[i]) == 0)
			return TRUE;
	return FALSE;
}

static gboolean
is_blank(
	Node *n
){
	const gchar *t;

	if (n->tag != NULL)
		return FALSE;
	for (t = n->text; *t != '\0' && g_ascii_isspace(*t); t++)
		;
	return *t == '\0';
}

static void
write_children(
	Writer  *w,
	Node    *n,
	GString *out,
	gboolean blocks  /* a block container: white space beside a block (or
	                  * at its start or end) is layout */
){
	guint i;

	for (i = 0; i < n->children->len; i++)
	{
		Node *c = g_ptr_array_index(n->children, i);
		Node *before = i > 0 ? g_ptr_array_index(n->children, i - 1) : NULL;
		Node *after = i + 1 < n->children->len ? g_ptr_array_index(n->children, i + 1) : NULL;

		if (blocks && is_blank(c) && (before == NULL || after == NULL || is_block(before) || is_block(after)))
			continue;
		write_node(w, c, out);
	}
}

/* @n's children written on their own, trimmed */
static gchar *
inner(
	Writer  *w,
	Node    *n,
	gboolean blocks
){
	GString *s = g_string_new(NULL);

	write_children(w, n, s, blocks);
	return g_strstrip(g_string_free(s, FALSE));
}

/* runs of three or more line breaks become a blank line */
static void
squeeze(
	GString *s
){
	GString *out = g_string_sized_new(s->len);
	guint run = 0;
	gsize i;

	for (i = 0; i < s->len; i++)
	{
		if (s->str[i] == '\n')
		{
			if (++run > 2)
				continue;
		}
		else
			run = 0;
		g_string_append_c(out, s->str[i]);
	}
	g_string_assign(s, out->str);
	g_string_free(out, TRUE);
}

static void
block(
	GString     *out,
	const gchar *text
){
	g_string_append(out, "\n\n");
	g_string_append(out, text);
	g_string_append(out, "\n\n");
}

/* text with Markdown's markup characters escaped */
static void
markdown_escaped(
	GString     *out,
	const gchar *text
){
	const gchar *p;

	for (p = text; *p != '\0'; p++)
	{
		if (strchr("\\`*_[]<>", *p) != NULL)
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);
	}
}

static void
write_text(
	Writer      *w,
	const gchar *text,
	GString     *out
){
	GString *t = g_string_new(NULL);
	const gchar *p;
	gboolean space = FALSE;

	/* HTML: a run of white space is one space */
	for (p = text; *p != '\0'; p++)
	{
		if (g_ascii_isspace(*p))
		{
			space = TRUE;
			continue;
		}
		if (space)
			g_string_append_c(t, ' ');
		space = FALSE;
		g_string_append_c(t, *p);
	}
	if (space)
		g_string_append_c(t, ' ');
	if (w->org)
		g_string_append(out, t->str);
	else
		markdown_escaped(out, t->str);
	g_string_free(t, TRUE);
}

/* inline code: Markdown fences it with more backticks than it holds, org
 * uses ~ (or = when it holds a ~, or nothing when it holds both) */
static void
write_code(
	Writer      *w,
	const gchar *code,
	GString     *out
){
	if (*code == '\0')
		return;
	if (w->org)
	{
		const gchar *mark = strchr(code, '~') == NULL ? "~" : strchr(code, '=') == NULL ? "=" : "";

		g_string_append_printf(out, "%s%s%s", mark, code, mark);
		return;
	}
	{
		guint longest = 0;
		guint run = 0;
		const gchar *p;
		g_autofree gchar *fence = NULL;
		gboolean pad;

		for (p = code; *p != '\0'; p++)
		{
			run = *p == '`' ? run + 1 : 0;
			longest = MAX(longest, run);
		}
		fence = g_strnfill(longest + 1, '`');
		pad = code[0] == '`' || code[strlen(code) - 1] == '`';
		g_string_append_printf(out, "%s%s%s%s%s", fence, pad ? " " : "", code, pad ? " " : "", fence);
	}
}

/* a code block's language: class="language-x" (on its <code>) */
static const gchar *
code_language(
	Node *pre
){
	guint i;
	const gchar *k = pre->klass;

	for (i = 0; k == NULL && i < pre->children->len; i++)
	{
		Node *c = g_ptr_array_index(pre->children, i);

		if (c->tag != NULL && strcmp(c->tag, "code") == 0)
			k = c->klass;
	}
	if (k == NULL || !g_str_has_prefix(k, "language-"))
		return "";
	return k + strlen("language-");
}

static void
write_pre(
	Writer  *w,
	Node    *n,
	GString *out
){
	GString *code = g_string_new(NULL);
	g_autofree gchar *lang = g_strdup(code_language(n));
	gchar *c;

	raw_text(n, code);
	while (code->len > 0 && code->str[code->len - 1] == '\n')
		g_string_truncate(code, code->len - 1);
	/* the language is one word */
	for (c = lang; *c != '\0'; c++)
		if (!g_ascii_isalnum(*c) && *c != '-' && *c != '+' && *c != '_' && *c != '#')
			*c = '\0';
	g_string_append(out, "\n\n");
	if (w->org)
	{
		g_auto(GStrv) lines = g_strsplit(code->str, "\n", -1);
		guint i;

		g_string_append_printf(out, "#+begin_src%s%s\n", *lang != '\0' ? " " : "", lang);
		for (i = 0; lines[i] != NULL; i++)
		{
			/* org's escape inside a block: a comma before "*", "#+" and an
			 * escaped one, after blanks too (org ends a block at an
			 * indented "#+end_src" as well) */
			const gchar *p = lines[i];

			while (*p == ' ' || *p == '\t')
				p++;
			g_string_append_len(out, lines[i], p - lines[i]);
			if (*p == '*' || *p == ',' || g_str_has_prefix(p, "#+"))
				g_string_append_c(out, ',');
			g_string_append(out, p);
			g_string_append_c(out, '\n');
		}
		g_string_append(out, "#+end_src");
	}
	else
	{
		guint longest = 0;
		guint run = 0;
		const gchar *p;
		g_autofree gchar *fence = NULL;

		for (p = code->str; *p != '\0'; p++)
		{
			run = *p == '`' ? run + 1 : 0;
			longest = MAX(longest, run);
		}
		fence = g_strnfill(MAX(3, longest + 1), '`');
		g_string_append_printf(out, "%s%s\n%s\n%s", fence, lang, code->str, fence);
	}
	g_string_append(out, "\n\n");
	g_string_free(code, TRUE);
}

/* @text with every line after the first indented by @indent spaces */
static void
append_hanging(
	GString     *out,
	const gchar *marker,
	const gchar *text
){
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	gsize indent = strlen(marker);
	guint i;

	g_string_append(out, marker);
	for (i = 0; lines[i] != NULL; i++)
	{
		if (i > 0)
		{
			g_string_append_c(out, '\n');
			if (lines[i][0] != '\0')
				g_string_append_printf(out, "%*s", (gint)indent, "");
		}
		g_string_append(out, lines[i]);
	}
}

/* a list item's text: blank lines inside are dropped (a tight list) */
static gchar *
item_text(
	Writer *w,
	Node   *li
){
	g_autofree gchar *raw = inner(w, li, TRUE);
	GString *s = g_string_new(NULL);
	const gchar *p;

	for (p = raw; *p != '\0'; p++)
	{
		if (*p == '\n' && p[1] == '\n')
			continue;
		g_string_append_c(s, *p);
	}
	return g_string_free(s, FALSE);
}

static void
write_list(
	Writer  *w,
	Node    *n,
	GString *out
){
	gboolean ordered = strcmp(n->tag, "ol") == 0;
	GString *s = g_string_new(NULL);
	gint number = n->start;
	guint i;

	for (i = 0; i < n->children->len; i++)
	{
		Node *c = g_ptr_array_index(n->children, i);
		g_autofree gchar *text = NULL;
		g_autofree gchar *marker = NULL;

		if (c->tag == NULL || strcmp(c->tag, "li") != 0)
			continue;
		text = item_text(w, c);
		marker = ordered ? g_strdup_printf("%d. ", number++) : g_strdup("- ");
		if (s->len > 0)
			g_string_append_c(s, '\n');
		append_hanging(s, marker, text);
	}
	block(out, s->str);
	g_string_free(s, TRUE);
}

static void
write_quote(
	Writer  *w,
	Node    *n,
	GString *out
){
	g_autofree gchar *text = inner(w, n, TRUE);
	GString *s = g_string_new(NULL);

	if (w->org)
		g_string_append_printf(s, "#+begin_quote\n%s\n#+end_quote", text);
	else
	{
		g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
		guint i;

		for (i = 0; lines[i] != NULL; i++)
			g_string_append_printf(s, "%s%s%s", i > 0 ? "\n" : "", lines[i][0] != '\0' ? "> " : ">", lines[i]);
	}
	block(out, s->str);
	g_string_free(s, TRUE);
}

/* the rows of a table (in thead, tbody, tfoot or straight in it) */
static void
collect_rows(
	Node      *n,
	GPtrArray *rows
){
	guint i;

	for (i = 0; i < n->children->len; i++)
	{
		Node *c = g_ptr_array_index(n->children, i);

		if (c->tag == NULL)
			continue;
		if (strcmp(c->tag, "tr") == 0)
			g_ptr_array_add(rows, c);
		else if (strcmp(c->tag, "thead") == 0 || strcmp(c->tag, "tbody") == 0 || strcmp(c->tag, "tfoot") == 0)
			collect_rows(c, rows);
	}
}

/* one cell's text: one line, the column separator made harmless */
static gchar *
cell_text(
	Writer *w,
	Node   *cell
){
	g_autofree gchar *text = inner(w, cell, FALSE);
	GString *s = g_string_new(NULL);
	const gchar *p;

	for (p = text; *p != '\0'; p++)
	{
		if (*p == '\n')
			g_string_append_c(s, ' ');
		else if (*p == '|')
			g_string_append(s, w->org ? "\xc2\xa6" : "\\|");
		else
			g_string_append_c(s, *p);
	}
	return g_string_free(s, FALSE);
}

static void
write_table(
	Writer  *w,
	Node    *n,
	GString *out
){
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	GString *s = g_string_new(NULL);
	guint columns = 0;
	guint r;
	guint i;

	for (i = 0; i < n->children->len; i++)
	{
		Node *c = g_ptr_array_index(n->children, i);

		if (c->tag != NULL && strcmp(c->tag, "caption") == 0)
		{
			g_autofree gchar *caption = inner(w, c, FALSE);

			block(out, caption);
		}
	}
	collect_rows(n, rows);
	for (r = 0; r < rows->len; r++)
	{
		Node *row = g_ptr_array_index(rows, r);
		guint cells = 0;

		for (i = 0; i < row->children->len; i++)
		{
			Node *c = g_ptr_array_index(row->children, i);

			if (c->tag != NULL && (strcmp(c->tag, "td") == 0 || strcmp(c->tag, "th") == 0))
				cells++;
		}
		columns = MAX(columns, cells);
	}
	if (columns == 0)
	{
		g_string_free(s, TRUE);
		return;
	}
	for (r = 0; r < rows->len; r++)
	{
		Node *row = g_ptr_array_index(rows, r);
		guint cells = 0;

		g_string_append(s, "|");
		for (i = 0; i < row->children->len; i++)
		{
			Node *c = g_ptr_array_index(row->children, i);
			g_autofree gchar *text = NULL;

			if (c->tag == NULL || (strcmp(c->tag, "td") != 0 && strcmp(c->tag, "th") != 0))
				continue;
			text = cell_text(w, c);
			g_string_append_printf(s, " %s |", text);
			cells++;
		}
		for (; cells < columns; cells++)
			g_string_append(s, "  |");
		g_string_append_c(s, '\n');
		/* the first row is the header */
		if (r == 0)
		{
			for (i = 0; i < columns; i++)
				g_string_append(s, w->org ? (i == 0 ? "|---" : "+---") : "| --- ");
			g_string_append(s, "|\n");
		}
	}
	while (s->len > 0 && s->str[s->len - 1] == '\n')
		g_string_truncate(s, s->len - 1);
	block(out, s->str);
	g_string_free(s, TRUE);
}

static void
write_link(
	Writer  *w,
	Node    *n,
	GString *out
){
	g_autofree gchar *text = inner(w, n, FALSE);
	const gchar *href = n->href;

	if (href == NULL || *href == '\0')
	{
		g_string_append(out, text);
		return;
	}
	if (w->org)
	{
		GString *t = g_string_new(NULL);
		const gchar *p;

		/* a description cannot hold square brackets */
		for (p = text; *p != '\0'; p++)
			g_string_append_c(t, *p == '[' ? '(' : *p == ']' ? ')' : *p);
		if (t->len == 0 || strcmp(t->str, href) == 0)
			g_string_append_printf(out, "[[%s]]", href);
		else
			g_string_append_printf(out, "[[%s][%s]]", href, t->str);
		g_string_free(t, TRUE);
		return;
	}
	{
		GString *h = g_string_new(NULL);
		const gchar *p;
		g_autofree gchar *plain_href = NULL;
		GString *esc = g_string_new(NULL);

		/* the link text was escaped; compared with the bare address */
		markdown_escaped(esc, href);
		plain_href = g_string_free(esc, FALSE);
		for (p = href; *p != '\0'; p++)
		{
			if (*p == '(')
				g_string_append(h, "%28");
			else if (*p == ')')
				g_string_append(h, "%29");
			else if (*p == ' ')
				g_string_append(h, "%20");
			else
				g_string_append_c(h, *p);
		}
		if (*text == '\0' || strcmp(text, plain_href) == 0 || strcmp(text, href) == 0)
			g_string_append_printf(out, "<%s>", h->str);
		else
			g_string_append_printf(out, "[%s](%s)", text, h->str);
		g_string_free(h, TRUE);
	}
}

/* an inline element wrapped in @mark on both sides (nothing when empty) */
static void
wrap(
	Writer      *w,
	Node        *n,
	const gchar *open,
	const gchar *close,
	GString     *out
){
	g_autofree gchar *text = inner(w, n, FALSE);

	if (*text == '\0')
		return;
	g_string_append_printf(out, "%s%s%s", open, text, close);
}

static void
write_node(
	Writer  *w,
	Node    *n,
	GString *out
){
	const gchar *t = n->tag;

	if (t == NULL)
	{
		write_text(w, n->text, out);
		return;
	}
	if (strcmp(t, "b") == 0 || strcmp(t, "strong") == 0)
		wrap(w, n, w->org ? "*" : "**", w->org ? "*" : "**", out);
	else if (strcmp(t, "i") == 0 || strcmp(t, "em") == 0)
		wrap(w, n, w->org ? "/" : "*", w->org ? "/" : "*", out);
	else if (strcmp(t, "u") == 0)
		wrap(w, n, w->org ? "_" : "", w->org ? "_" : "", out);
	else if (strcmp(t, "del") == 0 || strcmp(t, "s") == 0 || strcmp(t, "strike") == 0)
		wrap(w, n, w->org ? "+" : "~~", w->org ? "+" : "~~", out);
	else if (strcmp(t, "sup") == 0)
		wrap(w, n, w->org ? "^{" : "", w->org ? "}" : "", out);
	else if (strcmp(t, "sub") == 0)
		wrap(w, n, w->org ? "_{" : "", w->org ? "}" : "", out);
	else if (strcmp(t, "code") == 0)
	{
		GString *code = g_string_new(NULL);

		raw_text(n, code);
		write_code(w, code->str, out);
		g_string_free(code, TRUE);
	}
	else if (strcmp(t, "a") == 0)
		write_link(w, n, out);
	else if (strcmp(t, "br") == 0)
		g_string_append_c(out, '\n');
	else if (strcmp(t, "img") == 0)
	{
		if (n->alt != NULL)
			write_text(w, n->alt, out);
	}
	else if (strcmp(t, "hr") == 0)
		block(out, w->org ? "-----" : "---");
	else if (strcmp(t, "pre") == 0)
		write_pre(w, n, out);
	else if (strlen(t) == 2 && t[0] == 'h' && t[1] >= '1' && t[1] <= '6')
	{
		g_autofree gchar *text = inner(w, n, FALSE);
		g_autofree gchar *marks = g_strnfill((gsize)(t[1] - '0'), w->org ? '*' : '#');
		g_autofree gchar *line = NULL;
		gchar *c;

		for (c = text; *c != '\0'; c++)
			if (*c == '\n')
				*c = ' ';
		line = g_strdup_printf("%s %s", marks, text);
		block(out, line);
	}
	else if (strcmp(t, "blockquote") == 0)
		write_quote(w, n, out);
	else if (strcmp(t, "ul") == 0 || strcmp(t, "ol") == 0)
		write_list(w, n, out);
	else if (strcmp(t, "li") == 0)
	{
		/* an item outside a list */
		g_autofree gchar *text = item_text(w, n);
		GString *s = g_string_new(NULL);

		append_hanging(s, "- ", text);
		block(out, s->str);
		g_string_free(s, TRUE);
	}
	else if (strcmp(t, "table") == 0)
		write_table(w, n, out);
	else if (strcmp(t, "p") == 0 || strcmp(t, "div") == 0 || strcmp(t, "details") == 0 ||
	         strcmp(t, "summary") == 0 || strcmp(t, "caption") == 0)
	{
		g_autofree gchar *text = inner(w, n, strcmp(t, "p") != 0);

		block(out, text);
	}
	else
		write_children(w, n, out, FALSE);  /* font, span, unknown: their text */
}

/* org, for a plain body: a line that would read as a heading or a
 * keyword line is moved off column 0 */
static gchar *
org_protect(
	const gchar *text
){
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	GString *out = g_string_new(NULL);
	gboolean in_src = FALSE;
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *l = lines[i];

		if (i > 0)
			g_string_append_c(out, '\n');
		if (g_str_has_prefix(l, "#+begin_src"))
			in_src = TRUE;
		else if (g_str_has_prefix(l, "#+end_src"))
			in_src = FALSE;
		else if (!in_src && ((l[0] == '*' && (l[1] == ' ' || l[1] == '*')) || g_str_has_prefix(l, "#+")))
			g_string_append_c(out, ' ');
		g_string_append(out, l);
	}
	return g_string_free(out, FALSE);
}

static gchar *
convert(
	const gchar *html,
	gboolean     org
){
	Writer w = { org };
	Node *root = parse(html);
	GString *out = g_string_new(NULL);
	gchar *text;

	write_children(&w, root, out, TRUE);
	node_free(root);
	squeeze(out);
	text = g_strstrip(g_string_free(out, FALSE));
	return text;
}

/**
 * lattice_html_to_markdown:
 * @html: (nullable): a formatted_body *after* lattice_html_sanitize()
 *
 * The message as Markdown (CommonMark, with GitHub's tables and
 * strikethrough): emphasis, code and code blocks (with their language),
 * headings, quotes, lists, links (mentions included), rules and tables;
 * text with Markdown's markup characters escaped.
 *
 * Returns: (transfer full): the Markdown
 */
gchar *
lattice_html_to_markdown(
	const gchar *html
){
	return convert(html, FALSE);
}

/**
 * lattice_html_to_org:
 * @html: (nullable): a formatted_body *after* lattice_html_sanitize()
 *
 * The message as org markup: *bold*, /italic/, _underline_, +strike+,
 * ~code~, #+begin_src blocks (with their language), headings, quotes,
 * lists, [[links][descriptions]], rules and tables.
 *
 * Returns: (transfer full): the org text
 */
gchar *
lattice_html_to_org(
	const gchar *html
){
	return convert(html, TRUE);
}

/* a reply's quoted fallback at the top of a body ("> <@alice:x> hi", then
 * a blank line), gone */
static const gchar *
skip_reply_fallback(
	const gchar *body
){
	const gchar *p = body;

	if (!g_str_has_prefix(body, "> <@") && !g_str_has_prefix(body, "> * <@"))
		return body;
	while (*p == '>')
	{
		const gchar *end = strchr(p, '\n');

		if (end == NULL)
			return body;
		p = end + 1;
	}
	if (*p == '\n')
		p++;
	return p;
}

/**
 * lattice_message_copy_text:
 * @body: (nullable): the message's body (plain text)
 * @formatted_body: (nullable): its formatted_body, sanitized
 *   (lattice_timeline_item_get_formatted_body())
 * @format: what to give
 *
 * What "Copy text as" puts on the clipboard: the plain body (without a
 * reply's quoted fallback), or Markdown or org written from the
 * formatted body.  A message without a formatted body is plain text:
 * Markdown escapes its markup characters, org keeps a line that would
 * read as a heading off column 0.
 *
 * Returns: (transfer full): the text
 */
gchar *
lattice_message_copy_text(
	const gchar       *body,
	const gchar       *formatted_body,
	LatticeCopyFormat  format
){
	const gchar *plain = skip_reply_fallback(body != NULL ? body : "");

	if (format == LATTICE_COPY_FORMAT_PLAIN)
		return g_strdup(plain);
	if (formatted_body != NULL && *formatted_body != '\0')
		return format == LATTICE_COPY_FORMAT_ORG ? lattice_html_to_org(formatted_body)
		                                         : lattice_html_to_markdown(formatted_body);
	if (format == LATTICE_COPY_FORMAT_ORG)
		return org_protect(plain);
	{
		GString *out = g_string_new(NULL);

		markdown_escaped(out, plain);
		return g_string_free(out, FALSE);
	}
}

/* ── permalinks ──────────────────────────────────────────────────────── */

/* the server part of a Matrix id ("!room:example.org" -> "example.org") */
static const gchar *
server_of(
	const gchar *id
){
	const gchar *colon = id != NULL ? strchr(id, ':') : NULL;

	return colon != NULL && colon[1] != '\0' ? colon + 1 : NULL;
}

/*
 * append_via:
 *
 * Appends up to three `via` routing hints: the server of @room_id, then
 * those of @user_ids, each once.
 */
static void
append_via(
	GString             *out,
	const gchar         *room_id,
	const gchar * const *user_ids
){
	g_autoptr(GPtrArray) via = g_ptr_array_new();
	const gchar *s;
	guint i;

	s = server_of(room_id);
	if (s != NULL)
		g_ptr_array_add(via, (gpointer)s);
	for (i = 0; user_ids != NULL && user_ids[i] != NULL && via->len < 3; i++)
	{
		guint j;
		gboolean seen = FALSE;

		s = server_of(user_ids[i]);
		for (j = 0; s != NULL && j < via->len; j++)
			seen |= strcmp(g_ptr_array_index(via, j), s) == 0;
		if (s != NULL && !seen)
			g_ptr_array_add(via, (gpointer)s);
	}
	for (i = 0; i < via->len; i++)
	{
		g_autofree gchar *server = g_uri_escape_string(g_ptr_array_index(via, i), ":.-", FALSE);

		g_string_append_printf(out, "%svia=%s", i == 0 ? "?" : "&", server);
	}
}

/**
 * lattice_permalink_for_event:
 * @room_id: the room ("!abc:example.org")
 * @event_id: the message ("$xyz")
 * @user_ids: (nullable) (array zero-terminated=1): users whose servers
 *   are in the room (the sender, yourself): routing hints
 *
 * A matrix.to link to the message, the way Element shares one:
 * `https://matrix.to/#/!room:server/$event?via=server`, with up to three
 * `via` servers (the room id's, then those of @user_ids) so a server that
 * does not know the room can still find it.
 *
 * Returns: (transfer full) (nullable): the link, or %NULL for ids that
 *   are not a room's and an event's
 */
gchar *
lattice_permalink_for_event(
	const gchar         *room_id,
	const gchar         *event_id,
	const gchar * const *user_ids
){
	g_autofree gchar *room = NULL;
	g_autofree gchar *event = NULL;
	GString *out;

	if (room_id == NULL || room_id[0] != '!' || event_id == NULL || event_id[0] != '$' ||
	    !g_utf8_validate(room_id, -1, NULL) || !g_utf8_validate(event_id, -1, NULL))
		return NULL;
	room = g_uri_escape_string(room_id, "!:", FALSE);
	event = g_uri_escape_string(event_id, "$", FALSE);
	out = g_string_new("https://matrix.to/#/");
	g_string_append_printf(out, "%s/%s", room, event);
	append_via(out, room_id, user_ids);
	return g_string_free(out, FALSE);
}

/**
 * lattice_permalink_for_room:
 * @room_id: the room ("!abc:example.org")
 * @alias: (nullable): the room's canonical alias ("#lattice:example.org")
 * @user_ids: (nullable) (array zero-terminated=1): users whose servers
 *   are in the room: routing hints for a link by id
 *
 * A matrix.to link to the room ("Copy link"): by its alias when it has a
 * valid one (`https://matrix.to/#/#lattice:example.org`, which needs no
 * routing), else by its id with up to three `via` servers.
 *
 * Returns: (transfer full) (nullable): the link, or %NULL for an id that
 *   is not a room's
 */
gchar *
lattice_permalink_for_room(
	const gchar         *room_id,
	const gchar         *alias,
	const gchar * const *user_ids
){
	g_autofree gchar *escaped = NULL;
	GString *out;

	if (alias != NULL && alias[0] == '#' && strchr(alias, ':') != NULL && g_utf8_validate(alias, -1, NULL) &&
	    strpbrk(alias, " /?\n\r\t") == NULL)
	{
		escaped = g_uri_escape_string(alias, "#:", FALSE);
		return g_strdup_printf("https://matrix.to/#/%s", escaped);
	}
	if (room_id == NULL || room_id[0] != '!' || strchr(room_id, ':') == NULL || !g_utf8_validate(room_id, -1, NULL))
		return NULL;
	escaped = g_uri_escape_string(room_id, "!:", FALSE);
	out = g_string_new("https://matrix.to/#/");
	g_string_append(out, escaped);
	append_via(out, room_id, user_ids);
	return g_string_free(out, FALSE);
}
