/* lattice-widget-private.h - widget internals shared inside liblattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Only liblattice includes this.
 */

#ifndef LATTICE_WIDGET_PRIVATE_H
#define LATTICE_WIDGET_PRIVATE_H

#include "lattice.h"

G_BEGIN_DECLS

/* a placed widget bound to @registry; @config is kept raw until checked */
G_GNUC_INTERNAL LatticeWidgetInstance *
lattice_widget_instance_new_internal(
	LatticeWidgetRegistry *registry,
	const gchar           *id,
	const gchar           *type_id,
	const gchar           *room_id,
	GHashTable            *config
);

/* the settings as stored: checked when the type is known, else as read */
G_GNUC_INTERNAL GHashTable *
lattice_widget_instance_get_stored_config_internal(
	LatticeWidgetInstance *self
);

/* new data a provider pushed (a plugin's lattice.widget_update() with no
 * refresh waiting): shown at once, READY */
G_GNUC_INTERNAL void
lattice_widget_instance_push_data_internal(
	LatticeWidgetInstance *self,
	LatticeWidgetData     *data
);

/* replaces the settings from a layout (checked when the type is known) */
G_GNUC_INTERNAL void
lattice_widget_instance_set_stored_config_internal(
	LatticeWidgetInstance *self,
	GHashTable            *config
);

/* whether the refresh interval was set by the user (not the type's) */
G_GNUC_INTERNAL gboolean
lattice_widget_instance_has_own_refresh_internal(
	LatticeWidgetInstance *self
);

/* the refresh interval as read from a layout (not checked against a type yet) */
G_GNUC_INTERNAL void
lattice_widget_instance_set_stored_refresh_internal(
	LatticeWidgetInstance *self,
	guint                  seconds
);

/* sets the custom title from a layout (cleaned, never an error) */
G_GNUC_INTERNAL void
lattice_widget_instance_set_stored_title_internal(
	LatticeWidgetInstance *self,
	const gchar           *title
);

/* a fresh random instance id */
G_GNUC_INTERNAL gchar *
lattice_widget_instance_new_id_internal(void);

/* the built-in providers, registered by lattice_app_get_widget_registry() */
G_GNUC_INTERNAL LatticeWidgetProvider *
lattice_widget_lql_provider_new_internal(
	LatticeApp *app
);

G_GNUC_INTERNAL LatticeWidgetProvider *
lattice_widget_matrix_provider_new_internal(
	LatticeApp *app
);

G_GNUC_INTERNAL LatticeWidgetProvider *
lattice_widget_plugin_provider_new_internal(
	LatticeApp *app
);

G_END_DECLS

#endif /* LATTICE_WIDGET_PRIVATE_H */
