/* lattice-export.h - exporting a room's history: org, JSON, HTML or text
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_EXPORT_H
#define LATTICE_EXPORT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "account/lattice-room.h"

G_BEGIN_DECLS

/**
 * LatticeExportFormat:
 * @LATTICE_EXPORT_FORMAT_ORG: an org-mode document: a heading per day, a
 *   heading per message (time and sender), properties, the body in an
 *   example block, attachments as links (the default)
 * @LATTICE_EXPORT_FORMAT_JSON: the Matrix events as received, with the
 *   decrypted event beside each encrypted one, under a plaintext warning
 * @LATTICE_EXPORT_FORMAT_HTML: one self-contained HTML page, message HTML
 *   through the allowlist sanitizer, no remote resources
 * @LATTICE_EXPORT_FORMAT_TEXT: plain text, one line per message: date and
 *   time, sender, text (a line break inside a message is shown as a sign),
 *   for any editor and for grep
 *
 * What lattice_room_export_async() writes.  Values are append-only.
 */
typedef enum
{
	LATTICE_EXPORT_FORMAT_ORG,
	LATTICE_EXPORT_FORMAT_JSON,
	LATTICE_EXPORT_FORMAT_HTML,
	LATTICE_EXPORT_FORMAT_TEXT
} LatticeExportFormat;

GType
lattice_export_format_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_EXPORT_FORMAT (lattice_export_format_get_type ())

const gchar *
lattice_export_format_get_extension(
	LatticeExportFormat format
);

gboolean
lattice_export_format_from_string(
	const gchar         *name,
	LatticeExportFormat *format
);

/**
 * LATTICE_EXPORT_MAX_MEDIA_BYTES:
 * The largest single attachment an export with media saves (512 MiB);
 * bigger ones are linked, not downloaded.
 */
#define LATTICE_EXPORT_MAX_MEDIA_BYTES (G_GINT64_CONSTANT(512) * 1024 * 1024)

/* ── LatticeExportOptions ────────────────────────────────────────────── */

#define LATTICE_TYPE_EXPORT_OPTIONS (lattice_export_options_get_type ())

G_DECLARE_FINAL_TYPE(LatticeExportOptions, lattice_export_options, LATTICE, EXPORT_OPTIONS, GObject)

LatticeExportOptions *
lattice_export_options_new(void);

gint64
lattice_export_options_get_since(
	LatticeExportOptions *self
);

void
lattice_export_options_set_since(
	LatticeExportOptions *self,
	gint64                since_ms
);

gint64
lattice_export_options_get_until(
	LatticeExportOptions *self
);

void
lattice_export_options_set_until(
	LatticeExportOptions *self,
	gint64                until_ms
);

gboolean
lattice_export_options_get_include_media(
	LatticeExportOptions *self
);

void
lattice_export_options_set_include_media(
	LatticeExportOptions *self,
	gboolean              include_media
);

gboolean
lattice_export_options_get_include_state(
	LatticeExportOptions *self
);

void
lattice_export_options_set_include_state(
	LatticeExportOptions *self,
	gboolean              include_state
);

gboolean
lattice_export_options_get_confirmed(
	LatticeExportOptions *self
);

void
lattice_export_options_set_confirmed(
	LatticeExportOptions *self,
	gboolean              confirmed
);

LatticeExportOptions *
lattice_export_parse_arguments(
	const gchar          *arguments,
	LatticeExportFormat  *format,
	gchar               **path,
	GError              **error
);

/* ── exporting ───────────────────────────────────────────────────────── */

gboolean
lattice_room_export_needs_confirmation(
	LatticeRoom *room
);

gchar *
lattice_room_export_suggest_filename(
	LatticeRoom         *room,
	LatticeExportFormat  format
);

gchar *
lattice_room_export_media_dir(
	const gchar *path
);

void
lattice_room_export_async(
	LatticeRoom          *room,
	LatticeExportFormat   format,
	const gchar          *path,
	LatticeExportOptions *options,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

gboolean
lattice_room_export_finish(
	LatticeRoom   *room,
	GAsyncResult  *result,
	guint         *n_events,
	GError       **error
);

G_END_DECLS

#endif /* LATTICE_EXPORT_H */
