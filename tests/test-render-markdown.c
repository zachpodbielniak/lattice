/* test-render-markdown.c - composer Markdown to formatted_body
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>
#include <string.h>

/* Renders and also checks that lattice would display what it sends. */
static gchar *
render(
	const gchar *md
){
	gchar *body;
	gchar *html;
	gboolean formatted;

	body = NULL;
	html = NULL;
	formatted = lattice_markdown_render(md, &body, &html);
	g_assert_nonnull(body);
	g_assert_true(formatted == (html != NULL));
	if (html != NULL)
	{
		g_autoptr(LatticeRichText) rt = lattice_html_sanitize(html, -1, NULL);

		/* the sanitizer keeps everything the renderer produces; it adds
		 * only the highlight spans of a code block that names its
		 * language (lattice-code-highlight.c) */
		g_autoptr(GRegex) spans = g_regex_new("<span class=\"hl-[a-z]+\">|</span>", 0, 0, NULL);
		g_autofree gchar *shown = g_regex_replace_literal(spans, lattice_rich_text_get_html(rt), -1, 0, "", 0, NULL);

		g_assert_cmpstr(shown, ==, html);
	}
	g_free(body);
	return html;
}

static void
test_plain_passthrough(void)
{
	const gchar *plain[] = { "hello world", "hello\nworld", "a & b < c > d", "just a sentence.",
	                         "12:30 is lunch", "user@example.com wrote", "<b>typed html</b>", "  padded  ",
	                         "", NULL };
	guint i;

	for (i = 0; plain[i] != NULL; i++)
	{
		g_autofree gchar *body = NULL;
		g_autofree gchar *html = NULL;

		g_assert_false(lattice_markdown_render(plain[i], &body, &html));
		g_assert_cmpstr(body, ==, plain[i]);
		g_assert_null(html);
	}
	g_assert_null(lattice_markdown_to_html(NULL));
}

static void
test_emphasis_and_code(void)
{
	g_autofree gchar *em = render("*hi* **there** _x_");
	g_autofree gchar *code = render("use `x<y && z` here");
	g_autofree gchar *fence = render("```c\nint main(void) { return 1 < 2; }\n```");
	g_autofree gchar *fence_bad = render("```c\" onclick=\"x\ncode\n```");
	g_autofree gchar *strike = render("~~gone~~ but ~~ not this");
	g_autofree gchar *heading = render("# Title\n\nbody");
	g_autofree gchar *list = render("- a\n- b\n\n1. x\n2. y");
	g_autofree gchar *olist = render("3. three\n4. four");
	g_autofree gchar *quote = render("> quoted\n\nreply");
	g_autofree gchar *hard = render("line\\\nbreak");

	g_assert_cmpstr(em, ==, "<em>hi</em> <strong>there</strong> <em>x</em>");
	g_assert_cmpstr(code, ==, "use <code>x&lt;y &amp;&amp; z</code> here");
	g_assert_cmpstr(fence, ==, "<pre><code class=\"language-c\">int main(void) { return 1 &lt; 2; }\n</code></pre>");
	g_assert_cmpstr(fence_bad, ==, "<pre><code>code\n</code></pre>");
	g_assert_cmpstr(strike, ==, "<del>gone</del> but ~~ not this");
	g_assert_cmpstr(heading, ==, "<h1>Title</h1><p>body</p>");
	g_assert_cmpstr(list, ==, "<ul><li>a</li><li>b</li></ul><ol><li>x</li><li>y</li></ol>");
	g_assert_cmpstr(olist, ==, "<ol start=\"3\"><li>three</li><li>four</li></ol>");
	g_assert_cmpstr(quote, ==, "<blockquote><p>quoted</p></blockquote><p>reply</p>");
	g_assert_cmpstr(hard, ==, "line<br>break");
}

static void
test_raw_html_escaped(void)
{
	g_autofree gchar *mixed = render("**b** <script>alert(1)</script>");
	g_autofree gchar *block = render("*x*\n\n<div onclick=\"x\">\nhi\n</div>");
	g_autofree gchar *img = render("*a* <img src=x onerror=alert(1)>");

	g_assert_cmpstr(mixed, ==, "<strong>b</strong> &lt;script&gt;alert(1)&lt;/script&gt;");
	g_assert_null(strstr(block, "<div"));
	g_assert_nonnull(strstr(block, "&lt;div onclick=&quot;x&quot;&gt;"));
	g_assert_null(strstr(img, "<img"));
}

static void
test_mentions(void)
{
	g_autofree gchar *user = render("hi @alice:example.org!");
	g_autofree gchar *room = render("join #lattice:example.org.");
	g_autofree gchar *port = render("@bob:example.org:8448 there");
	g_autofree gchar *code = render("`@alice:example.org` is code");
	g_autofree gchar *in_link = render("[@alice:example.org](https://example.org)");
	g_autofree gchar *nested = render("*@alice:example.org*");
	g_autofree gchar *body = NULL;
	g_autofree gchar *html = NULL;

	g_assert_cmpstr(user, ==, "hi <a href=\"https://matrix.to/#/@alice:example.org\">@alice:example.org</a>!");
	g_assert_cmpstr(room, ==, "join <a href=\"https://matrix.to/#/#lattice:example.org\">#lattice:example.org</a>.");
	g_assert_cmpstr(port, ==, "<a href=\"https://matrix.to/#/@bob:example.org:8448\">@bob:example.org:8448</a> there");
	g_assert_cmpstr(code, ==, "<code>@alice:example.org</code> is code");
	g_assert_cmpstr(in_link, ==, "<a href=\"https://example.org\">@alice:example.org</a>");
	g_assert_cmpstr(nested, ==, "<em><a href=\"https://matrix.to/#/@alice:example.org\">@alice:example.org</a></em>");

	/* not mentions: inside a word, no server, no localpart */
	g_assert_false(lattice_markdown_render("mail me at a@b:c please", &body, &html));
	g_clear_pointer(&body, g_free);
	g_assert_false(lattice_markdown_render("@alice: hi and @ :x", &body, &html));
}

/* Pills: display names as link text, m.mentions, the ranges a composer draws. */
/*
 * GitHub pipe tables (cmark has none): a header, a delimiter row, rows
 * until a blank line; cells inline; "\|" a pipe in a cell; short rows
 * padded, long ones cut; never inside code; the plain body as typed.
 */
static void
test_tables(void)
{
	g_autofree gchar *simple = render("| test | thing |\n| --- | --- |\n| a | b |");
	g_autofree gchar *styled = render("intro **x**\n\n|h1|`h2`|\n|:-|-:|\n|**b**|c \\| d|\n|only|\n|1|2|3|\n\nafter");
	g_autofree gchar *bare = render("a | b\n--|--\n1 | 2");
	g_autofree gchar *head_only = render("| x |\n|---|");
	g_autofree gchar *blocky = render("| n |\n|---|\n| 1. |\n| # h |");
	g_autofree gchar *fenced = render("```\n| a | b |\n|---|---|\n```");
	g_autofree gchar *mismatch = render("| a | b |\n| --- |\n| c | d |");
	g_autofree gchar *not_delim = render("| a | b |\n| -x- | --- |");
	g_autofree gchar *indented = render("    | a | b |\n    |---|---|");
	g_autoptr(GHashTable) names = g_hash_table_new(g_str_hash, g_str_equal);
	g_autofree gchar *body = NULL;
	g_autofree gchar *html = NULL;
	g_auto(GStrv) mentions = NULL;

	/* the message from the bug report */
	g_assert_cmpstr(simple, ==, "<table><thead><tr><th>test</th><th>thing</th></tr></thead>"
	                            "<tbody><tr><td>a</td><td>b</td></tr></tbody></table>");
	/* text around it as before; inline styles in cells; ragged rows */
	g_assert_cmpstr(styled, ==, "<p>intro <strong>x</strong></p>"
	                            "<table><thead><tr><th>h1</th><th><code>h2</code></th></tr></thead><tbody>"
	                            "<tr><td><strong>b</strong></td><td>c | d</td></tr>"
	                            "<tr><td>only</td><td></td></tr>"
	                            "<tr><td>1</td><td>2</td></tr></tbody></table>"
	                            "<p>after</p>");
	g_assert_cmpstr(bare, ==, "<table><thead><tr><th>a</th><th>b</th></tr></thead>"
	                          "<tbody><tr><td>1</td><td>2</td></tr></tbody></table>");
	g_assert_cmpstr(head_only, ==, "<table><thead><tr><th>x</th></tr></thead></table>");
	/* a cell that would be a block is its text */
	g_assert_nonnull(strstr(blocky, "<td>1.</td>"));
	g_assert_nonnull(strstr(blocky, "<td># h</td>"));
	/* not tables */
	g_assert_null(strstr(fenced, "<table>"));
	g_assert_nonnull(strstr(fenced, "<pre><code>| a | b |"));
	g_assert_null(mismatch != NULL ? strstr(mismatch, "<table>") : NULL);
	g_assert_null(not_delim != NULL ? strstr(not_delim, "<table>") : NULL);
	g_assert_null(strstr(indented, "<table>"));

	/* pills in cells, the body as typed */
	g_hash_table_insert(names, "@alice:example.org", "Alice");
	g_assert_true(lattice_markdown_render_mentions("| who |\n|---|\n| @alice:example.org |", names, &body, &html,
	                                               &mentions));
	g_assert_nonnull(strstr(html, "<td><a href=\"https://matrix.to/#/@alice:example.org\">Alice</a></td>"));
	g_assert_cmpuint(g_strv_length(mentions), ==, 1);
	g_assert_cmpstr(body, ==, "| who |\n|---|\n| @alice:example.org |");
}

static void
test_pills(void)
{
	g_autoptr(GHashTable) names = g_hash_table_new(g_str_hash, g_str_equal);
	g_autofree gchar *body = NULL;
	g_autofree gchar *html = NULL;
	g_auto(GStrv) mentions = NULL;
	gsize start;
	gsize end;

	g_hash_table_insert(names, "@alice:example.org", "Alice <Liddell>");
	g_assert_true(lattice_markdown_render_mentions("hi @alice:example.org, @alice:example.org and @bob:example.org "
	                                               "in #room:example.org `@carol:example.org`",
	                                               names, &body, &html, &mentions));
	g_assert_nonnull(strstr(html, "<a href=\"https://matrix.to/#/@alice:example.org\">Alice &lt;Liddell&gt;</a>"));
	g_assert_nonnull(strstr(html, "<a href=\"https://matrix.to/#/@bob:example.org\">@bob:example.org</a>"));
	g_assert_nonnull(strstr(html, "<a href=\"https://matrix.to/#/#room:example.org\">#room:example.org</a>"));
	g_assert_nonnull(strstr(html, "<code>@carol:example.org</code>"));
	g_assert_cmpuint(g_strv_length(mentions), ==, 2);
	g_assert_cmpstr(mentions[0], ==, "@alice:example.org");
	g_assert_cmpstr(mentions[1], ==, "@bob:example.org");
	g_assert_cmpstr(body, ==, "hi @alice:example.org, @alice:example.org and @bob:example.org in "
	                          "#room:example.org `@carol:example.org`");
	g_clear_pointer(&mentions, g_strfreev);

	/* nothing to mention: an empty list */
	g_assert_false(lattice_markdown_render_mentions("plain words", NULL, NULL, NULL, &mentions));
	g_assert_cmpuint(g_strv_length(mentions), ==, 0);

	/* the ranges a composer draws as pills */
	g_assert_true(lattice_markdown_next_mention("see @alice:example.org.", 0, &start, &end));
	g_assert_cmpuint(start, ==, 4);
	g_assert_cmpuint(end, ==, 22);
	g_assert_false(lattice_markdown_next_mention("see @alice:example.org.", end, &start, &end));
	g_assert_false(lattice_markdown_next_mention("mail@example.org", 0, &start, &end));
	g_assert_false(lattice_markdown_next_mention("@:", 0, &start, &end));
	g_assert_false(lattice_markdown_next_mention(NULL, 0, &start, &end));
	g_assert_false(lattice_markdown_next_mention("x", 9, &start, &end));
}

static void
test_links_and_images(void)
{
	g_autofree gchar *link = render("[docs](https://example.org/a?b=1&c=\"2\")");
	g_autofree gchar *auto_link = render("<https://example.org>");
	g_autofree gchar *js = render("[click](javascript:alert(1))");
	g_autofree gchar *data = render("[x](data:text/html,hi)");
	g_autofree gchar *remote_img = render("![a cat](https://evil.example/cat.png)");
	g_autofree gchar *mxc_img = render("![a \"cat\"](mxc://example.org/abc123)");

	g_assert_cmpstr(link, ==, "<a href=\"https://example.org/a?b=1&amp;c=&quot;2&quot;\">docs</a>");
	g_assert_cmpstr(auto_link, ==, "<a href=\"https://example.org\">https://example.org</a>");
	g_assert_cmpstr(js, ==, "click");
	g_assert_cmpstr(data, ==, "x");
	g_assert_cmpstr(remote_img, ==, "a cat");
	g_assert_cmpstr(mxc_img, ==, "<img src=\"mxc://example.org/abc123\" alt=\"a &quot;cat&quot;\">");
}

static void
test_hostile_input(void)
{
	static const gchar bad[] = "**b\xff\xfe** \xc3";
	g_autofree gchar *body = NULL;
	g_autofree gchar *html = NULL;
	GString *deep;
	guint i;

	g_assert_true(lattice_markdown_render(bad, &body, &html));
	g_assert_true(g_utf8_validate(body, -1, NULL));
	g_assert_true(g_utf8_validate(html, -1, NULL));

	/* pathological nesting: bounded time, valid output */
	deep = g_string_new(NULL);
	for (i = 0; i < 5000; i++)
		g_string_append(deep, "> ");
	g_string_append(deep, "x");
	g_clear_pointer(&html, g_free);
	html = lattice_markdown_to_html(deep->str);
	g_assert_nonnull(html);
	g_string_free(deep, TRUE);

	/* text full of mention sigils stays linear (one pass, no copies) */
	deep = g_string_new("**x** ");
	while (deep->len < LATTICE_MARKDOWN_MAX_INPUT - 8)
		g_string_append(deep, "@a:b @ #");
	g_clear_pointer(&html, g_free);
	html = lattice_markdown_to_html(deep->str);
	g_assert_nonnull(html);
	g_string_free(deep, TRUE);

	/* over the cap: sent as typed */
	deep = g_string_new(NULL);
	while (deep->len <= LATTICE_MARKDOWN_MAX_INPUT)
		g_string_append(deep, "**x** ");
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&html, g_free);
	g_assert_false(lattice_markdown_render(deep->str, &body, &html));
	g_assert_cmpstr(body, ==, deep->str);
	g_string_free(deep, TRUE);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/markdown/plain", test_plain_passthrough);
	g_test_add_func("/markdown/emphasis-code", test_emphasis_and_code);
	g_test_add_func("/markdown/raw-html", test_raw_html_escaped);
	g_test_add_func("/markdown/mentions", test_mentions);
	g_test_add_func("/markdown/pills", test_pills);
	g_test_add_func("/markdown/tables", test_tables);
	g_test_add_func("/markdown/links-images", test_links_and_images);
	g_test_add_func("/markdown/hostile", test_hostile_input);
	return g_test_run();
}
