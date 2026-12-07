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

#include <glib-object.h>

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

G_END_DECLS

#endif /* LATTICE_FILE_H */
