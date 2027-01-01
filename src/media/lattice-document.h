/* lattice-document.h - the pages of a PDF somebody sent
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DOCUMENT_H
#define LATTICE_DOCUMENT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_DOCUMENT_MAX_BYTES:
 *
 * The largest PDF lattice_document_open_async() takes.
 *
 * Since: 0.76.0
 */
#define LATTICE_DOCUMENT_MAX_BYTES (32 * 1024 * 1024)

/**
 * LATTICE_DOCUMENT_MAX_PAGES:
 *
 * The most pages a #LatticeDocument has; a longer PDF is cut
 * (lattice_document_get_truncated()).
 *
 * Since: 0.76.0
 */
#define LATTICE_DOCUMENT_MAX_PAGES (300)

/**
 * LATTICE_DOCUMENT_MAX_WIDTH:
 *
 * The widest a page is drawn, in pixels.
 *
 * Since: 0.76.0
 */
#define LATTICE_DOCUMENT_MAX_WIDTH (2400)

#define LATTICE_TYPE_DOCUMENT (lattice_document_get_type())
G_DECLARE_FINAL_TYPE(LatticeDocument, lattice_document, LATTICE, DOCUMENT, GObject)

gboolean
lattice_document_is_supported(
	const gchar *filename,
	const gchar *mimetype,
	gint64       size
);

void
lattice_document_open_async(
	GBytes              *data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeDocument *
lattice_document_open_finish(
	GAsyncResult  *result,
	GError       **error
);

guint
lattice_document_get_n_pages(
	LatticeDocument *self
);

gboolean
lattice_document_get_truncated(
	LatticeDocument *self
);

gdouble
lattice_document_get_page_ratio(
	LatticeDocument *self,
	guint            page
);

void
lattice_document_render_page_async(
	LatticeDocument     *self,
	guint                page,
	guint                width,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GBytes *
lattice_document_render_page_finish(
	LatticeDocument  *self,
	GAsyncResult     *result,
	guint            *width,
	guint            *height,
	GError          **error
);

G_END_DECLS

#endif /* LATTICE_DOCUMENT_H */
