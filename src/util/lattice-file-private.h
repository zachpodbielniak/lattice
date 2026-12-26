/* lattice-file-private.h - files that several lattice processes write
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_FILE_PRIVATE_H
#define LATTICE_FILE_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-file-private.h is internal to liblattice."
#endif

#include <glib.h>

G_BEGIN_DECLS

/*
 * Holds the directory of @path (made when it is missing) against the other
 * lattice processes, from reading a shared file until what goes on top of
 * it is written.  It blocks while another one does the same, so never on
 * the main loop.  Returns what lattice_file_unlock_dir_internal() takes: -1
 * when it could not be had, which only loses the protection.
 */
G_GNUC_INTERNAL gint
lattice_file_lock_dir_internal(
	const gchar *path
);

G_GNUC_INTERNAL void
lattice_file_unlock_dir_internal(
	gint lock
);

/*
 * The file that a write to @path means when @path is the user's own and may
 * be a link (a configuration kept in a dotfiles repository, linked by GNU
 * Stow): @path itself, or what the link leads to, which may not exist yet.
 * A link lattice should not write through fails with %LATTICE_ERROR_DENIED:
 * into a directory that is not the user's or that anybody may write, or to
 * something that is not the user's file; one that leads nowhere fails with
 * %LATTICE_ERROR_IO.  It reads the disk, so never on the main loop.
 */
G_GNUC_INTERNAL gchar *
lattice_file_resolve_link_internal(
	const gchar  *path,
	GError      **error
);

G_END_DECLS

#endif /* LATTICE_FILE_PRIVATE_H */
