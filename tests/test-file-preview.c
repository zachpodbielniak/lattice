/* test-file-preview.c - reading a text file somebody sent
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>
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
	g_assert_false(lattice_file_preview_is_supported("a.pdf", "application/pdf", 10));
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
	g_autoptr(LatticeRichText) page = NULL;
	g_autoptr(LatticeRichText) log = NULL;

	g_assert_no_error(error);
	g_assert_cmpstr(lattice_rich_text_get_text(rich), ==, text);
	g_assert_null(strstr(lattice_rich_text_get_html(rich), "<script"));
	g_assert_null(strstr(lattice_rich_text_get_html(rich), "<b>"));
	/* a web page is its source */
	page = render("<h1>hi</h1><img src=\"https://evil.test/x.png\">", -1, "a.html", "text/html", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_rich_text_get_text(page), ==, "<h1>hi</h1><img src=\"https://evil.test/x.png\">");
	g_assert_null(strstr(lattice_rich_text_get_html(page), "<img"));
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
	g_assert_null(render("text", -1, "a.pdf", "application/pdf", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* The most that is taken, in the shapes that grow or nest the most, comes
 * back, and soon. */
static void
test_large(void)
{
	const gchar *units[] = { "&", "> ", "a_b* ", "- x\n", "`c` ", "| a ", "[", "# h\n\n", NULL };
	guint i;

	for (i = 0; units[i] != NULL; i++)
	{
		GString *text = g_string_new(NULL);
		const gchar *names[] = { "a.md", "a.org", "a.txt", NULL };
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
	g_test_add_func("/file-preview/large", test_large);
	g_test_add_func("/file-preview/newest", test_newest);
	return g_test_run();
}
