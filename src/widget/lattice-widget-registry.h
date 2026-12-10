/* lattice-widget-registry.h - every widget type lattice can place
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_WIDGET_REGISTRY_H
#define LATTICE_WIDGET_REGISTRY_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "widget/lattice-widget-provider.h"
#include "widget/lattice-widget-instance.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_WIDGET_REGISTRY (lattice_widget_registry_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWidgetRegistry, lattice_widget_registry, LATTICE, WIDGET_REGISTRY, GObject)

LatticeWidgetRegistry *
lattice_app_get_widget_registry(
	LatticeApp *self
);

LatticeWidgetRegistry *
lattice_widget_registry_new(void);

void
lattice_widget_registry_add_provider(
	LatticeWidgetRegistry *self,
	LatticeWidgetProvider *provider
);

void
lattice_widget_registry_remove_provider(
	LatticeWidgetRegistry *self,
	LatticeWidgetProvider *provider
);

GListModel *
lattice_widget_registry_get_types(
	LatticeWidgetRegistry *self
);

GPtrArray *
lattice_widget_registry_list_types(
	LatticeWidgetRegistry *self,
	LatticeWidgetContext   context
);

LatticeWidgetType *
lattice_widget_registry_lookup_type(
	LatticeWidgetRegistry *self,
	const gchar           *type_id
);

LatticeWidgetProvider *
lattice_widget_registry_lookup_provider(
	LatticeWidgetRegistry *self,
	const gchar           *type_id
);

LatticeWidgetInstance *
lattice_widget_registry_create_instance(
	LatticeWidgetRegistry  *self,
	const gchar            *type_id,
	const gchar            *room_id,
	GHashTable             *config,
	GError                **error
);

G_END_DECLS

#endif /* LATTICE_WIDGET_REGISTRY_H */
