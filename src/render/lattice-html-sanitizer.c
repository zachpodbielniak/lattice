/* lattice-html-sanitizer.c - allowlist sanitizer for inbound formatted_body
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A `formatted_body` is HTML written by a stranger.  It is never handed to
 * an HTML engine, a markup parser or a terminal as it arrived: it goes
 * through this file, which
 *
 *   1. caps the input (LATTICE_HTML_MAX_INPUT) and repairs invalid UTF-8
 *      (NUL bytes included) to U+FFFD;
 *   2. tokenizes it with a small tolerant tokenizer (no HTML library):
 *      comments, doctypes, processing instructions and CDATA are dropped,
 *      a tag left open at the end of input is dropped, entities are
 *      decoded in text and attribute values;
 *   3. keeps an element only if its name is on the Matrix client-server
 *      specification's recommended list, and an attribute only if it is
 *      on that element's list *and* its decoded value passes the check
 *      for that attribute (colours are #rrggbb, links use an allowlisted
 *      scheme, images are mxc:// only, numbers are numbers);
 *   4. drops the whole content of script-like elements (script, style,
 *      iframe, object, ...) and of the rich reply fallback (mx-reply);
 *   5. keeps the content of every other unknown element as text;
 *   6. balances the output itself: an end tag only closes an element
 *      that is open, everything still open at the end is closed, and
 *      nesting deeper than LATTICE_HTML_MAX_DEPTH is flattened.
 *
 * It is an allowlist from top to bottom: nothing is removed because it
 * looks dangerous, everything is kept only because it is known to be
 * safe.  The same walk feeds a LatticeRichBuilder, so the Pango markup
 * and the terminal spans come out of exactly the structure that
 * survived.
 */

#include "lattice.h"
#include "render/lattice-rich-text-private.h"
#include "render/lattice-code-highlight-private.h"

#include <stdlib.h>
#include <string.h>

#define MAX_ATTRS        (64)
#define MAX_ATTR_VALUE   (8192)
#define MAX_LINK_LENGTH  (4096)
#define MAX_ALT_LENGTH   (256)
#define LIST_INDENT      "  "
#define QUOTE_BAR        LATTICE_RICH_QUOTE_BAR      /* "▎ " */
#define BULLET           "\xe2\x80\xa2 "              /* "• " */
#define CELL_SEPARATOR   " \xe2\x94\x82 "             /* " │ " */
/* the lines of a table.  Android's fixed-width font has none of the drawn
 * ones, and the font that does is wider: the rule broke into two lines */
#ifdef __ANDROID__
#define TABLE_COLUMN " | "
#define TABLE_LINE   "-"
#define TABLE_CROSS  "-+-"
#else
#define TABLE_COLUMN " \xe2\x94\x82 "
#define TABLE_LINE   "\xe2\x94\x80"
#define TABLE_CROSS  "\xe2\x94\x80\xe2\x94\xbc\xe2\x94\x80"
#endif
#define RULE_TEXT        "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"

/* ── the element table ───────────────────────────────────────────────── */

#define EL_ALLOWED (1u << 0) /* on the spec's list: kept */
#define EL_VOID    (1u << 1) /* never has content or an end tag */
#define EL_RAW     (1u << 2) /* raw text content, dropped with the element */
#define EL_SKIP    (1u << 3) /* the whole subtree is dropped */

typedef struct
{
	const gchar *name;
	guint        flags;
} ElementInfo;

/*
 * The allowed set is exactly the client-server specification's list of
 * recommended tags (m.room.message, msgtype m.text, "HTML" section).  The
 * rest of the table exists only to drop things correctly.
 */
static const ElementInfo elements[] = {
	{ "font", EL_ALLOWED }, { "del", EL_ALLOWED },
	{ "h1", EL_ALLOWED }, { "h2", EL_ALLOWED }, { "h3", EL_ALLOWED },
	{ "h4", EL_ALLOWED }, { "h5", EL_ALLOWED }, { "h6", EL_ALLOWED },
	{ "blockquote", EL_ALLOWED }, { "p", EL_ALLOWED }, { "a", EL_ALLOWED },
	{ "ul", EL_ALLOWED }, { "ol", EL_ALLOWED }, { "sup", EL_ALLOWED },
	{ "sub", EL_ALLOWED }, { "li", EL_ALLOWED }, { "b", EL_ALLOWED },
	{ "i", EL_ALLOWED }, { "u", EL_ALLOWED }, { "strong", EL_ALLOWED },
	{ "em", EL_ALLOWED }, { "s", EL_ALLOWED }, { "code", EL_ALLOWED },
	{ "hr", EL_ALLOWED | EL_VOID }, { "br", EL_ALLOWED | EL_VOID },
	{ "div", EL_ALLOWED }, { "table", EL_ALLOWED }, { "thead", EL_ALLOWED },
	{ "tbody", EL_ALLOWED }, { "tr", EL_ALLOWED }, { "th", EL_ALLOWED },
	{ "td", EL_ALLOWED }, { "caption", EL_ALLOWED }, { "pre", EL_ALLOWED },
	{ "span", EL_ALLOWED }, { "img", EL_ALLOWED | EL_VOID },
	{ "details", EL_ALLOWED }, { "summary", EL_ALLOWED },

	/* content is raw text: skipped to the matching end tag, unparsed */
	{ "script", EL_RAW }, { "style", EL_RAW }, { "textarea", EL_RAW },
	{ "title", EL_RAW }, { "xmp", EL_RAW }, { "iframe", EL_RAW },
	{ "noembed", EL_RAW }, { "noframes", EL_RAW }, { "noscript", EL_RAW },
	{ "plaintext", EL_RAW },

	/* parsed but dropped with everything inside */
	{ "mx-reply", EL_SKIP }, { "object", EL_SKIP }, { "template", EL_SKIP },
	{ "svg", EL_SKIP }, { "math", EL_SKIP }, { "head", EL_SKIP },
	{ "select", EL_SKIP }, { "applet", EL_SKIP }, { "frameset", EL_SKIP },
	{ "audio", EL_SKIP }, { "video", EL_SKIP }, { "canvas", EL_SKIP },
	{ "button", EL_SKIP }, { "datalist", EL_SKIP },

	/* void elements that are not allowed: no end tag to wait for */
	{ "embed", EL_VOID }, { "input", EL_VOID }, { "link", EL_VOID },
	{ "meta", EL_VOID }, { "base", EL_VOID }, { "area", EL_VOID },
	{ "col", EL_VOID }, { "source", EL_VOID }, { "track", EL_VOID },
	{ "wbr", EL_VOID }, { "param", EL_VOID }, { "keygen", EL_VOID },
	{ "frame", EL_VOID },
};

static const ElementInfo *
element_lookup(
	const gchar *name
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(elements); i++)
	{
		if (strcmp(elements[i].name, name) == 0)
			return &elements[i];
	}
	return NULL;
}

static guint
element_flags(
	const gchar *name
){
	const ElementInfo *info;

	info = element_lookup(name);
	return (info != NULL) ? info->flags : 0;
}

/**
 * lattice_html_tag_is_allowed:
 * @tag: an element name
 *
 * Whether the sanitizer keeps @tag (case-insensitive).  The set is the
 * Matrix client-server specification's recommended list.
 *
 * Returns: %TRUE if @tag is allowed
 */
gboolean
lattice_html_tag_is_allowed(
	const gchar *tag
){
	g_autofree gchar *lower = NULL;

	if (tag == NULL)
		return FALSE;
	lower = g_ascii_strdown(tag, -1);
	return (element_flags(lower) & EL_ALLOWED) != 0;
}

/* ── entities ────────────────────────────────────────────────────────── */

typedef struct
{
	const gchar *name;
	gunichar     value;
} NamedEntity;

static const NamedEntity named_entities[] = {
	{ "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' },
	{ "nbsp", 0xa0 }, { "copy", 0xa9 }, { "reg", 0xae }, { "trade", 0x2122 },
	{ "hellip", 0x2026 }, { "mdash", 0x2014 }, { "ndash", 0x2013 },
	{ "lsquo", 0x2018 }, { "rsquo", 0x2019 }, { "ldquo", 0x201c }, { "rdquo", 0x201d },
	{ "laquo", 0xab }, { "raquo", 0xbb }, { "bull", 0x2022 }, { "middot", 0xb7 },
	{ "times", 0xd7 }, { "divide", 0xf7 }, { "deg", 0xb0 }, { "euro", 0x20ac },
	{ "pound", 0xa3 }, { "yen", 0xa5 }, { "cent", 0xa2 }, { "sect", 0xa7 },
	{ "para", 0xb6 }, { "plusmn", 0xb1 }, { "shy", 0xad }, { "zwj", 0x200d },
	{ "zwnj", 0x200c }, { "larr", 0x2190 }, { "rarr", 0x2192 }, { "uarr", 0x2191 },
	{ "darr", 0x2193 }, { "hearts", 0x2665 }, { "check", 0x2713 }, { "tab", '\t' },
	{ "newline", '\n' },
};

/*
 * decode_entities:
 *
 * Decodes character references in @len bytes of valid UTF-8.  Numeric
 * references with or without the closing semicolon; named ones only from
 * the table above and only with the semicolon.  A reference to NUL, a
 * surrogate or a code point past U+10FFFF is U+FFFD.  Anything that is not
 * a reference stays literal.  The result is valid UTF-8.
 */
static gchar *
decode_entities(
	const gchar *s,
	gsize        len
){
	GString *out;
	gsize i;

	out = g_string_sized_new(len);
	i = 0;
	while (i < len)
	{
		gsize j;

		if (s[i] != '&')
		{
			g_string_append_c(out, s[i]);
			i++;
			continue;
		}
		j = i + 1;
		if (j < len && s[j] == '#')
		{
			guint64 cp;
			gboolean hex;
			guint digits;

			j++;
			hex = (j < len && (s[j] == 'x' || s[j] == 'X'));
			if (hex)
				j++;
			cp = 0;
			digits = 0;
			while (j < len && (hex ? g_ascii_isxdigit(s[j]) : g_ascii_isdigit(s[j])))
			{
				/* saturate instead of overflowing on a 40-digit reference */
				if (cp <= 0x10ffff)
					cp = cp * (hex ? 16 : 10) + (guint64)(hex ? g_ascii_xdigit_value(s[j]) : g_ascii_digit_value(s[j]));
				digits++;
				j++;
			}
			if (digits == 0)
			{
				g_string_append_c(out, '&');
				i++;
				continue;
			}
			if (j < len && s[j] == ';')
				j++;
			if (cp == 0 || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
				cp = 0xfffd;
			g_string_append_unichar(out, (gunichar)cp);
			i = j;
			continue;
		}
		else
		{
			gsize k;
			gboolean found;

			found = FALSE;
			for (k = 0; k < G_N_ELEMENTS(named_entities); k++)
			{
				gsize n;

				n = strlen(named_entities[k].name);
				if (j + n < len && strncmp(s + j, named_entities[k].name, n) == 0 && s[j + n] == ';')
				{
					g_string_append_unichar(out, named_entities[k].value);
					i = j + n + 1;
					found = TRUE;
					break;
				}
			}
			if (!found)
			{
				g_string_append_c(out, '&');
				i++;
			}
		}
	}
	return g_string_free(out, FALSE);
}

/* ── the tokenizer ───────────────────────────────────────────────────── */

typedef enum
{
	TOK_EOF,
	TOK_TEXT,
	TOK_START,
	TOK_END
} TokType;

typedef struct
{
	gchar *name;
	gchar *value;
} Attr;

typedef struct
{
	TokType   type;
	gchar    *name;   /* lowercase tag name */
	gchar    *text;   /* decoded text */
	GArray   *attrs;  /* Attr, decoded values */
	gboolean  self_closing;
} Token;

typedef struct
{
	const gchar *p;
	const gchar *end;
} Tokenizer;

static void
attr_clear(
	gpointer data
){
	Attr *a;

	a = data;
	g_free(a->name);
	g_free(a->value);
}

static void
token_reset(
	Token *tok
){
	g_clear_pointer(&tok->name, g_free);
	g_clear_pointer(&tok->text, g_free);
	if (tok->attrs != NULL)
		g_array_set_size(tok->attrs, 0);
	tok->self_closing = FALSE;
	tok->type = TOK_EOF;
}

static gboolean
is_space(
	gchar c
){
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

/* Finds @needle (ASCII, case-insensitive) in [p, end). */
static const gchar *
find_ci(
	const gchar *p,
	const gchar *end,
	const gchar *needle
){
	gsize n;

	n = strlen(needle);
	while (p + n <= end)
	{
		if (g_ascii_strncasecmp(p, needle, n) == 0)
			return p;
		p++;
	}
	return NULL;
}

static const gchar *
find_char(
	const gchar *p,
	const gchar *end,
	gchar        c
){
	const gchar *q;

	q = memchr(p, c, (gsize)(end - p));
	return q;
}

/*
 * read_name:
 *
 * A tag or attribute name: everything up to whitespace, '/', '>' (and
 * '=' for attributes), lowercased.
 */
static gchar *
read_name(
	Tokenizer *t,
	gboolean   attribute
){
	const gchar *start;

	start = t->p;
	if (attribute && t->p < t->end && *t->p == '=')
		t->p++;
	while (t->p < t->end && !is_space(*t->p) && *t->p != '/' && *t->p != '>' &&
	       !(attribute && *t->p == '='))
		t->p++;
	return g_ascii_strdown(start, t->p - start);
}

static void
skip_space(
	Tokenizer *t
){
	while (t->p < t->end && is_space(*t->p))
		t->p++;
}

/*
 * parse_start_tag:
 *
 * At "<x".  Returns FALSE when the input ends inside the tag: such a tag
 * is dropped, never guessed at.
 */
static gboolean
parse_start_tag(
	Tokenizer *t,
	Token     *tok
){
	t->p++;
	tok->name = read_name(t, FALSE);
	for (;;)
	{
		g_autofree gchar *aname = NULL;
		g_autofree gchar *raw = NULL;

		skip_space(t);
		if (t->p >= t->end)
			return FALSE;
		if (*t->p == '>')
		{
			t->p++;
			return TRUE;
		}
		if (*t->p == '/')
		{
			t->p++;
			if (t->p < t->end && *t->p == '>')
			{
				tok->self_closing = TRUE;
				t->p++;
				return TRUE;
			}
			continue;
		}
		aname = read_name(t, TRUE);
		skip_space(t);
		if (t->p < t->end && *t->p == '=')
		{
			t->p++;
			skip_space(t);
			if (t->p >= t->end)
				return FALSE;
			if (*t->p == '"' || *t->p == '\'')
			{
				const gchar *close;

				close = find_char(t->p + 1, t->end, *t->p);
				if (close == NULL)
					return FALSE;
				raw = g_strndup(t->p + 1, close - (t->p + 1));
				t->p = close + 1;
			}
			else
			{
				const gchar *start;

				start = t->p;
				while (t->p < t->end && !is_space(*t->p) && *t->p != '>')
					t->p++;
				raw = g_strndup(start, t->p - start);
			}
		}
		if (*aname == '\0' || tok->attrs->len >= MAX_ATTRS)
			continue;
		{
			Attr a;
			gsize n;

			n = (raw != NULL) ? strlen(raw) : 0;
			if (n > MAX_ATTR_VALUE)
				n = MAX_ATTR_VALUE;
			a.name = g_steal_pointer(&aname);
			a.value = decode_entities(raw != NULL ? raw : "", n);
			/* the cut may have split a character */
			if (!g_utf8_validate(a.value, -1, NULL))
			{
				gchar *fixed;

				fixed = g_utf8_make_valid(a.value, -1);
				g_free(a.value);
				a.value = fixed;
			}
			g_array_append_val(tok->attrs, a);
		}
	}
}

/*
 * next_token:
 *
 * Fills @tok with the next text run, start tag or end tag; comments,
 * doctypes, processing instructions, CDATA sections and broken tags are
 * consumed silently.
 */
static void
next_token(
	Tokenizer *t,
	Token     *tok
){
	token_reset(tok);
	while (t->p < t->end)
	{
		const gchar *start;

		if (*t->p == '<')
		{
			const gchar *q;

			q = t->p + 1;
			if (t->end - t->p >= 4 && strncmp(t->p, "<!--", 4) == 0)
			{
				const gchar *close;

				close = find_ci(t->p + 4, t->end, "-->");
				t->p = (close != NULL) ? close + 3 : t->end;
				continue;
			}
			if (q < t->end && (*q == '!' || *q == '?'))
			{
				const gchar *close;

				close = find_char(q, t->end, '>');
				t->p = (close != NULL) ? close + 1 : t->end;
				continue;
			}
			if (q < t->end && *q == '/')
			{
				const gchar *close;

				if (q + 1 < t->end && g_ascii_isalpha(q[1]))
				{
					t->p = q + 1;
					tok->name = read_name(t, FALSE);
					close = find_char(t->p, t->end, '>');
					if (close == NULL)
					{
						/* unterminated end tag: dropped */
						t->p = t->end;
						token_reset(tok);
						return;
					}
					t->p = close + 1;
					tok->type = TOK_END;
					return;
				}
				/* "</>" or "</3": a bogus comment */
				close = find_char(q, t->end, '>');
				t->p = (close != NULL) ? close + 1 : t->end;
				continue;
			}
			if (q < t->end && g_ascii_isalpha(*q))
			{
				if (!parse_start_tag(t, tok))
				{
					t->p = t->end;
					token_reset(tok);
					return;
				}
				tok->type = TOK_START;
				return;
			}
		}

		/* text up to the next '<' that is not the one we stand on */
		start = t->p;
		t->p++;
		while (t->p < t->end && *t->p != '<')
			t->p++;
		tok->type = TOK_TEXT;
		tok->text = decode_entities(start, t->p - start);
		return;
	}
	tok->type = TOK_EOF;
}

/*
 * skip_raw:
 *
 * After the start tag of a raw-text element: skips to just past its end
 * tag ("</script" followed by whitespace, '/' or '>'), or to the end of
 * input when there is none.
 */
static void
skip_raw(
	Tokenizer   *t,
	const gchar *name
){
	g_autofree gchar *needle = g_strconcat("</", name, NULL);
	const gchar *p;

	p = t->p;
	for (;;)
	{
		const gchar *hit;
		const gchar *after;

		hit = find_ci(p, t->end, needle);
		if (hit == NULL)
		{
			t->p = t->end;
			return;
		}
		after = hit + strlen(needle);
		if (after >= t->end || is_space(*after) || *after == '/' || *after == '>')
		{
			const gchar *close;

			close = find_char(after, t->end, '>');
			t->p = (close != NULL) ? close + 1 : t->end;
			return;
		}
		p = hit + 1;
	}
}

/* ── attribute checks ────────────────────────────────────────────────── */

/* "#rrggbb", returned lowercase; anything else NULL. */
static gchar *
valid_color(
	const gchar *v
){
	guint i;

	if (v == NULL || v[0] != '#' || strlen(v) != 7)
		return NULL;
	for (i = 1; i < 7; i++)
	{
		if (!g_ascii_isxdigit(v[i]))
			return NULL;
	}
	return g_ascii_strdown(v, -1);
}

/*
 * normalize_link:
 *
 * Browsers ignore ASCII whitespace and control characters inside a URL's
 * scheme ("java\tscript:"), so they are removed from the whole value
 * before the scheme is read; what is checked is exactly what is emitted.
 * Characters that are not seen or that reorder what is (bidi overrides,
 * other format characters, C1 controls, exotic spaces) are written
 * percent-encoded, as a browser would send them: the link leads to the
 * same place, and the target shown beside it reads as it is.
 * The scheme must be one of the specification's list.  Relative links
 * mean nothing in a chat message and are dropped.
 */
static gchar *
normalize_link(
	const gchar *raw
){
	static const gchar * const schemes[] = { "https", "http", "ftp", "mailto", "magnet", "matrix", NULL };
	g_autofree gchar *scheme = NULL;
	GString *out;
	const gchar *p;
	const gchar *colon;
	guint i;

	if (raw == NULL)
		return NULL;
	out = g_string_new(NULL);
	for (p = raw; *p != '\0'; )
	{
		gunichar c = g_utf8_get_char_validated(p, -1);
		const gchar *next;

		/* not UTF-8 (only a caller of the public check): byte by byte */
		if (c == (gunichar)-1 || c == (gunichar)-2)
		{
			g_string_append_printf(out, "%%%02X", (guint)(guchar)*p);
			p++;
			continue;
		}
		next = g_utf8_next_char(p);
		if (c <= 0x20 || c == 0x7f)
			;
		else if (c >= 0x80 && (!g_unichar_isgraph(c) || c == 0x2028 || c == 0x2029))
			for (; p < next; p++)
				g_string_append_printf(out, "%%%02X", (guint)(guchar)*p);
		else
			g_string_append_len(out, p, next - p);
		p = next;
	}
	if (out->len == 0 || out->len > MAX_LINK_LENGTH)
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	colon = strchr(out->str, ':');
	if (colon == NULL || colon == out->str)
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	/* a '/', '?' or '#' before the colon makes it a relative path */
	for (p = out->str; p < colon; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '+' && *p != '-' && *p != '.')
		{
			g_string_free(out, TRUE);
			return NULL;
		}
	}
	scheme = g_ascii_strdown(out->str, colon - out->str);
	for (i = 0; schemes[i] != NULL; i++)
	{
		if (strcmp(scheme, schemes[i]) == 0)
		{
			/* emit the scheme lowercase so later prefix checks are simple */
			memcpy(out->str, scheme, strlen(scheme));
			return g_string_free(out, FALSE);
		}
	}
	g_string_free(out, TRUE);
	return NULL;
}

/**
 * lattice_html_link_is_allowed:
 * @url: a link target, already entity-decoded
 *
 * Whether the sanitizer keeps a link to @url: after removing ASCII
 * whitespace and control characters, its scheme must be `https`, `http`,
 * `ftp`, `mailto`, `magnet` or `matrix`.  `javascript:`, `data:`,
 * `vbscript:`, `file:` and relative links are refused.
 *
 * Returns: %TRUE if a link to @url is kept
 */
gboolean
lattice_html_link_is_allowed(
	const gchar *url
){
	g_autofree gchar *link = normalize_link(url);

	return link != NULL;
}

/* mxc://server/media-id with conservative character sets. */
static gboolean
valid_mxc(
	const gchar *v
){
	const gchar *p;
	const gchar *slash;

	if (v == NULL || !g_str_has_prefix(v, "mxc://"))
		return FALSE;
	p = v + 6;
	slash = strchr(p, '/');
	if (slash == NULL || slash == p || slash[1] == '\0' || strlen(v) > 512)
		return FALSE;
	for (; p < slash; p++)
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

static gboolean
valid_number(
	const gchar *v,
	guint        max_digits
){
	guint n;

	if (v == NULL || *v == '\0')
		return FALSE;
	for (n = 0; v[n] != '\0'; n++)
	{
		if (!g_ascii_isdigit(v[n]) || n >= max_digits)
			return FALSE;
	}
	return TRUE;
}

/* "language-xyz" with a short, plain identifier. */
static gchar *
valid_code_class(
	const gchar *v
){
	g_auto(GStrv) words = NULL;
	guint i;

	if (v == NULL)
		return NULL;
	words = g_strsplit_set(v, " \t\n", -1);
	for (i = 0; words[i] != NULL; i++)
	{
		const gchar *lang;
		const gchar *p;
		gboolean ok;

		if (!g_str_has_prefix(words[i], "language-"))
			continue;
		lang = words[i] + 9;
		if (*lang == '\0' || strlen(lang) > 32)
			continue;
		ok = TRUE;
		for (p = lang; *p != '\0'; p++)
		{
			if (!g_ascii_isalnum(*p) && *p != '_' && *p != '+' && *p != '#' && *p != '.' && *p != '-')
				ok = FALSE;
		}
		if (ok)
			return g_strdup(words[i]);
	}
	return NULL;
}

static const gchar *
attr_get(
	Token       *tok,
	const gchar *name
){
	guint i;

	/* the first occurrence wins, as in HTML */
	for (i = 0; i < tok->attrs->len; i++)
	{
		Attr *a;

		a = &g_array_index(tok->attrs, Attr, i);
		if (strcmp(a->name, name) == 0)
			return a->value;
	}
	return NULL;
}

static gboolean
attr_present(
	Token       *tok,
	const gchar *name
){
	return attr_get(tok, name) != NULL;
}

/* ── the sanitizer ───────────────────────────────────────────────────── */

typedef struct
{
	const gchar *name;       /* static, from the element table */
	guint        style;
	gchar       *fg;
	gchar       *bg;
	gchar       *link;
	gsize        link_start; /* builder offset where the link text began */
	gboolean     is_quote;
	gboolean     is_li;      /* set once the bullet is written */
	gboolean     ordered;
	gint         next_number;
	guint        cells;
	gchar       *code_lang;  /* a <code class="language-x"> in a <pre>: x */
	guint        heading;    /* h1..h6: 1..6 */
	gsize        code_start; /* builder offset where its text began */
	gsize        html_start; /* s->html offset after its start tag */
} Frame;

/* One table row: its cells' plain text, and whether it is a header. */
typedef struct
{
	GPtrArray *cells;    /* gchar* */
	gboolean   header;
} TableRow;

static void
table_row_free(
	gpointer data
){
	TableRow *row = data;

	g_ptr_array_unref(row->cells);
	g_free(row);
}

typedef struct
{
	GString            *html;
	LatticeRichBuilder *b;
	GArray             *stack;
	Tokenizer           t;
	gboolean            pending_space;
	gboolean            space_in_code; /* and it was met inside code */
	guint               pre_depth;
	gsize               pre_start;   /* builder offset where the outermost <pre> began */
	gchar              *pre_lang;    /* the language its first <code> names, or NULL */
	gboolean            pre_fresh;   /* just inside <pre>: drop one newline */
	gboolean            truncated;
	const gchar        *skip_name;   /* dropping a subtree of this element */
	guint               skip_depth;
	/* a table being collected, to be written as an aligned grid */
	guint               table_depth; /* nested tables are flattened */
	gsize               table_start; /* builder offset where it began */
	GPtrArray          *table_rows;  /* TableRow* */
	TableRow           *table_row;   /* the row being read, or NULL */
	gsize               cell_start;  /* builder offset of the cell's text */
} San;

static void
frame_clear(
	gpointer data
){
	Frame *f;

	f = data;
	g_free(f->fg);
	g_free(f->bg);
	g_free(f->link);
	g_free(f->code_lang);
}

static void html_escape(GString *out, const gchar *text);

/*
 * close_code:
 *
 * The end of a <code class="language-x"> in a <pre>: the rich text marks
 * the block for highlighting (lattice_rich_builder_mark_code()), and the
 * HTML written since its start tag, when it is plain escaped text (no
 * element inside), is written again with each token in a
 * <span class="hl-keyword"> (lattice_code_token_class()), for the web
 * frontend's stylesheet to colour.
 */
static void
close_code(
	San   *s,
	Frame *f
){
	g_autofree gchar *raw = NULL;
	g_autoptr(GArray) spans = NULL;
	g_autoptr(GString) out = NULL;
	const gchar *segment;
	gsize len;
	gsize pos = 0;
	guint i;

	lattice_rich_builder_mark_code(s->b, f->code_start, lattice_rich_builder_get_length(s->b), f->code_lang);
	if (f->html_start > s->html->len)
		return;
	segment = s->html->str + f->html_start;
	len = s->html->len - f->html_start;
	if (len == 0 || memchr(segment, '<', len) != NULL)
		return;
	/* back to the text: the escaper wrote only these four entities */
	{
		GString *text = g_string_sized_new(len);
		gsize k = 0;

		while (k < len)
		{
			static const struct
			{
				const gchar *entity;
				gchar        c;
			} entities[] = { { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' } };
			guint e;
			gboolean matched = FALSE;

			for (e = 0; e < G_N_ELEMENTS(entities) && !matched; e++)
			{
				gsize n = strlen(entities[e].entity);

				if (k + n <= len && strncmp(segment + k, entities[e].entity, n) == 0)
				{
					g_string_append_c(text, entities[e].c);
					k += n;
					matched = TRUE;
				}
			}
			if (!matched)
				g_string_append_c(text, segment[k++]);
		}
		raw = g_string_free(text, FALSE);
	}
	spans = lattice_code_highlight(f->code_lang, raw, strlen(raw));
	if (spans == NULL || spans->len == 0)
		return;
	out = g_string_sized_new(len + spans->len * 32);
	for (i = 0; i < spans->len; i++)
	{
		const LatticeCodeSpan *span = &g_array_index(spans, LatticeCodeSpan, i);
		const gchar *cls = lattice_code_token_class(span->token);
		g_autofree gchar *before = g_strndup(raw + pos, span->start - pos);
		g_autofree gchar *piece = g_strndup(raw + span->start, span->end - span->start);

		html_escape(out, before);
		if (cls != NULL)
			g_string_append_printf(out, "<span class=\"%s\">", cls);
		html_escape(out, piece);
		if (cls != NULL)
			g_string_append(out, "</span>");
		pos = span->end;
	}
	html_escape(out, raw + pos);
	/* the coloured version only when it fits the output's cap */
	if (f->html_start + out->len > LATTICE_HTML_MAX_OUTPUT)
		return;
	g_string_truncate(s->html, f->html_start);
	g_string_append_len(s->html, out->str, (gssize)out->len);
}

static void
html_escape(
	GString     *out,
	const gchar *text
){
	const gchar *p;

	for (p = text; *p != '\0'; p++)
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
		default:
			g_string_append_c(out, *p);
		}
	}
}

/*
 * html_escape_text:
 *
 * Text into the HTML, stopping at LATTICE_HTML_MAX_OUTPUT on a character
 * boundary: one text token of 256 KiB of '&' would otherwise grow five
 * times past the cap before the loop could check it.
 */
static gboolean
html_escape_text(
	GString     *out,
	const gchar *text
){
	const gchar *p;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (out->len >= LATTICE_HTML_MAX_OUTPUT)
			return FALSE;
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
		default:
			g_string_append_len(out, p, g_utf8_next_char(p) - p);
		}
	}
	return TRUE;
}

static void
html_attr(
	GString     *out,
	const gchar *name,
	const gchar *value
){
	g_string_append_printf(out, " %s=\"", name);
	html_escape(out, value);
	g_string_append_c(out, '"');
}

/* The style, colours and link in effect at the top of the stack. */
static void
current_style(
	San          *s,
	guint        *style,
	const gchar **fg,
	const gchar **bg,
	const gchar **link
){
	guint i;

	*style = 0;
	*fg = NULL;
	*bg = NULL;
	*link = NULL;
	/* the innermost heading's level, for the runs written now */
	lattice_rich_builder_set_heading(s->b, 0);
	for (i = 0; i < s->stack->len; i++)
	{
		Frame *f;

		f = &g_array_index(s->stack, Frame, i);
		*style |= f->style;
		if (f->heading > 0)
			lattice_rich_builder_set_heading(s->b, f->heading);
		if (f->fg != NULL)
			*fg = f->fg;
		if (f->bg != NULL)
			*bg = f->bg;
		if (f->link != NULL)
			*link = f->link;
	}
}

static void
update_prefix(
	San *s
){
	GString *prefix;
	guint i;

	prefix = g_string_new(NULL);
	for (i = 0; i < s->stack->len; i++)
	{
		Frame *f;

		f = &g_array_index(s->stack, Frame, i);
		if (f->is_quote)
			g_string_append(prefix, QUOTE_BAR);
		if (f->is_li)
			g_string_append(prefix, LIST_INDENT);
	}
	lattice_rich_builder_set_prefix(s->b, prefix->str);
	g_string_free(prefix, TRUE);
}

static void
block_break(
	San   *s,
	guint  lines
){
	s->pending_space = FALSE;
	lattice_rich_builder_request_break(s->b, lines);
}

/* Text added by the renderer itself, styled DIM on top of the context. */
static void
emit_decoration(
	San         *s,
	const gchar *text
){
	guint style;
	const gchar *fg;
	const gchar *bg;
	const gchar *link;

	current_style(s, &style, &fg, &bg, &link);
	if (s->pending_space && !lattice_rich_builder_at_line_start(s->b))
		lattice_rich_builder_append(s->b, " ", 1, 0, NULL, NULL, NULL);
	s->pending_space = FALSE;
	lattice_rich_builder_append(s->b, text, -1, (style & ~(guint)(LATTICE_TEXT_STYLE_LINK | LATTICE_TEXT_STYLE_MENTION)) | LATTICE_TEXT_STYLE_DIM,
	                            NULL, NULL, NULL);
}

/*
 * emit_text:
 *
 * Text into the builder: verbatim inside <pre>, otherwise with runs of
 * HTML whitespace collapsed to one space and no space at a line start.
 * A space between two words of code is code too: it has their font, and
 * `git status` is one piece of code, not two.
 */
static void
emit_text(
	San         *s,
	const gchar *text
){
	guint style;
	const gchar *fg;
	const gchar *bg;
	const gchar *link;
	const gchar *p;

	current_style(s, &style, &fg, &bg, &link);
	if (s->pre_depth > 0)
	{
		if (s->pre_fresh && text[0] == '\n')
			text++;
		s->pre_fresh = FALSE;
		lattice_rich_builder_append(s->b, text, -1, style, fg, bg, link);
		return;
	}
	p = text;
	while (*p != '\0')
	{
		const gchar *word;

		if (is_space(*p))
		{
			/* the first of a run is the one that is kept */
			if (!s->pending_space)
				s->space_in_code = (style & LATTICE_TEXT_STYLE_CODE) != 0;
			s->pending_space = TRUE;
			p++;
			continue;
		}
		word = p;
		while (*p != '\0' && !is_space(*p))
			p++;
		if (s->pending_space && !lattice_rich_builder_at_line_start(s->b))
		{
			if (s->space_in_code && (style & LATTICE_TEXT_STYLE_CODE) != 0)
				lattice_rich_builder_append(s->b, " ", 1,
				                            style & ~(guint)(LATTICE_TEXT_STYLE_LINK | LATTICE_TEXT_STYLE_MENTION),
				                            fg, bg, NULL);
			else
				lattice_rich_builder_append(s->b, " ", 1, style & LATTICE_TEXT_STYLE_QUOTE, NULL, NULL, NULL);
		}
		s->pending_space = FALSE;
		s->space_in_code = FALSE;
		lattice_rich_builder_append(s->b, word, p - word, style, fg, bg, link);
	}
}

/*
 * shown_target:
 *
 * What the anti-phishing rule shows for a link: the Matrix id of a
 * matrix.to permalink, the address of a mailto:, otherwise the URL.
 */
static gchar *
shown_target(
	const gchar *href
){
	if (g_str_has_prefix(href, "https://matrix.to/#/"))
	{
		const gchar *id;
		const gchar *q;
		g_autofree gchar *raw = NULL;
		gchar *decoded;

		id = href + strlen("https://matrix.to/#/");
		q = strchr(id, '?');
		raw = (q != NULL) ? g_strndup(id, q - id) : g_strdup(id);
		decoded = g_uri_unescape_string(raw, NULL);
		if (decoded != NULL && g_utf8_validate(decoded, -1, NULL) && *decoded != '\0')
		{
			gchar *clean;

			clean = lattice_rich_strip_controls(decoded, -1);
			g_free(decoded);
			return clean;
		}
		g_free(decoded);
		return g_strdup(href);
	}
	if (g_str_has_prefix(href, "mailto:"))
		return g_strdup(href + 7);
	return g_strdup(href);
}

static gboolean
is_mention_link(
	const gchar *href
){
	const gchar *id;

	if (g_str_has_prefix(href, "https://matrix.to/#/"))
	{
		id = href + strlen("https://matrix.to/#/");
		return id[0] == '@' || id[0] == '#' || id[0] == '!' ||
		       g_str_has_prefix(id, "%40") || g_str_has_prefix(id, "%23") || g_str_has_prefix(id, "%21");
	}
	return g_str_has_prefix(href, "matrix:u/") || g_str_has_prefix(href, "matrix:r/") ||
	       g_str_has_prefix(href, "matrix:roomid/");
}

/* Strips a trailing '/' and surrounding whitespace for the comparison. */
static gchar *
comparable(
	const gchar *text
){
	gchar *c;
	gsize n;

	c = g_strstrip(g_strdup(text));
	n = strlen(c);
	if (n > 1 && c[n - 1] == '/')
		c[n - 1] = '\0';
	return c;
}

/*
 * The link-target note in the HTML, between markers no input can produce
 * (the attribute is not on the allowlist, and text is always escaped).
 */
#define TARGET_OPEN  "<span data-lattice-link-target>"
#define TARGET_CLOSE "</span>"

/*
 * split_display:
 *
 * The finished HTML twice: @html without the link-target notes (as the
 * sender wrote it, safe to reuse as a formatted_body) and @display with
 * them as plain text after each link (to show).  @display is NULL when
 * there are no notes.
 */
static void
split_display(
	GString  *marked,
	gchar   **html,
	gchar   **display
){
	GString *clean;
	GString *shown;
	const gchar *p;
	const gchar *mark;

	if (strstr(marked->str, TARGET_OPEN) == NULL)
	{
		*html = g_strndup(marked->str, marked->len);
		*display = NULL;
		return;
	}
	clean = g_string_sized_new(marked->len);
	shown = g_string_sized_new(marked->len);
	p = marked->str;
	while ((mark = strstr(p, TARGET_OPEN)) != NULL)
	{
		const gchar *note = mark + strlen(TARGET_OPEN);
		const gchar *end = strstr(note, TARGET_CLOSE);

		g_string_append_len(clean, p, mark - p);
		g_string_append_len(shown, p, mark - p);
		if (end == NULL)
		{
			p = note;
			break;
		}
		g_string_append_len(shown, note, end - note);
		p = end + strlen(TARGET_CLOSE);
	}
	g_string_append(clean, p);
	g_string_append(shown, p);
	*html = g_string_free(clean, FALSE);
	*display = g_string_free(shown, FALSE);
}

/*
 * close_link:
 *
 * The anti-phishing rule: when the visible text of a link is not its
 * target, the target is shown after it, dimmed, so "paypal.com" pointing
 * somewhere else always says where it goes.
 */
static void
close_link(
	San   *s,
	Frame *f
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;
	g_autofree gchar *note = NULL;
	const gchar *all;
	gsize now;

	if (f->link == NULL || lattice_rich_builder_is_full(s->b))
		return;
	all = lattice_rich_builder_peek_text(s->b);
	now = lattice_rich_builder_get_length(s->b);
	text = g_strndup(all + MIN(f->link_start, now), now - MIN(f->link_start, now));
	shown = shown_target(f->link);
	a = comparable(text);
	b = comparable(shown);
	c = comparable(f->link);
	if (*a != '\0' && (strcmp(a, b) == 0 || strcmp(a, c) == 0))
		return;
	note = (*a == '\0') ? g_strdup(shown) : g_strdup_printf("(%s)", shown);
	s->pending_space = (*a != '\0');
	emit_decoration(s, note);
	/* the display HTML (the web frontend, HTML export) says it too:
	 * plain escaped text after the closed link, never part of it.  It
	 * goes in marked, and split_display() keeps it out of the HTML that
	 * is reused as a formatted_body (forwards, copies, edits) */
	if (s->html != NULL)
	{
		g_string_append(s->html, TARGET_OPEN);
		if (*a != '\0')
			g_string_append_c(s->html, ' ');
		html_escape(s->html, note);
		g_string_append(s->html, TARGET_CLOSE);
	}
}

/* ── tables ──────────────────────────────────────────────────────────── */

#define TABLE_MAX_COLUMNS  (16)
#define TABLE_MAX_CELL     (40)    /* columns of a cell, past it an ellipsis */
#define TABLE_MAX_ROWS     (200)

/* The display width of one character (wide: two, combining: none). */
static gint
char_columns(
	gunichar c
){
	if (g_unichar_iszerowidth(c))
		return 0;
	return g_unichar_iswide(c) ? 2 : 1;
}

static gint
text_columns(
	const gchar *text
){
	const gchar *p;
	gint n = 0;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
		n += char_columns(g_utf8_get_char(p));
	return n;
}

/* A table starts: its cells are read as text, the grid written at its end. */
static void
table_open(
	San *s
){
	/* set at the first row, so a <caption> before it stays */
	s->table_start = G_MAXSIZE;
	g_clear_pointer(&s->table_rows, g_ptr_array_unref);
	s->table_rows = g_ptr_array_new_with_free_func(table_row_free);
}

/* A cell ends: its text since cell_start, whitespace collapsed, capped. */
static void
table_cell_done(
	San *s
){
	const gchar *all = lattice_rich_builder_peek_text(s->b);
	gsize len = lattice_rich_builder_get_length(s->b);
	g_autofree gchar *raw = NULL;
	GString *clean;
	const gchar *p;
	gint width = 0;
	gboolean space = FALSE;

	if (s->table_row->cells->len >= TABLE_MAX_COLUMNS)
		return;
	raw = s->cell_start < len ? g_strndup(all + s->cell_start, len - s->cell_start) : g_strdup("");
	clean = g_string_new(NULL);
	for (p = raw; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_isspace(c))
		{
			space = clean->len > 0;
			continue;
		}
		if (space)
		{
			g_string_append_c(clean, ' ');
			width++;
			space = FALSE;
		}
		if (width + char_columns(c) > TABLE_MAX_CELL - 1 && g_utf8_next_char(p)[0] != '\0')
		{
			g_string_append(clean, "\xe2\x80\xa6");
			break;
		}
		g_string_append_unichar(clean, c);
		width += char_columns(c);
	}
	g_ptr_array_add(s->table_row->cells, g_string_free(clean, FALSE));
}

/* @row's cells padded to @widths, joined by " │ ". */
static gchar *
table_line(
	TableRow *row,
	GArray   *widths
){
	GString *out = g_string_new(NULL);
	guint c;

	for (c = 0; c < widths->len; c++)
	{
		const gchar *cell = c < row->cells->len ? g_ptr_array_index(row->cells, c) : "";
		gint pad = g_array_index(widths, gint, c) - text_columns(cell);

		if (c > 0)
			g_string_append(out, TABLE_COLUMN);
		g_string_append(out, cell);
		/* the last column needs no padding */
		if (c + 1 < widths->len)
			for (; pad > 0; pad--)
				g_string_append_c(out, ' ');
	}
	/* an empty last cell leaves no trailing space */
	while (out->len > 0 && out->str[out->len - 1] == ' ')
		g_string_truncate(out, out->len - 1);
	return g_string_free(out, FALSE);
}

/*
 * table_close:
 *
 * The outermost table ended: the text its cells left (" │ " between
 * them) is taken back and written again as an aligned grid in the code
 * font (columns padded to the widest cell, a header row bold with a
 * "─┼─" rule under it), so GTK and the terminal show columns lined up.
 * The HTML keeps the real table (the web frontend).  Cells lose their
 * inline styles (links stay readable as text).
 */
static void
table_close(
	San *s
){
	g_autoptr(GPtrArray) rows = g_steal_pointer(&s->table_rows);
	g_autoptr(GArray) widths = g_array_new(FALSE, TRUE, sizeof(gint));
	guint columns = 0;
	guint r;
	guint c;
	gboolean ruled = FALSE;

	g_clear_pointer(&s->table_row, table_row_free);
	if (rows == NULL)
		return;
	for (r = 0; r < rows->len; r++)
		columns = MAX(columns, ((TableRow *)g_ptr_array_index(rows, r))->cells->len);
	if (columns == 0 || s->table_start == G_MAXSIZE)
		return;
	g_array_set_size(widths, columns);
	for (r = 0; r < rows->len && r < TABLE_MAX_ROWS; r++)
	{
		TableRow *row = g_ptr_array_index(rows, r);

		for (c = 0; c < row->cells->len; c++)
			g_array_index(widths, gint, c) = MAX(g_array_index(widths, gint, c),
			                                      text_columns(g_ptr_array_index(row->cells, c)));
	}
	lattice_rich_builder_truncate(s->b, s->table_start);
	s->pending_space = FALSE;
	for (r = 0; r < rows->len && r < TABLE_MAX_ROWS; r++)
	{
		TableRow *row = g_ptr_array_index(rows, r);
		g_autofree gchar *line = table_line(row, widths);

		/* the rule after the header rows */
		if (!row->header && r > 0 && !ruled && ((TableRow *)g_ptr_array_index(rows, r - 1))->header)
		{
			GString *rule = g_string_new(NULL);

			for (c = 0; c < columns; c++)
			{
				gint w;

				if (c > 0)
					g_string_append(rule, TABLE_CROSS);
				for (w = 0; w < g_array_index(widths, gint, c); w++)
					g_string_append(rule, TABLE_LINE);
			}
			lattice_rich_builder_request_break(s->b, 1);
			lattice_rich_builder_append(s->b, rule->str, -1, LATTICE_TEXT_STYLE_CODE | LATTICE_TEXT_STYLE_TABLE |
			                            LATTICE_TEXT_STYLE_DIM, NULL, NULL, NULL);
			g_string_free(rule, TRUE);
			ruled = TRUE;
		}
		lattice_rich_builder_request_break(s->b, 1);
		lattice_rich_builder_append(s->b, line, -1,
		                            LATTICE_TEXT_STYLE_CODE | LATTICE_TEXT_STYLE_TABLE |
		                            (row->header ? LATTICE_TEXT_STYLE_BOLD : 0), NULL, NULL, NULL);
	}
	if (rows->len > TABLE_MAX_ROWS)
	{
		lattice_rich_builder_request_break(s->b, 1);
		lattice_rich_builder_append(s->b, "\xe2\x80\xa6", -1, LATTICE_TEXT_STYLE_DIM, NULL, NULL, NULL);
	}
}

/*
 * pop_frame:
 *
 * Closes the top element: its end tag into the HTML, its block and link
 * effects into the builder.
 */
static void
pop_frame(
	San *s
){
	Frame *f;
	const gchar *name;

	f = &g_array_index(s->stack, Frame, s->stack->len - 1);
	name = f->name;
	if (f->code_lang != NULL)
		close_code(s, f);
	/* a collected table: cells, rows, and at its end the grid */
	if (s->table_depth == 1 && s->table_rows != NULL)
	{
		if ((strcmp(name, "td") == 0 || strcmp(name, "th") == 0) && s->table_row != NULL)
			table_cell_done(s);
		else if (strcmp(name, "tr") == 0 && s->table_row != NULL)
			g_ptr_array_add(s->table_rows, g_steal_pointer(&s->table_row));
	}
	if (strcmp(name, "table") == 0 && s->table_depth > 0 && --s->table_depth == 0)
		table_close(s);
	g_string_append_printf(s->html, "</%s>", name);
	if (strcmp(name, "a") == 0)
		close_link(s, f);
	/* the outermost <pre> ended: a code block */
	if (strcmp(name, "pre") == 0 && s->pre_depth > 0 && --s->pre_depth == 0)
	{
		lattice_rich_builder_mark_pre(s->b, s->pre_start, lattice_rich_builder_get_length(s->b), s->pre_lang);
		g_clear_pointer(&s->pre_lang, g_free);
	}
	g_array_set_size(s->stack, s->stack->len - 1);
	update_prefix(s);

	if (strcmp(name, "p") == 0)
		block_break(s, 2);
	else if (strcmp(name, "div") == 0 || strcmp(name, "li") == 0 || strcmp(name, "tr") == 0 ||
	         strcmp(name, "table") == 0 || strcmp(name, "caption") == 0 || strcmp(name, "summary") == 0 ||
	         strcmp(name, "details") == 0 || strcmp(name, "pre") == 0 || strcmp(name, "blockquote") == 0 ||
	         strcmp(name, "ul") == 0 || strcmp(name, "ol") == 0 || (name[0] == 'h' && g_ascii_isdigit(name[1])))
		block_break(s, 1);
}

static gint
stack_find(
	San         *s,
	const gchar *name,
	const gchar *const *stop
){
	guint i;

	for (i = s->stack->len; i > 0; i--)
	{
		Frame *f;
		guint k;

		f = &g_array_index(s->stack, Frame, i - 1);
		if (strcmp(f->name, name) == 0)
			return (gint)(i - 1);
		for (k = 0; stop != NULL && stop[k] != NULL; k++)
		{
			if (strcmp(f->name, stop[k]) == 0)
				return -1;
		}
	}
	return -1;
}

static void
pop_to(
	San  *s,
	gint  index
){
	while ((gint)s->stack->len > index)
		pop_frame(s);
}

/*
 * close_implied:
 *
 * The few implicit end tags that matter for structure: a new <p> closes
 * an open <p>, a new <li> the previous item of the same list, a new row
 * the previous row, a new cell the previous cell.
 */
static void
close_implied(
	San         *s,
	const gchar *name
){
	static const gchar * const li_stop[] = { "ul", "ol", NULL };
	static const gchar * const tr_stop[] = { "table", "thead", "tbody", NULL };
	static const gchar * const cell_stop[] = { "tr", "table", NULL };
	gint at;

	if (strcmp(name, "p") == 0 && s->stack->len > 0 &&
	    strcmp(g_array_index(s->stack, Frame, s->stack->len - 1).name, "p") == 0)
		pop_frame(s);
	else if (strcmp(name, "li") == 0 && (at = stack_find(s, "li", li_stop)) >= 0)
		pop_to(s, at);
	else if (strcmp(name, "tr") == 0 && (at = stack_find(s, "tr", tr_stop)) >= 0)
		pop_to(s, at);
	else if (strcmp(name, "td") == 0 || strcmp(name, "th") == 0)
	{
		at = stack_find(s, "td", cell_stop);
		if (at < 0)
			at = stack_find(s, "th", cell_stop);
		if (at >= 0)
			pop_to(s, at);
	}
}

static Frame *
find_frame(
	San         *s,
	const gchar *name
){
	guint i;

	for (i = s->stack->len; i > 0; i--)
	{
		Frame *f;

		f = &g_array_index(s->stack, Frame, i - 1);
		if (strcmp(f->name, name) == 0)
			return f;
	}
	return NULL;
}

/*
 * handle_emoticon:
 *
 * A custom emoji, `<img data-mx-emoticon src="mxc://..." alt=":name:">`
 * (MSC2545).  With a valid mxc:// source it stays an <img> in the HTML
 * (data-mx-emoticon, src, alt, title, and a height only when it is a
 * number of at most LATTICE_HTML_EMOTICON_MAX_HEIGHT pixels: width is
 * never kept, a frontend draws emoji at text height) and becomes one
 * LATTICE_TEXT_STYLE_EMOTE run in the text: the shortcode, with the
 * mxc:// URI as the run's link.  Any other source (http(s)://, data:,
 * nothing) is never fetched: the alt text stays as plain text.
 */
static void
handle_emoticon(
	San         *s,
	Token       *tok,
	const gchar *src,
	const gchar *alt
){
	const gchar *label;
	const gchar *height;
	guint style;
	const gchar *fg;
	const gchar *bg;
	const gchar *link;

	label = (alt != NULL && *alt != '\0') ? alt : ":emoji:";
	if (!valid_mxc(src))
	{
		/* not an image lattice may load: the shortcode as words */
		html_escape(s->html, label);
		emit_text(s, label);
		return;
	}
	g_string_append(s->html, "<img data-mx-emoticon");
	html_attr(s->html, "src", src);
	height = attr_get(tok, "height");
	if (valid_number(height, 3) && atoi(height) > 0 && atoi(height) <= LATTICE_HTML_EMOTICON_MAX_HEIGHT)
		html_attr(s->html, "height", height);
	html_attr(s->html, "alt", label);
	html_attr(s->html, "title", label);
	g_string_append(s->html, ">");

	current_style(s, &style, &fg, &bg, &link);
	if (s->pending_space && !lattice_rich_builder_at_line_start(s->b))
		lattice_rich_builder_append(s->b, " ", 1, style & LATTICE_TEXT_STYLE_QUOTE, NULL, NULL, NULL);
	s->pending_space = FALSE;
	/* a link around the emoji does not survive: the run's link is the image */
	lattice_rich_builder_append(s->b, label, -1,
	                            (style & ~(guint)(LATTICE_TEXT_STYLE_LINK | LATTICE_TEXT_STYLE_MENTION)) |
	                            LATTICE_TEXT_STYLE_EMOTE, fg, bg, src);
}

/* <img>: kept in HTML only with an mxc:// source; text gets "[image: alt]". */
static void
handle_img(
	San   *s,
	Token *tok
){
	g_autofree gchar *alt = NULL;
	g_autofree gchar *label = NULL;
	const gchar *src;
	const gchar *v;

	v = attr_get(tok, "alt");
	if (v == NULL || *v == '\0')
		v = attr_get(tok, "title");
	if (v != NULL)
	{
		gchar *clean;

		clean = lattice_rich_strip_controls(v, -1);
		alt = g_strstrip(clean);
		if (g_utf8_strlen(alt, -1) > MAX_ALT_LENGTH)
		{
			gchar *cut;

			cut = g_utf8_substring(alt, 0, MAX_ALT_LENGTH);
			g_free(alt);
			alt = cut;
		}
	}

	src = attr_get(tok, "src");
	if (attr_present(tok, "data-mx-emoticon"))
	{
		handle_emoticon(s, tok, src, alt);
		return;
	}
	if (valid_mxc(src))
	{
		g_string_append(s->html, "<img");
		html_attr(s->html, "src", src);
		if (valid_number(attr_get(tok, "width"), 5))
			html_attr(s->html, "width", attr_get(tok, "width"));
		if (valid_number(attr_get(tok, "height"), 5))
			html_attr(s->html, "height", attr_get(tok, "height"));
		if (alt != NULL && *alt != '\0')
			html_attr(s->html, "alt", alt);
		if (attr_get(tok, "title") != NULL)
		{
			g_autofree gchar *title = lattice_rich_strip_controls(attr_get(tok, "title"), -1);

			html_attr(s->html, "title", title);
		}
		g_string_append(s->html, ">");
	}
	else if (alt != NULL && *alt != '\0')
	{
		/* a remote image is never fetched: its description stays as text */
		html_escape(s->html, alt);
	}

	label = (alt != NULL && *alt != '\0') ? g_strdup_printf("[image: %s]", alt) : g_strdup("[image]");
	emit_decoration(s, label);
}

/*
 * handle_start:
 *
 * An allowed start tag: its checked attributes into the HTML, a frame for
 * the builder.
 */
static void
handle_start(
	San         *s,
	Token       *tok,
	guint        flags
){
	Frame f;
	const gchar *name;
	const ElementInfo *info;

	info = element_lookup(tok->name);
	if (info == NULL)
		return;
	/* the table's own static string: frames never point into the token */
	name = info->name;

	/* void elements have no frame and need no depth */
	if (flags & EL_VOID)
	{
		if (strcmp(name, "br") == 0)
		{
			g_string_append(s->html, "<br>");
			s->pending_space = FALSE;
			lattice_rich_builder_newline(s->b);
		}
		else if (strcmp(name, "hr") == 0)
		{
			g_string_append(s->html, "<hr>");
			block_break(s, 1);
			emit_decoration(s, RULE_TEXT);
			block_break(s, 1);
		}
		else if (strcmp(name, "img") == 0)
			handle_img(s, tok);
		return;
	}

	close_implied(s, name);
	if (s->stack->len >= LATTICE_HTML_MAX_DEPTH)
		return;

	memset(&f, 0, sizeof f);
	f.name = name;
	g_string_append_printf(s->html, "<%s", name);

	/* ── per-element attributes and effects ── */
	if (strcmp(name, "font") == 0 || strcmp(name, "span") == 0)
	{
		gchar *mx_fg;
		gchar *mx_bg;
		gchar *color;

		/* colours are kept only as #rrggbb; `color` only on <font> */
		mx_fg = valid_color(attr_get(tok, "data-mx-color"));
		mx_bg = valid_color(attr_get(tok, "data-mx-bg-color"));
		color = (strcmp(name, "font") == 0) ? valid_color(attr_get(tok, "color")) : NULL;
		if (mx_fg != NULL)
			html_attr(s->html, "data-mx-color", mx_fg);
		if (mx_bg != NULL)
			html_attr(s->html, "data-mx-bg-color", mx_bg);
		if (color != NULL)
			html_attr(s->html, "color", color);
		if (mx_fg != NULL)
		{
			f.fg = mx_fg;
			g_free(color);
		}
		else
			f.fg = color;
		f.bg = mx_bg;
		if (strcmp(name, "span") == 0 && attr_present(tok, "data-mx-spoiler"))
		{
			g_autofree gchar *reason = lattice_rich_strip_controls(attr_get(tok, "data-mx-spoiler"), -1);

			html_attr(s->html, "data-mx-spoiler", reason);
			f.style |= LATTICE_TEXT_STYLE_SPOILER;
		}
		if (strcmp(name, "span") == 0 && attr_present(tok, "data-mx-maths"))
		{
			g_autofree gchar *maths = lattice_rich_strip_controls(attr_get(tok, "data-mx-maths"), -1);

			html_attr(s->html, "data-mx-maths", maths);
			f.style |= LATTICE_TEXT_STYLE_MATHS;
		}
	}
	else if (strcmp(name, "div") == 0)
	{
		if (attr_present(tok, "data-mx-maths"))
		{
			g_autofree gchar *maths = lattice_rich_strip_controls(attr_get(tok, "data-mx-maths"), -1);

			html_attr(s->html, "data-mx-maths", maths);
			f.style |= LATTICE_TEXT_STYLE_MATHS;
		}
		block_break(s, 1);
	}
	else if (strcmp(name, "a") == 0)
	{
		gchar *link;
		const gchar *target;

		link = normalize_link(attr_get(tok, "href"));
		if (link != NULL)
		{
			html_attr(s->html, "href", link);
			f.link = link;
			f.style |= LATTICE_TEXT_STYLE_LINK;
			if (is_mention_link(link))
				f.style |= LATTICE_TEXT_STYLE_MENTION;
		}
		target = attr_get(tok, "target");
		if (target != NULL && strcmp(target, "_blank") == 0)
			html_attr(s->html, "target", "_blank");
		if (s->pending_space && !lattice_rich_builder_at_line_start(s->b))
		{
			lattice_rich_builder_append(s->b, " ", 1, 0, NULL, NULL, NULL);
			s->pending_space = FALSE;
		}
		f.link_start = lattice_rich_builder_get_length(s->b);
	}
	else if (strcmp(name, "ol") == 0 || strcmp(name, "ul") == 0)
	{
		f.ordered = (name[0] == 'o');
		f.next_number = 1;
		if (f.ordered && valid_number(attr_get(tok, "start"), 6))
		{
			f.next_number = atoi(attr_get(tok, "start"));
			html_attr(s->html, "start", attr_get(tok, "start"));
		}
		block_break(s, 1);
	}
	else if (strcmp(name, "code") == 0)
	{
		g_autofree gchar *cls = valid_code_class(attr_get(tok, "class"));

		if (cls != NULL)
			html_attr(s->html, "class", cls);
		f.style |= LATTICE_TEXT_STYLE_CODE;
		/* a fenced block that names its language is highlighted */
		if (cls != NULL && s->pre_depth > 0)
		{
			f.code_lang = g_strdup(cls + strlen("language-"));
			if (s->pre_lang == NULL)
				s->pre_lang = g_strdup(f.code_lang);
		}
	}
	else if (strcmp(name, "b") == 0 || strcmp(name, "strong") == 0)
		f.style |= LATTICE_TEXT_STYLE_BOLD;
	else if (strcmp(name, "i") == 0 || strcmp(name, "em") == 0)
		f.style |= LATTICE_TEXT_STYLE_ITALIC;
	else if (strcmp(name, "u") == 0)
		f.style |= LATTICE_TEXT_STYLE_UNDERLINE;
	else if (strcmp(name, "s") == 0 || strcmp(name, "del") == 0)
		f.style |= LATTICE_TEXT_STYLE_STRIKETHROUGH;
	else if (strcmp(name, "sup") == 0)
		f.style |= LATTICE_TEXT_STYLE_SUPERSCRIPT;
	else if (strcmp(name, "sub") == 0)
		f.style |= LATTICE_TEXT_STYLE_SUBSCRIPT;
	else if (name[0] == 'h' && g_ascii_isdigit(name[1]))
	{
		f.style |= LATTICE_TEXT_STYLE_HEADING;
		f.heading = (guint)(name[1] - '0');
		block_break(s, 1);
	}
	else if (strcmp(name, "p") == 0)
		block_break(s, 2);
	else if (strcmp(name, "blockquote") == 0)
	{
		f.style |= LATTICE_TEXT_STYLE_QUOTE;
		f.is_quote = TRUE;
		block_break(s, 1);
	}
	else if (strcmp(name, "pre") == 0)
	{
		f.style |= LATTICE_TEXT_STYLE_CODE | LATTICE_TEXT_STYLE_CODE_BLOCK;
		if (s->pre_depth == 0)
			s->pre_start = lattice_rich_builder_get_length(s->b);
		block_break(s, 1);
	}
	else if (strcmp(name, "table") == 0)
	{
		block_break(s, 1);
		/* the outermost table is collected (table_open()) */
		if (s->table_depth++ == 0)
			table_open(s);
	}
	else if (strcmp(name, "tr") == 0 || strcmp(name, "details") == 0)
	{
		block_break(s, 1);
		if (strcmp(name, "tr") == 0 && s->table_depth == 1 && s->table_rows != NULL)
		{
			g_clear_pointer(&s->table_row, table_row_free);
			if (s->table_start == G_MAXSIZE)
				s->table_start = lattice_rich_builder_get_length(s->b);
			s->table_row = g_new0(TableRow, 1);
			s->table_row->cells = g_ptr_array_new_with_free_func(g_free);
			s->table_row->header = find_frame(s, "thead") != NULL;
		}
	}
	else if (strcmp(name, "caption") == 0)
	{
		f.style |= LATTICE_TEXT_STYLE_ITALIC;
		block_break(s, 1);
	}
	else if (strcmp(name, "summary") == 0)
	{
		f.style |= LATTICE_TEXT_STYLE_BOLD;
		block_break(s, 1);
	}
	else if (strcmp(name, "th") == 0 || strcmp(name, "td") == 0)
	{
		Frame *row;

		if (strcmp(name, "th") == 0)
			f.style |= LATTICE_TEXT_STYLE_BOLD;
		row = find_frame(s, "tr");
		if (row != NULL)
		{
			if (row->cells > 0)
			{
				s->pending_space = FALSE;
				emit_decoration(s, CELL_SEPARATOR);
			}
			row->cells++;
		}
		/* the cell's text, for the grid */
		if (s->table_depth == 1 && s->table_row != NULL)
		{
			s->cell_start = lattice_rich_builder_get_length(s->b);
			if (strcmp(name, "th") == 0)
				s->table_row->header = TRUE;
		}
	}
	g_string_append_c(s->html, '>');
	g_array_append_val(s->stack, f);
	if (f.code_lang != NULL)
	{
		Frame *code = &g_array_index(s->stack, Frame, s->stack->len - 1);

		code->code_start = lattice_rich_builder_get_length(s->b);
		code->html_start = s->html->len;
	}

	/* ── after the push: list bullets, quote bars, preformatted mode ── */
	if (strcmp(name, "li") == 0)
	{
		Frame *list;
		Frame *self;
		g_autofree gchar *bullet = NULL;

		list = NULL;
		{
			guint i;

			for (i = s->stack->len - 1; i > 0; i--)
			{
				Frame *g;

				g = &g_array_index(s->stack, Frame, i - 1);
				if (strcmp(g->name, "ul") == 0 || strcmp(g->name, "ol") == 0)
				{
					list = g;
					break;
				}
			}
		}
		block_break(s, 1);
		update_prefix(s);
		if (list != NULL && list->ordered)
			bullet = g_strdup_printf("%d. ", list->next_number++);
		else
			bullet = g_strdup(BULLET);
		emit_decoration(s, bullet);
		self = &g_array_index(s->stack, Frame, s->stack->len - 1);
		self->is_li = TRUE;
	}
	if (strcmp(name, "pre") == 0)
	{
		s->pre_depth++;
		s->pre_fresh = TRUE;
	}
	update_prefix(s);
}

static void
handle_end(
	San   *s,
	Token *tok
){
	gint at;

	at = stack_find(s, tok->name, NULL);
	if (at >= 0)
		pop_to(s, at);
}

/**
 * lattice_html_sanitize:
 * @html: a `formatted_body` (`org.matrix.custom.html`); untrusted, any bytes
 * @length: length of @html in bytes, or -1 if NUL-terminated
 * @monospace_family: (nullable): font family for code in the Pango markup
 *   (`ui.monospace_font`); %NULL or empty for "monospace"
 *
 * Sanitizes inbound HTML against the Matrix specification's allowlist and
 * renders it for display.  Only the recommended tags survive, each with
 * only its allowed and checked attributes; the rich reply fallback
 * (`mx-reply`) and the content of script-like elements are dropped;
 * unknown elements keep their text.  Links keep only the `https`, `http`,
 * `ftp`, `mailto`, `magnet` and `matrix` schemes; images keep only
 * `mxc://` sources and are shown in text as "[image: alt]".  A link
 * whose text differs from its target is followed by the target in the
 * text and markup.  Input past %LATTICE_HTML_MAX_INPUT and output past
 * %LATTICE_HTML_MAX_OUTPUT are cut and the result marked truncated.
 *
 * Returns: (transfer full): the sanitized and rendered text
 */
LatticeRichText *
lattice_html_sanitize(
	const gchar *html,
	gssize       length,
	const gchar *monospace_family
){
	g_autofree gchar *valid = NULL;
	San s;
	Token tok;
	gboolean truncated;

	if (html == NULL)
	{
		html = "";
		length = 0;
	}
	if (length < 0)
		length = (gssize)strlen(html);
	truncated = FALSE;
	if ((gsize)length > LATTICE_HTML_MAX_INPUT)
	{
		length = LATTICE_HTML_MAX_INPUT;
		truncated = TRUE;
	}
	/* invalid sequences and NUL bytes become U+FFFD */
	valid = g_utf8_make_valid(html, length);

	memset(&s, 0, sizeof s);
	s.html = g_string_sized_new((gsize)length + 16);
	s.b = lattice_rich_builder_new(LATTICE_RICH_TEXT_MAX_TEXT);
	s.stack = g_array_new(FALSE, TRUE, sizeof(Frame));
	g_array_set_clear_func(s.stack, frame_clear);
	s.t.p = valid;
	s.t.end = valid + strlen(valid);

	memset(&tok, 0, sizeof tok);
	tok.attrs = g_array_new(FALSE, TRUE, sizeof(Attr));
	g_array_set_clear_func(tok.attrs, attr_clear);

	for (;;)
	{
		guint flags;

		next_token(&s.t, &tok);
		if (tok.type == TOK_EOF)
			break;

		if (tok.type == TOK_START)
		{
			flags = element_flags(tok.name);
			/* raw text is skipped at the tokenizer whatever mode we are in */
			if (flags & EL_RAW)
			{
				/* "<style/>" still opens raw text in HTML */
				skip_raw(&s.t, tok.name);
				continue;
			}
			if (s.skip_name != NULL)
			{
				if (strcmp(tok.name, s.skip_name) == 0 && !tok.self_closing && !(flags & EL_VOID))
					s.skip_depth++;
				continue;
			}
			if (flags & EL_SKIP)
			{
				if (!tok.self_closing)
				{
					const ElementInfo *info;

					info = element_lookup(tok.name);
					s.skip_name = (info != NULL) ? info->name : NULL;
					s.skip_depth = 1;
				}
				continue;
			}
			if (flags & EL_ALLOWED)
				handle_start(&s, &tok, flags);
		}
		else if (tok.type == TOK_END)
		{
			if (s.skip_name != NULL)
			{
				if (strcmp(tok.name, s.skip_name) == 0 && --s.skip_depth == 0)
					s.skip_name = NULL;
				continue;
			}
			if (element_flags(tok.name) & EL_ALLOWED)
				handle_end(&s, &tok);
		}
		else if (tok.type == TOK_TEXT)
		{
			g_autofree gchar *clean = NULL;

			if (s.skip_name != NULL)
				continue;
			clean = lattice_rich_strip_controls(tok.text, -1);
			if (!html_escape_text(s.html, clean))
			{
				truncated = TRUE;
				break;
			}
			emit_text(&s, clean);
		}

		if (s.html->len > LATTICE_HTML_MAX_OUTPUT || lattice_rich_builder_is_full(s.b))
		{
			truncated = TRUE;
			break;
		}
	}

	/* everything still open is closed, so the output is always balanced */
	while (s.stack->len > 0)
		pop_frame(&s);

	token_reset(&tok);
	g_array_unref(tok.attrs);
	g_array_unref(s.stack);
	g_clear_pointer(&s.table_rows, g_ptr_array_unref);
	g_clear_pointer(&s.table_row, table_row_free);
	g_clear_pointer(&s.pre_lang, g_free);
	{
		gchar *clean = NULL;
		gchar *display = NULL;
		LatticeRichText *rich;

		split_display(s.html, &clean, &display);
		g_string_free(s.html, TRUE);
		rich = lattice_rich_builder_finish(s.b, clean, monospace_family, truncated);
		lattice_rich_text_set_display_html_internal(rich, display);
		return rich;
	}
}
