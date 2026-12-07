/* lattice-app.h - the client core every frontend drives
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_APP_H
#define LATTICE_APP_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_APP (lattice_app_get_type ())

G_DECLARE_FINAL_TYPE(LatticeApp, lattice_app, LATTICE, APP, GObject)

LatticeApp *
lattice_app_new(
	LatticeConfig *config
);

LatticeConfig *
lattice_app_get_config(
	LatticeApp *self
);

LatticeBackendRegistry *
lattice_app_get_backends(
	LatticeApp *self
);

LatticeTheme *
lattice_app_get_theme(
	LatticeApp *self
);

GListModel *
lattice_app_list_themes(
	LatticeApp *self
);

gboolean
lattice_app_set_theme(
	LatticeApp   *self,
	const gchar  *nick,
	GError      **error
);

void
lattice_app_set_theme_dir(
	LatticeApp  *self,
	const gchar *dir
);

LatticePluginManager *
lattice_app_get_plugins(
	LatticeApp *self
);

LatticeStickerStore *
lattice_app_get_stickers(
	LatticeApp *self
);

LatticeBackend *
lattice_app_select_backend(
	LatticeApp   *self,
	const gchar  *cli_choice,
	gchar       **notice,
	GError      **error
);

G_END_DECLS

#endif /* LATTICE_APP_H */
