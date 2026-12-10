/* lattice-editor.h - compose a message in an external editor
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_EDITOR_H
#define LATTICE_EDITOR_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

/**
 * LATTICE_EDITOR_MAX_TEXT:
 *
 * The largest draft read back from the editor, in bytes (a bigger file
 * is refused with %LATTICE_ERROR_TOO_LARGE).
 */
#define LATTICE_EDITOR_MAX_TEXT (1024 * 1024)

/**
 * LATTICE_EDITOR_TERMINAL_RETRY_US:
 *
 * An editor that fails within this many microseconds of starting is run
 * again inside a terminal by lattice_editor_edit_async(): that is what a
 * terminal editor (vi, nano) does without one.  One that fails later
 * was used, and is not.
 */
#define LATTICE_EDITOR_TERMINAL_RETRY_US (2 * G_USEC_PER_SEC)

gchar **
lattice_editor_get_argv(
	LatticeConfig  *config,
	GError        **error
);

const gchar *
lattice_editor_get_draft_name(
	LatticeConfig *config
);

gchar **
lattice_editor_get_terminal_argv(
	LatticeConfig  *config,
	GError        **error
);

void
lattice_editor_edit_async(
	LatticeConfig       *config,
	const gchar         *text,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_editor_edit_in_terminal_async(
	LatticeConfig       *config,
	const gchar         *text,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_editor_edit_finish(
	GAsyncResult  *result,
	GError       **error
);

gchar *
lattice_editor_edit_sync(
	LatticeConfig  *config,
	const gchar    *text,
	GError        **error
);

G_END_DECLS

#endif /* LATTICE_EDITOR_H */
