/* lattice-file-preview.c - reading a text file somebody sent
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A file in a room is a stranger's, and so are its name and its type:
 * those only say whether a preview is offered and how the text is read.
 * The bytes must be UTF-8 text.  Markdown and org become HTML as a
 * message's do (raw HTML in them is text, web pictures their alt text),
 * everything else is shown exactly as written, and all of it goes through
 * the sanitizer every message goes through.  Nothing is fetched or run.
 */

#include "lattice.h"

#include <string.h>

typedef enum
{
	FILE_NONE = 0,
	FILE_PLAIN,
	FILE_MARKDOWN,
	FILE_ORG
} FileKind;

/* Endings of text files.  The system's list of types is not asked: it
 * differs between systems, and may read its files. */
static const gchar * const text_endings[] = {
	"bash", "bat", "c", "cc", "cfg", "conf", "cpp", "cs", "css", "csv", "diff", "dockerfile", "el", "go", "h",
	"hpp", "htm", "html", "ini", "java", "js", "json", "kt", "log", "lua", "nix", "patch", "php", "pl", "ps1", "py",
	"rb", "rs", "sh", "sql", "swift", "tex", "text", "toml", "ts", "tsv", "txt", "xml", "yaml", "yml", "zsh", NULL
};

/* What is after the last dot of @filename, in lower case, or NULL. */
static gchar *
ending_of(
	const gchar *filename
){
	const gchar *dot = filename != NULL ? strrchr(filename, '.') : NULL;

	return dot != NULL && dot[1] != '\0' ? g_ascii_strdown(dot + 1, -1) : NULL;
}

static FileKind
kind_of(
	const gchar *filename,
	const gchar *mimetype
){
	g_autofree gchar *ending = ending_of(filename);
	g_autofree gchar *type = NULL;

	/* the name first: many programs send Markdown as text/plain or as
	 * application/octet-stream */
	if (ending != NULL)
	{
		if (strcmp(ending, "md") == 0 || strcmp(ending, "markdown") == 0)
			return FILE_MARKDOWN;
		if (strcmp(ending, "org") == 0)
			return FILE_ORG;
		if (g_strv_contains(text_endings, ending))
			return FILE_PLAIN;
	}
	if (mimetype == NULL)
		return FILE_NONE;
	/* "text/plain; charset=utf-8" */
	type = g_ascii_strdown(mimetype, (gssize)strcspn(mimetype, "; "));
	if (strcmp(type, "text/markdown") == 0 || strcmp(type, "text/x-markdown") == 0)
		return FILE_MARKDOWN;
	if (strcmp(type, "text/org") == 0 || strcmp(type, "text/x-org") == 0)
		return FILE_ORG;
	if (g_str_has_prefix(type, "text/") || strcmp(type, "application/json") == 0)
		return FILE_PLAIN;
	return FILE_NONE;
}

/**
 * lattice_file_preview_is_supported:
 * @filename: (nullable): the name its sender gave a file
 * @mimetype: (nullable): the type its sender gave it
 * @size: the size its sender gave, in bytes, or 0 when unknown
 *
 * Whether to offer a preview of a file: text of some kind by its name or
 * type, and no larger than %LATTICE_FILE_PREVIEW_MAX_BYTES.  Only the
 * sender's word: lattice_file_preview_render_async() checks the file.
 *
 * Returns: %TRUE for a file that may be previewed
 *
 * Since: 0.74.0
 */
gboolean
lattice_file_preview_is_supported(
	const gchar *filename,
	const gchar *mimetype,
	gint64       size
){
	return size <= LATTICE_FILE_PREVIEW_MAX_BYTES && kind_of(filename, mimetype) != FILE_NONE;
}

/**
 * lattice_file_preview_find_newest:
 * @timeline: a room's messages (#LatticeTimelineModel), oldest first
 *
 * The newest file in @timeline that lattice_file_preview_is_supported()
 * offers a preview of: what the command /read opens.
 *
 * Returns: (transfer full) (nullable): the message, or %NULL
 *
 * Since: 0.74.0
 */
LatticeTimelineItem *
lattice_file_preview_find_newest(
	GListModel *timeline
){
	guint i;

	g_return_val_if_fail(G_IS_LIST_MODEL(timeline), NULL);

	for (i = g_list_model_get_n_items(timeline); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(timeline, i - 1);

		if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_FILE &&
		    lattice_timeline_item_get_media_mxc(item) != NULL &&
		    lattice_file_preview_is_supported(lattice_timeline_item_get_media_filename(item),
		                                      lattice_timeline_item_get_media_mimetype(item),
		                                      lattice_timeline_item_get_media_size(item)))
			return g_steal_pointer(&item);
	}
	return NULL;
}

typedef struct
{
	GBytes   *data;
	FileKind  kind;
	gchar    *ending;
} PreviewJob;

static void
preview_job_free(
	gpointer data
){
	PreviewJob *job = data;

	g_bytes_unref(job->data);
	g_free(job->ending);
	g_free(job);
}

/* The file as HTML for the sanitizer. */
static gchar *
to_html(
	PreviewJob   *job,
	const gchar  *text
){
	g_autofree gchar *escaped = NULL;
	gchar *html = NULL;

	if (job->kind == FILE_MARKDOWN)
		html = lattice_markdown_to_html(text);
	else if (job->kind == FILE_ORG)
		html = lattice_org_to_html(text);
	if (html != NULL)
		return html;
	/* as written: also Markdown that has nothing to format */
	escaped = g_markup_escape_text(text, -1);
	if (job->kind != FILE_PLAIN)
		return g_strdup_printf("<p>%s</p>", escaped);
	/* the ending is one of ours: nothing of the sender's gets in here */
	if (job->ending != NULL && g_strv_contains(text_endings, job->ending))
		return g_strdup_printf("<pre><code class=\"language-%s\">%s</code></pre>", job->ending, escaped);
	return g_strdup_printf("<pre><code>%s</code></pre>", escaped);
}

static void
preview_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	PreviewJob *job = data;
	g_autofree gchar *text = NULL;
	const gchar *bytes;
	gsize length;

	(void)source;
	(void)cancellable;
	if (g_task_return_error_if_cancelled(task))
		return;
	bytes = g_bytes_get_data(job->data, &length);
	if (length > LATTICE_FILE_PREVIEW_MAX_BYTES)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "This file is too large to preview");
		return;
	}
	/* an editor's mark at the start of a UTF-8 file */
	if (length >= 3 && memcmp(bytes, "\xef\xbb\xbf", 3) == 0)
	{
		bytes += 3;
		length -= 3;
	}
	/* a NUL is not valid here either */
	if (job->kind == FILE_NONE || (length > 0 && !g_utf8_validate(bytes, (gssize)length, NULL)))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "This file is not text");
		return;
	}
	text = length > 0 ? g_strndup(bytes, length) : g_strdup("");
	g_task_return_pointer(task, to_html(job, text), g_free);
}

/**
 * lattice_file_preview_render_async:
 * @data: a file from a stranger, as downloaded
 * @filename: (nullable): the name its sender gave it
 * @mimetype: (nullable): the type its sender gave it
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): completed with
 *   lattice_file_preview_render_finish()
 * @user_data: data for @callback
 *
 * Reads a text file for display, on a worker thread: Markdown (`.md`) and
 * org formatted, any other text as written.  One larger than
 * %LATTICE_FILE_PREVIEW_MAX_BYTES is refused (%LATTICE_ERROR_TOO_LARGE),
 * and one that is not UTF-8 text (%LATTICE_ERROR_INVALID).
 *
 * Since: 0.74.0
 */
void
lattice_file_preview_render_async(
	GBytes              *data,
	const gchar         *filename,
	const gchar         *mimetype,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	PreviewJob *job;

	g_return_if_fail(data != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_file_preview_render_async);
	job = g_new0(PreviewJob, 1);
	job->data = g_bytes_ref(data);
	job->kind = kind_of(filename, mimetype);
	job->ending = ending_of(filename);
	g_task_set_task_data(task, job, preview_job_free);
	g_task_run_in_thread(task, preview_thread);
}

/**
 * lattice_file_preview_render_finish:
 * @result: the #GAsyncResult
 * @monospace_family: (nullable): font family for code
 *   (`ui.monospace_font`); %NULL or empty for "monospace"
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the file's text, sanitized as a
 *   message is (lattice_rich_text_get_truncated() when it was cut), or
 *   %NULL
 *
 * Since: 0.74.0
 */
LatticeRichText *
lattice_file_preview_render_finish(
	GAsyncResult  *result,
	const gchar   *monospace_family,
	GError       **error
){
	g_autofree gchar *html = NULL;

	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	g_return_val_if_fail(g_async_result_is_tagged(result, lattice_file_preview_render_async), NULL);
	html = g_task_propagate_pointer(G_TASK(result), error);
	if (html == NULL)
		return NULL;
	return lattice_html_sanitize(html, -1, monospace_family);
}
