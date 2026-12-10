/* test-docs-widgets.c - every example in docs/widgets works
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The widget documentation teaches by example; this keeps the examples
 * true.  In the org files of docs/widgets:
 *
 *   #+begin_src lql [:expect rows|error]   runs on the demo, in the
 *       showcase room (so here() names a room), like test-docs-queries;
 *   #+begin_src json :check widget-data    is read by
 *       lattice_widget_data_new_from_json() without an error;
 *   #+begin_src json :check dashboard      is read by
 *       lattice_dashboard_load_json() without an error, and written
 *       back with every dashboard it named;
 *   #+begin_src <any> :tangle <plugin>/<file>   is written out as that
 *       plugin's file; every plugin so made is turned on, approved,
 *       loaded, and each of its widgets drawn on a dashboard: it must
 *       come out READY.
 */

#include "plugin-test-util.h"

typedef struct
{
	gchar *file;
	guint  line;
	gchar *lang;     /* "lql", "json", or "tangle" (a plugin file) */
	gchar *check;    /* lql: NULL, "rows", "error"; json: "widget-data", "dashboard" */
	gchar *text;
} Example;

static void
example_free(
	gpointer data
){
	Example *e = data;

	g_free(e->file);
	g_free(e->lang);
	g_free(e->check);
	g_free(e->text);
	g_free(e);
}

/* the value after @key on a #+begin_src line, or NULL */
static gchar *
header_arg(
	const gchar *line,
	const gchar *key
){
	const gchar *at = strstr(line, key);
	const gchar *end;

	if (at == NULL)
		return NULL;
	at += strlen(key);
	end = at;
	while (*end != '\0' && *end != ' ')
		end++;
	return g_strndup(at, end - at);
}

static void
collect(
	const gchar *path,
	GPtrArray   *out
){
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	GString *body = NULL;
	Example *current = NULL;
	guint i;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *line = lines[i];

		if (current == NULL && g_ascii_strncasecmp(line, "#+begin_src lql", 15) == 0)
		{
			current = g_new0(Example, 1);
			current->lang = g_strdup("lql");
			current->check = header_arg(line, ":expect ");
		}
		else if (current == NULL && g_ascii_strncasecmp(line, "#+begin_src json", 16) == 0 &&
		         strstr(line, ":check ") != NULL)
		{
			current = g_new0(Example, 1);
			current->lang = g_strdup("json");
			current->check = header_arg(line, ":check ");
		}
		else if (current == NULL && g_ascii_strncasecmp(line, "#+begin_src ", 12) == 0 &&
		         strstr(line, ":tangle ") != NULL)
		{
			/* check: the path to write it to */
			current = g_new0(Example, 1);
			current->lang = g_strdup("tangle");
			current->check = header_arg(line, ":tangle ");
		}
		else if (current != NULL && g_ascii_strncasecmp(line, "#+end_src", 9) == 0)
		{
			current->text = g_string_free(body, FALSE);
			g_ptr_array_add(out, current);
			current = NULL;
			body = NULL;
			continue;
		}
		else if (current != NULL)
		{
			/* a query is one line; JSON and files keep their lines */
			if (strcmp(current->lang, "tangle") == 0)
			{
				g_string_append(body, line);
				g_string_append_c(body, '\n');
				continue;
			}
			if (body->len > 0)
				g_string_append_c(body, strcmp(current->lang, "lql") == 0 ? ' ' : '\n');
			g_string_append(body, line);
			continue;
		}
		else
			continue;
		current->file = g_path_get_basename(path);
		current->line = i + 1;
		body = g_string_new(NULL);
	}
	g_assert_null(current);
}

typedef struct
{
	GMainLoop          *loop;
	LatticeQueryResult *result;
	GError             *error;
} Wait;

static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *wait = user_data;

	wait->result = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &wait->error);
	g_main_loop_quit(wait->loop);
}

static void
check_lql(
	LatticeApp *app,
	Example    *e
){
	Wait wait = { g_main_loop_new(NULL, FALSE), NULL, NULL };

	lattice_query_engine_run_in_room_async(lattice_app_get_query_engine(app), e->text, LATTICE_DEMO_ROOM_ID, NULL,
	                                       on_done, &wait);
	g_main_loop_run(wait.loop);
	g_main_loop_unref(wait.loop);
	if (g_strcmp0(e->check, "error") == 0)
	{
		if (wait.result != NULL)
			g_error("%s:%u: expected an error: %s", e->file, e->line, e->text);
	}
	else if (wait.result == NULL)
		g_error("%s:%u: %s\n%s", e->file, e->line, e->text, wait.error->message);
	else if (g_strcmp0(e->check, "rows") == 0 && lattice_query_result_get_n_rows(wait.result) == 0)
		g_error("%s:%u: found nothing on the demo: %s", e->file, e->line, e->text);
	g_clear_object(&wait.result);
	g_clear_error(&wait.error);
}

static void
check_json(
	LatticeApp *app,
	Example    *e
){
	g_autoptr(GError) error = NULL;

	if (g_strcmp0(e->check, "widget-data") == 0)
	{
		g_autoptr(LatticeWidgetData) data = lattice_widget_data_new_from_json(e->text, -1, &error);

		if (data == NULL)
			g_error("%s:%u: %s", e->file, e->line, error->message);
	}
	else if (g_strcmp0(e->check, "dashboard") == 0)
	{
		g_autoptr(LatticeDashboard) dashboard = lattice_dashboard_new(lattice_app_get_widget_registry(app));
		g_autofree gchar *written = NULL;

		if (!lattice_dashboard_load_json(dashboard, e->text, &error))
			g_error("%s:%u: %s", e->file, e->line, error->message);
		written = lattice_dashboard_to_json(dashboard);
		g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_get_boards(dashboard)), >=, 1);
		g_assert_nonnull(written);
	}
	else
		g_error("%s:%u: unknown :check %s", e->file, e->line, e->check);
}

/* the tangled plugins: written, approved, loaded, every widget drawn */
static guint
check_plugins(
	GPtrArray *examples
){
	g_autofree gchar *root = test_plugin_root("docs-widgets");
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GHashTable) ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	LatticePluginManager *manager;
	GHashTableIter iter;
	gpointer key;
	const gchar *path[2];
	guint drawn = 0;
	guint i;

	for (i = 0; i < examples->len; i++)
	{
		Example *e = g_ptr_array_index(examples, i);
		g_autofree gchar *dir = NULL;
		g_autofree gchar *name = NULL;

		if (strcmp(e->lang, "tangle") != 0)
			continue;
		dir = g_path_get_dirname(e->check);
		name = g_path_get_basename(e->check);
		g_assert_cmpstr(dir, !=, ".");
		{
			g_autofree gchar *full = g_build_filename(root, dir, NULL);

			write_file(full, name, e->text);
		}
		g_hash_table_add(ids, g_strdup(dir));
	}

	app = lattice_app_new(config);
	lattice_app_activate_demo(app);
	(void)lattice_app_get_widget_registry(app);
	manager = lattice_app_get_plugins(app);
	path[0] = root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_load_all(manager);
	g_hash_table_iter_init(&iter, ids);
	while (g_hash_table_iter_next(&iter, &key, NULL))
	{
		LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, key);
		g_autoptr(GError) error = NULL;

		if (plugin == NULL)
			g_error("docs plugin %s was not found: %s", (const gchar *)key,
			        g_strjoinv("; ", lattice_plugin_manager_get_warnings(manager)));
		if (!lattice_plugin_runtime_is_supported(lattice_plugin_get_runtime(plugin)))
			continue;
		g_assert_true(lattice_plugin_manager_approve(manager, plugin, &error));
		g_assert_no_error(error);
	}
	lattice_plugin_manager_load_all(manager);

	g_hash_table_iter_init(&iter, ids);
	while (g_hash_table_iter_next(&iter, &key, NULL))
	{
		LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, key);
		g_autoptr(GPtrArray) types = NULL;
		guint t;

		if (!lattice_plugin_runtime_is_supported(lattice_plugin_get_runtime(plugin)))
			continue;
		expect_state(manager, key, LATTICE_PLUGIN_STATE_LOADED);
		types = lattice_plugin_get_widget_types(plugin);
		for (t = 0; t < types->len; t++)
		{
			const gchar *type_id = lattice_widget_type_get_id(g_ptr_array_index(types, t));
			g_autoptr(LatticeWidgetInstance) w = NULL;
			g_autoptr(GError) error = NULL;
			gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

			w = lattice_widget_registry_create_instance(lattice_app_get_widget_registry(app), type_id, NULL, NULL,
			                                            &error);
			if (w == NULL)
				g_error("%s: %s", type_id, error->message);
			lattice_widget_instance_refresh(w);
			while ((lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_LOADING ||
			        lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_IDLE) &&
			       g_get_monotonic_time() < until)
				g_main_context_iteration(NULL, FALSE);
			if (lattice_widget_instance_get_state(w) != LATTICE_WIDGET_STATE_READY)
				g_error("%s: state %d (%s)", type_id, lattice_widget_instance_get_state(w),
				        lattice_widget_instance_get_error(w) != NULL ? lattice_widget_instance_get_error(w) : "");
			drawn++;
		}
	}
	return drawn;
}

static void
test_docs_widgets(void)
{
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GPtrArray) examples = g_ptr_array_new_with_free_func(example_free);
	g_autoptr(GDir) dir = NULL;
	g_autofree gchar *docs = g_build_filename(LATTICE_SRCDIR, "docs", "widgets", NULL);
	const gchar *name;
	guint lql = 0;
	guint json = 0;
	guint i;

	dir = g_dir_open(docs, 0, NULL);
	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		if (g_str_has_suffix(name, ".org"))
		{
			g_autofree gchar *path = g_build_filename(docs, name, NULL);

			collect(path, examples);
		}
	}

	app = lattice_app_new(NULL);
	lattice_app_activate_demo(app);
	for (i = 0; i < examples->len; i++)
	{
		Example *e = g_ptr_array_index(examples, i);

		if (strcmp(e->lang, "lql") == 0)
		{
			check_lql(app, e);
			lql++;
		}
		else if (strcmp(e->lang, "json") == 0)
		{
			check_json(app, e);
			json++;
		}
	}
	{
		guint drawn = check_plugins(examples);

		/* the Lua example's two widgets at least */
		g_assert_cmpuint(drawn, >=, 2);
		g_test_message("%u widgets of documented plugins drawn", drawn);
	}
	/* a lost directory or a renamed marker is a failure */
	g_assert_cmpuint(lql, >=, 7);
	g_assert_cmpuint(json, >=, 2);
	g_test_message("%u queries and %u JSON examples checked", lql, json);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/docs/widget-examples", test_docs_widgets);
	return g_test_run();
}
