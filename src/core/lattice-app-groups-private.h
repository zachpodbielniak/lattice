/* lattice-app-groups-private.h - the composer's group commands
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_APP_GROUPS_PRIVATE_H
#define LATTICE_APP_GROUPS_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-app-groups-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

G_GNUC_INTERNAL gboolean
lattice_app_run_group_command_internal(
	LatticeChatController  *controller,
	const gchar            *name,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error,
	gpointer                data
);

G_GNUC_INTERNAL void
lattice_app_plugin_show_internal(
	LatticeApp  *self,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *text
);

G_GNUC_INTERNAL LatticeDemoSource *
lattice_app_get_demo_source_internal(
	LatticeApp *self
);

G_END_DECLS

#endif /* LATTICE_APP_GROUPS_PRIVATE_H */
