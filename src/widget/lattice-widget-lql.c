/* lattice-widget-lql.c - widgets that show an LQL query
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two widget types over the search engine (LatticeQueryEngine):
 *
 *   lql.query   a query of the user's own
 *   lql.saved   one of the saved queries (search.saved), by name
 *
 * Both show the answer as the user chose: auto (the chart the query asks
 * for, a big number for a one-cell answer, else a table), table, chart,
 * stat or list (lattice_widget_data_new_from_query_result()).  In a room's
 * sidebar the query runs for that room: `here()` is the room's id.
 *
 * Queries run on the engine's own thread (lattice_query_engine_run_in_
 * room_async()), never on the main loop; a refresh that is overtaken is
 * cancelled.  They run again when the search index took in new messages, so
 * a widget drawn before the account was open does not stay empty until its
 * refresh interval is over.  A query that does not parse, or fails, becomes the widget's
 * error, with the engine's message (which points at the problem).
 */

#include "lattice.h"
#include "account/lattice-account-data-private.h"
#include "account/lattice-account-private.h"
#include "widget/lattice-widget-private.h"

#include <string.h>

/* New messages run the queries again soon, but in a busy account not more
 * often than the types' shortest refresh interval. */
#define INDEXED_DELAY_MS 1000
#define INDEXED_GAP_MS   30000

#define LATTICE_TYPE_WIDGET_LQL_PROVIDER (lattice_widget_lql_provider_get_type())
G_DECLARE_FINAL_TYPE(LatticeWidgetLqlProvider, lattice_widget_lql_provider, LATTICE, WIDGET_LQL_PROVIDER, GObject)

struct _LatticeWidgetLqlProvider
{
	GObject             parent_instance;
	LatticeApp         *app;            /* weak */
	gulong              active_id;      /* its ::notify::active-account */
	gulong              rooms_id;       /* its ::rooms-changed */
	LatticeAccountData *data;           /* the active account's */
	gulong              indexed_id;     /* its ::indexed */
	guint               invalidate_id;
	gboolean            news;           /* messages came since the last run */
	gint64              invalidated_at; /* monotonic, the last run for news; 0: never */
};

static void provider_iface_init(LatticeWidgetProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeWidgetLqlProvider, lattice_widget_lql_provider, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_WIDGET_PROVIDER, provider_iface_init))

static const gchar * const displays[] = { "auto", "table", "chart", "stat", "list", NULL };

/* the "Show as" setting both types share */
static void
add_display_field(
	LatticeWidgetType *type
){
	g_autoptr(LatticeWidgetField) field = lattice_widget_field_new("display", LATTICE_WIDGET_FIELD_CHOICE, "Show as",
	                                                               NULL);

	lattice_widget_field_set_choices(field, displays);
	lattice_widget_field_set_description(field, "auto: the query's chart, one number, or a table");
	lattice_widget_type_add_field(type, field);
}

static GPtrArray *
list_types(
	LatticeWidgetProvider *provider
){
	GPtrArray *types = g_ptr_array_new_with_free_func(g_object_unref);
	LatticeWidgetType *query;
	LatticeWidgetType *saved;
	g_autoptr(LatticeWidgetField) text = NULL;
	g_autoptr(LatticeWidgetField) name = NULL;

	(void)provider;
	query = lattice_widget_type_new("lql.query", "LQL query",
	                                "Any search over your history as a table, a list, a number or a chart; in a room, "
	                                "here() is that room",
	                                LATTICE_WIDGET_CONTEXT_DASHBOARD | LATTICE_WIDGET_CONTEXT_ROOM, NULL);
	lattice_widget_type_set_icon(query, "system-search-symbolic");
	lattice_widget_type_set_source(query, "Built in");
	lattice_widget_type_set_refresh(query, 300, 30);
	lattice_widget_type_set_size(query, 2, 2);
	text = lattice_widget_field_new("query", LATTICE_WIDGET_FIELD_QUERY, "Query", NULL);
	lattice_widget_field_set_placeholder(text, "messages | filter ts > ago(1d) | summarize n = count(), by: {room}");
	lattice_widget_field_set_default(text, "rooms | filter unread > 0 | fields name, unread | sort unread DESC", NULL);
	lattice_widget_type_add_field(query, text);
	add_display_field(query);
	g_ptr_array_add(types, query);

	saved = lattice_widget_type_new("lql.saved", "Saved query", "One of your saved queries (search.saved), by name",
	                                LATTICE_WIDGET_CONTEXT_DASHBOARD | LATTICE_WIDGET_CONTEXT_ROOM, NULL);
	lattice_widget_type_set_icon(saved, "document-open-recent-symbolic");
	lattice_widget_type_set_source(saved, "Built in");
	lattice_widget_type_set_refresh(saved, 300, 30);
	lattice_widget_type_set_size(saved, 2, 2);
	name = lattice_widget_field_new("name", LATTICE_WIDGET_FIELD_TEXT, "Name", NULL);
	lattice_widget_field_set_description(name, "The name the query was saved under");
	lattice_widget_type_add_field(saved, name);
	add_display_field(saved);
	g_ptr_array_add(types, saved);
	return types;
}

/* the query a saved name stands for, or NULL */
static gchar *
saved_query(
	LatticeQueryEngine *engine,
	const gchar        *name
){
	g_autoptr(GPtrArray) saved = lattice_query_engine_get_saved(engine);
	guint i;

	for (i = 0; name != NULL && saved != NULL && i < saved->len; i++)
	{
		LatticeQueryCompletion *entry = g_ptr_array_index(saved, i);

		if (g_strcmp0(lattice_query_completion_get_label(entry), name) == 0)
			return g_strdup(lattice_query_completion_get_insert_text(entry));
	}
	return NULL;
}

typedef struct
{
	gchar *display;
} RenderData;

static void
render_data_free(
	gpointer data
){
	RenderData *r = data;

	g_free(r->display);
	g_free(r);
}

static void
on_query_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	RenderData *r = g_task_get_task_data(task);
	g_autoptr(LatticeQueryResult) answer = NULL;
	GError *error = NULL;

	answer = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	if (answer == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, lattice_widget_data_new_from_query_result(answer, r->display), g_object_unref);
	g_object_unref(task);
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
	LatticeWidgetLqlProvider *self = LATTICE_WIDGET_LQL_PROVIDER(provider);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	g_autofree gchar *query = NULL;
	LatticeQueryEngine *engine;
	RenderData *r;

	if (self->app == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "lattice is shutting down");
		g_object_unref(task);
		return;
	}
	engine = lattice_app_get_query_engine(self->app);

	/* the query: the user's, or the saved one by name */
	if (strcmp(lattice_widget_type_get_id(type), "lql.saved") == 0)
	{
		const gchar *name = lattice_widget_instance_get_config(instance, "name");

		query = saved_query(engine, name);
		if (query == NULL)
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no saved query named \"%s\"",
			                        name != NULL ? name : "");
			g_object_unref(task);
			return;
		}
	}
	else
		query = g_strdup(lattice_widget_instance_get_config(instance, "query"));
	if (query == NULL || query[0] == '\0')
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the query is empty");
		g_object_unref(task);
		return;
	}

	r = g_new0(RenderData, 1);
	r->display = g_strdup(lattice_widget_instance_get_config(instance, "display"));
	g_task_set_task_data(task, r, render_data_free);
	lattice_query_engine_run_in_room_async(engine, query, lattice_widget_instance_get_room_id(instance), cancellable,
	                                       on_query_done, task);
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

static void
provider_iface_init(
	LatticeWidgetProviderInterface *iface
){
	iface->list_types = list_types;
	iface->render_async = render_async;
	iface->render_finish = render_finish;
}

static gboolean
on_invalidate_timeout(
	gpointer data
){
	LatticeWidgetLqlProvider *self = data;

	self->invalidate_id = 0;
	/* the run for the account being open does not make its messages wait */
	if (self->news)
		self->invalidated_at = g_get_monotonic_time();
	self->news = FALSE;
	/* only the visible widgets draw again */
	lattice_widget_provider_invalidate(LATTICE_WIDGET_PROVIDER(self), NULL);
	return G_SOURCE_REMOVE;
}

/* The index has new messages: the queries run again, once for a burst. */
static void
on_indexed(
	LatticeAccountData *data,
	gpointer            user_data
){
	LatticeWidgetLqlProvider *self = user_data;
	gint64 wait = INDEXED_DELAY_MS;

	(void)data;
	self->news = TRUE;
	if (self->invalidate_id != 0)
		return;
	if (self->invalidated_at != 0)
		wait = MAX(wait, INDEXED_GAP_MS - (g_get_monotonic_time() - self->invalidated_at) / 1000);
	self->invalidate_id = g_timeout_add((guint)wait, on_invalidate_timeout, self);
}

/* Follows the active account's index (in a client the daemon tells of it). */
static void
watch_account(
	LatticeWidgetLqlProvider *self
){
	LatticeAccount *account = self->app != NULL ? lattice_app_get_active_account(self->app) : NULL;
	LatticeAccountData *data = account != NULL ? lattice_account_get_data_internal(account) : NULL;

	if (data == self->data)
		return;
	if (self->data != NULL)
		g_clear_signal_handler(&self->indexed_id, self->data);
	g_set_object(&self->data, data);
	/* another account's messages: no waiting for the last one's gap */
	g_clear_handle_id(&self->invalidate_id, g_source_remove);
	self->invalidated_at = 0;
	self->news = FALSE;
	if (data == NULL)
		return;
	self->indexed_id = g_signal_connect(data, "indexed", G_CALLBACK(on_indexed), self);
	/* what the store already holds can be read now */
	self->invalidate_id = g_timeout_add(INDEXED_DELAY_MS, on_invalidate_timeout, self);
}

static void
on_active_account(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	watch_account(user_data);
}

static void
on_rooms_changed(
	LatticeApp *app,
	gpointer    user_data
){
	(void)app;
	watch_account(user_data);
}

static void
lattice_widget_lql_provider_dispose(
	GObject *object
){
	LatticeWidgetLqlProvider *self = LATTICE_WIDGET_LQL_PROVIDER(object);

	g_clear_handle_id(&self->invalidate_id, g_source_remove);
	if (self->data != NULL)
		g_clear_signal_handler(&self->indexed_id, self->data);
	g_clear_object(&self->data);
	if (self->app != NULL)
	{
		g_clear_signal_handler(&self->active_id, self->app);
		g_clear_signal_handler(&self->rooms_id, self->app);
		g_object_remove_weak_pointer(G_OBJECT(self->app), (gpointer *)&self->app);
	}
	self->app = NULL;
	G_OBJECT_CLASS(lattice_widget_lql_provider_parent_class)->dispose(object);
}

static void
lattice_widget_lql_provider_class_init(
	LatticeWidgetLqlProviderClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_widget_lql_provider_dispose;
}

static void
lattice_widget_lql_provider_init(
	LatticeWidgetLqlProvider *self
){
	(void)self;
}

LatticeWidgetProvider *
lattice_widget_lql_provider_new_internal(
	LatticeApp *app
){
	LatticeWidgetLqlProvider *self = g_object_new(LATTICE_TYPE_WIDGET_LQL_PROVIDER, NULL);

	self->app = app;
	g_object_add_weak_pointer(G_OBJECT(app), (gpointer *)&self->app);
	self->active_id = g_signal_connect(app, "notify::active-account", G_CALLBACK(on_active_account), self);
	self->rooms_id = g_signal_connect(app, "rooms-changed", G_CALLBACK(on_rooms_changed), self);
	watch_account(self);
	return LATTICE_WIDGET_PROVIDER(self);
}
