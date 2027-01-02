/* test-render-org.c - composer org markup to formatted_body
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every rendering is also run through the inbound sanitizer, which must
 * keep it unchanged: lattice never sends what it would refuse to show.
 */

#include <lattice.h>
#include <string.h>
#include <time.h>

#include "lattice-test-time.h"

/*
 * The sanitizer's view of @html, without the code highlighter's spans,
 * or NULL when the sanitizer cut it at its display caps (lines, output
 * size): then there is nothing to compare.
 */
static gchar *
sanitized(
	const gchar *html
){
	g_autoptr(LatticeRichText) rt = lattice_html_sanitize(html, -1, NULL);
	g_autoptr(GRegex) spans = g_regex_new("<span class=\"hl-[a-z]+\">|</span>", 0, 0, NULL);

	if (lattice_rich_text_get_truncated(rt))
		return NULL;
	return g_regex_replace_literal(spans, lattice_rich_text_get_html(rt), -1, 0, "", 0, NULL);
}

/* Renders @org, checks the body and the sanitizer, returns the HTML (or NULL). */
static gchar *
render(
	const gchar *org
){
	gchar *body;
	gchar *html;
	gboolean formatted;

	body = NULL;
	html = NULL;
	formatted = lattice_org_render(org, &body, &html);
	g_assert_nonnull(body);
	g_assert_true(formatted == (html != NULL));
	if (html != NULL)
	{
		g_autofree gchar *shown = sanitized(html);

		g_assert_true(g_utf8_validate(html, -1, NULL));
		if (shown != NULL)
			g_assert_cmpstr(shown, ==, html);
	}
	g_free(body);
	return html;
}

/* A table of input -> expected formatted_body. */
typedef struct
{
	const gchar *org;
	const gchar *html;
} Case;

static void
check_cases(
	const Case *cases,
	gsize       n
){
	gsize i;

	for (i = 0; i < n; i++)
	{
		g_autofree gchar *html = render(cases[i].org);

		if (g_strcmp0(html, cases[i].html) != 0)
			g_error("org %s\n  expected %s\n  got      %s", cases[i].org, cases[i].html, html);
	}
}

/* ── plain text stays plain ──────────────────────────────────────────── */

static void
test_plain_passthrough(void)
{
	/* nothing here is org formatting: no formatted_body, the body as typed */
	const gchar *plain[] = {
		"hello world", "hello\nworld", "a & b < c > d", "just a sentence.", "12:30 is lunch",
		"user@example.com wrote", "<b>typed html</b>", "  padded  ", "",
		/* emphasis markers that org's border rules leave alone */
		"snake_case_name", "foo_bar_baz", "1+1+2", "price: 5+3=8", "a/b/c", "/usr/bin/",
		"/usr/local/bin/lattice", "see /tmp/x and /tmp/y", "3/4 and 1/2", "*nix", "2*3*4", "C++",
		"email_me@x.org", ":)", ";)", "a * b * c", "x = y = z", "*", "**", "=", "a=b",
		"*bold", "bold*", "*a\nb\nc*",
		/* not links, not blocks */
		"[[", "]]", "[[]]", "[not a link]", "[[a\nb]]", "[[a[b]]", "[[https://x.org",
		"-5 degrees", "+1", "----", ":not fixed", "#hashtag", "#+title: x",
		"#+begin_verse\nx\n#+end_verse", "#+end_src", "|---|",
		NULL
	};
	guint i;

	for (i = 0; plain[i] != NULL; i++)
	{
		g_autofree gchar *body = NULL;
		g_autofree gchar *html = NULL;

		if (lattice_org_render(plain[i], &body, &html))
			g_error("plain text %s was formatted: %s", plain[i], html);
		g_assert_cmpstr(body, ==, plain[i]);
		g_assert_null(html);
	}
	g_assert_null(lattice_org_to_html(NULL));
}

/* ── inline ──────────────────────────────────────────────────────────── */

static void
test_inline(void)
{
	static const Case cases[] = {
		{ "*hi* /there/ _u_ +gone+ =v= ~c~",
		  "<strong>hi</strong> <em>there</em> <u>u</u> <del>gone</del> <code>v</code> <code>c</code>" },
		/* at the start, at the end, before and after punctuation */
		{ "*bold* start", "<strong>bold</strong> start" },
		{ "end /it/", "end <em>it</em>" },
		{ "*bold*.", "<strong>bold</strong>." },
		{ "(*x*)", "(<strong>x</strong>)" },
		{ "\"/q/\"", "&quot;<em>q</em>&quot;" },
		{ "-_u_-", "-<u>u</u>-" },
		{ "{+s+}", "{<del>s</del>}" },
		/* nested */
		{ "*bold /it/*", "<strong>bold <em>it</em></strong>" },
		{ "/it *b* _u_/", "<em>it <strong>b</strong> <u>u</u></em>" },
		{ "*/both/*", "<strong><em>both</em></strong>" },
		/* the first valid closer wins */
		{ "*a**b*", "<strong>a**b</strong>" },
		{ "*a* *b*", "<strong>a</strong> <strong>b</strong>" },
		/* code and verbatim are literal */
		{ "=a *b* <c>=", "<code>a *b* &lt;c&gt;</code>" },
		{ "~`ls` && rm~", "<code>`ls` &amp;&amp; rm</code>" },
		{ "=a=b=", "<code>a=b</code>" },
		/* Markdown's ~~strike~~ is not org's: here it is code holding tildes */
		{ "~~a~~", "<code>~a~</code>" },
		{ "x ~~gone~~", "x <code>~gone~</code>" },
		/* one line break inside a span, not two */
		{ "*a\nb*", "<strong>a<br>b</strong>" },
		/* lines join with breaks; "\\" at a line end is a hard break */
		{ "line\\\\\nbreak", "line<br>break" },
		{ "*a*\nb", "<strong>a</strong><br>b" },
		{ "*a*\r\nb", "<strong>a</strong><br>b" },
		/* two paragraphs */
		{ "*a\n\nb*", "<p>*a</p><p>b*</p>" },
		{ "one\n\n*two*", "<p>one</p><p><strong>two</strong></p>" },
	};

	check_cases(cases, G_N_ELEMENTS(cases));
}

/* ── headings ────────────────────────────────────────────────────────── */

static void
test_headings(void)
{
	static const Case cases[] = {
		{ "* Title\nbody", "<h1>Title</h1><p>body</p>" },
		{ "** Two *bold*", "<h2>Two <strong>bold</strong></h2>" },
		{ "*** Three", "<h3>Three</h3>" },
		{ "****** six", "<h6>six</h6>" },
		{ "* x *", "<h1>x *</h1>" },
		{ "*\tTab", "<h1>Tab</h1>" },
		{ "* A\n* B", "<h1>A</h1><h1>B</h1>" },
	};
	g_autofree gchar *seven = render("******* seven");
	g_autofree gchar *indented = render("  * not a heading");

	check_cases(cases, G_N_ELEMENTS(cases));
	/* seven stars are not a heading; a heading is at column 0 */
	g_assert_null(strstr(seven != NULL ? seven : "", "<h"));
	g_assert_null(strstr(indented != NULL ? indented : "", "<h"));
}

/* ── lists ───────────────────────────────────────────────────────────── */

static void
test_lists(void)
{
	static const Case cases[] = {
		{ "- a\n- b", "<ul><li>a</li><li>b</li></ul>" },
		{ "+ a\n+ b", "<ul><li>a</li><li>b</li></ul>" },
		{ "1. x\n2. y", "<ol><li>x</li><li>y</li></ol>" },
		{ "1) x\n2) y", "<ol><li>x</li><li>y</li></ol>" },
		{ "3) three\n4) four", "<ol start=\"3\"><li>three</li><li>four</li></ol>" },
		{ "- *bold* item", "<ul><li><strong>bold</strong> item</li></ul>" },
		/* nested by indentation */
		{ "- a\n  - b\n- c", "<ul><li>a<ul><li>b</li></ul></li><li>c</li></ul>" },
		{ "1. a\n   - b\n2. c", "<ol><li>a<ul><li>b</li></ul></li><li>c</li></ol>" },
		{ "- a\n  - b\n    - c", "<ul><li>a<ul><li>b<ul><li>c</li></ul></li></ul></li></ul>" },
		/* continuation lines, and a blank line between items */
		{ "- a\n  more\n- b", "<ul><li>a<br>more</li><li>b</li></ul>" },
		{ "- a\n\n- b", "<ul><li>a</li><li>b</li></ul>" },
		/* a blank line inside an item: its paragraphs get <p> */
		{ "- a\n\n  b\n- c", "<ul><li><p>a</p><p>b</p></li><li><p>c</p></li></ul>" },
		/* bullets then numbers: two lists */
		{ "- a\n1. b", "<ul><li>a</li></ul><ol><li>b</li></ol>" },
		/* text, then a list, then text */
		{ "options:\n- a\n- b\ndone", "<p>options:</p><ul><li>a</li><li>b</li></ul><p>done</p>" },
		{ "- ", "<ul><li></li></ul>" },
		/* a list item holding a code block */
		{ "- see\n  #+begin_src sh\n  ls\n  #+end_src",
		  "<ul><li>see<pre><code class=\"language-sh\">ls\n</code></pre></li></ul>" },
	};

	check_cases(cases, G_N_ELEMENTS(cases));
}

/* ── blocks ──────────────────────────────────────────────────────────── */

static void
test_blocks(void)
{
	static const Case cases[] = {
		{ "#+begin_src c\nint x = 1 < 2;\n#+end_src",
		  "<pre><code class=\"language-c\">int x = 1 &lt; 2;\n</code></pre>" },
		{ "#+BEGIN_SRC python :results output\nprint(1)\n#+END_SRC",
		  "<pre><code class=\"language-python\">print(1)\n</code></pre>" },
		{ "#+begin_src\nx\n#+end_src", "<pre><code>x\n</code></pre>" },
		/* a language that is not a plain identifier is dropped */
		{ "#+begin_src c\"onclick\nx\n#+end_src", "<pre><code>x\n</code></pre>" },
		{ "#+begin_example\n*not bold*\n#+end_example", "<pre><code>*not bold*\n</code></pre>" },
		/* unterminated: to the end */
		{ "#+begin_src sh\necho hi", "<pre><code class=\"language-sh\">echo hi\n</code></pre>" },
		/* org's comma escape undone, common indentation removed */
		{ "#+begin_src org\n,* heading\n,#+begin_src\n#+end_src",
		  "<pre><code class=\"language-org\">* heading\n#+begin_src\n</code></pre>" },
		{ "#+begin_src c\n    a;\n      b;\n#+end_src", "<pre><code class=\"language-c\">a;\n  b;\n</code></pre>" },
		/* text around a block */
		{ "look:\n#+begin_src c\nx;\n#+end_src\nnice",
		  "<p>look:</p><pre><code class=\"language-c\">x;\n</code></pre><p>nice</p>" },
		/* quotes hold blocks */
		{ "#+begin_quote\n- a\n- b\n#+end_quote\nreply",
		  "<blockquote><ul><li>a</li><li>b</li></ul></blockquote><p>reply</p>" },
		{ "#+begin_quote\nsaid *this*\n#+end_quote",
		  "<blockquote><p>said <strong>this</strong></p></blockquote>" },
		{ "#+BEGIN_QUOTE\na\n#+END_QUOTE", "<blockquote><p>a</p></blockquote>" },
		/* fixed width */
		{ ": a < b\n: c\n:", "<pre><code>a &lt; b\nc\n\n</code></pre>" },
		{ "out:\n: 42", "<p>out:</p><pre><code>42\n</code></pre>" },
		/* rules: five dashes or more */
		{ "a\n\n-----\n\nb", "<p>a</p><hr><p>b</p>" },
		{ "----------", "<hr>" },
	};

	check_cases(cases, G_N_ELEMENTS(cases));
}

/* ── tables ──────────────────────────────────────────────────────────── */

static void
test_tables(void)
{
	static const Case cases[] = {
		{ "| a | b |\n|---+---|\n| 1 | *2* |",
		  "<table><thead><tr><th>a</th><th>b</th></tr></thead>"
		  "<tbody><tr><td>1</td><td><strong>2</strong></td></tr></tbody></table>" },
		/* no rule: no header */
		{ "| a | b |\n| c | d |",
		  "<table><tbody><tr><td>a</td><td>b</td></tr><tr><td>c</td><td>d</td></tr></tbody></table>" },
		/* ragged rows: as wide as the widest */
		{ "| a |\n|-\n| 1 | 2 | 3 |",
		  "<table><thead><tr><th>a</th><th></th><th></th></tr></thead>"
		  "<tbody><tr><td>1</td><td>2</td><td>3</td></tr></tbody></table>" },
		/* a rule above every row is not a header */
		{ "|---|\n| a |", "<table><tbody><tr><td>a</td></tr></tbody></table>" },
		/* the header alone */
		{ "| a |\n|---|", "<table><thead><tr><th>a</th></tr></thead></table>" },
		/* pipes always split cells, even inside =code= (as in org) */
		{ "| =a|b= | c |", "<table><tbody><tr><td>=a</td><td>b=</td><td>c</td></tr></tbody></table>" },
		/* no trailing pipe, indented */
		{ "  | a | b", "<table><tbody><tr><td>a</td><td>b</td></tr></tbody></table>" },
		/* text around it */
		{ "before\n| a |\nafter", "<p>before</p><table><tbody><tr><td>a</td></tr></tbody></table><p>after</p>" },
		/* cells are inline: links and code */
		{ "| [[https://x.org][x]] | ~y~ |",
		  "<table><tbody><tr><td><a href=\"https://x.org\">x</a></td><td><code>y</code></td></tr></tbody></table>" },
	};
	GString *wide;
	guint i;

	check_cases(cases, G_N_ELEMENTS(cases));

	/* past 64 columns the rest are dropped */
	wide = g_string_new(NULL);
	for (i = 0; i < 100; i++)
		g_string_append(wide, "| x ");
	{
		g_autofree gchar *html = render(wide->str);
		guint cells = 0;
		const gchar *p;

		for (p = html; (p = strstr(p, "<td>")) != NULL; p++)
			cells++;
		g_assert_cmpuint(cells, ==, 64);
	}
	g_string_free(wide, TRUE);
}

/* ── links, images, mentions ─────────────────────────────────────────── */

static void
test_links_and_images(void)
{
	static const Case cases[] = {
		{ "[[https://example.org][the docs]]", "<a href=\"https://example.org\">the docs</a>" },
		{ "[[https://example.org]]", "<a href=\"https://example.org\">https://example.org</a>" },
		{ "see [[https://x.org][*bold* link]].", "see <a href=\"https://x.org\"><strong>bold</strong> link</a>." },
		{ "[[https://e.org/?a=1&b=\"2\"][x]]", "<a href=\"https://e.org/?a=1&amp;b=&quot;2&quot;\">x</a>" },
		{ "[[mailto:a@example.org][mail]]", "<a href=\"mailto:a@example.org\">mail</a>" },
		{ "[[ https://x.org ][spaced]]", "<a href=\"https://x.org\">spaced</a>" },
		/* refused schemes: the text stays, the link goes */
		{ "[[javascript:alert(1)][click]]", "click" },
		{ "[[data:text/html,hi]]", "data:text/html,hi" },
		{ "[[file:///etc/passwd][pw]]", "pw" },
		/* an mxc:// target with no description is an image; others are not */
		{ "[[mxc://example.org/abc123]]", "<img src=\"mxc://example.org/abc123\" alt=\"mxc://example.org/abc123\">" },
		{ "[[mxc://example.org/a/../b]]", "mxc://example.org/a/../b" },
		{ "[[https://evil.example/cat.png]]",
		  "<a href=\"https://evil.example/cat.png\">https://evil.example/cat.png</a>" },
		/* two links on a line */
		{ "[[https://a.org][a]] and [[https://b.org][b]]",
		  "<a href=\"https://a.org\">a</a> and <a href=\"https://b.org\">b</a>" },
		/* a mention inside a description is not linked twice */
		{ "[[https://x.org][@alice:example.org]]", "<a href=\"https://x.org\">@alice:example.org</a>" },
	};

	check_cases(cases, G_N_ELEMENTS(cases));
}

static void
test_mentions(void)
{
	g_autoptr(GHashTable) names = g_hash_table_new(g_str_hash, g_str_equal);
	g_autofree gchar *body = NULL;
	g_autofree gchar *html = NULL;
	g_auto(GStrv) mentions = NULL;
	g_autofree gchar *emph = NULL;
	g_autofree gchar *room = NULL;

	g_hash_table_insert(names, "@alice:example.org", "Alice <Liddell>");
	g_assert_true(lattice_org_render_mentions("hi @alice:example.org, *@alice:example.org* and @bob:example.org "
	                                          "in #room:example.org =@carol:example.org=",
	                                          names, &body, &html, &mentions));
	g_assert_nonnull(strstr(html, "<a href=\"https://matrix.to/#/@alice:example.org\">Alice &lt;Liddell&gt;</a>"));
	g_assert_nonnull(strstr(html, "<strong><a href=\"https://matrix.to/#/@alice:example.org\">"));
	g_assert_nonnull(strstr(html, "<a href=\"https://matrix.to/#/@bob:example.org\">@bob:example.org</a>"));
	g_assert_nonnull(strstr(html, "<a href=\"https://matrix.to/#/#room:example.org\">#room:example.org</a>"));
	g_assert_nonnull(strstr(html, "<code>@carol:example.org</code>"));
	/* in order, each once, code excluded */
	g_assert_cmpuint(g_strv_length(mentions), ==, 2);
	g_assert_cmpstr(mentions[0], ==, "@alice:example.org");
	g_assert_cmpstr(mentions[1], ==, "@bob:example.org");
	g_assert_cmpstr(body, ==, "hi @alice:example.org, *@alice:example.org* and @bob:example.org in "
	                          "#room:example.org =@carol:example.org=");
	{
		g_autofree gchar *shown = sanitized(html);

		g_assert_cmpstr(shown, ==, html);
	}
	g_clear_pointer(&mentions, g_strfreev);

	/* a lone mention is formatting (it becomes a link) */
	room = render("#room:example.org");
	g_assert_cmpstr(room, ==, "<a href=\"https://matrix.to/#/#room:example.org\">#room:example.org</a>");
	/* in a table cell and a list item, in order */
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&html, g_free);
	g_assert_true(lattice_org_render_mentions("| @bob:example.org |\n- @alice:example.org", NULL, &body, &html,
	                                          &mentions));
	g_assert_cmpuint(g_strv_length(mentions), ==, 2);
	g_assert_cmpstr(mentions[0], ==, "@bob:example.org");
	g_assert_cmpstr(mentions[1], ==, "@alice:example.org");
	g_clear_pointer(&mentions, g_strfreev);

	/* nothing to mention: an empty list */
	g_assert_false(lattice_org_render_mentions("plain words", NULL, NULL, NULL, &mentions));
	g_assert_cmpuint(g_strv_length(mentions), ==, 0);

	/* an emphasised mention keeps its pill */
	emph = render("/@bob:example.org/");
	g_assert_cmpstr(emph, ==, "<em><a href=\"https://matrix.to/#/@bob:example.org\">@bob:example.org</a></em>");
}

/* ── hostile input ───────────────────────────────────────────────────── */

static void
test_raw_html_escaped(void)
{
	static const Case cases[] = {
		{ "<script>alert(1)</script> *x*", "&lt;script&gt;alert(1)&lt;/script&gt; <strong>x</strong>" },
		{ "*<b>x</b>*", "<strong>&lt;b&gt;x&lt;/b&gt;</strong>" },
		{ "[[https://x.org][<img src=x onerror=y>]]", "<a href=\"https://x.org\">&lt;img src=x onerror=y&gt;</a>" },
		{ "| <td>x</td> |", "<table><tbody><tr><td>&lt;td&gt;x&lt;/td&gt;</td></tr></tbody></table>" },
		{ "#+begin_src html\n<script>\n#+end_src", "<pre><code class=\"language-html\">&lt;script&gt;\n</code></pre>" },
	};

	check_cases(cases, G_N_ELEMENTS(cases));
}

/* Renders @text and checks only that it comes back valid and sanitizer-clean. */
static void
render_bounded(
	const gchar *text
){
	g_autofree gchar *html = render(text);

	if (html != NULL)
		g_assert_true(g_utf8_validate(html, -1, NULL));
}

/* A string of @unit repeated to just under the size cap. */
static gchar *
fill(
	const gchar *unit
){
	GString *s = g_string_new(NULL);
	gsize n = strlen(unit);

	while (s->len + n <= LATTICE_MARKDOWN_MAX_INPUT)
		g_string_append(s, unit);
	return g_string_free(s, FALSE);
}

static void
test_hostile_input(void)
{
	static const gchar bad[] = "*b\xff\xfe* \xc3";
	static const gchar *units[] = { "*a ", "/a ", "=a ", "~a ", "_a ", "+a ", "[[a][", "[[", "]]",
	                                "*a\n", "@a:b @ #", "| x ", "- ", "#+begin_quote\n", "\\\\\n", NULL };
	g_autofree gchar *body = NULL;
	g_autofree gchar *html = NULL;
	GString *deep;
	guint i;

	/* invalid UTF-8 is repaired on both sides */
	g_assert_true(lattice_org_render(bad, &body, &html));
	g_assert_true(g_utf8_validate(body, -1, NULL));
	g_assert_true(g_utf8_validate(html, -1, NULL));

	/* deeply nested lists: bounded depth, valid output */
	deep = g_string_new(NULL);
	for (i = 0; i < 3000; i++)
	{
		guint k;

		for (k = 0; k < i; k++)
			g_string_append_c(deep, ' ');
		g_string_append(deep, "- x\n");
	}
	render_bounded(deep->str);
	g_string_free(deep, TRUE);

	/* nested quote blocks */
	deep = g_string_new(NULL);
	for (i = 0; i < 5000; i++)
		g_string_append(deep, "#+begin_quote\n");
	g_string_append(deep, "x\n");
	for (i = 0; i < 5000; i++)
		g_string_append(deep, "#+end_quote\n");
	render_bounded(deep->str);
	g_string_free(deep, TRUE);

	/* nested emphasis: bounded recursion */
	deep = g_string_new(NULL);
	for (i = 0; i < 2000; i++)
		g_string_append(deep, (i % 2 == 0) ? "*" : "/");
	g_string_append(deep, "x");
	for (i = 2000; i > 0; i--)
		g_string_append(deep, ((i - 1) % 2 == 0) ? "*" : "/");
	render_bounded(deep->str);
	g_string_free(deep, TRUE);

	/* a line full of markers, brackets or sigils stays linear */
	for (i = 0; units[i] != NULL; i++)
	{
		g_autofree gchar *text = fill(units[i]);
		clock_t start = clock();

		render_bounded(text);
		/* generous: quadratic behaviour takes minutes here.  The
		 * program's own processor time: what else the computer is busy
		 * with does not count */
		g_assert_cmpint((gint64)(clock() - start) * G_USEC_PER_SEC / CLOCKS_PER_SEC, <,
		                lattice_test_patience(10));
	}

	/* exactly at the cap: rendered; one byte over: sent as typed */
	{
		g_autofree gchar *at_cap = g_strnfill(LATTICE_MARKDOWN_MAX_INPUT, 'a');
		g_autofree gchar *over = NULL;

		memcpy(at_cap, "*b* ", 4);
		g_clear_pointer(&html, g_free);
		g_assert_true(lattice_org_render(at_cap, NULL, &html));
		over = g_strconcat(at_cap, "a", NULL);
		g_clear_pointer(&body, g_free);
		g_clear_pointer(&html, g_free);
		g_assert_false(lattice_org_render(over, &body, &html));
		g_assert_cmpstr(body, ==, over);
		g_assert_null(html);
	}

	/* empty and whitespace-only */
	g_assert_null(lattice_org_to_html(""));
	g_assert_null(lattice_org_to_html(" \n\t\n "));
}

/* ── round trip with "Copy as org" ───────────────────────────────────── */

static void
test_round_trip(void)
{
	/* org -> HTML -> org (lattice_html_to_org) -> HTML is a fixed point */
	static const gchar *corpus[] = {
		"*bold* /it/ _u_ +s+ =code=",
		"[[https://example.org][docs]]",
		"* Heading\nbody",
		"- a\n- b",
		"1. x\n2. y",
		"#+begin_src c\nint x;\n#+end_src",
		"#+begin_quote\nhi\n#+end_quote",
		"| a | b |\n|---+---|\n| 1 | 2 |",
		"a\n\n-----\n\nb",
		"line one\nline two *and bold*",
		"- a\n  - b\n- c",
		NULL
	};
	guint i;

	for (i = 0; corpus[i] != NULL; i++)
	{
		g_autofree gchar *first = render(corpus[i]);
		g_autofree gchar *org = NULL;
		g_autofree gchar *second = NULL;

		g_assert_nonnull(first);
		org = lattice_html_to_org(first);
		second = render(org);
		if (g_strcmp0(first, second) != 0)
			g_error("round trip of %s\n  html  %s\n  org   %s\n  again %s", corpus[i], first, org, second);
	}
}

/* ── a seeded sweep over org's metacharacters ────────────────────────── */

static void
test_sweep(void)
{
	static const gchar alphabet[] = "*/_+=~[]|:-#\n \\abc@.,()0123";
	g_autoptr(GHashTable) names = g_hash_table_new(g_str_hash, g_str_equal);
	GRand *rand;
	guint i;

	g_hash_table_insert(names, "@a:b.c", "A");
	rand = g_rand_new_with_seed(0x0de7a11);
	for (i = 0; i < 5000; i++)
	{
		g_autofree gchar *body = NULL;
		g_autofree gchar *html = NULL;
		g_auto(GStrv) mentions = NULL;
		GString *text;
		guint len;
		guint k;

		text = g_string_new(NULL);
		len = (guint)g_rand_int_range(rand, 0, 160);
		for (k = 0; k < len; k++)
			g_string_append_c(text, alphabet[g_rand_int_range(rand, 0, (gint32)(sizeof alphabet - 1))]);
		/* sometimes a block opener in front */
		if (g_rand_int_range(rand, 0, 8) == 0)
			g_string_prepend(text, "#+begin_src c\n");
		if (g_rand_int_range(rand, 0, 8) == 0)
			g_string_prepend(text, "#+begin_quote\n");

		lattice_org_render_mentions(text->str, names, &body, &html, &mentions);
		g_assert_cmpstr(body, ==, text->str);
		g_assert_nonnull(mentions);
		if (html != NULL)
		{
			g_autofree gchar *shown = sanitized(html);

			g_assert_true(g_utf8_validate(html, -1, NULL));
			if (shown != NULL && g_strcmp0(shown, html) != 0)
				g_error("sweep %u: %s\n  html      %s\n  sanitized %s", i, text->str, html, shown);
		}
		g_string_free(text, TRUE);
	}
	g_rand_free(rand);
}

/* ── LatticeComposerSyntax ───────────────────────────────────────────── */

static void
test_syntax_enum(void)
{
	g_autoptr(GEnumClass) klass = g_type_class_ref(LATTICE_TYPE_COMPOSER_SYNTAX);

	g_assert_cmpint(lattice_composer_syntax_from_string("org"), ==, LATTICE_COMPOSER_SYNTAX_ORG);
	g_assert_cmpint(lattice_composer_syntax_from_string("ORG"), ==, LATTICE_COMPOSER_SYNTAX_ORG);
	g_assert_cmpint(lattice_composer_syntax_from_string("markdown"), ==, LATTICE_COMPOSER_SYNTAX_MARKDOWN);
	g_assert_cmpint(lattice_composer_syntax_from_string("rst"), ==, LATTICE_COMPOSER_SYNTAX_MARKDOWN);
	g_assert_cmpint(lattice_composer_syntax_from_string(NULL), ==, LATTICE_COMPOSER_SYNTAX_MARKDOWN);
	g_assert_cmpstr(lattice_composer_syntax_to_string(LATTICE_COMPOSER_SYNTAX_ORG), ==, "org");
	g_assert_cmpstr(lattice_composer_syntax_to_string(LATTICE_COMPOSER_SYNTAX_MARKDOWN), ==, "markdown");
	g_assert_cmpstr(g_enum_get_value(klass, LATTICE_COMPOSER_SYNTAX_ORG)->value_nick, ==, "org");
	g_assert_cmpstr(g_enum_get_value(klass, LATTICE_COMPOSER_SYNTAX_MARKDOWN)->value_nick, ==, "markdown");
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/org/plain", test_plain_passthrough);
	g_test_add_func("/org/inline", test_inline);
	g_test_add_func("/org/headings", test_headings);
	g_test_add_func("/org/lists", test_lists);
	g_test_add_func("/org/blocks", test_blocks);
	g_test_add_func("/org/tables", test_tables);
	g_test_add_func("/org/links-images", test_links_and_images);
	g_test_add_func("/org/mentions", test_mentions);
	g_test_add_func("/org/raw-html", test_raw_html_escaped);
	g_test_add_func("/org/hostile", test_hostile_input);
	g_test_add_func("/org/round-trip", test_round_trip);
	g_test_add_func("/org/sweep", test_sweep);
	g_test_add_func("/org/syntax-enum", test_syntax_enum);
	return g_test_run();
}
