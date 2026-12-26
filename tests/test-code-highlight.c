/* test-code-highlight.c - highlighted code blocks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   - /code/c: a ```c block: keywords, types, functions, numbers,
 *     strings, comments and #include each get their token, in the spans,
 *     in the HTML (<span class="hl-...">) and, once the render style has
 *     colours, in the Pango markup
 *   - /code/languages: Python, shell, JSON, YAML keys, Lisp, a diff
 *   - /code/plain: no language, an unknown one, and inline code stay
 *     plain; hostile text stays escaped; a huge block is not slow or cut
 *   - /code/linear: hostile blocks and quotes cost work in proportion to
 *     their size (counted, not timed), and tokens are capped
 *   - /code/pieces: tokens across emphasis and in several blocks
 *   - /code/theme: every built-in theme colours every token; a theme's
 *     own lattice_code_keyword wins; comments are dimmed text
 *   - /code/rerender: a new render style (theme, code font) renders the
 *     messages of a timeline again
 */

#include <lattice.h>
#include <glib/gstdio.h>

#include <string.h>

/* Whether @markup is well-formed, balanced markup (what Pango needs). */
static gboolean
markup_ok(
	const gchar *markup
){
	static const GMarkupParser parser = { 0 };
	g_autofree gchar *wrapped = g_strdup_printf("<markup>%s</markup>", markup);
	g_autoptr(GMarkupParseContext) ctx = g_markup_parse_context_new(&parser, 0, NULL, NULL);

	return g_markup_parse_context_parse(ctx, wrapped, -1, NULL) && g_markup_parse_context_end_parse(ctx, NULL);
}

/* The token of the span covering @needle in @rich, or -1. */
static gint
token_of(
	LatticeRichText *rich,
	const gchar     *needle
){
	const gchar *text = lattice_rich_text_get_text(rich);
	const gchar *at = strstr(text, needle);
	GListModel *spans = lattice_rich_text_get_spans(rich);
	guint offset;
	guint i;

	g_assert_nonnull(at);
	offset = (guint)(at - text);
	for (i = 0; i < g_list_model_get_n_items(spans); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, i);

		if (lattice_text_span_get_start(span) <= offset && offset < lattice_text_span_get_end(span))
			return (gint)lattice_text_span_get_token(span);
	}
	return -1;
}

static void
test_c(void)
{
	const gchar *colors[] = { "#111111", "#222222", "#333333", "#444444", "#555555", "#666666", "#777777",
	                          "#888888", NULL };
	g_autoptr(LatticeRichText) rich = NULL;
	const gchar *html;

	lattice_render_style_set_code_colors(lattice_render_style_get_default(), colors);
	rich = lattice_html_sanitize("<p>look:</p><pre><code class=\"language-c\">#include &lt;stdio.h&gt;\n"
	                             "/* entry */\nint\nmain(void)\n{\n\treturn printf(\"hi %d\", 42);\n}\n"
	                             "</code></pre>", -1, NULL);
	g_assert_cmpint(token_of(rich, "#include"), ==, LATTICE_CODE_TOKEN_PREPROC);
	g_assert_cmpint(token_of(rich, "/* entry */"), ==, LATTICE_CODE_TOKEN_COMMENT);
	g_assert_cmpint(token_of(rich, "int\n"), ==, LATTICE_CODE_TOKEN_TYPE);
	g_assert_cmpint(token_of(rich, "main"), ==, LATTICE_CODE_TOKEN_FUNCTION);
	g_assert_cmpint(token_of(rich, "void"), ==, LATTICE_CODE_TOKEN_TYPE);
	g_assert_cmpint(token_of(rich, "return"), ==, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_cmpint(token_of(rich, "printf"), ==, LATTICE_CODE_TOKEN_FUNCTION);
	g_assert_cmpint(token_of(rich, "\"hi %d\""), ==, LATTICE_CODE_TOKEN_STRING);
	g_assert_cmpint(token_of(rich, "42"), ==, LATTICE_CODE_TOKEN_NUMBER);
	/* the text before the block is no code */
	g_assert_cmpint(token_of(rich, "look"), !=, LATTICE_CODE_TOKEN_KEYWORD);

	/* the HTML, for the browser */
	html = lattice_rich_text_get_html(rich);
	g_assert_nonnull(strstr(html, "<span class=\"hl-keyword\">return</span>"));
	g_assert_nonnull(strstr(html, "<span class=\"hl-preproc\">#include &lt;stdio.h&gt;</span>"));
	g_assert_nonnull(strstr(html, "<code class=\"language-c\">"));

	/* the markup, for GTK: the keyword in the style's keyword colour,
	 * the comment in italic */
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(rich), "foreground=\"#111111\""));
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(rich), "style=\"italic\""));
	g_assert_true(markup_ok(lattice_rich_text_get_markup(rich)));
	lattice_render_style_set_code_colors(lattice_render_style_get_default(), NULL);
}

static void
test_languages(void)
{
	g_autoptr(LatticeRichText) py = lattice_html_sanitize(
		"<pre><code class=\"language-python\">def f(x):\n    return None  # nothing\n</code></pre>", -1, NULL);
	g_autoptr(LatticeRichText) sh = lattice_html_sanitize(
		"<pre><code class=\"language-bash\">echo \"$HOME\" # where\nfor f in *; do :; done\n</code></pre>", -1, NULL);
	g_autoptr(LatticeRichText) json = lattice_html_sanitize(
		"<pre><code class=\"language-json\">{\"name\": \"lattice\", \"ok\": true, \"n\": 3}</code></pre>", -1, NULL);
	g_autoptr(LatticeRichText) yaml = lattice_html_sanitize(
		"<pre><code class=\"language-yaml\">ui:\n  zoom: 120 # percent\n</code></pre>", -1, NULL);
	g_autoptr(LatticeRichText) lisp = lattice_html_sanitize(
		"<pre><code class=\"language-elisp\">(defun hello () (message \"hi\"))</code></pre>", -1, NULL);
	g_autoptr(LatticeRichText) diff = lattice_html_sanitize(
		"<pre><code class=\"language-diff\">@@ -1 +1 @@\n-old\n+new\n</code></pre>", -1, NULL);

	g_assert_cmpint(token_of(py, "def"), ==, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_cmpint(token_of(py, "None"), ==, LATTICE_CODE_TOKEN_CONSTANT);
	g_assert_cmpint(token_of(py, "# nothing"), ==, LATTICE_CODE_TOKEN_COMMENT);
	g_assert_cmpint(token_of(sh, "$HOME"), ==, LATTICE_CODE_TOKEN_STRING);  /* inside the quotes */
	g_assert_cmpint(token_of(sh, "# where"), ==, LATTICE_CODE_TOKEN_COMMENT);
	g_assert_cmpint(token_of(sh, "done"), ==, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_cmpint(token_of(json, "\"name\""), ==, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_cmpint(token_of(json, "\"lattice\""), ==, LATTICE_CODE_TOKEN_STRING);
	g_assert_cmpint(token_of(json, "true"), ==, LATTICE_CODE_TOKEN_CONSTANT);
	g_assert_cmpint(token_of(yaml, "zoom"), ==, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_cmpint(token_of(yaml, "120"), ==, LATTICE_CODE_TOKEN_NUMBER);
	g_assert_cmpint(token_of(lisp, "defun"), ==, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_cmpint(token_of(lisp, "message"), ==, LATTICE_CODE_TOKEN_FUNCTION);
	/* Tallow (```tallow, the language of lattice's suet plugins) */
	{
		g_autoptr(LatticeRichText) tlw = lattice_html_sanitize(
			"<pre><code class=\"language-tallow\">import lattice;\n/* a command */\n"
			"fn on_command(ev: Event) -&gt; own ?str {\n\tlet n: i32 = 42;\n"
			"\treturn some \"hi ${ev.args}\".dup();\n}\n</code></pre>", -1, NULL);
		g_autoptr(LatticeRichText) tlw_alias = lattice_html_sanitize(
			"<pre><code class=\"language-tlw\">pure fn f() -&gt; bool = true;</code></pre>", -1, NULL);

		g_assert_cmpint(token_of(tlw, "import"), ==, LATTICE_CODE_TOKEN_KEYWORD);
		g_assert_cmpint(token_of(tlw, "/* a command */"), ==, LATTICE_CODE_TOKEN_COMMENT);
		g_assert_cmpint(token_of(tlw, "fn"), ==, LATTICE_CODE_TOKEN_KEYWORD);
		g_assert_cmpint(token_of(tlw, "on_command"), ==, LATTICE_CODE_TOKEN_FUNCTION);
		g_assert_cmpint(token_of(tlw, "Event"), ==, LATTICE_CODE_TOKEN_TYPE);
		g_assert_cmpint(token_of(tlw, "own"), ==, LATTICE_CODE_TOKEN_KEYWORD);
		g_assert_cmpint(token_of(tlw, "i32"), ==, LATTICE_CODE_TOKEN_TYPE);
		g_assert_cmpint(token_of(tlw, "42"), ==, LATTICE_CODE_TOKEN_NUMBER);
		g_assert_cmpint(token_of(tlw, "some"), ==, LATTICE_CODE_TOKEN_CONSTANT);
		g_assert_cmpint(token_of(tlw, "\"hi ${ev.args}\""), ==, LATTICE_CODE_TOKEN_STRING);
		g_assert_cmpint(token_of(tlw_alias, "pure"), ==, LATTICE_CODE_TOKEN_KEYWORD);
		g_assert_cmpint(token_of(tlw_alias, "bool"), ==, LATTICE_CODE_TOKEN_TYPE);
		g_assert_cmpint(token_of(tlw_alias, "true"), ==, LATTICE_CODE_TOKEN_CONSTANT);
	}
	g_assert_cmpint(token_of(diff, "@@"), ==, LATTICE_CODE_TOKEN_PREPROC);
	g_assert_cmpint(token_of(diff, "+new"), ==, LATTICE_CODE_TOKEN_STRING);
	g_assert_cmpint(token_of(diff, "-old"), ==, LATTICE_CODE_TOKEN_CONSTANT);
}

static void
test_plain(void)
{
	g_autoptr(LatticeRichText) none = lattice_html_sanitize("<pre><code>return 1;</code></pre>", -1, NULL);
	g_autoptr(LatticeRichText) unknown = lattice_html_sanitize(
		"<pre><code class=\"language-cobol\">return 1;</code></pre>", -1, NULL);
	g_autoptr(LatticeRichText) inline_code = lattice_html_sanitize(
		"<p>use <code class=\"language-c\">return 1;</code></p>", -1, NULL);
	g_autoptr(LatticeRichText) hostile = lattice_html_sanitize(
		"<pre><code class=\"language-html\">&lt;script&gt;alert(1)&lt;/script&gt;</code></pre>", -1, NULL);
	g_autoptr(LatticeRichText) huge = NULL;
	GString *big = g_string_new("<pre><code class=\"language-c\">");
	guint i;

	g_assert_cmpint(token_of(none, "return"), !=, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_cmpint(token_of(unknown, "return"), !=, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_cmpint(token_of(inline_code, "return"), !=, LATTICE_CODE_TOKEN_KEYWORD);
	g_assert_null(strstr(lattice_rich_text_get_html(none), "hl-"));
	/* markup in code is text: escaped in the HTML, a tag name token */
	g_assert_null(strstr(lattice_rich_text_get_html(hostile), "<script"));
	g_assert_nonnull(strstr(lattice_rich_text_get_html(hostile), "&lt;<span class=\"hl-keyword\">script</span>&gt;"));
	g_assert_cmpstr(lattice_rich_text_get_text(hostile), ==, "<script>alert(1)</script>");

	/* a block far past the limit: highlighted up to it, all text kept */
	for (i = 0; i < 20000; i++)
		g_string_append(big, "int x = 1; /* unterminated ");
	g_string_append(big, "</code></pre>");
	huge = lattice_html_sanitize(big->str, (gssize)big->len, NULL);
	g_assert_cmpint(token_of(huge, "int"), ==, LATTICE_CODE_TOKEN_TYPE);
	g_assert_true(markup_ok(lattice_rich_text_get_markup(huge)));
	g_string_free(big, TRUE);
}

/* what building the text took; exported, not public */
guint64
lattice_rich_text_get_steps_internal(
	LatticeRichText *self
);

/*
 * The work of a hostile message grows with its size, not its square: a
 * code block of single digits (a token and a gap every two bytes), and a
 * quote whose lines change depth and are blank all the time.
 */
static void
test_linear(void)
{
	GString *code = g_string_new("<pre><code class=\"language-c\">");
	GString *quotes = g_string_new(NULL);
	g_autoptr(LatticeRichText) digits = NULL;
	g_autoptr(LatticeRichText) deep = NULL;
	guint tokens = 0;
	guint i;

	while (code->len < 64 * 1024)
		g_string_append(code, "1 ");
	g_string_append(code, "</code></pre>");
	digits = lattice_html_sanitize(code->str, (gssize)code->len, NULL);
	g_assert_cmpuint(lattice_rich_text_get_steps_internal(digits), >, 1000);
	g_assert_cmpuint(lattice_rich_text_get_steps_internal(digits), <=, 4 * code->len);
	/* one block gets a bounded number of tokens, and keeps all its text */
	for (i = 0; i < g_list_model_get_n_items(lattice_rich_text_get_spans(digits)); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(lattice_rich_text_get_spans(digits), i);

		if (lattice_text_span_get_token(span) == LATTICE_CODE_TOKEN_NUMBER)
			tokens++;
	}
	g_assert_cmpuint(tokens, ==, 16384);
	g_assert_cmpuint(strlen(lattice_rich_text_get_text(digits)), >, 60 * 1024);
	g_assert_true(markup_ok(lattice_rich_text_get_markup(digits)));

	while (quotes->len < 64 * 1024)
		g_string_append(quotes, "<blockquote><b>a</b><br><br><br></blockquote>b<br><br>");
	deep = lattice_html_sanitize(quotes->str, (gssize)quotes->len, NULL);
	g_assert_cmpuint(lattice_rich_text_get_steps_internal(deep), >, 1000);
	g_assert_cmpuint(lattice_rich_text_get_steps_internal(deep), <=, 4 * quotes->len);
	g_string_free(code, TRUE);
	g_string_free(quotes, TRUE);
}

/* Tokens end where they did: across emphasis inside a block, and in two
 * blocks of one message. */
static void
test_pieces(void)
{
	g_autoptr(LatticeRichText) mixed = lattice_html_sanitize(
		"<pre><code class=\"language-c\">/* one <b>two</b> three */ return 12;</code></pre><p>return 5</p>"
		"<pre><code class=\"language-python\">return None</code></pre>", -1, NULL);
	GListModel *spans = lattice_rich_text_get_spans(mixed);
	const gchar *text = lattice_rich_text_get_text(mixed);
	guint comment = 0;
	guint end = 0;
	guint keywords = 0;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(spans); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, i);

		/* in order, never overlapping */
		g_assert_cmpuint(lattice_text_span_get_start(span), >=, end);
		end = lattice_text_span_get_end(span);
		if (lattice_text_span_get_token(span) == LATTICE_CODE_TOKEN_COMMENT)
			comment += end - lattice_text_span_get_start(span);
		if (lattice_text_span_get_token(span) == LATTICE_CODE_TOKEN_KEYWORD)
		{
			g_assert_true(g_str_has_prefix(text + lattice_text_span_get_start(span), "return"));
			g_assert_cmpuint(end - lattice_text_span_get_start(span), ==, 6);
			keywords++;
		}
	}
	g_assert_cmpuint(comment, ==, strlen("/* one two three */"));
	g_assert_cmpuint(keywords, ==, 2);
	g_assert_cmpint(token_of(mixed, "12"), ==, LATTICE_CODE_TOKEN_NUMBER);
	g_assert_cmpint(token_of(mixed, "None"), ==, LATTICE_CODE_TOKEN_CONSTANT);
}

static void
test_theme(void)
{
	const gchar *nicks[] = { "light", "dark", "catppuccin-mocha", "catppuccin-latte", "gruvbox-dark", "nord", NULL };
	g_autofree gchar *dir = g_dir_make_tmp("code-theme-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mine.css", NULL);
	g_autoptr(LatticeTheme) mine = NULL;
	g_autofree gchar *keyword = NULL;
	g_autofree gchar *comment = NULL;
	guint i;
	guint t;

	for (i = 0; nicks[i] != NULL; i++)
	{
		g_autoptr(LatticeTheme) theme = lattice_theme_lookup(nicks[i], NULL);
		g_auto(GStrv) colors = NULL;

		g_assert_nonnull(theme);
		colors = lattice_theme_get_code_colors(theme);
		g_assert_cmpuint(g_strv_length(colors), ==, LATTICE_CODE_TOKEN_COUNT - 1);
		for (t = 0; colors[t] != NULL; t++)
		{
			g_assert_cmpuint(strlen(colors[t]), ==, 7);
			g_assert_true(colors[t][0] == '#');
		}
	}
	g_assert_true(g_file_set_contents(path,
		"/* lattice-theme: Mine (dark) */\n"
		"@define-color window_bg_color #000000;\n@define-color window_fg_color #ffffff;\n"
		"@define-color accent_color #ff0000;\n@define-color lattice_code_keyword #00ff00;\n", -1, NULL));
	mine = lattice_theme_lookup("mine", dir);
	g_assert_nonnull(mine);
	keyword = lattice_theme_get_code_color(mine, LATTICE_CODE_TOKEN_KEYWORD);
	comment = lattice_theme_get_code_color(mine, LATTICE_CODE_TOKEN_COMMENT);
	g_assert_cmpstr(keyword, ==, "#00ff00");
	g_assert_cmpstr(comment, ==, "#7f7f7f");
	g_assert_null(lattice_theme_get_code_color(mine, LATTICE_CODE_TOKEN_NONE));
	g_unlink(path);
	g_rmdir(dir);
}

static void
test_rerender(void)
{
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:example.org");
	g_autoptr(LatticeEventData) data = lattice_event_data_new("$code", "@bob:example.org", 1000,
	                                                          LATTICE_TIMELINE_ITEM_KIND_TEXT);
	const gchar *red[] = { "#aa0000", NULL };
	const gchar *blue[] = { "#0000aa", NULL };
	LatticeTimelineItem *item;

	lattice_render_style_set_code_colors(lattice_render_style_get_default(), red);
	lattice_event_data_set_body(data, "```rust\nfn main() {}\n```",
	                            "<pre><code class=\"language-rust\">fn main() {}</code></pre>");
	lattice_timeline_model_append_event(timeline, data);
	item = lattice_timeline_model_lookup(timeline, "$code", NULL);
	g_assert_nonnull(strstr(lattice_timeline_item_get_markup(item), "#aa0000"));
	/* another theme: the message is drawn in its colours, and the code
	 * font follows too */
	lattice_render_style_set_code_colors(lattice_render_style_get_default(), blue);
	g_assert_nonnull(strstr(lattice_timeline_item_get_markup(item), "#0000aa"));
	g_assert_null(strstr(lattice_timeline_item_get_markup(item), "#aa0000"));
	lattice_render_style_set_monospace(lattice_render_style_get_default(), "Fira Code 13");
	g_assert_nonnull(strstr(lattice_timeline_item_get_markup(item), "font=\"Fira Code 13\""));
	lattice_render_style_set_monospace(lattice_render_style_get_default(), NULL);
	lattice_render_style_set_code_colors(lattice_render_style_get_default(), NULL);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/code/c", test_c);
	g_test_add_func("/code/languages", test_languages);
	g_test_add_func("/code/plain", test_plain);
	g_test_add_func("/code/linear", test_linear);
	g_test_add_func("/code/pieces", test_pieces);
	g_test_add_func("/code/theme", test_theme);
	g_test_add_func("/code/rerender", test_rerender);
	return g_test_run();
}
