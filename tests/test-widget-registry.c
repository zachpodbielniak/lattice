/* test-widget-registry.c - widget providers, the registry, placed widgets
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A fake provider (two types, a counter it renders, switches to fail, to
 * answer late, to stop offering its types) drives:
 *
 *   - the registry: listing, ordering, contexts, lookups, a type offered
 *     twice (the first provider keeps it), removing a provider;
 *   - creating widgets: unknown type, wrong place, bad settings, defaults;
 *   - refreshing: loading, ready, stale (data kept), error (no data), a
 *     refresh overtaken by a newer one (the old answer is dropped),
 *     cancelling on dispose;
 *   - visibility: only a visible widget renders on its own;
 *   - availability: a type that goes away leaves the widget UNAVAILABLE
 *     with its settings intact, and it comes back with them;
 *   - actions: plugin actions reach the provider, the rest are refused;
 *   - settings, refresh interval and title checks;
 *   - ::invalidated redraws a visible widget, but never one the user set
 *     to refresh by hand only.
 */

#include <lattice.h>
#include <string.h>

/* ── a fake provider ─────────────────────────────────────────────────── */

#define TEST_TYPE_PROVIDER (test_provider_get_type())
G_DECLARE_FINAL_TYPE(TestProvider, test_provider, TEST, PROVIDER, GObject)

struct _TestProvider
{
	GObject  parent_instance;
	gchar   *prefix;        /* type ids: "<prefix>.counter", "<prefix>.room" */
	gboolean offer;         /* whether types are listed */
	gboolean fail;          /* render fails */
	gboolean answer_error;  /* render succeeds with error data (a plugin's "kind": "error") */
	guint    delay_ms;      /* answer after this long (ignores cancellation) */
	guint    renders;       /* how many renders started */
	guint    counter;       /* the value the next render shows */
	gchar   *last_action;   /* the last plugin action id */
};

static void test_provider_iface_init(LatticeWidgetProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestProvider, test_provider, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_WIDGET_PROVIDER, test_provider_iface_init))

static GPtrArray *
provider_list_types(
	LatticeWidgetProvider *provider
){
	TestProvider *self = TEST_PROVIDER(provider);
	GPtrArray *types = g_ptr_array_new_with_free_func(g_object_unref);
	g_autofree gchar *counter_id = g_strdup_printf("%s.counter", self->prefix);
	g_autofree gchar *room_id = g_strdup_printf("%s.room", self->prefix);
	LatticeWidgetType *counter;
	LatticeWidgetType *room;
	g_autoptr(LatticeWidgetField) step = NULL;

	if (!self->offer)
		return types;
	counter = lattice_widget_type_new(counter_id, "Counter", "Counts renders",
	                                  LATTICE_WIDGET_CONTEXT_DASHBOARD | LATTICE_WIDGET_CONTEXT_ROOM, NULL);
	lattice_widget_type_set_refresh(counter, 60, 30);
	lattice_widget_type_set_size(counter, 2, 1);
	lattice_widget_type_set_source(counter, "Test");
	step = lattice_widget_field_new("step", LATTICE_WIDGET_FIELD_INT, "Step", NULL);
	lattice_widget_field_set_range(step, 1, 10);
	lattice_widget_field_set_default(step, "1", NULL);
	lattice_widget_type_add_field(counter, step);
	g_ptr_array_add(types, counter);
	room = lattice_widget_type_new(room_id, "A room thing", NULL, LATTICE_WIDGET_CONTEXT_ROOM, NULL);
	lattice_widget_type_set_source(room, "Test");
	g_ptr_array_add(types, room);
	return types;
}

static gboolean
on_late_answer(
	gpointer data
){
	GTask *task = data;
	TestProvider *self = g_task_get_source_object(task);
	g_autofree gchar *value = g_strdup_printf("%u", ++self->counter);

	/* deliberately ignores cancellation: the instance must drop it itself */
	g_task_return_pointer(task, lattice_widget_data_new_stat(value, "late", NULL, 0), g_object_unref);
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

static void
provider_render_async(
	LatticeWidgetProvider *provider,
	LatticeWidgetType     *type,
	LatticeWidgetInstance *instance,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	TestProvider *self = TEST_PROVIDER(provider);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	g_autofree gchar *value = NULL;
	guint64 step = 1;

	self->renders++;
	if (self->delay_ms > 0)
	{
		g_task_set_check_cancellable(task, FALSE);
		g_timeout_add(self->delay_ms, on_late_answer, task);
		return;
	}
	if (self->answer_error)
	{
		g_task_return_pointer(task, lattice_widget_data_new_error("the server refused"), g_object_unref);
		g_object_unref(task);
		return;
	}
	if (self->fail)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the backend is down");
		g_object_unref(task);
		return;
	}
	g_ascii_string_to_unsigned(lattice_widget_instance_get_config(instance, "step") != NULL
	                           ? lattice_widget_instance_get_config(instance, "step") : "1", 10, 1, 10, &step, NULL);
	self->counter += (guint)step;
	value = g_strdup_printf("%u", self->counter);
	g_task_return_pointer(task, lattice_widget_data_new_stat(value, lattice_widget_type_get_id(type), NULL, 0),
	                      g_object_unref);
	g_object_unref(task);
}

static LatticeWidgetData *
provider_render_finish(
	LatticeWidgetProvider  *provider,
	GAsyncResult           *result,
	GError                **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static gboolean
provider_activate(
	LatticeWidgetProvider  *provider,
	LatticeWidgetType      *type,
	LatticeWidgetInstance  *instance,
	LatticeWidgetAction    *action,
	GError                **error
){
	TestProvider *self = TEST_PROVIDER(provider);

	g_free(self->last_action);
	self->last_action = g_strdup(lattice_widget_action_get_id(action));
	return TRUE;
}

static void
test_provider_iface_init(
	LatticeWidgetProviderInterface *iface
){
	iface->list_types = provider_list_types;
	iface->render_async = provider_render_async;
	iface->render_finish = provider_render_finish;
	iface->activate = provider_activate;
}

static void
test_provider_finalize(
	GObject *object
){
	TestProvider *self = TEST_PROVIDER(object);

	g_free(self->prefix);
	g_free(self->last_action);
	G_OBJECT_CLASS(test_provider_parent_class)->finalize(object);
}

static void
test_provider_class_init(
	TestProviderClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = test_provider_finalize;
}

static void
test_provider_init(
	TestProvider *self
){
	self->offer = TRUE;
}

static TestProvider *
provider_new(
	const gchar *prefix
){
	TestProvider *self = g_object_new(TEST_TYPE_PROVIDER, NULL);

	self->prefix = g_strdup(prefix);
	return self;
}

/* runs the main loop until @instance leaves LOADING (or 5 s) */
static void
settle(
	LatticeWidgetInstance *instance
){
	gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

	while (lattice_widget_instance_get_state(instance) == LATTICE_WIDGET_STATE_LOADING &&
	       g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	while (g_main_context_iteration(NULL, FALSE))
		;
}

/* runs the main loop for @ms milliseconds */
static void
spin(
	guint ms
){
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

/* ── the registry ────────────────────────────────────────────────────── */

static void
test_registry(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = lattice_widget_registry_new();
	g_autoptr(TestProvider) a = provider_new("alpha");
	g_autoptr(TestProvider) b = provider_new("alpha");
	g_autoptr(GPtrArray) dashboard = NULL;
	g_autoptr(GPtrArray) room = NULL;
	guint changes = 0;

	g_signal_connect_swapped(registry, "types-changed", G_CALLBACK(g_atomic_int_inc), &changes);
	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(a));
	g_assert_cmpuint(changes, ==, 1);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_widget_registry_get_types(registry)), ==, 2);
	g_assert_nonnull(lattice_widget_registry_lookup_type(registry, "alpha.counter"));
	g_assert_true(lattice_widget_registry_lookup_provider(registry, "alpha.counter") == LATTICE_WIDGET_PROVIDER(a));
	g_assert_null(lattice_widget_registry_lookup_type(registry, "alpha.nothing"));

	/* contexts */
	dashboard = lattice_widget_registry_list_types(registry, LATTICE_WIDGET_CONTEXT_DASHBOARD);
	room = lattice_widget_registry_list_types(registry, LATTICE_WIDGET_CONTEXT_ROOM);
	g_assert_cmpuint(dashboard->len, ==, 1);
	g_assert_cmpuint(room->len, ==, 2);

	/* the same ids from a second provider: the first keeps them */
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*offered twice*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*offered twice*");
	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(b));
	g_test_assert_expected_messages();
	g_assert_true(lattice_widget_registry_lookup_provider(registry, "alpha.counter") == LATTICE_WIDGET_PROVIDER(a));

	/* adding twice does nothing; removing the first hands the ids to the second */
	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(b));
	lattice_widget_registry_remove_provider(registry, LATTICE_WIDGET_PROVIDER(a));
	g_assert_true(lattice_widget_registry_lookup_provider(registry, "alpha.counter") == LATTICE_WIDGET_PROVIDER(b));
	lattice_widget_registry_remove_provider(registry, LATTICE_WIDGET_PROVIDER(b));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_widget_registry_get_types(registry)), ==, 0);
}

static void
test_create(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = lattice_widget_registry_new();
	g_autoptr(TestProvider) p = provider_new("t");
	g_autoptr(GHashTable) config = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(LatticeWidgetInstance) w = NULL;
	g_autoptr(LatticeWidgetInstance) w2 = NULL;
	g_autoptr(GError) error = NULL;
	guint col;
	guint row;
	guint width;
	guint height;

	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(p));

	g_assert_null(lattice_widget_registry_create_instance(registry, "t.nope", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	/* a room-only type on a dashboard */
	g_assert_null(lattice_widget_registry_create_instance(registry, "t.room", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_hash_table_insert(config, "step", "11");
	g_assert_null(lattice_widget_registry_create_instance(registry, "t.counter", NULL, config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	g_hash_table_insert(config, "step", "3");
	w = lattice_widget_registry_create_instance(registry, "t.counter", NULL, config, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_widget_instance_validate_id(lattice_widget_instance_get_id(w), NULL));
	g_assert_cmpstr(lattice_widget_instance_get_type_id(w), ==, "t.counter");
	g_assert_null(lattice_widget_instance_get_room_id(w));
	g_assert_cmpstr(lattice_widget_instance_get_title(w), ==, "Counter");
	g_assert_cmpstr(lattice_widget_instance_get_config(w, "step"), ==, "3");
	g_assert_cmpuint(lattice_widget_instance_get_refresh(w), ==, 60);
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_IDLE);
	g_assert_null(lattice_widget_instance_get_data(w));
	lattice_widget_instance_get_geometry(w, &col, &row, &width, &height);
	g_assert_cmpuint(width, ==, 2);
	g_assert_cmpuint(height, ==, 1);

	/* ids are unique; a room widget knows its room */
	w2 = lattice_widget_registry_create_instance(registry, "t.room", "!r:example.org", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_widget_instance_get_id(w), !=, lattice_widget_instance_get_id(w2));
	g_assert_cmpstr(lattice_widget_instance_get_room_id(w2), ==, "!r:example.org");

	/* id checks */
	g_assert_false(lattice_widget_instance_validate_id("", NULL));
	g_assert_false(lattice_widget_instance_validate_id("a b", NULL));
	g_assert_false(lattice_widget_instance_validate_id("../x", NULL));
}

/* ── refreshing ──────────────────────────────────────────────────────── */

static void
test_refresh(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = lattice_widget_registry_new();
	g_autoptr(TestProvider) p = provider_new("t");
	g_autoptr(LatticeWidgetInstance) w = NULL;
	g_autoptr(LatticeWidgetInstance) fresh = NULL;
	guint changes = 0;
	gint64 before;

	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(p));
	w = lattice_widget_registry_create_instance(registry, "t.counter", NULL, NULL, NULL);
	g_signal_connect_swapped(w, "changed", G_CALLBACK(g_atomic_int_inc), &changes);

	/* not visible: nothing renders on its own */
	spin(50);
	g_assert_cmpuint(p->renders, ==, 0);

	/* visible with no data: renders at once */
	before = g_get_real_time() / G_USEC_PER_SEC;
	lattice_widget_instance_set_visible(w, TRUE);
	g_assert_true(lattice_widget_instance_get_visible(w));
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_LOADING);
	settle(w);
	g_assert_cmpuint(p->renders, ==, 1);
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(w)), ==, "1");
	g_assert_cmpint(lattice_widget_instance_get_updated(w), >=, before);
	g_assert_cmpuint(changes, >=, 2);

	/* hidden and shown again with fresh data: no new render */
	lattice_widget_instance_set_visible(w, FALSE);
	lattice_widget_instance_set_visible(w, TRUE);
	settle(w);
	g_assert_cmpuint(p->renders, ==, 1);

	/* a failure with data: stale, data kept */
	p->fail = TRUE;
	lattice_widget_instance_refresh(w);
	settle(w);
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_STALE);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(w)), ==, "1");
	g_assert_cmpstr(lattice_widget_instance_get_error(w), ==, "the backend is down");

	/* recovering clears the error */
	p->fail = FALSE;
	lattice_widget_instance_refresh(w);
	settle(w);
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_null(lattice_widget_instance_get_error(w));

	/* a failure without data: error, with an error message to show */
	p->fail = TRUE;
	fresh = lattice_widget_registry_create_instance(registry, "t.counter", NULL, NULL, NULL);
	lattice_widget_instance_refresh(fresh);
	settle(fresh);
	g_assert_cmpint(lattice_widget_instance_get_state(fresh), ==, LATTICE_WIDGET_STATE_ERROR);
	g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(fresh)), ==,
	                LATTICE_WIDGET_DATA_ERROR);
	/* an errored widget becoming visible tries again */
	p->fail = FALSE;
	lattice_widget_instance_set_visible(fresh, TRUE);
	settle(fresh);
	g_assert_cmpint(lattice_widget_instance_get_state(fresh), ==, LATTICE_WIDGET_STATE_READY);

	/* a render that answers error data is an error, as pushed error data is */
	p->answer_error = TRUE;
	lattice_widget_instance_refresh(fresh);
	settle(fresh);
	g_assert_cmpint(lattice_widget_instance_get_state(fresh), ==, LATTICE_WIDGET_STATE_ERROR);
	g_assert_cmpstr(lattice_widget_instance_get_error(fresh), ==, "the server refused");
	p->answer_error = FALSE;
	lattice_widget_instance_refresh(fresh);
	settle(fresh);
	g_assert_cmpint(lattice_widget_instance_get_state(fresh), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_null(lattice_widget_instance_get_error(fresh));
}

static void
test_overtaken(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = lattice_widget_registry_new();
	g_autoptr(TestProvider) p = provider_new("t");
	g_autoptr(LatticeWidgetInstance) w = NULL;
	gint64 until;

	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(p));
	w = lattice_widget_registry_create_instance(registry, "t.counter", NULL, NULL, NULL);

	/* two refreshes; the first answers after the second started: only the second counts */
	p->delay_ms = 50;
	lattice_widget_instance_refresh(w);
	p->delay_ms = 0;
	p->counter = 100;
	lattice_widget_instance_refresh(w);
	settle(w);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(w)), ==, "101");
	/* the late answer arrives and is dropped */
	until = g_get_monotonic_time() + 200 * 1000;
	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(w)), ==, "101");
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);

	/* disposed while a late answer is out: nothing crashes */
	p->delay_ms = 30;
	lattice_widget_instance_refresh(w);
	g_clear_object(&w);
	spin(100);
}

/* ── availability ────────────────────────────────────────────────────── */

/* "by hand only" is kept when the provider says its data changed */
static void
test_invalidated(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = lattice_widget_registry_new();
	g_autoptr(TestProvider) p = provider_new("t");
	g_autoptr(LatticeWidgetInstance) w = NULL;
	guint renders;

	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(p));
	w = lattice_widget_registry_create_instance(registry, "t.counter", NULL, NULL, NULL);
	lattice_widget_instance_set_visible(w, TRUE);
	settle(w);
	renders = p->renders;

	/* on its interval: new data is drawn at once */
	lattice_widget_provider_invalidate(LATTICE_WIDGET_PROVIDER(p), "t.counter");
	settle(w);
	g_assert_cmpuint(p->renders, ==, renders + 1);

	/* by hand only: not for new data, only when asked */
	g_assert_true(lattice_widget_instance_set_refresh(w, 0, NULL));
	lattice_widget_provider_invalidate(LATTICE_WIDGET_PROVIDER(p), "t.counter");
	lattice_widget_provider_invalidate(LATTICE_WIDGET_PROVIDER(p), NULL);
	settle(w);
	g_assert_cmpuint(p->renders, ==, renders + 1);
	lattice_widget_instance_refresh(w);
	settle(w);
	g_assert_cmpuint(p->renders, ==, renders + 2);

	/* and an interval again */
	g_assert_true(lattice_widget_instance_set_refresh(w, 45, NULL));
	lattice_widget_provider_invalidate(LATTICE_WIDGET_PROVIDER(p), NULL);
	settle(w);
	g_assert_cmpuint(p->renders, ==, renders + 3);
}

static void
test_unavailable(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = lattice_widget_registry_new();
	g_autoptr(TestProvider) p = provider_new("t");
	g_autoptr(LatticeWidgetInstance) w = NULL;
	g_autoptr(GHashTable) config = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GError) error = NULL;

	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(p));
	g_hash_table_insert(config, "step", "5");
	w = lattice_widget_registry_create_instance(registry, "t.counter", NULL, config, NULL);
	lattice_widget_instance_set_visible(w, TRUE);
	settle(w);
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);

	/* the same types listed again (another plugin changed): data kept, no render */
	{
		guint renders = p->renders;

		lattice_widget_provider_types_changed(LATTICE_WIDGET_PROVIDER(p));
		settle(w);
		g_assert_cmpuint(p->renders, ==, renders);
		g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);
		g_assert_nonnull(lattice_widget_instance_get_data(w));
	}

	/* the type goes away (a plugin turned off) */
	p->offer = FALSE;
	lattice_widget_provider_types_changed(LATTICE_WIDGET_PROVIDER(p));
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_UNAVAILABLE);
	g_assert_null(lattice_widget_instance_get_widget_type(w));
	g_assert_null(lattice_widget_instance_get_data(w));
	/* the title falls back to the type id; the settings stay */
	g_assert_cmpstr(lattice_widget_instance_get_title(w), ==, "t.counter");
	g_assert_cmpstr(lattice_widget_instance_get_config(w, "step"), ==, "5");
	g_assert_false(lattice_widget_instance_set_config(w, config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	/* refreshing does nothing */
	lattice_widget_instance_refresh(w);
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_UNAVAILABLE);

	/* it comes back with its settings, and renders since it is visible */
	p->offer = TRUE;
	lattice_widget_provider_types_changed(LATTICE_WIDGET_PROVIDER(p));
	settle(w);
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_cmpstr(lattice_widget_instance_get_config(w, "step"), ==, "5");
	g_assert_cmpstr(lattice_widget_instance_get_title(w), ==, "Counter");
}

/* ── actions and settings ────────────────────────────────────────────── */

static void
test_actions_and_settings(void)
{
	g_autoptr(LatticeWidgetRegistry) registry = lattice_widget_registry_new();
	g_autoptr(TestProvider) p = provider_new("t");
	g_autoptr(LatticeWidgetInstance) w = NULL;
	g_autoptr(LatticeWidgetAction) plugin = lattice_widget_action_new_plugin("close", "7", NULL);
	g_autoptr(LatticeWidgetAction) room = lattice_widget_action_new_open_room("!a:b", NULL);
	g_autoptr(GHashTable) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *long_title = g_strnfill(LATTICE_WIDGET_TITLE_MAX + 1, 'x');

	lattice_widget_registry_add_provider(registry, LATTICE_WIDGET_PROVIDER(p));
	w = lattice_widget_registry_create_instance(registry, "t.counter", NULL, NULL, NULL);

	g_assert_true(lattice_widget_instance_activate(w, plugin, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(p->last_action, ==, "close");
	g_assert_false(lattice_widget_instance_activate(w, room, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	/* settings: a bad value changes nothing; a good one refreshes */
	config = lattice_widget_instance_dup_config(w);
	g_hash_table_replace(config, g_strdup("step"), g_strdup("0"));
	g_assert_false(lattice_widget_instance_set_config(w, config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpstr(lattice_widget_instance_get_config(w, "step"), ==, "1");
	g_hash_table_replace(config, g_strdup("step"), g_strdup("4"));
	g_assert_true(lattice_widget_instance_set_config(w, config, NULL));
	settle(w);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(w)), ==, "4");

	/* refresh: 0 or at least the type's minimum (30), at most a day */
	g_assert_false(lattice_widget_instance_set_refresh(w, 10, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_widget_instance_set_refresh(w, 90000, NULL));
	g_assert_true(lattice_widget_instance_set_refresh(w, 0, NULL));
	g_assert_cmpuint(lattice_widget_instance_get_refresh(w), ==, 0);
	g_assert_true(lattice_widget_instance_set_refresh(w, 45, NULL));

	/* titles: cleaned, blank goes back to the type's name, too long refused */
	g_assert_true(lattice_widget_instance_set_title(w, "  My\tcounter  ", NULL));
	g_assert_cmpstr(lattice_widget_instance_get_title(w), ==, "My counter");
	g_assert_true(lattice_widget_instance_set_title(w, "   ", NULL));
	g_assert_null(lattice_widget_instance_get_custom_title(w));
	g_assert_cmpstr(lattice_widget_instance_get_title(w), ==, "Counter");
	g_assert_false(lattice_widget_instance_set_title(w, long_title, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* geometry is clamped */
	lattice_widget_instance_set_geometry(w, 2, 3, 0, 99);
	{
		guint c;
		guint r;
		guint width;
		guint height;

		lattice_widget_instance_get_geometry(w, &c, &r, &width, &height);
		g_assert_cmpuint(c, ==, 2);
		g_assert_cmpuint(r, ==, 3);
		g_assert_cmpuint(width, ==, 1);
		g_assert_cmpuint(height, ==, LATTICE_WIDGET_MAX_SPAN);
	}
}

/* a provider with no vfuncs at all: the wrappers refuse, never succeed */
#define TEST_TYPE_EMPTY_PROVIDER (test_empty_provider_get_type())
G_DECLARE_FINAL_TYPE(TestEmptyProvider, test_empty_provider, TEST, EMPTY_PROVIDER, GObject)

struct _TestEmptyProvider
{
	GObject parent_instance;
};

static void
test_empty_provider_iface_init(
	LatticeWidgetProviderInterface *iface
){
	(void)iface;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TestEmptyProvider, test_empty_provider, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_WIDGET_PROVIDER, test_empty_provider_iface_init))

static void
test_empty_provider_class_init(
	TestEmptyProviderClass *klass
){
	(void)klass;
}

static void
test_empty_provider_init(
	TestEmptyProvider *self
){
	(void)self;
}

static void
on_empty_render(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError **error = user_data;

	g_assert_null(lattice_widget_provider_render_finish(LATTICE_WIDGET_PROVIDER(source), result, error));
}

static void
test_missing_vfuncs(void)
{
	g_autoptr(TestEmptyProvider) p = g_object_new(TEST_TYPE_EMPTY_PROVIDER, NULL);
	g_autoptr(GPtrArray) types = lattice_widget_provider_list_types(LATTICE_WIDGET_PROVIDER(p));
	g_autoptr(GError) error = NULL;

	g_assert_cmpuint(types->len, ==, 0);
	lattice_widget_provider_render_async(LATTICE_WIDGET_PROVIDER(p), NULL, NULL, NULL, on_empty_render, &error);
	while (error == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	g_assert_false(lattice_widget_provider_activate(LATTICE_WIDGET_PROVIDER(p), NULL, NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/widget/registry/types", test_registry);
	g_test_add_func("/widget/registry/create", test_create);
	g_test_add_func("/widget/instance/refresh", test_refresh);
	g_test_add_func("/widget/instance/invalidated", test_invalidated);
	g_test_add_func("/widget/instance/overtaken", test_overtaken);
	g_test_add_func("/widget/instance/unavailable", test_unavailable);
	g_test_add_func("/widget/instance/actions-settings", test_actions_and_settings);
	g_test_add_func("/widget/provider/missing-vfuncs", test_missing_vfuncs);
	return g_test_run();
}
