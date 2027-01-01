/* lattice-document-private.h - who reads a PDF
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DOCUMENT_PRIVATE_H
#define LATTICE_DOCUMENT_PRIVATE_H

#include "lattice.h"

G_BEGIN_DECLS

/* the most of a PDF's text that is taken */
#define LATTICE_DOCUMENT_MAX_TEXT (256 * 1024)

/* a page as it is looked at (turned already), in points */
typedef struct
{
	gdouble width;
	gdouble height;
	guint   turned; /* the quarter turns in that, in degrees */
} LatticeDocumentPage;

/*
 * The three things asked of a reader, each on a worker thread.  @fd is the
 * PDF, a file in memory that cannot be written.  @state is the reader's own
 * (Android's open document), freed with lattice_document_reader_close().
 */
gboolean
lattice_document_reader_open(
	gint            fd,
	GArray         *pages,
	gboolean       *more,
	gpointer       *state,
	GCancellable   *cancellable,
	GError        **error
);

GBytes *
lattice_document_reader_page(
	gint                        fd,
	gpointer                    state,
	guint                       page,
	const LatticeDocumentPage  *size,
	guint                      *width,
	guint                      *height,
	GCancellable               *cancellable,
	GError                    **error
);

void
lattice_document_reader_close(
	gpointer state
);

gchar *
lattice_document_read_text(
	GBytes        *data,
	GCancellable  *cancellable,
	GError       **error
);

/* @data checked and as a sealed file in memory, or -1 (Linux, Android) */
gint
lattice_document_memory_file_internal(
	GBytes  *data,
	GError **error
);

/* the parsers of what a reader in another process says */
gboolean
lattice_document_parse_info(
	const gchar *text,
	GArray      *pages,
	gboolean    *more
);

GBytes *
lattice_document_parse_ppm(
	const guint8 *data,
	gsize         length,
	guint        *width,
	guint        *height
);

G_END_DECLS

#endif /* LATTICE_DOCUMENT_PRIVATE_H */
