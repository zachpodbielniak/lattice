/* test-render-sanitizer.c - the inbound HTML allowlist, adversarially
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every case runs through check_invariants(): the sanitized HTML holds
 * only allowlisted tags and attributes and is balanced, the Pango markup
 * holds only the tags lattice emits and is balanced, and all three
 * outputs are valid UTF-8.  The cases then check what was kept.
 */

#include <lattice.h>
#include <string.h>

static const gchar * const allowed_attrs[] = {
	"data-mx-bg-color", "data-mx-color", "color", "href", "target", "width", "height", "alt",
	"title", "src", "start", "class", "data-mx-spoiler", "data-mx-maths", NULL
};

static gboolean
is_void(
	const gchar *name
){
	return strcmp(name, "br") == 0 || strcmp(name, "hr") == 0 || strcmp(name, "img") == 0;
}

/*
 * check_html:
 *
 * A small strict parser over the sanitizer's output: every tag must be
 * allowlisted, every attribute allowlisted and double-quoted, every
 * value free of raw '<' and '"', every element closed in order.
 */
static void
check_html(
	const gchar *html
){
	g_autoptr(GPtrArray) stack = g_ptr_array_new_with_free_func(g_free);
	const gchar *p;

	g_assert_true(g_utf8_validate(html, -1, NULL));
	for (p = html; *p != '\0'; p++)
	{
		gboolean closing;
		const gchar *start;
		g_autofree gchar *name = NULL;

		if (*p == '>')
			g_error("stray '>' in sanitized HTML: %s", html);
		if (*p != '<')
			continue;
		p++;
		closing = (*p == '/');
		if (closing)
			p++;
		start = p;
		while (g_ascii_isalnum(*p))
			p++;
		name = g_strndup(start, p - start);
		if (!lattice_html_tag_is_allowed(name))
			g_error("tag <%s> is not allowed: %s", name, html);
		while (*p == ' ')
		{
			const gchar *astart;
			g_autofree gchar *aname = NULL;

			p++;
			astart = p;
			while (*p != '=' && *p != '\0')
				p++;
			aname = g_strndup(astart, p - astart);
			if (!g_strv_contains(allowed_attrs, aname))
				g_error("attribute %s is not allowed: %s", aname, html);
			g_assert_cmpint(p[1], ==, '"');
			p += 2;
			while (*p != '"' && *p != '\0')
			{
				g_assert_cmpint(*p, !=, '<');
				g_assert_cmpint(*p, !=, '>');
				p++;
			}
			g_assert_cmpint(*p, ==, '"');
			p++;
		}
		g_assert_cmpint(*p, ==, '>');
		if (closing)
		{
			g_assert_cmpuint(stack->len, >, 0);
			g_assert_cmpstr(stack->pdata[stack->len - 1], ==, name);
			g_ptr_array_remove_index(stack, stack->len - 1);
		}
		else if (!is_void(name))
			g_ptr_array_add(stack, g_steal_pointer(&name));
	}
	g_assert_cmpuint(stack->len, ==, 0);
}

/* Pango markup: only <span ...>, </span>, <a href="...">, </a>, balanced. */
static void
check_markup(
	const gchar *markup
){
	const gchar *p;
	gint spans;
	gint links;

	g_assert_true(g_utf8_validate(markup, -1, NULL));
	spans = 0;
	links = 0;
	for (p = markup; *p != '\0'; p++)
	{
		if (*p == '>')
			g_error("unescaped '>' in markup: %s", markup);
		if (*p != '<')
			continue;
		if (g_str_has_prefix(p, "<span "))
		{
			spans++;
			p = strchr(p, '>');
		}
		else if (g_str_has_prefix(p, "</span>"))
		{
			spans--;
			p += 6;
		}
		else if (g_str_has_prefix(p, "<a href=\""))
		{
			g_assert_cmpint(spans, ==, 0);
			links++;
			p = strchr(p + 9, '"');
			g_assert_nonnull(p);
			g_assert_cmpint(p[1], ==, '>');
			p++;
		}
		else if (g_str_has_prefix(p, "</a>"))
		{
			links--;
			p += 3;
		}
		else
			g_error("unexpected tag in markup: %s", p);
		g_assert_nonnull(p);
		g_assert_cmpint(spans, >=, 0);
		g_assert_cmpint(spans, <=, 1);
		g_assert_cmpint(links, >=, 0);
		g_assert_cmpint(links, <=, 1);
	}
	g_assert_cmpint(spans, ==, 0);
	g_assert_cmpint(links, ==, 0);
}

/* Spans are ordered, non-overlapping and inside the text on boundaries. */
static void
check_spans(
	LatticeRichText *rt
){
	GListModel *spans;
	const gchar *text;
	guint end;
	guint i;

	spans = lattice_rich_text_get_spans(rt);
	text = lattice_rich_text_get_text(rt);
	end = 0;
	for (i = 0; i < g_list_model_get_n_items(spans); i++)
	{
		g_autoptr(LatticeTextSpan) s = g_list_model_get_item(spans, i);

		g_assert_cmpuint(lattice_text_span_get_start(s), >=, end);
		g_assert_cmpuint(lattice_text_span_get_end(s), >, lattice_text_span_get_start(s));
		g_assert_cmpuint(lattice_text_span_get_end(s), <=, strlen(text));
		g_assert_true(g_utf8_validate(text + lattice_text_span_get_start(s),
		                              lattice_text_span_get_end(s) - lattice_text_span_get_start(s), NULL));
		end = lattice_text_span_get_end(s);
	}
}

static LatticeRichText *
sanitize_len(
	const gchar *html,
	gssize       len
){
	LatticeRichText *rt;

	rt = lattice_html_sanitize(html, len, NULL);
	check_html(lattice_rich_text_get_html(rt));
	check_markup(lattice_rich_text_get_markup(rt));
	g_assert_true(g_utf8_validate(lattice_rich_text_get_text(rt), -1, NULL));
	check_spans(rt);
	return rt;
}

static LatticeRichText *
sanitize(
	const gchar *html
){
	return sanitize_len(html, -1);
}

/* Style flags at byte @offset of the text. */
static guint
style_at(
	LatticeRichText *rt,
	guint            offset
){
	GListModel *spans;
	guint i;

	spans = lattice_rich_text_get_spans(rt);
	for (i = 0; i < g_list_model_get_n_items(spans); i++)
	{
		g_autoptr(LatticeTextSpan) s = g_list_model_get_item(spans, i);

		if (offset >= lattice_text_span_get_start(s) && offset < lattice_text_span_get_end(s))
			return lattice_text_span_get_style(s);
	}
	return 0;
}

static LatticeTextSpan *
span_at(
	LatticeRichText *rt,
	guint            offset
){
	GListModel *spans;
	guint i;

	spans = lattice_rich_text_get_spans(rt);
	for (i = 0; i < g_list_model_get_n_items(spans); i++)
	{
		LatticeTextSpan *s = g_list_model_get_item(spans, i);

		if (offset >= lattice_text_span_get_start(s) && offset < lattice_text_span_get_end(s))
			return s;
		g_object_unref(s);
	}
	return NULL;
}

/* ── the allowlist ───────────────────────────────────────────────────── */

static void
test_basic_formatting(void)
{
	g_autoptr(LatticeRichText) rt = sanitize("<b>bold</b> <i>it</i> <code>x</code> <del>gone</del> <u>u</u>");
	const gchar *text = lattice_rich_text_get_text(rt);

	g_assert_cmpstr(text, ==, "bold it x gone u");
	g_assert_cmpstr(lattice_rich_text_get_html(rt), ==,
	                "<b>bold</b> <i>it</i> <code>x</code> <del>gone</del> <u>u</u>");
	g_assert_cmpuint(style_at(rt, 0), ==, LATTICE_TEXT_STYLE_BOLD);
	g_assert_cmpuint(style_at(rt, 5), ==, LATTICE_TEXT_STYLE_ITALIC);
	g_assert_cmpuint(style_at(rt, 8), ==, LATTICE_TEXT_STYLE_CODE);
	g_assert_cmpuint(style_at(rt, 10), ==, LATTICE_TEXT_STYLE_STRIKETHROUGH);
	g_assert_cmpuint(style_at(rt, 15), ==, LATTICE_TEXT_STYLE_UNDERLINE);
	g_assert_cmpuint(style_at(rt, 4), ==, 0);
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(rt), "weight=\"bold\""));
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(rt), "font_family=\"monospace\""));
	g_assert_false(lattice_rich_text_get_truncated(rt));
	/* a space inside code is code, the one before it is not */
	{
		g_autoptr(LatticeRichText) words = lattice_html_sanitize("a <code> b  c</code> d", -1, NULL);

		g_assert_cmpstr(lattice_rich_text_get_text(words), ==, "a b c d");
		g_assert_cmpuint(style_at(words, 1), ==, 0);
		g_assert_cmpuint(style_at(words, 3), ==, LATTICE_TEXT_STYLE_CODE);
		g_assert_cmpuint(style_at(words, 5), ==, 0);
	}
}

static void
test_tag_lists(void)
{
	const gchar *allowed[] = { "font", "del", "h1", "h2", "h3", "h4", "h5", "h6", "blockquote", "p", "a",
	                           "ul", "ol", "sup", "sub", "li", "b", "i", "u", "strong", "em", "s", "code",
	                           "hr", "br", "div", "table", "thead", "tbody", "tr", "th", "td", "caption",
	                           "pre", "span", "img", "details", "summary", NULL };
	const gchar *refused[] = { "script", "style", "iframe", "object", "embed", "form", "input", "svg",
	                           "math", "link", "meta", "mx-reply", "marquee", "video", "audio", "base",
	                           "", NULL };
	guint i;

	for (i = 0; allowed[i] != NULL; i++)
		g_assert_true(lattice_html_tag_is_allowed(allowed[i]));
	g_assert_true(lattice_html_tag_is_allowed("STRONG"));
	for (i = 0; refused[i] != NULL; i++)
		g_assert_false(lattice_html_tag_is_allowed(refused[i]));
	g_assert_false(lattice_html_tag_is_allowed(NULL));

	g_assert_true(lattice_html_link_is_allowed("https://example.org/"));
	g_assert_true(lattice_html_link_is_allowed("HTTP://example.org/"));
	g_assert_true(lattice_html_link_is_allowed("mailto:a@example.org"));
	g_assert_true(lattice_html_link_is_allowed("matrix:u/alice:example.org"));
	g_assert_true(lattice_html_link_is_allowed("magnet:?xt=urn:btih:abc"));
	g_assert_true(lattice_html_link_is_allowed("ftp://example.org/f"));
	g_assert_false(lattice_html_link_is_allowed("javascript:alert(1)"));
	g_assert_false(lattice_html_link_is_allowed(" JavaScript:alert(1)"));
	g_assert_false(lattice_html_link_is_allowed("java\tscript:alert(1)"));
	g_assert_false(lattice_html_link_is_allowed("data:text/html,<script>"));
	g_assert_false(lattice_html_link_is_allowed("vbscript:x"));
	g_assert_false(lattice_html_link_is_allowed("file:///etc/passwd"));
	g_assert_false(lattice_html_link_is_allowed("/relative"));
	g_assert_false(lattice_html_link_is_allowed("//evil.example/x"));
	g_assert_false(lattice_html_link_is_allowed("mxc://server/media"));
	g_assert_false(lattice_html_link_is_allowed(""));
	g_assert_false(lattice_html_link_is_allowed(NULL));
}

/* ── script-like content ─────────────────────────────────────────────── */

static void
test_script_dropped(void)
{
	const gchar *cases[][2] = {
		{ "hi<script>alert(1)</script>there", "hithere" },
		{ "<SCRIPT>alert(1)</ScRiPt>ok", "ok" },
		{ "<script type=\"text/javascript\">var a = '</scrip' + 't>';</script>ok", "ok" },
		{ "<style>body{display:none}</style>ok", "ok" },
		{ "<style/>gone<b>still gone</b></style>ok", "ok" },
		{ "<iframe src=\"https://evil\">inner <b>x</b></iframe>after", "after" },
		{ "<object data=\"x\"><param name=a>inside</object>after", "after" },
		{ "<svg><script>alert(1)</script><text>t</text></svg>ok", "ok" },
		{ "<math><mi>x</mi></math>ok", "ok" },
		{ "<noscript><img src=x onerror=alert(1)></noscript>ok", "ok" },
		{ "<textarea><b>raw</b></textarea>ok", "ok" },
		{ "<template><b>x</b></template>ok", "ok" },
		{ "a<script>never closed", "a" },
		{ "<script", "" },
		{ "a<!-- <script>x</script> -->b", "ab" },
		{ "a<!-- unterminated", "a" },
		{ "<!DOCTYPE html><?php echo 1 ?>ok<![CDATA[x]]>", "ok" },
		{ NULL, NULL }
	};
	guint i;

	for (i = 0; cases[i][0] != NULL; i++)
	{
		g_autoptr(LatticeRichText) rt = sanitize(cases[i][0]);

		g_assert_cmpstr(lattice_rich_text_get_text(rt), ==, cases[i][1]);
		g_assert_null(strstr(lattice_rich_text_get_html(rt), "<script"));
		g_assert_null(strstr(lattice_rich_text_get_html(rt), "alert(1)"));
	}
}

/* ── links ───────────────────────────────────────────────────────────── */

static void
test_dangerous_links(void)
{
	const gchar *cases[] = {
		"<a href=\"javascript:alert(1)\">x</a>",
		"<a href=\"JaVaScRiPt:alert(1)\">x</a>",
		"<a href=\"&#106;avascript:alert(1)\">x</a>",
		"<a href=\"&#x6A;avascript:alert(1)\">x</a>",
		"<a href=\"&#0000106;&#0000097;vascript:alert(1)\">x</a>",
		"<a href=\"jav&#x09;ascript:alert(1)\">x</a>",
		"<a href=\"jav&#x0A;ascript:alert(1)\">x</a>",
		"<a href=\" javascript:alert(1)\">x</a>",
		"<a href=\"\x01javascript:alert(1)\">x</a>",
		"<a href=javascript:alert(1)>x</a>",
		"<a href='javascript:alert(1)'>x</a>",
		"<a href=\"data:text/html;base64,PHNjcmlwdD5hbGVydCgxKTwvc2NyaXB0Pg==\">x</a>",
		"<a href=\"vbscript:msgbox\">x</a>",
		"<a href=\"file:///etc/passwd\">x</a>",
		"<a href=\"/relative/path\">x</a>",
		"<a href=\"//evil.example\">x</a>",
		"<a href=\"mxc://server/media\">x</a>",
		NULL
	};
	guint i;

	for (i = 0; cases[i] != NULL; i++)
	{
		g_autoptr(LatticeRichText) rt = sanitize(cases[i]);

		g_assert_cmpstr(lattice_rich_text_get_html(rt), ==, "<a>x</a>");
		g_assert_null(strstr(lattice_rich_text_get_markup(rt), "<a"));
		g_assert_cmpstr(lattice_rich_text_get_text(rt), ==, "x");
	}
}

static void
test_link_kept_and_anti_phishing(void)
{
	g_autoptr(LatticeRichText) same = sanitize("see <a href=\"https://example.org/\">https://example.org</a> now");
	g_autoptr(LatticeRichText) differ = sanitize("<a href=\"https://evil.example/login\">https://paypal.com</a>");
	g_autoptr(LatticeRichText) words = sanitize("<a href=\"HTTPS://example.org/a\" target=\"_blank\">click</a>");
	g_autoptr(LatticeRichText) target = sanitize("<a href=\"https://example.org\" target=\"_top\">t</a>");
	g_autoptr(LatticeRichText) pill = sanitize("hi <a href=\"https://matrix.to/#/%40alice%3Aexample.org\">Alice</a>!");
	g_autoptr(LatticeRichText) mail = sanitize("<a href=\"mailto:a@example.org\">a@example.org</a>");
	g_autoptr(LatticeTextSpan) link = NULL;
	g_autoptr(LatticeTextSpan) mention = NULL;
	const gchar *text;

	/* text equal to the target: nothing added */
	g_assert_cmpstr(lattice_rich_text_get_text(same), ==, "see https://example.org now");
	g_assert_cmpstr(lattice_rich_text_get_html(same), ==,
	                "see <a href=\"https://example.org/\">https://example.org</a> now");
	link = span_at(same, 4);
	g_assert_nonnull(link);
	g_assert_cmpstr(lattice_text_span_get_link(link), ==, "https://example.org/");
	g_assert_true(lattice_text_span_get_style(link) & LATTICE_TEXT_STYLE_LINK);

	/* text that looks like a different URL: the real target is shown */
	text = lattice_rich_text_get_text(differ);
	g_assert_cmpstr(text, ==, "https://paypal.com (https://evil.example/login)");
	g_assert_cmpuint(style_at(differ, strlen("https://paypal.com ") + 1), ==, LATTICE_TEXT_STYLE_DIM);
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(differ), "(https://evil.example/login)"));
	/* and in the display HTML (the web frontend, HTML export): after the
	 * link, as plain text, never part of it; the reusable HTML (a forward,
	 * a copy, an edit) stays as the sender wrote it */
	g_assert_cmpstr(lattice_rich_text_get_display_html(differ), ==,
	                "<a href=\"https://evil.example/login\">https://paypal.com</a> (https://evil.example/login)");
	g_assert_cmpstr(lattice_rich_text_get_html(differ), ==,
	                "<a href=\"https://evil.example/login\">https://paypal.com</a>");
	g_assert_cmpstr(lattice_rich_text_get_display_html(same), ==, lattice_rich_text_get_html(same));

	g_assert_cmpstr(lattice_rich_text_get_text(words), ==, "click (https://example.org/a)");
	g_assert_cmpstr(lattice_rich_text_get_html(words), ==,
	                "<a href=\"https://example.org/a\" target=\"_blank\">click</a>");
	g_assert_cmpstr(lattice_rich_text_get_display_html(words), ==,
	                "<a href=\"https://example.org/a\" target=\"_blank\">click</a> (https://example.org/a)");
	g_assert_cmpstr(lattice_rich_text_get_html(target), ==, "<a href=\"https://example.org\">t</a>");

	/* a pill shows the user id it really points at */
	g_assert_cmpstr(lattice_rich_text_get_text(pill), ==, "hi Alice (@alice:example.org)!");
	mention = span_at(pill, 3);
	g_assert_nonnull(mention);
	g_assert_true(lattice_text_span_get_style(mention) & LATTICE_TEXT_STYLE_MENTION);

	g_assert_cmpstr(lattice_rich_text_get_text(mail), ==, "a@example.org");
}

/* What is unseen or reorders text (bidi overrides, C1, zero width) is
 * percent-encoded in a target: the same address, shown as it is. */
static void
test_link_target_bidi(void)
{
	g_autoptr(LatticeRichText) rt = sanitize("<a href=\"https://evil.example/&#x202e;moc.knab&#x2066;&#x9b;\xe2\x80\x8b"
	                                         "\xe2\x80\xa8/\xc3\xa9\">bank</a>");
	g_autoptr(LatticeRichText) scheme = sanitize("<a href=\"java&#x200b;script:alert(1)\">x</a>");
	const gchar *outputs[4];
	guint i;

	outputs[0] = lattice_rich_text_get_text(rt);
	outputs[1] = lattice_rich_text_get_html(rt);
	outputs[2] = lattice_rich_text_get_display_html(rt);
	outputs[3] = lattice_rich_text_get_markup(rt);
	for (i = 0; i < G_N_ELEMENTS(outputs); i++)
	{
		g_assert_null(strstr(outputs[i], "\xe2\x80"));
		g_assert_null(strstr(outputs[i], "\xe2\x81"));
		g_assert_null(strstr(outputs[i], "\xc2\x9b"));
		/* an ordinary letter stays one */
		g_assert_nonnull(strstr(outputs[i], "https://evil.example/%E2%80%AEmoc.knab%E2%81%A6"));
		g_assert_nonnull(strstr(outputs[i], "/\xc3\xa9"));
	}
	g_assert_null(strstr(lattice_rich_text_get_html(scheme), "href"));
	g_assert_false(lattice_html_link_is_allowed("java\xe2\x80\x8bscript:x"));
	g_assert_true(lattice_html_link_is_allowed("https://a.example/\xff"));
}

static void
test_attribute_injection(void)
{
	g_autoptr(LatticeRichText) quote = sanitize("<a href='https://ok.example/\" onmouseover=\"alert(1)'>x</a>");
	g_autoptr(LatticeRichText) events = sanitize("<b onclick=\"alert(1)\" ONMOUSEOVER=alert(1) style=\"x\">t</b>");
	g_autoptr(LatticeRichText) style = sanitize("<span style=\"background:url(https://track)\">x</span>");
	g_autoptr(LatticeRichText) cls = sanitize("<code class=\"language-c&quot; onclick=&quot;x\">c</code>");
	g_autoptr(LatticeRichText) cls_ok = sanitize("<code class=\"foo language-python bar\">c</code>");
	g_autoptr(LatticeRichText) dup = sanitize("<a href=\"https://first.example\" href=\"javascript:x\">d</a>");
	g_autoptr(LatticeRichText) noval = sanitize("<a href>x</a><img src>");

	g_assert_null(strstr(lattice_rich_text_get_html(quote), "onmouseover=\""));
	g_assert_nonnull(strstr(lattice_rich_text_get_html(quote), "&quot;"));
	g_assert_cmpstr(lattice_rich_text_get_html(events), ==, "<b>t</b>");
	g_assert_cmpstr(lattice_rich_text_get_html(style), ==, "<span>x</span>");
	g_assert_cmpstr(lattice_rich_text_get_html(cls), ==, "<code>c</code>");
	g_assert_cmpstr(lattice_rich_text_get_html(cls_ok), ==, "<code class=\"language-python\">c</code>");
	g_assert_cmpstr(lattice_rich_text_get_html(dup), ==, "<a href=\"https://first.example\">d</a>");
	g_assert_cmpstr(lattice_rich_text_get_html(noval), ==, "<a>x</a>");
}

/* ── images ──────────────────────────────────────────────────────────── */

static void
test_images(void)
{
	g_autoptr(LatticeRichText) remote = sanitize("<img src=\"https://evil.example/pixel.png\" alt=\"pic\">");
	g_autoptr(LatticeRichText) data = sanitize("<img src=\"data:image/png;base64,AAAA\" alt=\"d\">");
	g_autoptr(LatticeRichText) mxc = sanitize("<img src=\"mxc://example.org/AbC_12-x\" alt=\"cat\" width=\"64\""
	                                          " height=\"99999999\" onerror=\"alert(1)\">");
	g_autoptr(LatticeRichText) bad_mxc = sanitize("<img src=\"mxc://example.org/../../x\" alt=\"t\">");
	g_autoptr(LatticeRichText) noalt = sanitize("a<img src=\"mxc://s/m\">b");

	g_assert_cmpstr(lattice_rich_text_get_text(remote), ==, "[image: pic]");
	g_assert_cmpstr(lattice_rich_text_get_html(remote), ==, "pic");
	g_assert_cmpstr(lattice_rich_text_get_html(data), ==, "d");
	g_assert_cmpstr(lattice_rich_text_get_html(mxc), ==, "<img src=\"mxc://example.org/AbC_12-x\" width=\"64\" alt=\"cat\">");
	g_assert_cmpstr(lattice_rich_text_get_text(mxc), ==, "[image: cat]");
	g_assert_cmpuint(style_at(mxc, 0), ==, LATTICE_TEXT_STYLE_DIM);
	g_assert_cmpstr(lattice_rich_text_get_html(bad_mxc), ==, "t");
	g_assert_cmpstr(lattice_rich_text_get_text(noalt), ==, "a[image]b");
}

/* ── structure ───────────────────────────────────────────────────────── */

static void
test_reply_fallback_dropped(void)
{
	g_autoptr(LatticeRichText) rt = sanitize(
		"<mx-reply><blockquote><a href=\"https://matrix.to/#/!r:x/$e\">In reply to</a> "
		"<a href=\"https://matrix.to/#/@a:x\">@a:x</a><br>quoted <mx-reply>nested</mx-reply> more"
		"</blockquote></mx-reply>the actual reply");
	g_autoptr(LatticeRichText) unclosed = sanitize("<mx-reply>never closed<b>x</b>");

	g_assert_cmpstr(lattice_rich_text_get_text(rt), ==, "the actual reply");
	g_assert_cmpstr(lattice_rich_text_get_html(rt), ==, "the actual reply");
	g_assert_cmpstr(lattice_rich_text_get_text(unclosed), ==, "");
}

static void
test_unclosed_and_misnested(void)
{
	g_autoptr(LatticeRichText) open = sanitize("<b>bold <i>both");
	g_autoptr(LatticeRichText) misnest = sanitize("<b>a<i>b</b>c</i>d");
	g_autoptr(LatticeRichText) stray = sanitize("</b></i>text</p>");
	g_autoptr(LatticeRichText) broken = sanitize("ok<b class=\"x");
	g_autoptr(LatticeRichText) lt = sanitize("1 < 2 & 3 > 2 <3 <<b>x</b>");
	g_autoptr(LatticeRichText) paras = sanitize("<p>one<p>two</p>");

	g_assert_cmpstr(lattice_rich_text_get_html(open), ==, "<b>bold <i>both</i></b>");
	g_assert_cmpstr(lattice_rich_text_get_html(misnest), ==, "<b>a<i>b</i></b>cd");
	g_assert_cmpstr(lattice_rich_text_get_html(stray), ==, "text");
	g_assert_cmpstr(lattice_rich_text_get_text(broken), ==, "ok");
	g_assert_cmpstr(lattice_rich_text_get_text(lt), ==, "1 < 2 & 3 > 2 <3 <x");
	g_assert_cmpstr(lattice_rich_text_get_html(lt), ==, "1 &lt; 2 &amp; 3 &gt; 2 &lt;3 &lt;<b>x</b>");
	/* no user '<' reaches the markup unescaped */
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(lt), "1 &lt; 2 &amp; 3 &gt; 2"));
	g_assert_cmpstr(lattice_rich_text_get_html(paras), ==, "<p>one</p><p>two</p>");
	g_assert_cmpstr(lattice_rich_text_get_text(paras), ==, "one\n\ntwo");
}

static void
test_deep_nesting(void)
{
	GString *html;
	guint i;
	g_autoptr(LatticeRichText) rt = NULL;
	g_autoptr(LatticeRichText) divs = NULL;
	const gchar *p;
	guint opens;

	html = g_string_new(NULL);
	for (i = 0; i < 10000; i++)
		g_string_append(html, "<b>");
	g_string_append(html, "deep");
	for (i = 0; i < 10000; i++)
		g_string_append(html, "</b>");
	rt = sanitize(html->str);
	g_assert_cmpstr(lattice_rich_text_get_text(rt), ==, "deep");
	opens = 0;
	for (p = lattice_rich_text_get_html(rt); (p = strstr(p, "<b>")) != NULL; p++)
		opens++;
	g_assert_cmpuint(opens, <=, LATTICE_HTML_MAX_DEPTH);
	g_string_free(html, TRUE);

	html = g_string_new(NULL);
	for (i = 0; i < 10000; i++)
		g_string_append(html, "<div><blockquote><ul><li>");
	g_string_append(html, "x");
	/* bounded: whatever the nesting does, the text stops at its cap */
	divs = sanitize(html->str);
	g_assert_cmpuint(strlen(lattice_rich_text_get_text(divs)), <=, LATTICE_RICH_TEXT_MAX_TEXT + 3);
	g_string_free(html, TRUE);
}

static void
test_lists_quotes_tables(void)
{
	g_autoptr(LatticeRichText) list = sanitize("<ul><li>one</li><li>two<ol start=\"5\"><li>a</li><li>b</li></ol></li></ul>after");
	g_autoptr(LatticeRichText) quote = sanitize("<blockquote>q1<br>q2</blockquote>after");
	g_autoptr(LatticeRichText) table = sanitize("<table><caption>c</caption><thead><tr><th>a</th><th>b</th></tr></thead>"
	                                            "<tbody><tr><td>1</td><td>2</td></tr></tbody></table>");
	g_autoptr(LatticeRichText) pre = sanitize("<pre><code class=\"language-c\">\nint x;\n  y &lt; 2</code></pre>tail");
	g_autoptr(LatticeRichText) heads = sanitize("<h1>Title</h1><p>body <sup>2</sup><sub>i</sub></p><hr>end");
	g_autoptr(LatticeRichText) details = sanitize("<details><summary>More</summary>hidden</details>");
	g_autoptr(LatticeRichText) ws = sanitize("  lots   of\n\n spaces  ");

	g_assert_cmpstr(lattice_rich_text_get_text(list), ==,
	                "\xe2\x80\xa2 one\n\xe2\x80\xa2 two\n  5. a\n  6. b\nafter");
	g_assert_cmpstr(lattice_rich_text_get_html(list), ==,
	                "<ul><li>one</li><li>two<ol start=\"5\"><li>a</li><li>b</li></ol></li></ul>after");
	g_assert_cmpstr(lattice_rich_text_get_text(quote), ==, "\xe2\x96\x8e q1\n\xe2\x96\x8e q2\nafter");
	g_assert_true(style_at(quote, 4) & LATTICE_TEXT_STYLE_QUOTE);
	/* a grid: the header bold, a rule under it, all in the code font */
	g_assert_cmpstr(lattice_rich_text_get_text(table), ==,
	                "c\na \xe2\x94\x82 b\n\xe2\x94\x80\xe2\x94\x80\xe2\x94\xbc\xe2\x94\x80\xe2\x94\x80\n1 \xe2\x94\x82 2");
	g_assert_true(style_at(table, 2) & LATTICE_TEXT_STYLE_BOLD);
	g_assert_true(style_at(table, 2) & LATTICE_TEXT_STYLE_CODE);
	g_assert_cmpstr(lattice_rich_text_get_text(pre), ==, "int x;\n  y < 2\ntail");
	g_assert_true(style_at(pre, 0) & LATTICE_TEXT_STYLE_CODE);
	g_assert_nonnull(strstr(lattice_rich_text_get_html(pre), "class=\"language-c\""));
	g_assert_cmpstr(lattice_rich_text_get_text(heads), ==,
	                "Title\n\nbody 2i\n\n\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\nend");
	g_assert_true(style_at(heads, 0) & LATTICE_TEXT_STYLE_HEADING);
	g_assert_true(style_at(heads, strlen("Title\n\nbody ")) & LATTICE_TEXT_STYLE_SUPERSCRIPT);
	g_assert_cmpstr(lattice_rich_text_get_text(details), ==, "More\nhidden");
	g_assert_cmpstr(lattice_rich_text_get_text(ws), ==, "lots of spaces");
}

/*
 * Tables become aligned grids: columns padded to the widest cell (wide
 * characters count two), ragged rows padded, a nested table flattened
 * into its cell, an unclosed table still written, a link's target shown,
 * the HTML keeping the real table for the web.
 */
static void
test_table_grid(void)
{
	g_autoptr(LatticeRichText) aligned = sanitize("<table><tr><th>name</th><th>n</th></tr>"
	                                              "<tr><td>a</td><td>12345</td></tr>"
	                                              "<tr><td>\xe6\x97\xa5\xe6\x9c\xac</td></tr></table>after");
	g_autoptr(LatticeRichText) plain = sanitize("<table><tr><td>x</td><td><b>yy</b></td></tr>"
	                                            "<tr><td><a href=\"https://e.org\">l</a></td><td>z</td></tr></table>");
	g_autoptr(LatticeRichText) nested = sanitize("<table><tr><td>a<table><tr><td>b</td><td>c</td></tr></table></td>"
	                                             "<td>d</td></tr></table>");
	g_autoptr(LatticeRichText) open = sanitize("<table><tr><td>one</td><td>two");
	g_autoptr(LatticeRichText) empty = sanitize("<table></table>x");

	/* the header column pads "a" to "name", the wide cell is 4 columns */
	g_assert_cmpstr(lattice_rich_text_get_text(aligned), ==,
	                "name \xe2\x94\x82 n\n"
	                "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\xbc"
	                "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\n"
	                "a    \xe2\x94\x82 12345\n"
	                "\xe6\x97\xa5\xe6\x9c\xac \xe2\x94\x82\n"
	                "after");
	g_assert_true(style_at(aligned, 0) & LATTICE_TEXT_STYLE_BOLD);
	g_assert_false(style_at(aligned, strlen(lattice_rich_text_get_text(aligned)) - 1) & LATTICE_TEXT_STYLE_CODE);
	g_assert_nonnull(strstr(lattice_rich_text_get_html(aligned), "<th>name</th>"));

	/* no header: no rule, no bold */
	g_assert_cmpstr(lattice_rich_text_get_text(plain), ==, "x                 \xe2\x94\x82 yy\nl (https://e.org) \xe2\x94\x82 z");
	g_assert_false(style_at(plain, 0) & LATTICE_TEXT_STYLE_BOLD);
	g_assert_true(style_at(plain, 0) & LATTICE_TEXT_STYLE_CODE);

	/* the inner table's text is part of the outer cell */
	g_assert_cmpstr(lattice_rich_text_get_text(nested), ==, "a b \xe2\x94\x82 c \xe2\x94\x82 d");
	g_assert_cmpstr(lattice_rich_text_get_text(open), ==, "one \xe2\x94\x82 two");
	g_assert_cmpstr(lattice_rich_text_get_text(empty), ==, "x");
}

/*
 * Quote blocks: lines grouped by quote depth with the bars cut out, so
 * a frontend can draw the bar down every wrapped line (the bug: one bar
 * on the first line of a long quoted line).
 */
static void
test_quote_blocks(void)
{
	g_autoptr(LatticeRichText) reply = sanitize("<blockquote>a long <b>quoted</b> line</blockquote><p>my reply</p>");
	g_autoptr(LatticeRichText) nested = sanitize("<blockquote>outer<blockquote>inner</blockquote>back</blockquote>");
	g_autoptr(LatticeRichText) paras = sanitize("<blockquote><p>one</p><p>two</p></blockquote>after");
	g_autoptr(LatticeRichText) none = sanitize("<p>no</p><p>quote</p>");

	/* the bar stays in the plain text and the whole markup */
	g_assert_nonnull(strstr(lattice_rich_text_get_text(reply), "\xe2\x96\x8e a long"));
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(reply), ==, 2);
	g_assert_cmpuint(lattice_rich_text_get_block_quote_depth(reply, 0), ==, 1);
	g_assert_null(strstr(lattice_rich_text_get_block_markup(reply, 0), "\xe2\x96\x8e"));
	g_assert_nonnull(strstr(lattice_rich_text_get_block_markup(reply, 0), "a long <span weight=\"bold\">quoted</span> line"));
	g_assert_cmpuint(lattice_rich_text_get_block_quote_depth(reply, 1), ==, 0);
	g_assert_cmpstr(lattice_rich_text_get_block_markup(reply, 1), ==, "my reply");
	g_assert_null(lattice_rich_text_get_block_markup(reply, 2));

	g_assert_cmpuint(lattice_rich_text_get_n_blocks(nested), ==, 3);
	g_assert_cmpuint(lattice_rich_text_get_block_quote_depth(nested, 0), ==, 1);
	g_assert_cmpuint(lattice_rich_text_get_block_quote_depth(nested, 1), ==, 2);
	g_assert_cmpuint(lattice_rich_text_get_block_quote_depth(nested, 2), ==, 1);
	g_assert_nonnull(strstr(lattice_rich_text_get_block_markup(nested, 1), "inner"));
	g_assert_null(strstr(lattice_rich_text_get_block_markup(nested, 1), "\xe2\x96\x8e"));

	/* a blank line inside a quote stays in it */
	g_assert_cmpuint(lattice_rich_text_get_n_blocks(paras), ==, 2);
	g_assert_cmpstr(lattice_rich_text_get_block_markup(paras, 0), ==, "one\n\ntwo");

	g_assert_cmpuint(lattice_rich_text_get_n_blocks(none), ==, 0);
	g_assert_null(lattice_rich_text_get_block_markup(none, 0));
}

/*
 * Headings: each level its own size, h1 the largest (the bug: every
 * level was the same "larger", so an h2 could look like an h1); the
 * level is on the spans; a heading inside a heading takes the inner one.
 */
static void
test_heading_levels(void)
{
	g_autoptr(LatticeRichText) rt = sanitize("<h1>one</h1><h2>two</h2><h3>three</h3><h4>four</h4>"
	                                         "<h5>five</h5><h6>six</h6><p>body</p>");
	g_autoptr(LatticeRichText) nested = sanitize("<h1>a<h3>b</h3></h1>");
	static const gchar *const words[] = { "one", "two", "three", "four", "five", "six" };
	static const gchar *const sizes[] = { "150%", "130%", "115%", "105%", "100%", "90%" };
	const gchar *markup = lattice_rich_text_get_markup(rt);
	const gchar *text = lattice_rich_text_get_text(rt);
	GListModel *spans = lattice_rich_text_get_spans(rt);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(words); i++)
	{
		g_autofree gchar *expect = g_strdup_printf("size=\"%s\">%s<", sizes[i], words[i]);
		gsize at = (gsize)(strstr(text, words[i]) - text);
		guint k;
		gboolean found = FALSE;

		g_assert_nonnull(strstr(markup, expect));
		for (k = 0; k < g_list_model_get_n_items(spans); k++)
		{
			g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, k);

			if (lattice_text_span_get_start(span) <= at && at < lattice_text_span_get_end(span))
			{
				g_assert_cmpuint(lattice_text_span_get_heading_level(span), ==, i + 1);
				found = TRUE;
			}
		}
		g_assert_true(found);
	}
	/* body text is no heading */
	g_assert_false(style_at(rt, strstr(text, "body") - text) & LATTICE_TEXT_STYLE_HEADING);
	g_assert_null(strstr(markup, "size=\"larger\""));
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(nested), "size=\"115%\">b<"));
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(nested), "size=\"150%\">a"));
}

static void
test_colors_and_spoilers(void)
{
	g_autoptr(LatticeRichText) rt = sanitize("<font color=\"#FF0000\">r</font><span data-mx-color=\"red\">n</span>"
	                                         "<span data-mx-bg-color=\"#00FF00\">g</span>"
	                                         "<font color=\"#12345\">s</font>"
	                                         "<span data-mx-color=\"#0000ff\" color=\"#ffffff\">b</span>");
	g_autoptr(LatticeRichText) spoiler = sanitize("<span data-mx-spoiler=\"plot\">secret</span>");
	g_autoptr(LatticeRichText) maths = sanitize("<span data-mx-maths=\"x^2\">x2</span>");
	g_autoptr(LatticeTextSpan) red = NULL;
	g_autoptr(LatticeTextSpan) green = NULL;
	g_autoptr(LatticeTextSpan) blue = NULL;

	g_assert_cmpstr(lattice_rich_text_get_html(rt), ==,
	                "<font color=\"#ff0000\">r</font><span>n</span><span data-mx-bg-color=\"#00ff00\">g</span>"
	                "<font>s</font><span data-mx-color=\"#0000ff\">b</span>");
	red = span_at(rt, 0);
	g_assert_cmpstr(lattice_text_span_get_foreground(red), ==, "#ff0000");
	g_assert_null(span_at(rt, 1));
	green = span_at(rt, 2);
	g_assert_cmpstr(lattice_text_span_get_background(green), ==, "#00ff00");
	blue = span_at(rt, 4);
	g_assert_cmpstr(lattice_text_span_get_foreground(blue), ==, "#0000ff");
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(rt), "foreground=\"#ff0000\""));

	g_assert_cmpstr(lattice_rich_text_get_html(spoiler), ==, "<span data-mx-spoiler=\"plot\">secret</span>");
	g_assert_cmpuint(style_at(spoiler, 0), ==, LATTICE_TEXT_STYLE_SPOILER);
	g_assert_true(style_at(maths, 0) & LATTICE_TEXT_STYLE_MATHS);
}

/* ── hostile bytes ───────────────────────────────────────────────────── */

static void
test_entities(void)
{
	g_autoptr(LatticeRichText) rt = sanitize("&lt;script&gt;alert(1)&lt;/script&gt; &amp;amp; &#60;b&#62; &#x1F600; "
	                                         "&#0; &#xD800; &#99999999999999999999; &bogus; &nbsp;");
	const gchar *text = lattice_rich_text_get_text(rt);

	g_assert_true(g_str_has_prefix(text, "<script>alert(1)</script> &amp; <b> \xf0\x9f\x98\x80 "));
	g_assert_nonnull(strstr(text, "\xef\xbf\xbd \xef\xbf\xbd \xef\xbf\xbd &bogus; \xc2\xa0"));
	g_assert_null(strstr(lattice_rich_text_get_html(rt), "<script"));
	g_assert_null(strstr(lattice_rich_text_get_markup(rt), "<script"));
	g_assert_nonnull(strstr(lattice_rich_text_get_markup(rt), "&lt;script&gt;"));
}

static void
test_nul_and_invalid_utf8(void)
{
	static const gchar nul[] = "a\0<script>b</script>c<b>\0</b>";
	static const gchar bad[] = "\xff\xfe<b>x\xc3</b>\xe2\x82";
	g_autoptr(LatticeRichText) rt = sanitize_len(nul, sizeof nul - 1);
	g_autoptr(LatticeRichText) rt2 = sanitize_len(bad, sizeof bad - 1);
	g_autoptr(LatticeRichText) ctl = sanitize("a\x01\x1b[31mb\x7f\xc2\x85\xe2\x80\xae" "c\td");

	g_assert_null(strchr(lattice_rich_text_get_text(rt), 'b'));
	g_assert_nonnull(strchr(lattice_rich_text_get_text(rt), 'c'));
	g_assert_true(g_utf8_validate(lattice_rich_text_get_html(rt2), -1, NULL));
	/* escape sequences, DEL, C1 and bidi overrides never survive */
	g_assert_cmpstr(lattice_rich_text_get_text(ctl), ==, "a[31mbc d");
}

static void
test_huge_input(void)
{
	gchar *big;
	g_autoptr(LatticeRichText) rt = NULL;
	g_autoptr(LatticeRichText) amp = NULL;

	big = g_malloc(LATTICE_HTML_MAX_INPUT * 2 + 1);
	memset(big, 'a', LATTICE_HTML_MAX_INPUT * 2);
	big[LATTICE_HTML_MAX_INPUT * 2] = '\0';
	rt = sanitize(big);
	g_assert_true(lattice_rich_text_get_truncated(rt));
	g_assert_cmpuint(strlen(lattice_rich_text_get_html(rt)), <=, LATTICE_HTML_MAX_INPUT);
	g_assert_cmpuint(strlen(lattice_rich_text_get_text(rt)), <=, LATTICE_RICH_TEXT_MAX_TEXT + 3);

	/* escaping expands output: the output cap holds */
	memset(big, '&', LATTICE_HTML_MAX_INPUT);
	big[LATTICE_HTML_MAX_INPUT] = '\0';
	amp = sanitize(big);
	g_assert_cmpuint(strlen(lattice_rich_text_get_html(amp)), <=, LATTICE_HTML_MAX_OUTPUT + 16);
	g_free(big);
}

static void
test_null_and_empty(void)
{
	g_autoptr(LatticeRichText) a = sanitize(NULL);
	g_autoptr(LatticeRichText) b = sanitize("");
	g_autoptr(LatticeRichText) c = sanitize("<br><br><p></p>");

	g_assert_cmpstr(lattice_rich_text_get_text(a), ==, "");
	g_assert_cmpstr(lattice_rich_text_get_text(b), ==, "");
	g_assert_cmpstr(lattice_rich_text_get_markup(b), ==, "");
	g_assert_cmpstr(lattice_rich_text_get_text(c), ==, "");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_rich_text_get_spans(a)), ==, 0);
}

static void
test_monospace_family(void)
{
	g_autoptr(LatticeRichText) rt = lattice_html_sanitize("<code>x</code>", -1, "Iosevka \"Term\"");

	g_assert_nonnull(strstr(lattice_rich_text_get_markup(rt), "font=\"Iosevka &quot;Term&quot;\""));
	check_markup(lattice_rich_text_get_markup(rt));
}

/* A crude fuzz: random tag soup never breaks the invariants. */
static void
test_tag_soup(void)
{
	static const gchar * const pieces[] = {
		"<", ">", "</", "/>", "b", "a", "script", "mx-reply", "li", "ul", "pre", "\"", "'", "=",
		" href=", "javascript:", "https://x", "&#", "&amp;", "x", " ", "\n", "<!--", "-->",
		"<p>", "<td>", "<tr>", "<table>", "\xc3", "\xa9", "\xe2\x80\xae", "data-mx-color=#fff000",
	};
	GRand *rand;
	guint round;

	rand = g_rand_new_with_seed(0x1a77);
	for (round = 0; round < 2000; round++)
	{
		GString *s;
		guint n;
		guint i;
		LatticeRichText *rt;

		s = g_string_new(NULL);
		n = (guint)g_rand_int_range(rand, 1, 60);
		for (i = 0; i < n; i++)
			g_string_append(s, pieces[g_rand_int_range(rand, 0, G_N_ELEMENTS(pieces))]);
		rt = sanitize_len(s->str, (gssize)s->len);
		/* the word may survive as text; never as a link target */
		g_assert_null(strstr(lattice_rich_text_get_html(rt), "href=\"javascript"));
		g_assert_null(strstr(lattice_rich_text_get_markup(rt), "href=\"javascript"));
		g_object_unref(rt);
		g_string_free(s, TRUE);
	}
	g_rand_free(rand);
}

/* Mentions (users and rooms) are drawn as pills; other links are not. */
static void
test_pills(void)
{
	g_autoptr(LatticeRichText) rt = NULL;
	const gchar *html = "<a href=\"https://matrix.to/#/@bob:example.org\">Bob</a> in "
	                    "<a href=\"https://matrix.to/#/%23room:example.org\">#room</a>, see "
	                    "<a href=\"https://example.org/\">https://example.org/</a>";
	const gchar *markup;

	rt = lattice_html_sanitize(html, -1, NULL);
	markup = lattice_rich_text_get_markup(rt);
	check_markup(markup);
	g_assert_nonnull(strstr(markup, "background=\"" LATTICE_RICH_TEXT_PILL_COLOR "\""));
	g_assert_nonnull(strstr(markup, "\xe2\x80\x89" "Bob" "\xe2\x80\x89"));
	g_assert_nonnull(strstr(markup, "\xe2\x80\x89" "#room" "\xe2\x80\x89"));
	g_assert_null(strstr(markup, "\xe2\x80\x89" "https://example.org/"));
	/* the plain text carries no padding */
	g_assert_null(strstr(lattice_rich_text_get_text(rt), "\xe2\x80\x89"));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/sanitizer/basic", test_basic_formatting);
	g_test_add_func("/sanitizer/pills", test_pills);
	g_test_add_func("/sanitizer/lists", test_tag_lists);
	g_test_add_func("/sanitizer/script", test_script_dropped);
	g_test_add_func("/sanitizer/dangerous-links", test_dangerous_links);
	g_test_add_func("/sanitizer/links", test_link_kept_and_anti_phishing);
	g_test_add_func("/sanitizer/link-target-bidi", test_link_target_bidi);
	g_test_add_func("/sanitizer/attribute-injection", test_attribute_injection);
	g_test_add_func("/sanitizer/images", test_images);
	g_test_add_func("/sanitizer/mx-reply", test_reply_fallback_dropped);
	g_test_add_func("/sanitizer/unclosed", test_unclosed_and_misnested);
	g_test_add_func("/sanitizer/deep-nesting", test_deep_nesting);
	g_test_add_func("/sanitizer/structure", test_lists_quotes_tables);
	g_test_add_func("/sanitizer/table-grid", test_table_grid);
	g_test_add_func("/sanitizer/quote-blocks", test_quote_blocks);
	g_test_add_func("/sanitizer/heading-levels", test_heading_levels);
	g_test_add_func("/sanitizer/colors", test_colors_and_spoilers);
	g_test_add_func("/sanitizer/entities", test_entities);
	g_test_add_func("/sanitizer/nul-invalid-utf8", test_nul_and_invalid_utf8);
	g_test_add_func("/sanitizer/huge", test_huge_input);
	g_test_add_func("/sanitizer/empty", test_null_and_empty);
	g_test_add_func("/sanitizer/monospace", test_monospace_family);
	g_test_add_func("/sanitizer/tag-soup", test_tag_soup);
	return g_test_run();
}
