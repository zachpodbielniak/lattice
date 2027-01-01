/* lattice-document.c - the pages of a PDF somebody sent
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A PDF is a stranger's, and readers of PDF are large programs that have
 * had many holes.  So it is never parsed by lattice itself:
 *
 *   - Linux: poppler's pdfinfo, pdftoppm and pdftotext, each started for
 *     one question in a bubblewrap sandbox (lattice-document-sandbox.c);
 *   - Android: the system's PdfRenderer (lattice-document-android.c);
 *   - elsewhere nobody: lattice_document_is_supported() says so.
 *
 * What comes back is as untrusted as the PDF: numbers that are checked,
 * and plain pixels whose size is checked.  Links, forms, scripts and
 * attachments of a PDF do not exist here: a page is a picture.  The PDF is
 * kept in memory (a sealed memfd) and never written to a disk.
 */

/* memfd_create() and its seals */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "media/lattice-document-private.h"

#include <math.h>
#include <string.h>

#ifdef __linux__
#define HAVE_READER (1)
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __ANDROID__
/* src/compat/lattice-android.h comes before _GNU_SOURCE above, so bionic
 * does not declare it */
#include <linux/memfd.h>
#include <sys/syscall.h>
#define memfd_create(name, flags) ((gint)syscall(__NR_memfd_create, (name), (flags)))
#endif
#endif

struct _LatticeDocument
{
	GObject   parent_instance;
	gint      fd;         /* the PDF, or -1 */
	GArray   *pages;      /* LatticeDocumentPage */
	gboolean  truncated;
	gpointer  state;      /* the reader's */
};

G_DEFINE_FINAL_TYPE(LatticeDocument, lattice_document, G_TYPE_OBJECT)

static void
lattice_document_finalize(
	GObject *object
){
	LatticeDocument *self = LATTICE_DOCUMENT(object);

#ifdef HAVE_READER
	if (self->state != NULL)
		lattice_document_reader_close(self->state);
	if (self->fd >= 0)
		close(self->fd);
#endif
	g_array_unref(self->pages);
	G_OBJECT_CLASS(lattice_document_parent_class)->finalize(object);
}

static void
lattice_document_class_init(
	LatticeDocumentClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_document_finalize;
}

static void
lattice_document_init(
	LatticeDocument *self
){
	self->fd = -1;
	self->pages = g_array_new(FALSE, FALSE, sizeof(LatticeDocumentPage));
}

/**
 * lattice_document_is_supported:
 * @filename: (nullable): the name its sender gave a file
 * @mimetype: (nullable): the type its sender gave it
 * @size: the size its sender gave, in bytes, or 0 when unknown
 *
 * Whether to offer to show a file's pages: a PDF by its name or type, no
 * larger than %LATTICE_DOCUMENT_MAX_BYTES, on a system that has a reader
 * (Linux and Android).  Only the sender's word; the file itself is checked
 * when it is opened.
 *
 * Returns: %TRUE for a PDF that may be shown
 *
 * Since: 0.76.0
 */
gboolean
lattice_document_is_supported(
	const gchar *filename,
	const gchar *mimetype,
	gint64       size
){
#ifdef HAVE_READER
	const gchar *dot = filename != NULL ? strrchr(filename, '.') : NULL;

	if (size > LATTICE_DOCUMENT_MAX_BYTES)
		return FALSE;
	if (dot != NULL && g_ascii_strcasecmp(dot, ".pdf") == 0)
		return TRUE;
	return mimetype != NULL && strcspn(mimetype, "; ") == strlen("application/pdf") &&
	       g_ascii_strncasecmp(mimetype, "application/pdf", strlen("application/pdf")) == 0;
#else
	(void)filename;
	(void)mimetype;
	(void)size;
	return FALSE;
#endif
}

/* ── what a reader says ──────────────────────────────────────────────── */

/* A page size that can be drawn: points, and no strip a mile long. */
static gboolean
size_ok(
	gdouble width,
	gdouble height
){
	return isfinite(width) && isfinite(height) && width >= 1.0 && height >= 1.0 && width <= 100000.0 &&
	       height <= 100000.0 && width / height <= 50.0 && height / width <= 50.0;
}

/*
 * lattice_document_parse_info:
 *
 * pdfinfo's words: "Pages: N", and "Page N size: W x H pts" and
 * "Page N rot: R" for each page.  A page of no usable size is taken as an
 * A4 one, so that the numbers of the others stay right.
 */
gboolean
lattice_document_parse_info(
	const gchar *text,
	GArray      *pages,
	gboolean    *more
){
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint64 total = 0;
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		gchar *p = lines[i];
		gchar *end;
		guint64 number;
		LatticeDocumentPage *page;

		if (g_str_has_prefix(p, "Pages:") && pages->len == 0)
		{
			total = g_ascii_strtoull(p + strlen("Pages:"), NULL, 10);
			if (total == 0)
				return FALSE;
			*more = total > LATTICE_DOCUMENT_MAX_PAGES;
			while (pages->len < MIN(total, LATTICE_DOCUMENT_MAX_PAGES))
			{
				LatticeDocumentPage a4 = { 595.0, 842.0, 0 };

				g_array_append_val(pages, a4);
			}
			continue;
		}
		if (!g_str_has_prefix(p, "Page "))
			continue;
		number = g_ascii_strtoull(p + strlen("Page "), &end, 10);
		if (number == 0 || number > pages->len)
			continue;
		page = &g_array_index(pages, LatticeDocumentPage, number - 1);
		if (g_str_has_prefix(end, " size:"))
		{
			gdouble width = g_ascii_strtod(end + strlen(" size:"), &end);
			gdouble height;

			if (!g_str_has_prefix(end, " x "))
				continue;
			height = g_ascii_strtod(end + strlen(" x "), NULL);
			if (size_ok(width, height))
			{
				page->width = width;
				page->height = height;
			}
		}
		else if (g_str_has_prefix(end, " rot:"))
		{
			guint64 turned = g_ascii_strtoull(end + strlen(" rot:"), NULL, 10) % 360;

			if (turned == 90 || turned == 270)
			{
				gdouble width = page->width;

				page->width = page->height;
				page->height = width;
			}
			page->turned = (guint)turned;
		}
	}
	return pages->len > 0;
}

/* The next number of a PPM's header, or 0. */
static guint
ppm_number(
	const guint8 *data,
	gsize         length,
	gsize        *at
){
	guint n = 0;

	while (*at < length && g_ascii_isspace(data[*at]))
		(*at)++;
	while (*at < length && g_ascii_isdigit(data[*at]) && n <= 100000)
		n = n * 10 + (guint)(data[(*at)++] - '0');
	return n;
}

/*
 * lattice_document_parse_ppm:
 *
 * A "P6" picture (a header of three numbers, then red, green and blue
 * bytes) as RGBA.  Returns NULL when it is anything else, or not exactly
 * as long as its header says.
 */
GBytes *
lattice_document_parse_ppm(
	const guint8 *data,
	gsize         length,
	guint        *width,
	guint        *height
){
	guint w;
	guint h;
	gsize at = 2;
	gsize count;
	gsize i;
	guint8 *out;

	if (length < 11 || data[0] != 'P' || data[1] != '6')
		return NULL;
	w = ppm_number(data, length, &at);
	h = ppm_number(data, length, &at);
	if (w == 0 || h == 0 || w > 2 * LATTICE_DOCUMENT_MAX_WIDTH || h > 50 * LATTICE_DOCUMENT_MAX_WIDTH ||
	    ppm_number(data, length, &at) != 255 || at >= length || !g_ascii_isspace(data[at]))
		return NULL;
	at++;
	count = (gsize)w * h;
	if (length - at != count * 3)
		return NULL;
	out = g_malloc(count * 4);
	for (i = 0; i < count; i++)
	{
		out[i * 4] = data[at + i * 3];
		out[i * 4 + 1] = data[at + i * 3 + 1];
		out[i * 4 + 2] = data[at + i * 3 + 2];
		out[i * 4 + 3] = 0xff;
	}
	*width = w;
	*height = h;
	return g_bytes_new_take(out, count * 4);
}

/* ── opening ─────────────────────────────────────────────────────────── */

#ifdef HAVE_READER

/* @data as a file in memory that nobody can change, or -1. */
static gint
to_memory_file(
	GBytes  *data,
	GError **error
){
	const guint8 *p;
	gsize length;
	gint fd;

	p = g_bytes_get_data(data, &length);
	fd = memfd_create("lattice-pdf", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	while (fd >= 0 && length > 0)
	{
		gssize n = write(fd, p, length);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
		{
			close(fd);
			fd = -1;
			break;
		}
		p += n;
		length -= (gsize)n;
	}
	if (fd < 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "No memory for the PDF: %s", g_strerror(errno));
		return -1;
	}
	(void)fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
	return fd;
}

/* The start of a PDF is somewhere in its first 1024 bytes. */
static gboolean
check_data(
	GBytes  *data,
	GError **error
){
	gsize length;
	const guint8 *p = g_bytes_get_data(data, &length);
	gsize i;

	if (length > LATTICE_DOCUMENT_MAX_BYTES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "This PDF is too large to show");
		return FALSE;
	}
	for (i = 0; i + 5 <= length && i < 1024; i++)
	{
		if (memcmp(p + i, "%PDF-", 5) == 0)
			return TRUE;
	}
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "This file is not a PDF");
	return FALSE;
}

static void
open_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_autoptr(LatticeDocument) self = NULL;
	GError *error = NULL;

	(void)source;
	self = g_object_new(LATTICE_TYPE_DOCUMENT, NULL);
	if (!check_data(data, &error) || (self->fd = to_memory_file(data, &error)) < 0 ||
	    !lattice_document_reader_open(self->fd, self->pages, &self->truncated, &self->state, cancellable, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, g_steal_pointer(&self), g_object_unref);
}

#endif /* HAVE_READER */

/**
 * lattice_document_open_async:
 * @data: a PDF from a stranger, as downloaded
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): completed with lattice_document_open_finish()
 * @user_data: data for @callback
 *
 * Asks how many pages a PDF has and how large they are, outside of
 * lattice's own process (on Android in the system's reader).  Fails with
 * %LATTICE_ERROR_INVALID for what is no PDF or a damaged one,
 * %LATTICE_ERROR_DENIED for one with a password,
 * %LATTICE_ERROR_TOO_LARGE, and %LATTICE_ERROR_NOT_SUPPORTED where there
 * is no reader, in words for the user.
 *
 * Since: 0.76.0
 */
void
lattice_document_open_async(
	GBytes              *data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(data != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_document_open_async);
#ifdef HAVE_READER
	g_task_set_task_data(task, g_bytes_ref(data), (GDestroyNotify)g_bytes_unref);
	g_task_run_in_thread(task, open_thread);
#else
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "lattice cannot show a PDF here");
#endif
}

/**
 * lattice_document_open_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the document, or %NULL
 *
 * Since: 0.76.0
 */
LatticeDocument *
lattice_document_open_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	g_return_val_if_fail(g_async_result_is_tagged(result, lattice_document_open_async), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_document_get_n_pages:
 * @self: a #LatticeDocument
 *
 * Returns: how many pages can be shown, 1 to %LATTICE_DOCUMENT_MAX_PAGES
 *
 * Since: 0.76.0
 */
guint
lattice_document_get_n_pages(
	LatticeDocument *self
){
	g_return_val_if_fail(LATTICE_IS_DOCUMENT(self), 0);
	return self->pages->len;
}

/**
 * lattice_document_get_truncated:
 * @self: a #LatticeDocument
 *
 * Returns: %TRUE when the PDF has more pages than are shown
 *
 * Since: 0.76.0
 */
gboolean
lattice_document_get_truncated(
	LatticeDocument *self
){
	g_return_val_if_fail(LATTICE_IS_DOCUMENT(self), FALSE);
	return self->truncated;
}

/**
 * lattice_document_get_page_ratio:
 * @self: a #LatticeDocument
 * @page: a page, from 0
 *
 * Returns: the page's height divided by its width, as it is looked at;
 *   1.0 past the last page
 *
 * Since: 0.76.0
 */
gdouble
lattice_document_get_page_ratio(
	LatticeDocument *self,
	guint            page
){
	const LatticeDocumentPage *p;

	g_return_val_if_fail(LATTICE_IS_DOCUMENT(self), 1.0);
	if (page >= self->pages->len)
		return 1.0;
	p = &g_array_index(self->pages, LatticeDocumentPage, page);
	return p->height / p->width;
}

/* ── a page ──────────────────────────────────────────────────────────── */

typedef struct
{
	guint page;
	guint width;
	guint height;
} RenderJob;

#ifdef HAVE_READER
static void
render_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	LatticeDocument *self = LATTICE_DOCUMENT(source);
	RenderJob *job = data;
	GError *error = NULL;
	GBytes *pixels;

	if (g_task_return_error_if_cancelled(task))
		return;
	pixels = lattice_document_reader_page(self->fd, self->state, job->page,
	                                      &g_array_index(self->pages, LatticeDocumentPage, job->page), &job->width,
	                                      &job->height, cancellable, &error);
	if (pixels == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, pixels, (GDestroyNotify)g_bytes_unref);
}
#endif

/**
 * lattice_document_render_page_async:
 * @self: a #LatticeDocument
 * @page: a page, from 0
 * @width: how wide to draw it, in pixels (at most
 *   %LATTICE_DOCUMENT_MAX_WIDTH; a very long page is drawn narrower)
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): completed with
 *   lattice_document_render_page_finish()
 * @user_data: data for @callback
 *
 * Draws a page on white.  Ask for the pages on the screen, one after the
 * other: each one is a process of its own on Linux.
 *
 * Since: 0.76.0
 */
void
lattice_document_render_page_async(
	LatticeDocument     *self,
	guint                page,
	guint                width,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	RenderJob *job;
	gdouble ratio;

	g_return_if_fail(LATTICE_IS_DOCUMENT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_document_render_page_async);
	if (page >= self->pages->len)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "The PDF has no such page");
		return;
	}
	ratio = lattice_document_get_page_ratio(self, page);
	job = g_new0(RenderJob, 1);
	job->page = page;
	job->width = CLAMP(width, 16, LATTICE_DOCUMENT_MAX_WIDTH);
	/* never more pixels than four times the widest square */
	if (job->width * (job->width * ratio) > 4.0 * LATTICE_DOCUMENT_MAX_WIDTH * LATTICE_DOCUMENT_MAX_WIDTH)
		job->width = (guint)sqrt(4.0 * LATTICE_DOCUMENT_MAX_WIDTH * LATTICE_DOCUMENT_MAX_WIDTH / ratio);
	job->height = MAX(1, (guint)(job->width * ratio + 0.5));
	g_task_set_task_data(task, job, g_free);
#ifdef HAVE_READER
	g_task_run_in_thread(task, render_thread);
#else
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "lattice cannot show a PDF here");
#endif
}

/**
 * lattice_document_render_page_finish:
 * @self: a #LatticeDocument
 * @result: the #GAsyncResult
 * @width: (out): the picture's width; it may differ by a pixel or two from
 *   what was asked
 * @height: (out): its height
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the page's pixels (RGBA, opaque, rows
 *   of width x 4 bytes), or %NULL
 *
 * Since: 0.76.0
 */
GBytes *
lattice_document_render_page_finish(
	LatticeDocument  *self,
	GAsyncResult     *result,
	guint            *width,
	guint            *height,
	GError          **error
){
	GBytes *pixels;
	RenderJob *job;

	g_return_val_if_fail(LATTICE_IS_DOCUMENT(self), NULL);
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	g_return_val_if_fail(g_async_result_is_tagged(result, lattice_document_render_page_async), NULL);
	g_return_val_if_fail(width != NULL && height != NULL, NULL);
	job = g_task_get_task_data(G_TASK(result));
	pixels = g_task_propagate_pointer(G_TASK(result), error);
	*width = pixels != NULL ? job->width : 0;
	*height = pixels != NULL ? job->height : 0;
	return pixels;
}

/*
 * lattice_document_read_text:
 *
 * The words of a PDF, for a terminal (/read); on a worker thread.
 */
#if !defined(__linux__)
gchar *
lattice_document_read_text(
	GBytes        *data,
	GCancellable  *cancellable,
	GError       **error
){
	(void)data;
	(void)cancellable;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "lattice cannot read a PDF here");
	return NULL;
}
#else
gint
lattice_document_memory_file_internal(
	GBytes  *data,
	GError **error
){
	return check_data(data, error) ? to_memory_file(data, error) : -1;
}
#endif
