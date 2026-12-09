/* test-docs-queries.c - every query in docs/search runs on the demo
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The search documentation teaches by example; this keeps the examples
 * true.  Every `#+begin_src lql` block of the org files in docs/search runs (as
 * quick search or LQL, the way the minibuffer and the query pane do) on
 * the offline demo:
 *
 *   #+begin_src lql                 must run
 *   #+begin_src lql :expect rows    must run and find something
 *   #+begin_src lql :expect error   must fail (an example of an error)
 *
 * A block may hold one query over several lines (joined with spaces).
 */

#include "lattice.h"

#include <string.h>

typedef struct
{
	gchar *file;
	guint  line;
	gchar *query;
	gchar *expect;   /* NULL, "rows" or "error" */
} Example;

static void
example_free(
	gpointer data
){
	Example *e = data;

	g_free(e->file);
	g_free(e->query);
	g_free(e->expect);
	g_free(e);
}

/* The lql blocks of one org file. */
static void
collect(
	const gchar *path,
	GPtrArray   *out
){
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;
	GString *query = NULL;
	Example *current = NULL;
	guint i;

	g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
	lines = g_strsplit(contents, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_autofree gchar *line = g_strstrip(g_strdup(lines[i]));

		if (current == NULL && g_ascii_strncasecmp(line, "#+begin_src lql", 15) == 0)
		{
			const gchar *expect = strstr(line, ":expect ");

			current = g_new0(Example, 1);
			current->file = g_path_get_basename(path);
			current->line = i + 1;
			current->expect = expect != NULL ? g_strstrip(g_strdup(expect + 8)) : NULL;
			query = g_string_new(NULL);
			continue;
		}
		if (current == NULL)
			continue;
		if (g_ascii_strncasecmp(line, "#+end_src", 9) == 0)
		{
			current->query = g_string_free(query, FALSE);
			g_ptr_array_add(out, current);
			current = NULL;
			query = NULL;
			continue;
		}
		if (query->len > 0)
			g_string_append_c(query, ' ');
		g_string_append(query, line);
	}
	g_assert_null(current);
}

static void
test_docs_queries(void)
{
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GPtrArray) examples = NULL;
	g_autoptr(GDir) dir = NULL;
	g_autofree gchar *docs = NULL;
	LatticeQueryEngine *engine;
	const gchar *name;
	guint checked;
	guint i;

	docs = g_build_filename(LATTICE_SRCDIR, "docs", "search", NULL);
	dir = g_dir_open(docs, 0, NULL);
	g_assert_nonnull(dir);
	examples = g_ptr_array_new_with_free_func(example_free);
	while ((name = g_dir_read_name(dir)) != NULL)
		if (g_str_has_suffix(name, ".org"))
		{
			g_autofree gchar *path = g_build_filename(docs, name, NULL);

			collect(path, examples);
		}
	/* the docs teach with many examples; a lost directory is a failure */
	g_assert_cmpuint(examples->len, >=, 40);

	app = lattice_app_new(NULL);
	lattice_app_activate_demo(app);
	engine = lattice_app_get_query_engine(app);
	checked = 0;
	for (i = 0; i < examples->len; i++)
	{
		Example *e = g_ptr_array_index(examples, i);
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeQueryResult) result = NULL;
		g_autofree gchar *query = NULL;

		query = lattice_query_quick_to_lql(e->query, NULL, &error);
		if (query != NULL)
			result = lattice_query_engine_run_sync(engine, query, NULL, &error);
		if (g_strcmp0(e->expect, "error") == 0)
		{
			if (result != NULL)
				g_error("%s:%u: expected an error: %s", e->file, e->line, e->query);
			g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY);
		}
		else if (result == NULL)
			g_error("%s:%u: %s\n%s", e->file, e->line, e->query, error->message);
		else if (g_strcmp0(e->expect, "rows") == 0 && lattice_query_result_get_n_rows(result) == 0)
			g_error("%s:%u: found nothing on the demo: %s", e->file, e->line, e->query);
		checked++;
	}
	g_test_message("%u documented queries checked", checked);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/docs/search-queries", test_docs_queries);
	return g_test_run();
}
