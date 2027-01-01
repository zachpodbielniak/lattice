/* test-file-preview.c - reading a text file somebody sent
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>
#include "media/lattice-document-private.h"
#include <string.h>

static void
on_rendered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

static LatticeRichText *
render(
	const gchar  *bytes,
	gssize        length,
	const gchar  *filename,
	const gchar  *mimetype,
	GError      **error
){
	g_autoptr(GBytes) data = g_bytes_new(bytes, length < 0 ? strlen(bytes) : (gsize)length);
	g_autoptr(GAsyncResult) result = NULL;

	lattice_file_preview_render_async(data, filename, mimetype, NULL, on_rendered, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	return lattice_file_preview_render_finish(result, NULL, error);
}

static void
test_supported(void)
{
	g_assert_true(lattice_file_preview_is_supported("notes.md", NULL, 0));
	g_assert_true(lattice_file_preview_is_supported("NOTES.MD", "application/octet-stream", 2600));
	g_assert_true(lattice_file_preview_is_supported("todo.org", NULL, 10));
	g_assert_true(lattice_file_preview_is_supported("a.txt", NULL, 10));
	g_assert_true(lattice_file_preview_is_supported("server.log", NULL, 10));
	g_assert_true(lattice_file_preview_is_supported("noending", "text/plain; charset=utf-8", 10));
	g_assert_true(lattice_file_preview_is_supported(NULL, "text/markdown", 10));
	g_assert_false(lattice_file_preview_is_supported("notes.md", NULL, LATTICE_FILE_PREVIEW_MAX_BYTES + 1));
	g_assert_false(lattice_file_preview_is_supported("a.tar.zst", "application/zstd", 10));
	g_assert_true(lattice_file_preview_is_supported("a.html", NULL, LATTICE_FILE_PREVIEW_MAX_BYTES + 1));
	g_assert_false(lattice_file_preview_is_supported("a.html", NULL, LATTICE_FILE_PREVIEW_MAX_HTML_BYTES + 1));
	/* a PDF where there is somebody to read it */
#ifdef __linux__
	g_assert_true(lattice_file_preview_is_supported("a.pdf", "application/pdf", 10));
	g_assert_true(lattice_file_preview_is_supported("A.PDF", "application/octet-stream", 1024 * 1024));
	g_assert_true(lattice_file_preview_is_supported("noending", "application/pdf", 10));
	g_assert_false(lattice_file_preview_is_supported("a.pdf", "application/pdf", LATTICE_DOCUMENT_MAX_BYTES + 1));
#else
	g_assert_false(lattice_file_preview_is_supported("a.pdf", "application/pdf", 10));
#endif
	g_assert_true(lattice_file_preview_is_formatted("a.md", NULL));
	g_assert_true(lattice_file_preview_is_formatted("a.org", NULL));
	g_assert_true(lattice_file_preview_is_formatted("a.htm", NULL));
	g_assert_false(lattice_file_preview_is_formatted("a.txt", NULL));
	g_assert_false(lattice_file_preview_is_formatted("a.pdf", NULL));
	g_assert_false(lattice_file_preview_is_supported("md", NULL, 10));
	g_assert_false(lattice_file_preview_is_supported("trailing.", NULL, 10));
	g_assert_false(lattice_file_preview_is_supported(NULL, NULL, 0));
}

static void
test_markdown(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeRichText) rich = render("\xef\xbb\xbf# Title\n\nSome **bold** text\n\n- one\n- two\n", -1,
	                                         "a.md", "application/octet-stream", &error);
	g_autoptr(LatticeRichText) plain = NULL;
	g_autoptr(LatticeRichText) org = NULL;
	g_autoptr(LatticeRichText) empty = NULL;

	g_assert_no_error(error);
	g_assert_nonnull(strstr(lattice_rich_text_get_html(rich), "<h1>Title</h1>"));
	g_assert_nonnull(strstr(lattice_rich_text_get_html(rich), "<strong>bold</strong>"));
	g_assert_nonnull(strstr(lattice_rich_text_get_html(rich), "<li>"));
	g_assert_null(strstr(lattice_rich_text_get_text(rich), "**"));
	g_assert_false(lattice_rich_text_get_truncated(rich));
	plain = render("nothing to format", -1, "a.md", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_rich_text_get_text(plain), ==, "nothing to format");
	org = render("* Title\n\nSome *bold* text\n", -1, "a.org", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(lattice_rich_text_get_html(org), "bold</"));
	empty = render("", 0, "a.md", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_rich_text_get_text(empty), ==, "");
}

/* Other text is shown as it is written, whatever it says. */
static void
test_as_written(void)
{
	const gchar *text = "# not a heading\n  **stars**\t<b>tag</b> &amp; </code></pre><script>x</script>";
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeRichText) rich = render(text, -1, "a.txt", NULL, &error);
	g_autoptr(LatticeRichText) log = NULL;

	g_assert_no_error(error);
	g_assert_cmpstr(lattice_rich_text_get_text(rich), ==, text);
	g_assert_null(strstr(lattice_rich_text_get_html(rich), "<script"));
	g_assert_null(strstr(lattice_rich_text_get_html(rich), "<b>"));
	/* a name cannot add an attribute */
	log = render("x", -1, "a.txt\" onclick=\"y", "text/plain", &error);
	g_assert_no_error(error);
	g_assert_null(strstr(lattice_rich_text_get_html(log), "onclick"));
}

static void
test_hostile(void)
{
	const gchar *md = "<script>alert(1)</script>\n\n<img src=x onerror=y>\n\n"
	                  "![track](https://evil.test/pixel.png)\n\n[a](javascript:alert(1)) [b](file:///etc/passwd)\n\n"
	                  "\x1b[31mred \xe2\x80\xaetxt.exe\n\n**ok**\n";
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeRichText) rich = render(md, -1, "evil.md", NULL, &error);
	const gchar *html;

	g_assert_no_error(error);
	html = lattice_rich_text_get_html(rich);
	g_assert_null(strstr(html, "<script"));
	g_assert_null(strstr(html, "<img"));
	g_assert_null(strstr(html, "pixel.png"));
	g_assert_null(strstr(html, "href=\"javascript:"));
	g_assert_null(strstr(html, "href=\"file:"));
	g_assert_null(strchr(lattice_rich_text_get_text(rich), 0x1b));
	g_assert_null(strstr(lattice_rich_text_get_text(rich), "\xe2\x80\xae"));
	g_assert_nonnull(strstr(html, "<strong>ok</strong>"));
}

static void
test_refused(void)
{
	static const struct
	{
		const gchar *bytes;
		gssize       length;
	} binary[] = { { "\x89PNG\r\n\x1a\n\0\0\0", 11 }, { "a\0b", 3 }, { "\xff\xfe" "a\0", 4 }, { "bad \xc3\x28", 6 } };
	g_autofree gchar *large = g_strnfill(LATTICE_FILE_PREVIEW_MAX_BYTES + 1, 'a');
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(binary); i++)
	{
		g_assert_null(render(binary[i].bytes, binary[i].length, "a.md", "text/markdown", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	/* the sender said it is small */
	g_assert_null(render(large, -1, "a.txt", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
	g_clear_error(&error);
	g_assert_null(render("text", -1, "a.exe", "application/octet-stream", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

static LatticeRichText *
render_source(
	const gchar *bytes,
	const gchar *filename
){
	g_autoptr(GBytes) data = g_bytes_new(bytes, strlen(bytes));
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	LatticeRichText *rich;

	lattice_file_preview_render_source_async(data, filename, NULL, NULL, on_rendered, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	rich = lattice_file_preview_render_finish(result, NULL, &error);
	g_assert_no_error(error);
	return rich;
}

/* A web page is its words and their structure, and nothing else of it. */
static void
test_html(void)
{
	static const struct
	{
		const gchar *page;
		const gchar *text;
	} pages[] = {
		{ "<p>a<script>alert(1)</script>b<!-- c --></p>", "ab" },
		{ "<p>a</p><SCRIPT SRC=x>1 < 2 </scripty> </Script ><p>b</p>", "a\n\nb" },
		{ "<p>a</p><style>p{}", "a" },
		{ "<p>a</p><!-- never ends <p>b</p>", "a" },
		{ "<header>a</header><section>b</section>", "a\nb" },
		{ "<head><title>t</title><body><p>a</p>", "a" },
		{ "<HEAD><TITLE>t</TITLE></HEAD><BODY><p>a</p></BODY>", "a" },
		{ "<p>a</p><script", "a" },
		{ "<", "<" },
	};
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(1000000000000);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(LatticeRichText) rich = NULL;
	g_autoptr(LatticeRichText) hostile = NULL;
	g_autoptr(LatticeRichText) source = NULL;
	g_autoptr(GString) large = g_string_new("<html><head><style>");
	const gchar *html;
	gsize length;
	guint i;

	bytes = lattice_demo_source_get_media(demo, LATTICE_DEMO_PAGE_MXC, &error);
	g_assert_no_error(error);
	html = g_bytes_get_data(bytes, &length);
	rich = render(html, (gssize)length, "a.html", "text/html", &error);
	g_assert_no_error(error);
	html = lattice_rich_text_get_html(rich);
	g_assert_nonnull(strstr(html, "<h1>Lattice 0.2.0</h1>"));
	g_assert_nonnull(strstr(html, "<strong>terminal</strong>"));
	g_assert_nonnull(strstr(html, "<td>Themes</td>"));
	g_assert_nonnull(strstr(html, "https://example.org/docs"));
	g_assert_null(strstr(html, "never run"));
	g_assert_null(strstr(html, "teal"));
	g_assert_null(strstr(html, "screenshot.png"));
	for (i = 0; i < G_N_ELEMENTS(pages); i++)
	{
		g_autoptr(LatticeRichText) page = render(pages[i].page, -1, "a.html", NULL, &error);
		g_autofree gchar *text = NULL;

		g_assert_no_error(error);
		text = g_strstrip(g_strdup(lattice_rich_text_get_text(page)));
		g_test_message("page %u: '%s'", i, text);
		g_assert_cmpstr(text, ==, pages[i].text);
	}
	hostile = render("<body onload=x()><iframe src=\"https://evil.test\"></iframe><img src=\"https://evil.test/x.png\" "
	                 "onerror=y><a href=\"javascript:z\">l</a><form action=\"https://evil.test\"><input name=p></form>"
	                 "<scr<script></script>ipt>w</script><svg><a href=\"https://evil.test\">s</a></svg>", -1, "a.html",
	                 NULL, &error);
	g_assert_no_error(error);
	html = lattice_rich_text_get_html(hostile);
	g_assert_null(strstr(html, "evil.test"));
	g_assert_null(strstr(html, "javascript"));
	g_assert_null(strstr(html, "<script"));
	g_assert_null(strstr(html, "<input"));
	/* the words come after more style than a message may have */
	for (i = 0; i < 30000; i++)
		g_string_append(large, "a { color: red }\n");
	g_string_append(large, "</style></head><body><p>the words</p></body></html>");
	g_clear_object(&rich);
	rich = render(large->str, (gssize)large->len, "a.html", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(lattice_rich_text_get_text(rich), "the words"));
	/* as it is written */
	source = render_source("<h1>hi</h1><img src=\"https://evil.test/x.png\">", "a.html");
	g_assert_cmpstr(lattice_rich_text_get_text(source), ==, "<h1>hi</h1><img src=\"https://evil.test/x.png\">");
	g_assert_null(strstr(lattice_rich_text_get_html(source), "<img"));
	g_clear_object(&source);
	source = render_source("# hi\n**there**", "a.md");
	g_assert_cmpstr(lattice_rich_text_get_text(source), ==, "# hi\n**there**");
}

/* What the reader in the sandbox says is not trusted either. */
static void
test_pdf_answers(void)
{
	g_autoptr(GArray) pages = g_array_new(FALSE, FALSE, sizeof(LatticeDocumentPage));
	static const guint8 good[] = "P6\n2 1\n255\n\001\002\003\004\005\006";
	static const struct
	{
		const gchar *bytes;
		gsize        length;
	} bad[] = {
		{ "", 0 }, { "P5\n2 1\n255\n123456", 17 }, { "P6\n2 1\n255\n12345", 16 }, { "P6\n2 1\n255\n1234567", 18 },
		{ "P6\n0 1\n255\n", 11 }, { "P6\n99999999999 99999999999\n255\n1", 32 }, { "P6\n2 1\n65535\n123456", 19 },
		{ "P6\n2 1\n255", 10 }, { "P6 -2 -1 255 123456", 19 }
	};
	g_autoptr(GBytes) pixels = NULL;
	const guint8 *p;
	gboolean more = FALSE;
	gsize length;
	guint w;
	guint h;
	guint i;

	g_assert_true(lattice_document_parse_info("Title: Pages: 9\nPages:           3\nPage    1 size:  612 x 792 pts (letter)\n"
	                                          "Page    2 size:  nan x 1e999 pts\nPage    3 size:  200 x 100 pts\n"
	                                          "Page    3 rot:   270\nPage    4 size:  1 x 1 pts\nPage 0 size: 1 x 1\n",
	                                          pages, &more));
	g_assert_cmpuint(pages->len, ==, 3);
	g_assert_false(more);
	g_assert_cmpfloat(g_array_index(pages, LatticeDocumentPage, 0).height, ==, 792.0);
	g_assert_cmpfloat(g_array_index(pages, LatticeDocumentPage, 1).width, ==, 595.0);
	g_assert_cmpfloat(g_array_index(pages, LatticeDocumentPage, 2).width, ==, 100.0);
	g_assert_cmpfloat(g_array_index(pages, LatticeDocumentPage, 2).height, ==, 200.0);
	g_array_set_size(pages, 0);
	g_assert_true(lattice_document_parse_info("Pages: 99999999999999999999\n", pages, &more));
	g_assert_cmpuint(pages->len, ==, LATTICE_DOCUMENT_MAX_PAGES);
	g_assert_true(more);
	g_array_set_size(pages, 0);
	g_assert_false(lattice_document_parse_info("Pages: 0\n", pages, &more));
	g_assert_false(lattice_document_parse_info("", pages, &more));

	pixels = lattice_document_parse_ppm(good, sizeof good - 1, &w, &h);
	g_assert_nonnull(pixels);
	g_assert_cmpuint(w, ==, 2);
	g_assert_cmpuint(h, ==, 1);
	p = g_bytes_get_data(pixels, &length);
	g_assert_cmpmem(p, length, "\001\002\003\377\004\005\006\377", 8);
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
		g_assert_null(lattice_document_parse_ppm((const guint8 *)bad[i].bytes, bad[i].length, &w, &h));
}

static LatticeDocument *
open_pdf(
	GBytes        *data,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GAsyncResult) result = NULL;

	lattice_document_open_async(data, cancellable, on_rendered, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	return lattice_document_open_finish(result, error);
}

static GBytes *
draw_page(
	LatticeDocument  *document,
	guint             page,
	guint             width,
	guint            *w,
	guint            *h,
	GError          **error
){
	g_autoptr(GAsyncResult) result = NULL;

	lattice_document_render_page_async(document, page, width, NULL, on_rendered, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	return lattice_document_render_page_finish(document, result, w, h, error);
}

/* Whether this system can open a PDF; else the test is skipped. */
static gboolean
can_read_pdf(
	const GError *error
){
	if (!g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED))
		return TRUE;
	g_test_skip(error->message);
	return FALSE;
}

static void
test_pdf(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(1000000000000);
	g_autoptr(GBytes) data = lattice_demo_source_get_media(demo, LATTICE_DEMO_PDF_MXC, NULL);
	g_autoptr(LatticeDocument) document = NULL;
	g_autoptr(LatticeRichText) words = NULL;
	g_autoptr(GBytes) pixels = NULL;
	g_autoptr(GError) error = NULL;
	const guint8 *p;
	gsize length;
	gsize dark = 0;
	gsize i;
	guint w;
	guint h;

	document = open_pdf(data, NULL, &error);
	if (!can_read_pdf(error))
		return;
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_document_get_n_pages(document), ==, 4);
	g_assert_false(lattice_document_get_truncated(document));
	g_assert_cmpfloat_with_epsilon(lattice_document_get_page_ratio(document, 0), 842.0 / 595.0, 0.01);
	g_assert_cmpfloat_with_epsilon(lattice_document_get_page_ratio(document, 2), 595.0 / 842.0, 0.01);
	pixels = draw_page(document, 0, 400, &w, &h, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(w, >=, 398);
	g_assert_cmpuint(w, <=, 402);
	g_assert_cmpuint(h, >=, 563);
	g_assert_cmpuint(h, <=, 569);
	p = g_bytes_get_data(pixels, &length);
	g_assert_cmpuint(length, ==, (gsize)w * h * 4);
	/* white paper with something on it */
	g_assert_cmpuint(p[0], ==, 0xff);
	for (i = 0; i < length; i += 4)
		dark += p[i] < 0x60;
	g_assert_cmpuint(dark, >, 500);
	g_assert_cmpuint(dark, <, length / 8);
	/* the turned one is wide */
	g_clear_pointer(&pixels, g_bytes_unref);
	pixels = draw_page(document, 2, 400, &w, &h, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(w, >=, 398);
	g_assert_cmpuint(w, <=, 402);
	g_assert_cmpuint(h, >=, 280);
	g_assert_cmpuint(h, <=, 286);
	g_assert_null(draw_page(document, 4, 400, &w, &h, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	/* /read in a terminal */
	p = g_bytes_get_data(data, &length);
	words = render((const gchar *)p, (gssize)length, "a.pdf", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(lattice_rich_text_get_text(words), "What is new"));
	g_assert_nonnull(strstr(lattice_rich_text_get_text(words), "Page 4, line 20 of the release notes."));
}

static void
test_pdf_refused(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(1000000000000);
	g_autoptr(GBytes) whole = lattice_demo_source_get_media(demo, LATTICE_DEMO_PDF_MXC, NULL);
	g_autoptr(GBytes) text = g_bytes_new_static("not a PDF", 9);
	g_autoptr(GBytes) empty = g_bytes_new_static("", 0);
	g_autoptr(GBytes) broken = g_bytes_new_static("%PDF-1.7\n<< /Encrypt", 21);
	g_autoptr(GBytes) large = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;

	g_assert_null(open_pdf(text, NULL, &error));
#ifndef __linux__
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	return;
#endif
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(open_pdf(empty, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	large = g_bytes_new_take(g_malloc0(LATTICE_DOCUMENT_MAX_BYTES + 1), LATTICE_DOCUMENT_MAX_BYTES + 1);
	g_assert_null(open_pdf(large, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
	g_clear_error(&error);
	g_cancellable_cancel(cancellable);
	g_assert_null(open_pdf(whole, cancellable, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_assert_null(open_pdf(broken, NULL, &error));
	if (can_read_pdf(error))
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* The most that is taken, in the shapes that grow or nest the most, comes
 * back, and soon. */
static void
test_large(void)
{
	const gchar *units[] = { "&", "> ", "a_b* ", "- x\n", "`c` ", "| a ", "[", "# h\n\n", "<", "<!--", "<script ",
	                         "<head>", "<section>", "</style", NULL };
	guint i;

	for (i = 0; units[i] != NULL; i++)
	{
		GString *text = g_string_new(NULL);
		const gchar *names[] = { "a.md", "a.org", "a.txt", "a.html", NULL };
		guint n;

		while (text->len + strlen(units[i]) <= LATTICE_FILE_PREVIEW_MAX_BYTES)
			g_string_append(text, units[i]);
		for (n = 0; names[n] != NULL; n++)
		{
			g_autoptr(GError) error = NULL;
			gint64 start = g_get_monotonic_time();
			g_autoptr(LatticeRichText) rich = render(text->str, (gssize)text->len, names[n], NULL, &error);

			g_assert_no_error(error);
			g_assert_nonnull(lattice_rich_text_get_markup(rich));
			g_test_message("'%s' as %s: %.0f ms", units[i], names[n], (g_get_monotonic_time() - start) / 1000.0);
		}
		g_string_free(text, TRUE);
	}
}

/* What /read opens: the newest text file, passing over other files. */
static void
test_newest(void)
{
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:example.org");
	static const struct
	{
		const gchar *id;
		const gchar *name;
		const gchar *type;
		gint64       size;
	} files[] = {
		{ "$1", "old.md", "text/markdown", 10 },
		{ "$2", "new.txt", "text/plain", 10 },
		{ "$3", "photo.zip", "application/zip", 10 },
		{ "$4", "huge.log", "text/plain", LATTICE_FILE_PREVIEW_MAX_BYTES + 1 },
	};
	g_autoptr(LatticeTimelineItem) item = NULL;
	guint i;

	g_assert_null(lattice_file_preview_find_newest(G_LIST_MODEL(timeline)));
	for (i = 0; i < G_N_ELEMENTS(files); i++)
	{
		g_autoptr(LatticeEventData) data = lattice_event_data_new(files[i].id, "@a:example.org", 1000 + i,
		                                                          LATTICE_TIMELINE_ITEM_KIND_FILE);

		lattice_event_data_set_body(data, files[i].name, NULL);
		lattice_event_data_set_media(data, "mxc://example.org/f", files[i].type, files[i].size, 0, 0, NULL);
		lattice_timeline_model_append_event(timeline, data);
	}
	item = lattice_file_preview_find_newest(G_LIST_MODEL(timeline));
	g_assert_nonnull(item);
	g_assert_cmpstr(lattice_timeline_item_get_event_id(item), ==, "$2");
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/file-preview/supported", test_supported);
	g_test_add_func("/file-preview/markdown", test_markdown);
	g_test_add_func("/file-preview/as-written", test_as_written);
	g_test_add_func("/file-preview/hostile", test_hostile);
	g_test_add_func("/file-preview/refused", test_refused);
	g_test_add_func("/file-preview/html", test_html);
	g_test_add_func("/file-preview/large", test_large);
	g_test_add_func("/file-preview/pdf-answers", test_pdf_answers);
	g_test_add_func("/file-preview/pdf", test_pdf);
	g_test_add_func("/file-preview/pdf-refused", test_pdf_refused);
	g_test_add_func("/file-preview/newest", test_newest);
	return g_test_run();
}
