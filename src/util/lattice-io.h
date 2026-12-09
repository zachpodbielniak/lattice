/* lattice-io.h - lattice's ordered I/O thread: file work off the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_IO_H
#define LATTICE_IO_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

void
lattice_io_run_in_thread(
	GTask           *task,
	GTaskThreadFunc  func
);

void
lattice_io_flush(void);

void
lattice_io_flush_async(
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_io_flush_finish(
	GAsyncResult  *result,
	GError       **error
);

void
lattice_file_write_async(
	const gchar         *path,
	GBytes              *contents,
	gint                 mode,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_file_write_finish(
	GAsyncResult  *result,
	GError       **error
);

void
lattice_file_wipe_dir_async(
	const gchar         *dir,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_file_wipe_dir_finish(
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS

#endif /* LATTICE_IO_H */
