/* lattice-previews.h - what a push notification says, read on the device
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PREVIEWS_H
#define LATTICE_PREVIEWS_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

gchar *
lattice_preview_key_new(
	gchar  **public_key,
	GError **error
);

gchar *
lattice_preview_key_get_public(
	const gchar  *key,
	GError      **error
);

void
lattice_previews_export_async(
	GListModel          *accounts,
	const gchar         *key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_previews_export_finish(
	GAsyncResult  *result,
	GError       **error
);

gchar *
lattice_previews_get_key(
	const gchar *keys
);

gchar *
lattice_preview_open(
	const gchar *message,
	const gchar *keys
);

G_END_DECLS

#endif /* LATTICE_PREVIEWS_H */
