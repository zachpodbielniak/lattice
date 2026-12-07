/* lattice-file.c - small, careful file helpers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>

/**
 * lattice_file_write_atomic:
 * @path: destination path
 * @contents: data to write
 * @length: length of @contents, or -1 for NUL-terminated
 * @mode: permission bits for a newly created file (e.g. 0600)
 * @error: return location for a #GError
 *
 * Writes @contents to a temporary file beside @path, fsyncs it and renames
 * it over @path, so a crash leaves either the old file or the new one,
 * never a truncated mix.  Missing parent directories are created 0700:
 * lattice's directories hold account state and must not be world-readable.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_file_write_atomic(
	const gchar  *path,
	const gchar  *contents,
	gssize        length,
	gint          mode,
	GError      **error
){
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) local = NULL;

	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(contents != NULL, FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0700) != 0)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO,
		            "Cannot create directory %s: %s", dir, g_strerror(saved));
		return FALSE;
	}
	if (!g_file_set_contents_full(path, contents, length,
	                              G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
	                              mode, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO,
		            "Cannot write %s: %s", path, local->message);
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_file_sha256:
 * @path: a file path
 *
 * Returns: (transfer full) (nullable): the hex SHA-256 of the file's
 *   contents, or %NULL if it cannot be read
 */
gchar *
lattice_file_sha256(
	const gchar *path
){
	g_autofree gchar *data = NULL;
	gsize len;

	if (path == NULL || !g_file_get_contents(path, &data, &len, NULL))
		return NULL;
	return g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)data, len);
}

/**
 * lattice_path_expand:
 * @path: a path, possibly starting with `~/`
 *
 * Expands a leading `~/` (or a bare `~`) to the home directory.  Other
 * forms (`~user`, environment variables) are deliberately not expanded:
 * config values are data, not shell input.
 *
 * Returns: (transfer full): the expanded path
 */
gchar *
lattice_path_expand(
	const gchar *path
){
	g_return_val_if_fail(path != NULL, NULL);

	if (strcmp(path, "~") == 0)
		return g_strdup(g_get_home_dir());
	if (g_str_has_prefix(path, "~/"))
		return g_build_filename(g_get_home_dir(), path + 2, NULL);
	return g_strdup(path);
}
