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
 *   - /code/style/plain, /blocks, /inline, /hostile: ui.code_style: what a
 *     message comes apart into in each look; plain is what it always was;
 *     ranges are of the text the markup shows; spoilers stay covered,
 *     hostile text escaped, the work and the widgets bounded
 *   - /code/style/live: the option redraws an open timeline
 *   - /code/style/web: the browser's rules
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

/* ── ui.code_style ───────────────────────────────────────────────────── */

static void
set_style(
	LatticeCodeStyle style
){
	lattice_render_style_set_code_style(lattice_render_style_get_default(), style);
}

/* The text @markup shows: its character data. */
static void
collect_text(
	GMarkupParseContext  *ctx,
	const gchar          *text,
	gsize                 len,
	gpointer              user_data,
	GError              **error
){
	(void)ctx;
	(void)error;
	g_string_append_len(user_data, text, (gssize)len);
}

static gchar *
shown_text(
	const gchar *markup
){
	static const GMarkupParser parser = { NULL, NULL, collect_text, NULL, NULL };
	GString *out = g_string_new(NULL);
	g_autofree gchar *wrapped = g_strdup_printf("<markup>%s</markup>", markup);
	g_autoptr(GMarkupParseContext) ctx = g_markup_parse_context_new(&parser, 0, out, NULL);

	g_assert_true(g_markup_parse_context_parse(ctx, wrapped, -1, NULL));
	g_assert_true(g_markup_parse_context_end_parse(ctx, NULL));
	return g_string_free(out, FALSE);
}

/* The inline code of a block, as its text shows it: "one|two". */
static gchar *
inline_code_of(
	LatticeRichText *rich,
	guint            block
){
	g_autofree gchar *text = shown_text(lattice_rich_text_get_block_markup(rich, block));
	GListModel *code = lattice_rich_text_get_block_inline_code(rich, block);
	GString *out = g_string_new(NULL);
	guint end = 0;
	guint i;

	for (i = 0; code != NULL && i < g_list_model_get_n_items(code); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(code, i);

		/* in order, apart, inside the text, on characters */
		g_assert_cmpuint(lattice_text_span_get_start(span), >=, end);
		end = lattice_text_span_get_end(span);
		g_assert_cmpuint(end, >, lattice_text_span_get_start(span));
		g_assert_cmpuint(end, <=, strlen(text));
		if (i > 0)
			g_string_append_c(out, '|');
		g_string_append_len(out, text + lattice_text_span_get_start(span), end - lattice_text_span_get_start(span));
	}
	g_assert_true(g_utf8_validate(out->str, -1, NULL));
	return g_string_free(out, FALSE);
}

#define A_MESSAGE \
	"<p>run <code>make</code> then</p><pre><code class=\"language-bash\">for f in *; do\n\n\techo \"$f\" # each\n" \
	"done\n</code></pre><p>and <b>look</b></p>"

/* The look lattice always had: one text, nothing set apart; a quote's
 * blocks are of quotes alone. */
static void
test_style_plain(void)
{
	g_autoptr(LatticeRichText) rich = NULL;
	g_autoptr(LatticeRichText) quoted = NULL;

	g_assert_cmpint(lattice_render_style_get_code_style(lattice_render_style_get_default()), ==,
	                LATTICE_CODE_STYLE_PLAIN);
	rich = lattice_html_sanitize(A_MESSAGE, -1, NULL);
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(rich), ==, 0);
	g_assert_null(lattice_rich_text_get_block_inline_code(rich, 0));
	g_assert_false(lattice_rich_text_get_block_is_code(rich, 0));
	g_assert_null(lattice_rich_text_get_block_language(rich, 0));

	quoted = lattice_html_sanitize("<blockquote>q</blockquote><p>a <code>b</code></p><pre>c</pre>", -1, NULL);
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(quoted), ==, 2);
	g_assert_false(lattice_rich_text_get_block_is_code(quoted, 1));
	g_assert_null(lattice_rich_text_get_block_inline_code(quoted, 1));

	g_assert_cmpint(lattice_code_style_from_string("slack"), ==, LATTICE_CODE_STYLE_SLACK);
	g_assert_cmpint(lattice_code_style_from_string("claude-code"), ==, LATTICE_CODE_STYLE_CLAUDE_CODE);
	g_assert_cmpint(lattice_code_style_from_string("theme"), ==, LATTICE_CODE_STYLE_THEME);
	g_assert_cmpint(lattice_code_style_from_string("plain"), ==, LATTICE_CODE_STYLE_PLAIN);
	g_assert_cmpint(lattice_code_style_from_string("Slack {}"), ==, LATTICE_CODE_STYLE_PLAIN);
	g_assert_cmpint(lattice_code_style_from_string(NULL), ==, LATTICE_CODE_STYLE_PLAIN);
}

/* A code block is a block, all its whitespace kept; Slack's is one colour,
 * Claude Code's highlighted; in a quote, a list, a table. */
static void
test_style_blocks(void)
{
	const LatticeCodeStyle styles[] = { LATTICE_CODE_STYLE_SLACK, LATTICE_CODE_STYLE_CLAUDE_CODE,
	                                    LATTICE_CODE_STYLE_THEME };
	const gchar *colors[] = { "#111111", "#222222", "#333333", "#444444", "#555555", "#666666", "#777777",
	                          "#888888", NULL };
	guint s;

	lattice_render_style_set_code_colors(lattice_render_style_get_default(), colors);
	for (s = 0; s < G_N_ELEMENTS(styles); s++)
	{
		g_autoptr(LatticeRichText) rich = NULL;
		g_autoptr(LatticeRichText) only = NULL;
		g_autoptr(LatticeRichText) two = NULL;
		g_autoptr(LatticeRichText) quoted = NULL;
		g_autoptr(LatticeRichText) listed = NULL;
		g_autoptr(LatticeRichText) table = NULL;
		g_autoptr(LatticeRichText) neither = NULL;
		g_autofree gchar *before = NULL;
		g_autofree gchar *code = NULL;
		g_autofree gchar *after = NULL;
		g_autofree gchar *inner = NULL;
		g_autofree gchar *item = NULL;
		const gchar *markup;

		set_style(styles[s]);
		rich = lattice_html_sanitize(A_MESSAGE, -1, NULL);
		g_assert_cmpuint(lattice_rich_text_get_n_blocks(rich), ==, 3);
		before = shown_text(lattice_rich_text_get_block_markup(rich, 0));
		code = shown_text(lattice_rich_text_get_block_markup(rich, 1));
		after = shown_text(lattice_rich_text_get_block_markup(rich, 2));
		g_assert_cmpstr(before, ==, "run make then");
		g_assert_cmpstr(code, ==, "for f in *; do\n\n\techo \"$f\" # each\ndone");
		g_assert_cmpstr(after, ==, "and look");
		g_assert_false(lattice_rich_text_get_block_is_code(rich, 0));
		g_assert_true(lattice_rich_text_get_block_is_code(rich, 1));
		g_assert_false(lattice_rich_text_get_block_is_code(rich, 2));
		g_assert_cmpstr(lattice_rich_text_get_block_language(rich, 1), ==, "bash");
		g_assert_null(lattice_rich_text_get_block_language(rich, 0));
		g_assert_null(lattice_rich_text_get_block_inline_code(rich, 1));
		markup = lattice_rich_text_get_block_markup(rich, 1);
		g_assert_nonnull(strstr(markup, "foreground=\"#111111\""));
		g_assert_nonnull(strstr(markup, "italic"));
		g_assert_nonnull(strstr(markup, "font_family=\"monospace\""));
		/* what is copied and sent on is the same in every look */
		g_assert_cmpstr(lattice_rich_text_get_text(rich), ==,
		                "run make then\n\nfor f in *; do\n\n\techo \"$f\" # each\ndone\n\nand look");

		/* no language, or one nobody highlights: still a block */
		only = lattice_html_sanitize("<pre>  x\n y</pre>", -1, NULL);
		g_assert_cmpuint(lattice_rich_text_get_n_blocks(only), ==, 1);
		g_assert_true(lattice_rich_text_get_block_is_code(only, 0));
		g_assert_null(lattice_rich_text_get_block_language(only, 0));
		/* blocks next to each other stay two */
		two = lattice_html_sanitize("<pre><code class=\"language-zig\">a</code></pre><pre>b</pre>", -1, NULL);
		g_assert_cmpuint(lattice_rich_text_get_n_blocks(two), ==, 2);
		g_assert_cmpstr(lattice_rich_text_get_block_language(two, 0), ==, "zig");
		g_assert_null(lattice_rich_text_get_block_language(two, 1));

		quoted = lattice_html_sanitize("<blockquote><p>see</p><pre>a\n\nb</pre></blockquote>mine", -1, NULL);
		g_assert_cmpuint(lattice_rich_text_get_n_blocks(quoted), ==, 3);
		g_assert_true(lattice_rich_text_get_block_is_code(quoted, 1));
		g_assert_cmpuint(lattice_rich_text_get_block_quote_depth(quoted, 1), ==, 1);
		g_assert_cmpuint(lattice_rich_text_get_block_quote_depth(quoted, 2), ==, 0);
		inner = shown_text(lattice_rich_text_get_block_markup(quoted, 1));
		g_assert_cmpstr(inner, ==, "a\n\nb");

		/* a list's indentation is no part of the code */
		listed = lattice_html_sanitize("<ul><li>do<pre>a\n  b</pre></li></ul>", -1, NULL);
		g_assert_cmpuint(lattice_rich_text_get_n_blocks(listed), ==, 2);
		item = shown_text(lattice_rich_text_get_block_markup(listed, 1));
		g_assert_cmpstr(item, ==, "a\n  b");

		/* a table's grid is monospace, but no code; its cells lose theirs */
		table = lattice_html_sanitize("<table><tr><td><code>a</code></td><td><pre>b</pre></td></tr></table>", -1, NULL);
		g_assert_cmpuint(lattice_rich_text_get_n_blocks(table), ==, 0);
		neither = lattice_html_sanitize("<p>one</p><p>two</p>", -1, NULL);
		g_assert_cmpuint(lattice_rich_text_get_n_blocks(neither), ==, 0);
	}
	set_style(LATTICE_CODE_STYLE_PLAIN);
	lattice_render_style_set_code_colors(lattice_render_style_get_default(), NULL);
}

/* The ranges of inline code are of the text the markup shows: after a
 * mention (which it pads), in two languages, across emphasis. */
static void
test_style_inline(void)
{
	g_autoptr(LatticeRichText) rich = NULL;
	g_autoptr(LatticeRichText) kinds = NULL;
	g_autoptr(LatticeRichText) spoiler = NULL;
	g_autofree gchar *code = NULL;
	g_autofree gchar *kinds_code = NULL;
	g_autofree gchar *spoiler_code = NULL;
	g_autoptr(LatticeTextSpan) link = NULL;
	g_autoptr(LatticeTextSpan) red = NULL;

	set_style(LATTICE_CODE_STYLE_SLACK);
	rich = lattice_html_sanitize("<a href=\"https://matrix.to/#/@a:b.c\">A</a> &amp; <code>gr\xc3\xbc\xc3\x9f &lt;b&gt;</code>, "
	                             "<code>a<b>b</b>c</code> <code>d</code>", -1, NULL);
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(rich), ==, 1);
	code = inline_code_of(rich, 0);
	g_assert_cmpstr(code, ==, "gr\xc3\xbc\xc3\x9f <b>|abc|d");

	/* the spaces inside are code, the ones around it are not */
	{
		g_autoptr(LatticeRichText) words = lattice_html_sanitize(
			"a <code> git  <b>status</b> -s </code> b <a href=\"https://x.org\"><code>x y</code></a>", -1, NULL);
		g_autofree gchar *words_code = inline_code_of(words, 0);

		g_assert_cmpstr(words_code, ==, "git status -s|x y");
	}

	/* a mention in code is padded: the range has all of it */
	{
		g_autoptr(LatticeRichText) mention = lattice_html_sanitize(
			"<code><a href=\"https://matrix.to/#/@\xc3\xbc:b.c\">\xc3\xbc</a></code> <code>z</code>", -1, NULL);
		g_autofree gchar *mention_code = inline_code_of(mention, 0);

		g_assert_true(g_str_has_prefix(mention_code, "\xe2\x80\x89\xc3\xbc\xe2\x80\x89"));
		g_assert_true(g_str_has_suffix(mention_code, "|z"));
	}

	/* a link and a colour of the sender's are told, to be left alone */
	kinds = lattice_html_sanitize("<a href=\"https://x.org\"><code>https://x.org</code></a> "
	                              "<font color=\"#ff0000\"><code>red</code></font>", -1, NULL);
	kinds_code = inline_code_of(kinds, 0);
	g_assert_cmpstr(kinds_code, ==, "https://x.org|red");
	link = g_list_model_get_item(lattice_rich_text_get_block_inline_code(kinds, 0), 0);
	red = g_list_model_get_item(lattice_rich_text_get_block_inline_code(kinds, 0), 1);
	g_assert_true(lattice_text_span_get_style(link) & LATTICE_TEXT_STYLE_LINK);
	g_assert_cmpstr(lattice_text_span_get_foreground(red), ==, "#ff0000");

	/* a colour on hidden code would show it */
	spoiler = lattice_html_sanitize("<span data-mx-spoiler><code>secret word</code></span> <code>open</code>", -1, NULL);
	spoiler_code = inline_code_of(spoiler, 0);
	g_assert_cmpstr(spoiler_code, ==, "open");
	g_assert_nonnull(strstr(lattice_rich_text_get_block_markup(spoiler, 0),
	                        "foreground=\"#808080\" background=\"#808080\">secret word"));
	set_style(LATTICE_CODE_STYLE_PLAIN);
}

static void
test_style_hostile(void)
{
	g_autoptr(LatticeRichText) tags = NULL;
	g_autoptr(LatticeRichText) lang = NULL;
	g_autoptr(LatticeRichText) open = NULL;
	g_autoptr(LatticeRichText) cell = NULL;
	g_autoptr(LatticeRichText) blocks = NULL;
	g_autoptr(LatticeRichText) pieces = NULL;
	g_autoptr(GString) many = g_string_new(NULL);
	g_autoptr(GString) bits = g_string_new(NULL);
	g_autofree gchar *shown = NULL;
	g_autofree gchar *code = NULL;
	guint n_code = 0;
	guint i;

	set_style(LATTICE_CODE_STYLE_CLAUDE_CODE);
	/* Pango markup in code is text */
	tags = lattice_html_sanitize("<code>&lt;/span&gt;&lt;span size='999999'&gt;&amp;amp;</code>"
	                             "<pre>&lt;/span&gt;&lt;a href=\"x\"&gt;\x1b[31m\xe2\x80\xae</pre>", -1, NULL);
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(tags), ==, 2);
	code = inline_code_of(tags, 0);
	g_assert_cmpstr(code, ==, "</span><span size='999999'>&amp;");
	shown = shown_text(lattice_rich_text_get_block_markup(tags, 1));
	g_assert_cmpstr(shown, ==, "</span><a href=\"x\">[31m");
	/* a language is a short plain word or none */
	lang = lattice_html_sanitize("<pre><code class=\"language-&lt;b&gt;\">a</code></pre>"
	                             "<pre><code class=\"language-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\">b</code></pre>",
	                             -1, NULL);
	g_assert_null(lattice_rich_text_get_block_language(lang, 0));
	g_assert_null(lattice_rich_text_get_block_language(lang, 1));
	/* never closed, nested */
	open = lattice_html_sanitize("a<pre>b<pre>c<code class=\"language-c\">d", -1, NULL);
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(open), ==, 2);
	g_assert_true(lattice_rich_text_get_block_is_code(open, 1));
	/* a block that opened in a cell the grid took back */
	cell = lattice_html_sanitize("<table><tr><td>x<pre>y</table>z<pre>w</pre>", -1, NULL);
	for (i = 0; i < lattice_rich_text_get_n_blocks(cell); i++)
		g_assert_true(markup_ok(lattice_rich_text_get_block_markup(cell, i)));

	/* thousands of blocks: a bounded number of boxes, all of the text */
	for (i = 0; i < 3000; i++)
		g_string_append(many, "<pre>x</pre>y");
	blocks = lattice_html_sanitize(many->str, (gssize)many->len, NULL);
	for (i = 0; i < lattice_rich_text_get_n_blocks(blocks); i++)
	{
		g_assert_true(markup_ok(lattice_rich_text_get_block_markup(blocks, i)));
		if (lattice_rich_text_get_block_is_code(blocks, i))
			n_code++;
	}
	g_assert_cmpuint(n_code, ==, 64);
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(blocks), ==, 128);
	g_assert_cmpuint(lattice_rich_text_get_steps_internal(blocks), <=, 4 * many->len);
	/* and of pieces of inline code */
	for (i = 0; i < 3000; i++)
		g_string_append(bits, "<code>x</code>y");
	pieces = lattice_html_sanitize(bits->str, (gssize)bits->len, NULL);
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(pieces), ==, 1);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_rich_text_get_block_inline_code(pieces, 0)), ==,
	                 LATTICE_RICH_TEXT_MAX_INLINE_CODE);
	g_assert_cmpuint(lattice_rich_text_get_steps_internal(pieces), <=, 4 * bits->len);
	set_style(LATTICE_CODE_STYLE_PLAIN);
}

/* The option, through the app: an open timeline is drawn again at once. */
static void
test_style_live(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:example.org");
	g_autoptr(LatticeEventData) data = lattice_event_data_new("$style", "@bob:example.org", 1000,
	                                                          LATTICE_TIMELINE_ITEM_KIND_TEXT);
	LatticeTimelineItem *item;

	/* the user's theme, unless the corporate look is asked for */
	app = lattice_app_new(config);
	g_assert_cmpint(lattice_render_style_get_code_style(lattice_render_style_get_default()), ==,
	                LATTICE_CODE_STYLE_THEME);
	g_assert_true(lattice_config_set_boolean(config, "ui.corporate_code_style", TRUE, NULL));
	g_assert_cmpint(lattice_render_style_get_code_style(lattice_render_style_get_default()), ==,
	                LATTICE_CODE_STYLE_SLACK);
	g_assert_true(lattice_config_set_boolean(config, "ui.corporate_code_style", FALSE, NULL));
	g_assert_cmpint(lattice_render_style_get_code_style(lattice_render_style_get_default()), ==,
	                LATTICE_CODE_STYLE_THEME);
	/* a choice from before there was a theme look stays */
	g_assert_true(lattice_config_set_string(config, "ui.code_style", "slack", NULL));
	g_assert_cmpint(lattice_render_style_get_code_style(lattice_render_style_get_default()), ==,
	                LATTICE_CODE_STYLE_SLACK);
	lattice_event_data_set_body(data, "`a`", "<code>a</code>");
	lattice_timeline_model_append_event(timeline, data);
	item = lattice_timeline_model_lookup(timeline, "$style", NULL);
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(lattice_timeline_item_get_rich_text(item)), ==, 1);
	g_assert_true(lattice_config_set_string(config, "ui.code_style", "plain", NULL));
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(lattice_timeline_item_get_rich_text(item)), ==, 0);
	g_assert_true(lattice_config_set_string(config, "ui.code_style", "claude-code", NULL));
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(lattice_timeline_item_get_rich_text(item)), ==, 1);
	/* another value is refused, and changes nothing */
	g_assert_false(lattice_config_set_string(config, "ui.code_style", "teams", NULL));
	g_assert_cmpint(lattice_render_style_get_code_style(lattice_render_style_get_default()), ==,
	                LATTICE_CODE_STYLE_CLAUDE_CODE);
	set_style(LATTICE_CODE_STYLE_PLAIN);
}

/* The browser: colours of the theme only, and no code shown through a
 * spoiler by a colour of its own. */
static void
test_style_web(void)
{
	const LatticeCodeStyle styles[] = { LATTICE_CODE_STYLE_SLACK, LATTICE_CODE_STYLE_CLAUDE_CODE,
	                                    LATTICE_CODE_STYLE_THEME };
	guint i;

	g_assert_cmpstr(lattice_code_style_get_web_css(LATTICE_CODE_STYLE_PLAIN), ==, "");
	for (i = 0; i < G_N_ELEMENTS(styles); i++)
	{
		const gchar *css = lattice_code_style_get_web_css(styles[i]);
		const gchar *p;
		gint depth = 0;

		g_assert_null(strstr(css, "#"));
		g_assert_null(strstr(css, "url("));
		/* inline code stands on a ground of its own in all of them */
		g_assert_nonnull(strstr(css, "background: color-mix("));
		g_assert_nonnull(strstr(css, "[data-mx-spoiler] code { color: inherit;"));
		/* only the corporate look has colours of its own */
		g_assert_true((strstr(css, "rgb(") != NULL) == (styles[i] == LATTICE_CODE_STYLE_SLACK));
		for (p = css; *p != '\0'; p++)
		{
			depth += (*p == '{') - (*p == '}');
			g_assert_true(depth == 0 || depth == 1);
		}
		g_assert_cmpint(depth, ==, 0);
	}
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
	g_test_add_func("/code/style/plain", test_style_plain);
	g_test_add_func("/code/style/blocks", test_style_blocks);
	g_test_add_func("/code/style/inline", test_style_inline);
	g_test_add_func("/code/style/hostile", test_style_hostile);
	g_test_add_func("/code/style/live", test_style_live);
	g_test_add_func("/code/style/web", test_style_web);
	return g_test_run();
}
