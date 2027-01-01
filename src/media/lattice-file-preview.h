/* lattice-file-preview.h - reading a text file somebody sent
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_FILE_PREVIEW_H
#define LATTICE_FILE_PREVIEW_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

#include "model/lattice-timeline-item.h"
#include "render/lattice-rich-text.h"

G_BEGIN_DECLS

/**
 * LATTICE_FILE_PREVIEW_MAX_BYTES:
 *
 * The largest file lattice_file_preview_render_async() takes.
 *
 * Since: 0.75.0
 */
#define LATTICE_FILE_PREVIEW_MAX_BYTES (128 * 1024)

/**
 * LATTICE_FILE_PREVIEW_MAX_HTML_BYTES:
 *
 * The same for a web page, most of which is not text.
 *
 * Since: 0.76.0
 */
#define LATTICE_FILE_PREVIEW_MAX_HTML_BYTES (1024 * 1024)

gboolean
lattice_file_preview_is_formatted(
	const gchar *filename,
	const gchar *mimetype
);

gboolean
lattice_file_preview_is_supported(
	const gchar *filename,
	const gchar *mimetype,
	gint64       size
);

LatticeTimelineItem *
lattice_file_preview_find_newest(
	GListModel *timeline
);

void
lattice_file_preview_render_async(
	GBytes              *data,
	const gchar         *filename,
	const gchar         *mimetype,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_file_preview_render_source_async(
	GBytes              *data,
	const gchar         *filename,
	const gchar         *mimetype,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeRichText *
lattice_file_preview_render_finish(
	GAsyncResult  *result,
	const gchar   *monospace_family,
	GError       **error
);

G_END_DECLS

#endif /* LATTICE_FILE_PREVIEW_H */
