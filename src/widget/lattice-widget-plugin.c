/* lattice-widget-plugin.c - widgets drawn by plugins
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The bridge between the widget registry and the plugin manager.
 *
 * Types.  A plugin's manifest declares its widgets (`widgets:`); they
 * are offered as "plugin.<plugin id>.<widget id>" only while the plugin is
 * loaded and holds the `widgets` grant.  The list is made again whenever
 * the plugins load (turned on, off, granted) or one fails, and placed
 * widgets of a plugin that went away become UNAVAILABLE with their
 * settings kept.
 *
 * Drawing.  A refresh calls the plugin's `widget` hook (on_widget) with
 * the widget's id, the placed widget's id, its room and its settings:
 *
 *   - returning JSON: that is the data, read strictly
 *     (lattice_widget_data_new_from_json(): limits, plain text, no
 *     commands, confirmed links);
 *   - returning nothing: the plugin answers later with
 *     lattice.widget_update(instance, data) (after an http_response); the
 *     refresh waits at most WAIT_SECONDS, then fails with "no answer";
 *   - an update with no refresh waiting (the plugin's own timer) is shown
 *     at once, if the widget is one of that plugin's;
 *   - a plugin that crashes or runs over its budget is unloaded by the
 *     manager, and its widgets become unavailable.
 *
 * Actions.  A row's plugin action calls the plugin's `widget_action` hook
 * (on_widget_action) with the action's id and payload; nothing else
 * happens outside the plugin.
 *
 * Plugins run on the main loop under their instruction budget (like every
 * hook); nothing here blocks.
 */

#include "lattice.h"
#include "widget/lattice-widget-private.h"

#include <string.h>

/* how long a refresh waits for a plugin's lattice.widget_update() */
#define WAIT_SECONDS (60)

#define LATTICE_TYPE_WIDGET_PLUGIN_PROVIDER (lattice_widget_plugin_provider_get_type())
G_DECLARE_FINAL_TYPE(LatticeWidgetPluginProvider, lattice_widget_plugin_provider, LATTICE, WIDGET_PLUGIN_PROVIDER,
                     GObject)

typedef struct
{
	GTask  *task;        /* ref */
	gchar  *plugin_id;
	guint   timeout_id;
	gulong  cancelled_id;
} Waiting;

struct _LatticeWidgetPluginProvider
{
	GObject               parent_instance;
	LatticeApp           *app;       /* weak */
	LatticePluginManager *manager;   /* ref */
	GHashTable           *waiting;   /* instance id -> Waiting */
	GHashTable           *instances; /* instance id -> LatticeWidgetInstance (weak) */
};

static void provider_iface_init(LatticeWidgetProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeWidgetPluginProvider, lattice_widget_plugin_provider, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_WIDGET_PROVIDER, provider_iface_init))

/* ── type ids ────────────────────────────────────────────────────────── */

/* the plugin and the plugin's widget id of "plugin.<plugin>.<widget>" */
static gboolean
split_type_id(
	const gchar  *type_id,
	gchar       **plugin_id,
	const gchar **widget_id
){
	const gchar *rest;
	const gchar *dot;

	if (type_id == NULL || !g_str_has_prefix(type_id, "plugin."))
		return FALSE;
	rest = type_id + strlen("plugin.");
	dot = strchr(rest, '.');
	if (dot == NULL || dot == rest || dot[1] == '\0')
		return FALSE;
	*plugin_id = g_strndup(rest, dot - rest);
	*widget_id = dot + 1;
	return TRUE;
}

/* ── waiting refreshes ───────────────────────────────────────────────── */

static void
waiting_free(
	gpointer data
){
	Waiting *w = data;

	g_clear_handle_id(&w->timeout_id, g_source_remove);
	if (w->cancelled_id != 0)
		g_cancellable_disconnect(g_task_get_cancellable(w->task), w->cancelled_id);
	g_clear_object(&w->task);
	g_free(w->plugin_id);
	g_free(w);
}

/* ends a waiting refresh with @data, or @error when @data is NULL */
static void
finish_waiting(
	LatticeWidgetPluginProvider *self,
	const gchar                 *instance_id,
	LatticeWidgetData           *data,
	GError                      *error
){
	Waiting *w = g_hash_table_lookup(self->waiting, instance_id);
	GTask *task;

	if (w == NULL)
	{
		g_clear_error(&error);
		return;
	}
	task = g_object_ref(w->task);
	g_hash_table_remove(self->waiting, instance_id);
	if (data != NULL)
		g_task_return_pointer(task, g_object_ref(data), g_object_unref);
	else
		g_task_return_error(task, error);
	g_object_unref(task);
}

typedef struct
{
	LatticeWidgetPluginProvider *self;
	gchar                       *instance_id;
} TimeoutData;

static gboolean
on_wait_timeout(
	gpointer data
){
	TimeoutData *t = data;
	Waiting *w = g_hash_table_lookup(t->self->waiting, t->instance_id);

	if (w != NULL)
	{
		w->timeout_id = 0;
		finish_waiting(t->self, t->instance_id, NULL,
		               g_error_new(LATTICE_ERROR, LATTICE_ERROR_FAILED, "the plugin did not answer within %d seconds",
		                           WAIT_SECONDS));
	}
	return G_SOURCE_REMOVE;
}

static void
timeout_data_free(
	gpointer data
){
	TimeoutData *t = data;

	g_free(t->instance_id);
	g_free(t);
}

static void
on_wait_cancelled(
	GCancellable *cancellable,
	gpointer      user_data
){
	TimeoutData *t = user_data;
	Waiting *w = g_hash_table_lookup(t->self->waiting, t->instance_id);

	(void)cancellable;
	if (w == NULL)
		return;
	/* never disconnect from inside the handler (GCancellable would deadlock):
	 * forget the handler, which goes with the cancellable */
	w->cancelled_id = 0;
	finish_waiting(t->self, t->instance_id, NULL,
	               g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "the refresh was cancelled"));
}

/* the instances of this provider that were drawn, by id, while they live */
static void
on_instance_gone(
	gpointer  data,
	GObject  *where_the_object_was
){
	LatticeWidgetPluginProvider *self = data;
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->instances);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		if (value == (gpointer)where_the_object_was)
		{
			g_hash_table_iter_remove(&iter);
			return;
		}
	}
}

static void
remember_instance(
	LatticeWidgetPluginProvider *self,
	LatticeWidgetInstance       *instance
){
	const gchar *id = lattice_widget_instance_get_id(instance);
	LatticeWidgetInstance *known = g_hash_table_lookup(self->instances, id);

	if (known == instance)
		return;
	if (known != NULL)
		g_object_weak_unref(G_OBJECT(known), on_instance_gone, self);
	g_hash_table_replace(self->instances, g_strdup(id), instance);
	g_object_weak_ref(G_OBJECT(instance), on_instance_gone, self);
}

/* ── the manager's signals ───────────────────────────────────────────── */

static void
on_plugins_changed(
	LatticeWidgetPluginProvider *self
){
	lattice_widget_provider_types_changed(LATTICE_WIDGET_PROVIDER(self));
}

static void
on_plugin_failed(
	LatticePluginManager *manager,
	LatticePlugin        *plugin,
	gpointer              user_data
){
	LatticeWidgetPluginProvider *self = user_data;
	const gchar *id = lattice_plugin_get_id(plugin);
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	(void)manager;
	/* its waiting refreshes fail now, not after the timeout */
	g_hash_table_iter_init(&iter, self->waiting);
	while (g_hash_table_iter_next(&iter, &key, &value))
		if (g_strcmp0(((Waiting *)value)->plugin_id, id) == 0)
			g_ptr_array_add(ids, g_strdup(key));
	for (i = 0; i < ids->len; i++)
		finish_waiting(self, g_ptr_array_index(ids, i), NULL,
		               g_error_new(LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "plugin %s failed", id));
	on_plugins_changed(self);
}

/*
 * on_widget_update:
 *
 * lattice.widget_update(): the data for a waiting refresh, or (nothing
 * waiting) for the widget directly.  Only a widget of a type of that very
 * plugin takes it: a plugin cannot draw another plugin's widgets.
 */
static void
on_widget_update(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *instance_id,
	const gchar          *json,
	gpointer              user_data
){
	LatticeWidgetPluginProvider *self = user_data;
	LatticeWidgetInstance *instance = g_hash_table_lookup(self->instances, instance_id);
	Waiting *w = g_hash_table_lookup(self->waiting, instance_id);
	g_autofree gchar *owner = NULL;
	g_autoptr(LatticeWidgetData) data = NULL;
	GError *error = NULL;
	const gchar *widget_id;

	(void)manager;
	if (instance == NULL || !split_type_id(lattice_widget_instance_get_type_id(instance), &owner, &widget_id) ||
	    strcmp(owner, plugin_id) != 0)
	{
		g_info("plugin %s sent data for a widget that is not its own", plugin_id);
		return;
	}
	data = lattice_widget_data_new_from_json(json, -1, &error);
	if (data == NULL)
	{
		if (w != NULL)
			finish_waiting(self, instance_id, NULL, error);
		else
		{
			g_autoptr(LatticeWidgetData) shown = lattice_widget_data_new_error(error->message);

			lattice_widget_instance_push_data_internal(instance, shown);
			g_error_free(error);
		}
		return;
	}
	if (w != NULL)
		finish_waiting(self, instance_id, data, NULL);
	else
		lattice_widget_instance_push_data_internal(instance, data);
}

/* ── the provider ────────────────────────────────────────────────────── */

static GPtrArray *
list_types(
	LatticeWidgetProvider *provider
){
	LatticeWidgetPluginProvider *self = LATTICE_WIDGET_PLUGIN_PROVIDER(provider);
	GPtrArray *types = g_ptr_array_new_with_free_func(g_object_unref);
	GListModel *plugins = self->manager != NULL ? lattice_plugin_manager_get_plugins(self->manager) : NULL;
	guint n = plugins != NULL ? g_list_model_get_n_items(plugins) : 0;
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(plugins, i);
		g_autoptr(GPtrArray) own = NULL;
		guint t;

		/* on, loaded, and granted: nothing else is ever offered */
		if (lattice_plugin_get_state(plugin) != LATTICE_PLUGIN_STATE_LOADED ||
		    !lattice_plugin_has_capability(plugin, "widgets") ||
		    !lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_WIDGET))
			continue;
		own = lattice_plugin_get_widget_types(plugin);
		for (t = 0; t < own->len; t++)
			g_ptr_array_add(types, g_object_ref(g_ptr_array_index(own, t)));
	}
	return types;
}

static void
render_async(
	LatticeWidgetProvider *provider,
	LatticeWidgetType     *type,
	LatticeWidgetInstance *instance,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	LatticeWidgetPluginProvider *self = LATTICE_WIDGET_PLUGIN_PROVIDER(provider);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	g_autofree gchar *plugin_id = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(GHashTable) config = NULL;
	g_autoptr(LatticeWidgetData) data = NULL;
	const gchar *instance_id = lattice_widget_instance_get_id(instance);
	const gchar *widget_id;
	GError *error = NULL;
	Waiting *w;
	TimeoutData *t;

	if (self->manager == NULL || !split_type_id(lattice_widget_type_get_id(type), &plugin_id, &widget_id))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such plugin widget");
		g_object_unref(task);
		return;
	}
	remember_instance(self, instance);

	/* an older refresh of this widget still waiting is overtaken */
	finish_waiting(self, instance_id, NULL,
	               g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "overtaken by a newer refresh"));

	config = lattice_widget_instance_dup_config(instance);
	if (!lattice_plugin_manager_render_widget(self->manager, plugin_id, widget_id, instance_id,
	                                          lattice_widget_instance_get_room_id(instance), config, &json, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}

	/* an answer now */
	if (json != NULL)
	{
		data = lattice_widget_data_new_from_json(json, -1, &error);
		if (data == NULL)
			g_task_return_error(task, error);
		else
			g_task_return_pointer(task, g_steal_pointer(&data), g_object_unref);
		g_object_unref(task);
		return;
	}

	/* an answer later (lattice.widget_update()), within WAIT_SECONDS; a
	 * refresh cancelled meanwhile ends here (connecting to a cancelled
	 * cancellable would run the handler at once) */
	if (cancellable != NULL && g_cancellable_is_cancelled(cancellable))
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "the refresh was cancelled");
		g_object_unref(task);
		return;
	}
	w = g_new0(Waiting, 1);
	w->task = task;
	w->plugin_id = g_strdup(plugin_id);
	g_hash_table_replace(self->waiting, g_strdup(instance_id), w);
	t = g_new0(TimeoutData, 1);
	t->self = self;
	t->instance_id = g_strdup(instance_id);
	w->timeout_id = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, WAIT_SECONDS, on_wait_timeout, t,
	                                           timeout_data_free);
	if (cancellable != NULL)
	{
		TimeoutData *c = g_new0(TimeoutData, 1);

		c->self = self;
		c->instance_id = g_strdup(instance_id);
		w->cancelled_id = g_cancellable_connect(cancellable, G_CALLBACK(on_wait_cancelled), c, timeout_data_free);
	}
}

static LatticeWidgetData *
render_finish(
	LatticeWidgetProvider  *provider,
	GAsyncResult           *result,
	GError                **error
){
	(void)provider;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static gboolean
activate(
	LatticeWidgetProvider  *provider,
	LatticeWidgetType      *type,
	LatticeWidgetInstance  *instance,
	LatticeWidgetAction    *action,
	GError                **error
){
	LatticeWidgetPluginProvider *self = LATTICE_WIDGET_PLUGIN_PROVIDER(provider);
	g_autofree gchar *plugin_id = NULL;
	const gchar *widget_id;

	if (self->manager == NULL || !split_type_id(lattice_widget_type_get_id(type), &plugin_id, &widget_id))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such plugin widget");
		return FALSE;
	}
	return lattice_plugin_manager_run_widget_action(self->manager, plugin_id, widget_id,
	                                                lattice_widget_instance_get_id(instance),
	                                                lattice_widget_instance_get_room_id(instance),
	                                                lattice_widget_action_get_id(action),
	                                                lattice_widget_action_get_payload(action), error);
}

static void
provider_iface_init(
	LatticeWidgetProviderInterface *iface
){
	iface->list_types = list_types;
	iface->render_async = render_async;
	iface->render_finish = render_finish;
	iface->activate = activate;
}

static void
lattice_widget_plugin_provider_dispose(
	GObject *object
){
	LatticeWidgetPluginProvider *self = LATTICE_WIDGET_PLUGIN_PROVIDER(object);
	GHashTableIter iter;
	gpointer value;

	if (self->waiting != NULL)
	{
		GList *ids = g_hash_table_get_keys(self->waiting);
		GList *l;

		for (l = ids; l != NULL; l = l->next)
		{
			gchar *id = g_strdup(l->data);

			finish_waiting(self, id, NULL,
			               g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "lattice is shutting down"));
			g_free(id);
		}
		g_list_free(ids);
	}
	if (self->instances != NULL)
	{
		g_hash_table_iter_init(&iter, self->instances);
		while (g_hash_table_iter_next(&iter, NULL, &value))
			g_object_weak_unref(value, on_instance_gone, self);
		g_hash_table_remove_all(self->instances);
	}
	if (self->manager != NULL)
		g_signal_handlers_disconnect_by_data(self->manager, self);
	g_clear_object(&self->manager);
	if (self->app != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->app), (gpointer *)&self->app);
	self->app = NULL;
	G_OBJECT_CLASS(lattice_widget_plugin_provider_parent_class)->dispose(object);
}

static void
lattice_widget_plugin_provider_finalize(
	GObject *object
){
	LatticeWidgetPluginProvider *self = LATTICE_WIDGET_PLUGIN_PROVIDER(object);

	g_hash_table_unref(self->waiting);
	g_hash_table_unref(self->instances);
	G_OBJECT_CLASS(lattice_widget_plugin_provider_parent_class)->finalize(object);
}

static void
lattice_widget_plugin_provider_class_init(
	LatticeWidgetPluginProviderClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_widget_plugin_provider_dispose;
	object_class->finalize = lattice_widget_plugin_provider_finalize;
}

static void
lattice_widget_plugin_provider_init(
	LatticeWidgetPluginProvider *self
){
	self->waiting = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, waiting_free);
	self->instances = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

LatticeWidgetProvider *
lattice_widget_plugin_provider_new_internal(
	LatticeApp *app
){
	LatticeWidgetPluginProvider *self = g_object_new(LATTICE_TYPE_WIDGET_PLUGIN_PROVIDER, NULL);

	self->app = app;
	g_object_add_weak_pointer(G_OBJECT(app), (gpointer *)&self->app);
	self->manager = lattice_app_get_plugins(app);
	if (self->manager != NULL)
	{
		g_object_ref(self->manager);
		g_signal_connect_swapped(self->manager, "loaded", G_CALLBACK(on_plugins_changed), self);
		g_signal_connect(self->manager, "plugin-failed", G_CALLBACK(on_plugin_failed), self);
		g_signal_connect(self->manager, "widget-update", G_CALLBACK(on_widget_update), self);
	}
	return LATTICE_WIDGET_PROVIDER(self);
}
