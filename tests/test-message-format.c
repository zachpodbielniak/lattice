/* test-message-format.c - "Copy text as" (plain, Markdown, org) and permalinks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every conversion goes through the real sanitizer first (what a message
 * holds is sanitized HTML): emphasis, code and code blocks with their
 * language, headings, quotes, nested and numbered lists, links and
 * mentions, rules, tables; escaping (Markdown's markup characters,
 * backticks inside code, a | inside a cell, brackets in an org link);
 * a plain body (a reply's quoted fallback gone; Markdown escaped; org
 * kept off column 0); hostile input (unclosed tags, deep nesting, junk
 * entities) never crashes and gives text.  Permalinks: matrix.to with
 * escaped ids and at most three distinct via servers.
 */

#include <lattice.h>
#include <string.h>

/* @html as a message holds it (sanitized), in @format */
static gchar *
as(
	const gchar       *html,
	LatticeCopyFormat  format
){
	g_autoptr(LatticeRichText) rich = lattice_html_sanitize(html, -1, NULL);

	return lattice_message_copy_text("(plain body)", lattice_rich_text_get_html(rich), format);
}

static void
check(
	const gchar       *html,
	LatticeCopyFormat  format,
	const gchar       *expected
){
	g_autofree gchar *got = as(html, format);

	if (g_strcmp0(got, expected) != 0)
		g_error("%s as %d:\n--- got\n%s\n--- expected\n%s", html, format, got, expected);
}

static void
test_inline(void)
{
	const gchar *html = "<b>bold</b> <i>it</i> <u>under</u> <del>gone</del> <code>a`b</code> x<sup>2</sup>";

	check(html, LATTICE_COPY_FORMAT_MARKDOWN, "**bold** *it* under ~~gone~~ ``a`b`` x2");
	check(html, LATTICE_COPY_FORMAT_ORG, "*bold* /it/ _under_ +gone+ ~a`b~ x^{2}");
	/* org's inline code with a ~ inside uses =, with both: nothing */
	check("<code>a~b</code>", LATTICE_COPY_FORMAT_ORG, "=a~b=");
	check("<code>a~=b</code>", LATTICE_COPY_FORMAT_ORG, "a~=b");
	/* Markdown's markup characters in text are escaped */
	check("<p>snake_case *x* [y] &lt;z&gt;</p>", LATTICE_COPY_FORMAT_MARKDOWN, "snake\\_case \\*x\\* \\[y\\] \\<z\\>");
	/* HTML white space collapses */
	check("<p>a\n\n   b</p>", LATTICE_COPY_FORMAT_MARKDOWN, "a b");
}

static void
test_links(void)
{
	check("<a href=\"https://example.org/a(1)\">a link</a>", LATTICE_COPY_FORMAT_MARKDOWN,
	      "[a link](https://example.org/a%281%29)");
	check("<a href=\"https://example.org/\">https://example.org/</a>", LATTICE_COPY_FORMAT_MARKDOWN,
	      "<https://example.org/>");
	check("<a href=\"https://matrix.to/#/@alice:example.org\">Alice</a>", LATTICE_COPY_FORMAT_ORG,
	      "[[https://matrix.to/#/@alice:example.org][Alice]]");
	check("<a href=\"https://example.org/\">x [y]</a>", LATTICE_COPY_FORMAT_ORG, "[[https://example.org/][x (y)]]");
	check("<a href=\"https://example.org/\">https://example.org/</a>", LATTICE_COPY_FORMAT_ORG,
	      "[[https://example.org/]]");
}

static void
test_blocks(void)
{
	const gchar *code = "<pre><code class=\"language-c\">int main(void)\n{\n*p = 1;\n}\n</code></pre>";
	const gchar *lists = "<ul><li>one</li><li>two<ul><li>nested</li></ul></li></ul><ol start=\"3\"><li>three</li>"
	                     "<li>four</li></ol>";
	const gchar *quote = "<blockquote><p>quoted<br>line two</p></blockquote>";
	const gchar *table = "<table><thead><tr><th>a</th><th>b|c</th></tr></thead><tbody><tr><td>1</td></tr>"
	                     "</tbody></table>";

	check(code, LATTICE_COPY_FORMAT_MARKDOWN, "```c\nint main(void)\n{\n*p = 1;\n}\n```");
	/* org escapes a line starting with * inside the block */
	check(code, LATTICE_COPY_FORMAT_ORG, "#+begin_src c\nint main(void)\n{\n,*p = 1;\n}\n#+end_src");
	/* org ends a block at an indented "#+end_src" too */
	check("<pre><code>a\n  #+end_src\n\t* b\n</code></pre>", LATTICE_COPY_FORMAT_ORG,
	      "#+begin_src\na\n  ,#+end_src\n\t,* b\n#+end_src");
	/* a block holding ``` gets a longer fence */
	check("<pre><code>a\n```\nb</code></pre>", LATTICE_COPY_FORMAT_MARKDOWN, "````\na\n```\nb\n````");
	check(lists, LATTICE_COPY_FORMAT_MARKDOWN, "- one\n- two\n  - nested\n\n3. three\n4. four");
	check(lists, LATTICE_COPY_FORMAT_ORG, "- one\n- two\n  - nested\n\n3. three\n4. four");
	check(quote, LATTICE_COPY_FORMAT_MARKDOWN, "> quoted\n> line two");
	check(quote, LATTICE_COPY_FORMAT_ORG, "#+begin_quote\nquoted\nline two\n#+end_quote");
	check("<h2>Title</h2><hr><p>after</p>", LATTICE_COPY_FORMAT_MARKDOWN, "## Title\n\n---\n\nafter");
	check("<h2>Title</h2><hr><p>after</p>", LATTICE_COPY_FORMAT_ORG, "** Title\n\n-----\n\nafter");
	/* a short row is padded; a | in a cell cannot split it */
	check(table, LATTICE_COPY_FORMAT_MARKDOWN, "| a | b\\|c |\n| --- | --- |\n| 1 |  |");
	check(table, LATTICE_COPY_FORMAT_ORG, "| a | b\xc2\xa6" "c |\n|---+---|\n| 1 |  |");
}

static void
test_plain(void)
{
	g_autofree gchar *reply = lattice_message_copy_text("> <@bob:example.org> earlier\n> more\n\nmy answer", NULL,
	                                                    LATTICE_COPY_FORMAT_PLAIN);
	g_autofree gchar *quote = lattice_message_copy_text("> just a quote\n\nmine", NULL, LATTICE_COPY_FORMAT_PLAIN);
	g_autofree gchar *md = lattice_message_copy_text("use *stars* and snake_case", NULL,
	                                                 LATTICE_COPY_FORMAT_MARKDOWN);
	g_autofree gchar *org = lattice_message_copy_text("* not a heading\n#+keyword\nnormal", NULL,
	                                                  LATTICE_COPY_FORMAT_ORG);
	g_autofree gchar *plain = lattice_message_copy_text("the body", "<b>formatted</b>", LATTICE_COPY_FORMAT_PLAIN);
	g_autofree gchar *none = lattice_message_copy_text(NULL, NULL, LATTICE_COPY_FORMAT_MARKDOWN);

	/* a reply's fallback goes; a quote the sender wrote stays */
	g_assert_cmpstr(reply, ==, "my answer");
	g_assert_cmpstr(quote, ==, "> just a quote\n\nmine");
	g_assert_cmpstr(md, ==, "use \\*stars\\* and snake\\_case");
	g_assert_cmpstr(org, ==, " * not a heading\n #+keyword\nnormal");
	/* plain text is the body, not the formatted one */
	g_assert_cmpstr(plain, ==, "the body");
	g_assert_cmpstr(none, ==, "");
}

/* hostile HTML (not sanitized: the converters must cope anyway) never
 * crashes and gives the text */
static void
test_hostile(void)
{
	g_autoptr(GString) deep = g_string_new(NULL);
	g_autofree gchar *a = lattice_html_to_markdown("<b><i>unclosed <code>x");
	g_autofree gchar *b = lattice_html_to_org("</b></p>stray ends<p");
	g_autofree gchar *c = lattice_html_to_markdown("&#x110000; &#0; &bogus; &#65; &amp");
	g_autofree gchar *e = NULL;
	guint i;

	g_assert_nonnull(strstr(a, "unclosed"));
	g_assert_nonnull(strstr(b, "stray ends"));
	g_assert_nonnull(strstr(c, "A"));
	for (i = 0; i < 5000; i++)
		g_string_append(deep, "<blockquote>");
	g_string_append(deep, "deep");
	e = lattice_html_to_org(deep->str);
	g_assert_nonnull(strstr(e, "deep"));
	g_free(lattice_html_to_markdown(NULL));
}

static void
test_permalink(void)
{
	const gchar *users[] = { "@bob:matrix.org", "@me:example.org", "@x:example.org", "@y:third.org", "@z:fourth.org",
	                         NULL };
	g_autofree gchar *link = lattice_permalink_for_event("!abc:example.org", "$ev/1+2", users);
	g_autofree gchar *bare = lattice_permalink_for_event("!abc", "$e", NULL);

	/* ids escaped, the room's server first, at most three distinct */
	g_assert_cmpstr(link, ==,
	                "https://matrix.to/#/!abc:example.org/$ev%2F1%2B2?via=example.org&via=matrix.org&via=third.org");
	g_assert_cmpstr(bare, ==, "https://matrix.to/#/!abc/$e");
	g_assert_null(lattice_permalink_for_event("#alias:example.org", "$e", NULL));
	g_assert_null(lattice_permalink_for_event("!abc:example.org", "e", NULL));
	g_assert_null(lattice_permalink_for_event(NULL, NULL, NULL));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/message-format/inline", test_inline);
	g_test_add_func("/message-format/links", test_links);
	g_test_add_func("/message-format/blocks", test_blocks);
	g_test_add_func("/message-format/plain", test_plain);
	g_test_add_func("/message-format/hostile", test_hostile);
	g_test_add_func("/message-format/permalink", test_permalink);
	return g_test_run();
}
