/* lattice-file.h - small, careful file helpers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_FILE_H
#define LATTICE_FILE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

gboolean
lattice_file_write_atomic(
	const gchar  *path,
	const gchar  *contents,
	gssize        length,
	gint          mode,
	GError      **error
);

gchar *
lattice_file_sha256(
	const gchar *path
);

void
lattice_file_sha256_async(
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_file_sha256_finish(
	GAsyncResult  *result,
	GError       **error
);

gchar *
lattice_path_expand(
	const gchar *path
);

gchar *
lattice_path_resolve_inside(
	const gchar  *base_dir,
	const gchar  *relative,
	GError      **error
);

gchar *
lattice_file_make_private_dir(
	const gchar  *prefix,
	GError      **error
);

void
lattice_file_wipe_dir(
	const gchar *dir
);

void
lattice_file_wipe_private_dirs(
	gint64 before
);

gchar *
lattice_file_fetch(
	GFile   *file,
	gchar  **dir,
	GError **error
);

gboolean
lattice_file_deliver(
	GFile         *file,
	GInputStream  *contents,
	GError       **error
);

G_END_DECLS

#endif /* LATTICE_FILE_H */
