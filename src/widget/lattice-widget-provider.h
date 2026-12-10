/* lattice-widget-provider.h - where widget types and their data come from
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_WIDGET_PROVIDER_H
#define LATTICE_WIDGET_PROVIDER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "widget/lattice-widget-action.h"
#include "widget/lattice-widget-data.h"
#include "widget/lattice-widget-type.h"
#include "widget/lattice-widget-instance.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_WIDGET_PROVIDER (lattice_widget_provider_get_type ())
G_DECLARE_INTERFACE(LatticeWidgetProvider, lattice_widget_provider, LATTICE, WIDGET_PROVIDER, GObject)

/**
 * LatticeWidgetProviderInterface:
 * @g_iface: the parent interface
 * @list_types: the widget types this provider offers now (required)
 * @render_async: produce a placed widget's data, never blocking the main
 *   loop (required)
 * @render_finish: the data, or an error (required)
 * @activate: carry out a %LATTICE_WIDGET_ACTION_PLUGIN action (optional;
 *   the default refuses with %LATTICE_ERROR_NOT_SUPPORTED)
 *
 * A source of widgets: LQL, the Matrix models, the plugins.  Emit
 * #LatticeWidgetProvider::types-changed when the list of types changes.
 */
struct _LatticeWidgetProviderInterface
{
	GTypeInterface g_iface;

	GPtrArray *         (*list_types)    (LatticeWidgetProvider  *self);
	void                (*render_async)  (LatticeWidgetProvider  *self,
	                                      LatticeWidgetType      *type,
	                                      LatticeWidgetInstance  *instance,
	                                      GCancellable           *cancellable,
	                                      GAsyncReadyCallback     callback,
	                                      gpointer                user_data);
	LatticeWidgetData * (*render_finish) (LatticeWidgetProvider  *self,
	                                      GAsyncResult           *result,
	                                      GError                **error);
	gboolean            (*activate)      (LatticeWidgetProvider  *self,
	                                      LatticeWidgetType      *type,
	                                      LatticeWidgetInstance  *instance,
	                                      LatticeWidgetAction    *action,
	                                      GError                **error);
};

GPtrArray *
lattice_widget_provider_list_types(
	LatticeWidgetProvider *self
);

void
lattice_widget_provider_render_async(
	LatticeWidgetProvider *self,
	LatticeWidgetType     *type,
	LatticeWidgetInstance *instance,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

LatticeWidgetData *
lattice_widget_provider_render_finish(
	LatticeWidgetProvider  *self,
	GAsyncResult           *result,
	GError                **error
);

gboolean
lattice_widget_provider_activate(
	LatticeWidgetProvider  *self,
	LatticeWidgetType      *type,
	LatticeWidgetInstance  *instance,
	LatticeWidgetAction    *action,
	GError                **error
);

void
lattice_widget_provider_types_changed(
	LatticeWidgetProvider *self
);

void
lattice_widget_provider_invalidate(
	LatticeWidgetProvider *self,
	const gchar           *type_id
);

G_END_DECLS

#endif /* LATTICE_WIDGET_PROVIDER_H */
