/* lattice-widget-registry.c - every widget type lattice can place
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The registry gathers the types of every provider (LQL, Matrix, the
 * plugins) into one list, the one "Add widget" shows, and knows which
 * provider renders which type.  It is the app's (lattice_app_get_widget_
 * registry(), which registers the built-in providers), or a test's own
 * (lattice_widget_registry_new(), empty).
 *
 * When a provider's types change (a plugin turned on or off) the list is
 * built again and ::types-changed fires; every placed widget listens and
 * binds to its type again, becoming UNAVAILABLE when the type is gone and
 * coming back with its settings intact when it returns.
 *
 * A type id offered by two providers belongs to the first one added; the
 * second is ignored with a warning (a plugin cannot shadow a built-in).
 */

#include "lattice.h"
#include "widget/lattice-widget-private.h"

#include <string.h>

typedef struct
{
	LatticeWidgetType     *type;      /* ref */
	LatticeWidgetProvider *provider;  /* the registry's ref, in providers */
} Entry;

struct _LatticeWidgetRegistry
{
	GObject     parent_instance;
	GPtrArray  *providers;  /* LatticeWidgetProvider, ref, in order added */
	GHashTable *entries;    /* type id -> Entry */
	GListStore *types;      /* LatticeWidgetType, sorted */
};

enum
{
	SIGNAL_TYPES_CHANGED,
	SIGNAL_INVALIDATED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LatticeWidgetRegistry, lattice_widget_registry, G_TYPE_OBJECT)

static void
entry_free(
	gpointer data
){
	Entry *entry = data;

	g_object_unref(entry->type);
	g_free(entry);
}

/* built-ins first ("Built in"), then by source, then by name */
static gint
compare_types(
	gconstpointer a,
	gconstpointer b,
	gpointer      user_data
){
	LatticeWidgetType *ta = (LatticeWidgetType *)a;
	LatticeWidgetType *tb = (LatticeWidgetType *)b;
	gboolean builtin_a = g_str_has_prefix(lattice_widget_type_get_id(ta), "plugin.") == FALSE;
	gboolean builtin_b = g_str_has_prefix(lattice_widget_type_get_id(tb), "plugin.") == FALSE;
	gint cmp;

	(void)user_data;
	if (builtin_a != builtin_b)
		return builtin_a ? -1 : 1;
	cmp = g_strcmp0(lattice_widget_type_get_source(ta), lattice_widget_type_get_source(tb));
	if (cmp != 0)
		return cmp;
	return g_utf8_collate(lattice_widget_type_get_name(ta), lattice_widget_type_get_name(tb));
}

/* lists every provider's types again and announces the change */
static void
rebuild(
	LatticeWidgetRegistry *self
){
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	GHashTableIter iter;
	gpointer value;
	guint p;

	g_hash_table_remove_all(self->entries);
	for (p = 0; p < self->providers->len; p++)
	{
		LatticeWidgetProvider *provider = g_ptr_array_index(self->providers, p);
		g_autoptr(GPtrArray) types = lattice_widget_provider_list_types(provider);
		guint i;

		for (i = 0; types != NULL && i < types->len; i++)
		{
			LatticeWidgetType *type = g_ptr_array_index(types, i);
			const gchar *id = lattice_widget_type_get_id(type);
			Entry *entry;

			if (g_hash_table_contains(self->entries, id))
			{
				g_warning("widget type %s is offered twice; keeping the first", id);
				continue;
			}
			entry = g_new0(Entry, 1);
			entry->type = g_object_ref(type);
			entry->provider = provider;
			g_hash_table_insert(self->entries, (gpointer)lattice_widget_type_get_id(entry->type), entry);
		}
	}

	g_hash_table_iter_init(&iter, self->entries);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(sorted, ((Entry *)value)->type);
	g_ptr_array_sort_values_with_data(sorted, compare_types, NULL);
	g_list_store_splice(self->types, 0, g_list_model_get_n_items(G_LIST_MODEL(self->types)), sorted->pdata,
	                    sorted->len);
	g_signal_emit(self, signals[SIGNAL_TYPES_CHANGED], 0);
}

static void
on_provider_types_changed(
	LatticeWidgetProvider *provider,
	gpointer               user_data
){
	(void)provider;
	rebuild(user_data);
}

static void
on_provider_invalidated(
	LatticeWidgetProvider *provider,
	const gchar           *type_id,
	gpointer               user_data
){
	LatticeWidgetRegistry *self = user_data;
	GHashTableIter iter;
	gpointer value;

	/* the provider's types (all of them, or the one named) */
	g_hash_table_iter_init(&iter, self->entries);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Entry *entry = value;
		const gchar *id = lattice_widget_type_get_id(entry->type);

		if (entry->provider == provider && (type_id == NULL || strcmp(type_id, id) == 0))
			g_signal_emit(self, signals[SIGNAL_INVALIDATED], 0, id);
	}
}

static void
lattice_widget_registry_dispose(
	GObject *object
){
	LatticeWidgetRegistry *self = LATTICE_WIDGET_REGISTRY(object);
	guint i;

	for (i = 0; self->providers != NULL && i < self->providers->len; i++)
	{
		g_signal_handlers_disconnect_by_func(g_ptr_array_index(self->providers, i), on_provider_types_changed, self);
		g_signal_handlers_disconnect_by_func(g_ptr_array_index(self->providers, i), on_provider_invalidated, self);
	}
	if (self->entries != NULL)
		g_hash_table_remove_all(self->entries);
	g_clear_pointer(&self->providers, g_ptr_array_unref);
	G_OBJECT_CLASS(lattice_widget_registry_parent_class)->dispose(object);
}

static void
lattice_widget_registry_finalize(
	GObject *object
){
	LatticeWidgetRegistry *self = LATTICE_WIDGET_REGISTRY(object);

	g_hash_table_unref(self->entries);
	g_object_unref(self->types);
	G_OBJECT_CLASS(lattice_widget_registry_parent_class)->finalize(object);
}

static void
lattice_widget_registry_class_init(
	LatticeWidgetRegistryClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_widget_registry_dispose;
	object_class->finalize = lattice_widget_registry_finalize;

	/**
	 * LatticeWidgetRegistry::types-changed:
	 * @self: the registry
	 *
	 * The list of widget types changed.  Placed widgets bind to their
	 * types again on their own.
	 */
	signals[SIGNAL_TYPES_CHANGED] = g_signal_new("types-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeWidgetRegistry::invalidated:
	 * @self: the registry
	 * @type_id: the type whose data changed
	 *
	 * A provider said a type's data changed; placed widgets of that type
	 * that are visible refresh.
	 */
	signals[SIGNAL_INVALIDATED] = g_signal_new("invalidated", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
lattice_widget_registry_init(
	LatticeWidgetRegistry *self
){
	self->providers = g_ptr_array_new_with_free_func(g_object_unref);
	self->entries = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, entry_free);
	self->types = g_list_store_new(LATTICE_TYPE_WIDGET_TYPE);
}

/**
 * lattice_widget_registry_new:
 *
 * An empty registry, for tests and embedders; lattice's own is
 * lattice_app_get_widget_registry().
 *
 * Returns: (transfer full): the registry
 */
LatticeWidgetRegistry *
lattice_widget_registry_new(void)
{
	return g_object_new(LATTICE_TYPE_WIDGET_REGISTRY, NULL);
}

/**
 * lattice_widget_registry_add_provider:
 * @self: a #LatticeWidgetRegistry
 * @provider: a widget source
 *
 * Adds a provider and lists its types.  Its types lose to any already
 * registered under the same id.
 */
void
lattice_widget_registry_add_provider(
	LatticeWidgetRegistry *self,
	LatticeWidgetProvider *provider
){
	g_return_if_fail(LATTICE_IS_WIDGET_REGISTRY(self));
	g_return_if_fail(LATTICE_IS_WIDGET_PROVIDER(provider));
	if (g_ptr_array_find(self->providers, provider, NULL))
		return;
	g_ptr_array_add(self->providers, g_object_ref(provider));
	g_signal_connect(provider, "types-changed", G_CALLBACK(on_provider_types_changed), self);
	g_signal_connect(provider, "invalidated", G_CALLBACK(on_provider_invalidated), self);
	rebuild(self);
}

/**
 * lattice_widget_registry_remove_provider:
 * @self: a #LatticeWidgetRegistry
 * @provider: a provider added before
 *
 * Removes a provider; widgets of its types become unavailable.
 */
void
lattice_widget_registry_remove_provider(
	LatticeWidgetRegistry *self,
	LatticeWidgetProvider *provider
){
	g_return_if_fail(LATTICE_IS_WIDGET_REGISTRY(self));
	if (!g_ptr_array_find(self->providers, provider, NULL))
		return;
	g_signal_handlers_disconnect_by_func(provider, on_provider_types_changed, self);
	g_signal_handlers_disconnect_by_func(provider, on_provider_invalidated, self);
	/* the entries point at the provider: drop them before its last ref */
	g_hash_table_remove_all(self->entries);
	g_ptr_array_remove(self->providers, provider);
	rebuild(self);
}

/**
 * lattice_widget_registry_get_types:
 * @self: a #LatticeWidgetRegistry
 *
 * Every type, built-ins first, then by source and name; kept up to date.
 *
 * Returns: (transfer none): a #GListModel of #LatticeWidgetType
 */
GListModel *
lattice_widget_registry_get_types(
	LatticeWidgetRegistry *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_REGISTRY(self), NULL);
	return G_LIST_MODEL(self->types);
}

/**
 * lattice_widget_registry_list_types:
 * @self: a #LatticeWidgetRegistry
 * @context: where the widget is to go
 *
 * Returns: (transfer full) (element-type LatticeWidgetType): the types
 *   that fit @context, in the order of lattice_widget_registry_get_types()
 */
GPtrArray *
lattice_widget_registry_list_types(
	LatticeWidgetRegistry *self,
	LatticeWidgetContext   context
){
	GPtrArray *out;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_WIDGET_REGISTRY(self), NULL);
	out = g_ptr_array_new_with_free_func(g_object_unref);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->types));
	for (i = 0; i < n; i++)
	{
		LatticeWidgetType *type = g_list_model_get_item(G_LIST_MODEL(self->types), i);

		if ((lattice_widget_type_get_contexts(type) & context) != 0)
			g_ptr_array_add(out, type);
		else
			g_object_unref(type);
	}
	return out;
}

/**
 * lattice_widget_registry_lookup_type:
 * @self: a #LatticeWidgetRegistry
 * @type_id: a widget type id
 *
 * Returns: (transfer none) (nullable): the type, or %NULL when nobody
 *   offers it now
 */
LatticeWidgetType *
lattice_widget_registry_lookup_type(
	LatticeWidgetRegistry *self,
	const gchar           *type_id
){
	Entry *entry;

	g_return_val_if_fail(LATTICE_IS_WIDGET_REGISTRY(self), NULL);
	entry = type_id != NULL ? g_hash_table_lookup(self->entries, type_id) : NULL;
	return entry != NULL ? entry->type : NULL;
}

/**
 * lattice_widget_registry_lookup_provider:
 * @self: a #LatticeWidgetRegistry
 * @type_id: a widget type id
 *
 * Returns: (transfer none) (nullable): the provider that renders it
 */
LatticeWidgetProvider *
lattice_widget_registry_lookup_provider(
	LatticeWidgetRegistry *self,
	const gchar           *type_id
){
	Entry *entry;

	g_return_val_if_fail(LATTICE_IS_WIDGET_REGISTRY(self), NULL);
	entry = type_id != NULL ? g_hash_table_lookup(self->entries, type_id) : NULL;
	return entry != NULL ? entry->provider : NULL;
}

/**
 * lattice_widget_registry_create_instance:
 * @self: a #LatticeWidgetRegistry
 * @type_id: the widget type
 * @room_id: (nullable): the room, for a room sidebar widget; %NULL on a
 *   dashboard
 * @config: (nullable) (element-type utf8 utf8): settings (checked; the
 *   rest come from the defaults)
 * @error: return location for a #GError, or %NULL
 *
 * A new widget of a type offered now, with a fresh id and the type's
 * default size and refresh.  An unknown type is %LATTICE_ERROR_NOT_FOUND;
 * a type that does not fit the place (a dashboard-only type in a room)
 * or a bad setting is %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the widget, or %NULL on error
 */
LatticeWidgetInstance *
lattice_widget_registry_create_instance(
	LatticeWidgetRegistry  *self,
	const gchar            *type_id,
	const gchar            *room_id,
	GHashTable             *config,
	GError                **error
){
	g_autoptr(GHashTable) checked = NULL;
	g_autofree gchar *id = NULL;
	LatticeWidgetInstance *instance;
	LatticeWidgetType *type;
	LatticeWidgetContext want;

	g_return_val_if_fail(LATTICE_IS_WIDGET_REGISTRY(self), NULL);
	type = lattice_widget_registry_lookup_type(self, type_id);
	if (type == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no widget type %s",
		            type_id != NULL ? type_id : "");
		return NULL;
	}
	want = room_id != NULL ? LATTICE_WIDGET_CONTEXT_ROOM : LATTICE_WIDGET_CONTEXT_DASHBOARD;
	if ((lattice_widget_type_get_contexts(type) & want) == 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s cannot be placed %s",
		            lattice_widget_type_get_name(type), room_id != NULL ? "in a room" : "on a dashboard");
		return NULL;
	}
	checked = lattice_widget_type_check_config(type, config, error);
	if (checked == NULL)
		return NULL;
	id = lattice_widget_instance_new_id_internal();
	instance = lattice_widget_instance_new_internal(self, id, type_id, room_id, checked);
	lattice_widget_instance_set_geometry(instance, 0, 0, lattice_widget_type_get_default_width(type),
	                                     lattice_widget_type_get_default_height(type));
	return instance;
}
