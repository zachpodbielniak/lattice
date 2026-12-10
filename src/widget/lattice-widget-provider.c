/* lattice-widget-provider.c - where widget types and their data come from
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The interface every widget source implements: the built-in LQL and
 * Matrix providers (lattice-widget-lql.c, lattice-widget-matrix.c) and
 * the bridge to plugins (lattice-widget-plugin.c).  The wrappers never
 * report success for a missing vfunc: a provider without render reports
 * LATTICE_ERROR_NOT_SUPPORTED, one without list_types offers nothing.
 */

#include "lattice.h"

G_DEFINE_INTERFACE(LatticeWidgetProvider, lattice_widget_provider, G_TYPE_OBJECT)

enum
{
	SIGNAL_TYPES_CHANGED,
	SIGNAL_INVALIDATED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
lattice_widget_provider_default_init(
	LatticeWidgetProviderInterface *iface
){
	/**
	 * LatticeWidgetProvider::types-changed:
	 * @self: the provider
	 *
	 * The provider's list of widget types changed (a plugin was turned
	 * on or off).  The registry lists them again.
	 */
	signals[SIGNAL_TYPES_CHANGED] = g_signal_new("types-changed", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeWidgetProvider::invalidated:
	 * @self: the provider
	 * @type_id: (nullable): the type whose data changed, or %NULL for all
	 *   of the provider's
	 *
	 * The data behind some widgets changed (a room got a message): the
	 * visible ones refresh, once, without waiting for their timer.
	 */
	signals[SIGNAL_INVALIDATED] = g_signal_new("invalidated", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST, 0,
	                                           NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

/**
 * lattice_widget_provider_list_types:
 * @self: a #LatticeWidgetProvider
 *
 * Returns: (transfer full) (element-type LatticeWidgetType): the types it
 *   offers now (empty when it implements no list)
 */
GPtrArray *
lattice_widget_provider_list_types(
	LatticeWidgetProvider *self
){
	LatticeWidgetProviderInterface *iface;

	g_return_val_if_fail(LATTICE_IS_WIDGET_PROVIDER(self), NULL);
	iface = LATTICE_WIDGET_PROVIDER_GET_IFACE(self);
	if (iface->list_types == NULL)
		return g_ptr_array_new_with_free_func(g_object_unref);
	return iface->list_types(self);
}

/**
 * lattice_widget_provider_render_async:
 * @self: a #LatticeWidgetProvider
 * @type: the widget's type (one of this provider's)
 * @instance: the placed widget (its settings and room)
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the result on the caller's main context
 * @user_data: data for @callback
 *
 * Produces the widget's data.  Never blocks: providers do their work on
 * a thread, through an async API, or from models already in memory.
 */
void
lattice_widget_provider_render_async(
	LatticeWidgetProvider *self,
	LatticeWidgetType     *type,
	LatticeWidgetInstance *instance,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	LatticeWidgetProviderInterface *iface;

	g_return_if_fail(LATTICE_IS_WIDGET_PROVIDER(self));
	iface = LATTICE_WIDGET_PROVIDER_GET_IFACE(self);
	if (iface->render_async == NULL)
	{
		g_task_report_new_error(self, callback, user_data, lattice_widget_provider_render_async, LATTICE_ERROR,
		                        LATTICE_ERROR_NOT_SUPPORTED, "this widget provider cannot render");
		return;
	}
	iface->render_async(self, type, instance, cancellable, callback, user_data);
}

/**
 * lattice_widget_provider_render_finish:
 * @self: a #LatticeWidgetProvider
 * @result: the #GAsyncResult
 * @error: return location for a #GError, or %NULL
 *
 * Returns: (transfer full) (nullable): the data, or %NULL on error
 */
LatticeWidgetData *
lattice_widget_provider_render_finish(
	LatticeWidgetProvider  *self,
	GAsyncResult           *result,
	GError                **error
){
	LatticeWidgetProviderInterface *iface;

	g_return_val_if_fail(LATTICE_IS_WIDGET_PROVIDER(self), NULL);
	if (g_async_result_is_tagged(result, lattice_widget_provider_render_async))
		return g_task_propagate_pointer(G_TASK(result), error);
	iface = LATTICE_WIDGET_PROVIDER_GET_IFACE(self);
	if (iface->render_finish == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "this widget provider cannot render");
		return NULL;
	}
	return iface->render_finish(self, result, error);
}

/**
 * lattice_widget_provider_activate:
 * @self: a #LatticeWidgetProvider
 * @type: the widget's type
 * @instance: the placed widget
 * @action: a %LATTICE_WIDGET_ACTION_PLUGIN action from its data
 * @error: return location for a #GError, or %NULL
 *
 * Hands an action back to the provider.  A provider without actions
 * refuses with %LATTICE_ERROR_NOT_SUPPORTED.
 *
 * Returns: %TRUE if it was handled
 */
gboolean
lattice_widget_provider_activate(
	LatticeWidgetProvider  *self,
	LatticeWidgetType      *type,
	LatticeWidgetInstance  *instance,
	LatticeWidgetAction    *action,
	GError                **error
){
	LatticeWidgetProviderInterface *iface;

	g_return_val_if_fail(LATTICE_IS_WIDGET_PROVIDER(self), FALSE);
	iface = LATTICE_WIDGET_PROVIDER_GET_IFACE(self);
	if (iface->activate == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "this widget has no actions of its own");
		return FALSE;
	}
	return iface->activate(self, type, instance, action, error);
}

/**
 * lattice_widget_provider_types_changed:
 * @self: a #LatticeWidgetProvider
 *
 * Emits #LatticeWidgetProvider::types-changed; for implementations.
 */
void
lattice_widget_provider_types_changed(
	LatticeWidgetProvider *self
){
	g_return_if_fail(LATTICE_IS_WIDGET_PROVIDER(self));
	g_signal_emit(self, signals[SIGNAL_TYPES_CHANGED], 0);
}

/**
 * lattice_widget_provider_invalidate:
 * @self: a #LatticeWidgetProvider
 * @type_id: (nullable): the type whose data changed, or %NULL for all
 *
 * Emits #LatticeWidgetProvider::invalidated; for implementations whose
 * data changes on its own (the Matrix models).
 */
void
lattice_widget_provider_invalidate(
	LatticeWidgetProvider *self,
	const gchar           *type_id
){
	g_return_if_fail(LATTICE_IS_WIDGET_PROVIDER(self));
	g_signal_emit(self, signals[SIGNAL_INVALIDATED], 0, type_id);
}
