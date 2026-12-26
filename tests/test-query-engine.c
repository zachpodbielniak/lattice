/* test-query-engine.c - LQL search: sources, pushdown, functions, quick search, results
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything runs against the offline demo (its timelines are matched
 * with the same rules as an account's event index), so no network and no
 * store are needed.  The event index itself is tested in matrix-glib.
 */

#include "lattice.h"

#include <string.h>
#include <sys/stat.h>
#include <glib/gstdio.h>

typedef struct
{
	LatticeApp         *app;
	LatticeQueryEngine *engine;
} Fixture;

static void
fixture_init(
	Fixture *f
){
	f->app = lattice_app_new(NULL);
	lattice_app_activate_demo(f->app);
	f->engine = lattice_app_get_query_engine(f->app);
	/* one clock for every run of a test: ago() means the same */
	lattice_query_engine_set_now(f->engine, g_get_real_time());
}

static void
fixture_clear(
	Fixture *f
){
	g_clear_object(&f->app);
}

static LatticeQueryResult *
run(
	Fixture     *f,
	const gchar *query
){
	g_autoptr(GError) error = NULL;
	LatticeQueryResult *result;

	result = lattice_query_engine_run_sync(f->engine, query, NULL, &error);
	if (result == NULL)
		g_error("%s: %s", query, error->message);
	return result;
}

static gint
compare_cells(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* One column of a query's rows, joined by spaces (sorted when asked). */
static gchar *
column(
	Fixture     *f,
	const gchar *query,
	const gchar *name,
	gboolean     sorted
){
	g_autoptr(LatticeQueryResult) result = run(f, query);
	g_autoptr(GPtrArray) cells = g_ptr_array_new();
	gint c;
	guint r;

	c = lattice_query_result_find_column(result, name);
	g_assert_cmpint(c, >=, 0);
	for (r = 0; r < lattice_query_result_get_n_rows(result); r++)
		g_ptr_array_add(cells, (gpointer)lattice_query_result_get_cell(result, r, (guint)c));
	if (sorted)
		g_ptr_array_sort(cells, compare_cells);
	g_ptr_array_add(cells, NULL);
	return g_strjoinv(" ", (gchar **)cells->pdata);
}

/* Asserts one column's joined cells (and frees them). */
#define ASSERT_COLUMN(expected, ...)                          \
	G_STMT_START {                                            \
		g_autofree gchar *got_ = column(__VA_ARGS__);         \
		g_assert_cmpstr(got_, ==, (expected));                \
	} G_STMT_END

static guint
count(
	Fixture     *f,
	const gchar *query
){
	g_autoptr(LatticeQueryResult) result = run(f, query);

	return lattice_query_result_get_n_rows(result);
}

static void
assert_query_error(
	Fixture     *f,
	const gchar *query,
	const gchar *contains
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) result = NULL;

	result = lattice_query_engine_run_sync(f->engine, query, NULL, &error);
	g_assert_null(result);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY);
	if (contains != NULL && strstr(error->message, contains) == NULL)
		g_error("%s: \"%s\" lacks \"%s\"", query, error->message, contains);
}

/* ── Sources ─────────────────────────────────────────────────────────── */

/* the I/O thread's queued work done and its answers delivered */
static void
io_settle(void)
{
	lattice_io_flush();
	while (g_main_context_iteration(NULL, FALSE))
		;
}

static void
test_sources(void)
{
	Fixture f;
	g_autoptr(LatticeQueryResult) messages = NULL;
	g_autofree gchar *names = NULL;
	g_autofree gchar *kinds = NULL;
	guint all;
	guint attachments;

	fixture_init(&f);

	/* messages: every column, newest first */
	messages = run(&f, "messages");
	all = lattice_query_result_get_n_rows(messages);
	g_assert_cmpuint(all, >, 20);
	g_assert_cmpint(lattice_query_result_find_column(messages, "sender_name"), >=, 0);
	g_assert_cmpint(lattice_query_result_find_column(messages, "mimetype"), >=, 0);
	g_assert_cmpint(lattice_query_result_find_column(messages, "account"), >=, 0);
	g_assert_cmpstr(lattice_query_result_get_column_type(messages, (guint)lattice_query_result_find_column(messages, "ts")),
	                ==, "timestamp");
	{
		gdouble first;
		gdouble last;
		gint ts = lattice_query_result_find_column(messages, "ts");

		g_assert_true(lattice_query_result_get_number(messages, 0, (guint)ts, &first));
		g_assert_true(lattice_query_result_get_number(messages, all - 1, (guint)ts, &last));
		g_assert_cmpfloat(first, >=, last);
	}
	/* every row is a jump target */
	g_assert_nonnull(lattice_query_result_get_row_room_id(messages, 0));
	g_assert_nonnull(lattice_query_result_get_row_event_id(messages, 0));
	g_assert_null(lattice_query_result_get_warning(messages));

	/* attachments: only messages with a file, each with a kind */
	attachments = count(&f, "attachments");
	g_assert_cmpuint(attachments, >, 0);
	g_assert_cmpuint(attachments, <, all);
	g_assert_cmpuint(count(&f, "attachments | filter not has_media"), ==, 0);
	g_assert_cmpuint(count(&f, "messages | filter has_media"), ==, attachments);
	kinds = column(&f, "attachments | summarize n = count(), by: {kind} | sort kind", "kind", FALSE);
	g_assert_cmpstr(kinds, ==, "audio file image video");
	{
		g_autofree gchar *mime = column(&f, "attachments | filter filename == \"ridge-at-dusk.png\"", "mimetype", FALSE);

		g_assert_cmpstr(mime, ==, "image/png");
	}

	/* rooms and members */
	names = column(&f, "rooms | filter not space | fields name", "name", TRUE);
	g_assert_nonnull(strstr(names, "Release notes"));
	g_assert_nonnull(strstr(names, "Weekend plans"));
	g_assert_null(strstr(names, "Friends"));   /* a space */
	ASSERT_COLUMN("TRUE", &f, "rooms | filter name == \"Alice Chen\"", "dm", FALSE);
	ASSERT_COLUMN("@ci-bot:lattice.demo @you:lattice.demo", &f, "members | filter room == \"Release notes\"", "user", TRUE);
	ASSERT_COLUMN("You", &f, "members | filter room_id == \"!releases:lattice.demo\" and user == me()", "name", FALSE);

	/* sender names come from the room's members */
	ASSERT_COLUMN("CI Bot", &f, "messages | filter sender == \"@ci-bot:lattice.demo\" | dedup sender_name",
	                       "sender_name", FALSE);
	fixture_clear(&f);
}

/* ── Pushdown answers exactly what LQL would ─────────────────────────── */

static void
test_pushdown_equivalence(void)
{
	static const gchar *const predicates[] = {
		"room == \"Lattice Dev\"",
		"room == \"No such room\"",
		"room_id == \"!dm-alice:lattice.demo\"",
		"room_id in [\"!dm-alice:lattice.demo\", \"!releases:lattice.demo\"]",
		"sender == \"@alice:lattice.demo\"",
		"sender == user(\"bob\")",
		"sender in [\"@alice:lattice.demo\", \"@ci-bot:lattice.demo\"]",
		"sender == \"@alice:lattice.demo\" and sender == \"@bob:lattice.demo\"",
		"kind == \"image\"",
		"kind == \"audio\"",
		"kind in [\"image\", \"file\"]",
		"kind == \"nonsense\"",
		"msgtype == \"m.text\"",
		"type == \"m.sticker\"",
		"mimetype == \"image/png\"",
		"starts_with(mimetype, \"image/\")",
		"starts_with(mimetype, \"%\")",
		"has_media",
		"has_media == TRUE",
		"ts > ago(2h)",
		"ts <= ago(1h)",
		"ago(3h) < ts",
		"between(ts, ago(1d), ago(1h))",
		"contains(text, \"build\", TRUE)",
		"contains(body, \"Build\")",
		"contains(text, \"%\", TRUE)",
		"sender == \"@alice:lattice.demo\" and kind == \"image\" and ts > ago(30d)",
		"room == \"Alice Chen\" and contains(text, \"dusk\", TRUE)",
		"kind == \"image\" and msgtype == \"m.file\"",
		"encrypted",
		"mine",
		/* what the index cannot hold together, or refuses, is LQL's */
		"mimetype in [\"image/png\", \"application/pdf\", \"video/mp4\"]",
		"mimetype in [\"image/png\", \"image/png\"]",
		"kind in [\"sticker\", \"image\"]",
		"kind in [\"image\", \"sticker\", \"file\"]",
		"kind in [\"sticker\", \"sticker\"]",
		"sender == \"\"",
		"type == \"\"",
		"msgtype == \"\"",
		"mimetype == \"\"",
		"kind == \"\"",
		"room == \"\"",
		"room_id == \"\"",
		"starts_with(mimetype, \"\")",
		"sender in [\"\", \"@alice:lattice.demo\"]",
	};
	Fixture f;
	guint i;

	fixture_init(&f);
	for (i = 0; i < G_N_ELEMENTS(predicates); i++)
	{
		g_autofree gchar *pushed = g_strdup_printf("messages | filter %s", predicates[i]);
		/* a sort between the source and the filter stops pushdown */
		g_autofree gchar *local = g_strdup_printf("messages | sort ts | filter %s", predicates[i]);
		g_autofree gchar *a = column(&f, pushed, "event_id", TRUE);
		g_autofree gchar *b = column(&f, local, "event_id", TRUE);

		if (g_strcmp0(a, b) != 0)
			g_error("pushdown differs for `%s`:\n  pushed: %s\n  local:  %s", predicates[i], a, b);
	}
	/* a few that must find something, so the comparison means something */
	g_assert_cmpuint(count(&f, "messages | filter kind == \"image\""), >, 0);
	g_assert_cmpuint(count(&f, "messages | filter sender == user(\"bob\")"), >, 0);
	g_assert_cmpuint(count(&f, "messages | filter contains(text, \"build\", TRUE)"), ==, 3);
	g_assert_cmpuint(count(&f, "messages | filter room == \"No such room\""), ==, 0);
	g_assert_cmpuint(count(&f, "messages | filter sender == \"\""), ==, 0);
	g_assert_cmpuint(count(&f, "messages | filter kind in [\"sticker\", \"image\"]"), >, 0);
	g_assert_cmpuint(count(&f, "messages | filter mimetype in [\"image/png\", \"video/x-msvideo\", \"audio/wav\", "
	                           "\"application/pdf\"]"), >,
	                 count(&f, "messages | filter mimetype == \"image/png\""));
	{
		/* longer than any value the index takes */
		g_autofree gchar *fill = g_strnfill(3000, 'x');
		g_autofree gchar *sender = g_strdup_printf("messages | filter sender == \"%s\"", fill);
		g_autofree gchar *mime = g_strdup_printf("messages | filter mimetype == \"%s\"", fill);
		g_autofree gchar *prefix = g_strdup_printf("messages | filter starts_with(mimetype, \"%s\")", fill);

		g_assert_cmpuint(count(&f, sender), ==, 0);
		g_assert_cmpuint(count(&f, mime), ==, 0);
		g_assert_cmpuint(count(&f, prefix), ==, 0);
	}

	/* the limit: pushed when every conjunct is exact, same rows either way */
	{
		g_autofree gchar *a = column(&f, "messages | limit 3", "event_id", FALSE);
		g_autofree gchar *b = column(&f, "messages | sort ts DESC | limit 3", "event_id", FALSE);
		g_autofree gchar *c = column(&f, "messages | filter contains(text, \"a\", TRUE) | limit 2", "event_id", FALSE);
		g_autofree gchar *d = column(&f, "messages | sort ts DESC | filter contains(text, \"a\", TRUE) | limit 2",
		                             "event_id", FALSE);

		g_assert_cmpstr(a, ==, b);
		g_assert_cmpstr(c, ==, d);
	}
	fixture_clear(&f);
}

/* ── Functions ───────────────────────────────────────────────────────── */

static void
test_functions(void)
{
	Fixture f;
	g_autoptr(LatticeQueryResult) r = NULL;

	fixture_init(&f);
	r = run(&f, "data {} | fields me = me(), a = user(\"alice\"), b = user(\"Bob Martin\"), "
	            "c = user(\"@x:example.org\"), d = user(\"nobody at all\"), w = room_id(\"weekend\"), "
	            "x = room_id(\"Release Notes\"), y = room_id(\"no such room\"), k = kind(\"video/webm\"), "
	            "p = permalink(\"!r:x.org\", \"$e/1\"), u = array_join(urls(\"see https://a.org/x, and "
	            "(http://b.org/y). ok\"), \" \")");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 0), ==, "@you:lattice.demo");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 1), ==, "@alice:lattice.demo");
	/* two rooms have a "Bob Martin": one of them */
	g_assert_true(g_str_has_prefix(lattice_query_result_get_cell(r, 0, 2), "@bob:"));
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 3), ==, "@x:example.org");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 4), ==, "");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 5), ==, "!weekend:lattice.demo");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 6), ==, "!releases:lattice.demo");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 7), ==, "");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 8), ==, "video");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 9), ==, "https://matrix.to/#/%21r%3Ax.org/%24e%2F1");
	g_assert_cmpstr(lattice_query_result_get_cell(r, 0, 10), ==, "https://a.org/x http://b.org/y");

	/* every link shared, once */
	g_assert_cmpuint(count(&f, "messages | fields u = urls(body) | expand u | filter is_not_null(u) | dedup u"), >, 0);
	fixture_clear(&f);
}

/* ── Security: only lattice's data, bounded ──────────────────────────── */

static void
test_sandbox(void)
{
	Fixture f;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryEngine) orphan = NULL;

	fixture_init(&f);
	/* no file, program, git or network source exists */
	assert_query_error(&f, "read \"/etc/passwd\"", NULL);
	assert_query_error(&f, "fetch files", NULL);
	assert_query_error(&f, "exec \"ls\"", NULL);
	assert_query_error(&f, "git log", NULL);
	assert_query_error(&f, "messages | lookup \"/etc/passwd\" on x", NULL);

	/* errors point at the problem */
	assert_query_error(&f, "messages | filter", "^");
	assert_query_error(&f, "messages | filter no_such_function(body)", "no_such_function");
	g_assert_false(lattice_query_engine_check(f.engine, "messages | frobnicate", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY);
	g_clear_error(&error);
	g_assert_true(lattice_query_engine_check(f.engine, "messages | filter kind == \"image\" | limit 5", &error));
	g_assert_no_error(error);

	/* a query too long for the limit is refused before it runs */
	{
		g_autofree gchar *huge = g_strnfill(20000, 'x');
		g_autofree gchar *query = g_strdup_printf("messages | filter body == \"%s\"", huge);

		assert_query_error(&f, query, NULL);
	}

	/* without an app there is nothing to read */
	orphan = lattice_query_engine_new(NULL);
	{
		g_autoptr(LatticeQueryResult) r = lattice_query_engine_run_sync(orphan, "messages", NULL, &error);

		g_assert_null(r);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY);
		g_assert_nonnull(strstr(error->message, "no account"));
	}
	fixture_clear(&f);
}

static void
on_run(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	*(GAsyncResult **)user_data = g_object_ref(result);
}

static void
test_async(void)
{
	Fixture f;
	g_autoptr(GAsyncResult) async = NULL;
	g_autoptr(GCancellable) cancel = NULL;
	g_autoptr(LatticeQueryResult) result = NULL;
	g_autoptr(GError) error = NULL;

	fixture_init(&f);
	lattice_query_engine_run_async(f.engine, "messages | summarize n = count()", NULL, on_run, &async);
	while (async == NULL)
		g_main_context_iteration(NULL, TRUE);
	result = lattice_query_engine_run_finish(f.engine, async, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_query_result_get_n_rows(result), ==, 1);
	g_assert_cmpint(lattice_query_result_get_elapsed_ms(result), >=, 0);
	g_clear_object(&async);
	g_clear_object(&result);

	cancel = g_cancellable_new();
	g_cancellable_cancel(cancel);
	lattice_query_engine_run_async(f.engine, "messages", cancel, on_run, &async);
	while (async == NULL)
		g_main_context_iteration(NULL, TRUE);
	result = lattice_query_engine_run_finish(f.engine, async, &error);
	g_assert_null(result);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_clear_object(&async);

	lattice_query_engine_run_async(f.engine, "messages | filter (", NULL, on_run, &async);
	while (async == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_null(lattice_query_engine_run_finish(f.engine, async, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY);
	fixture_clear(&f);
}

/* ── Threads ───────────────────────────────────────────────────────── */

/*
 * A query runs on a thread of its own and asks the main loop only for
 * quick copies (members, names): the callback never comes before the
 * main loop is iterated, several runs at once agree, and a run cancelled
 * while it waits for the main loop leaves nothing behind that a late
 * main-loop answer could touch (ASAN catches a use after free).
 */
static void
test_threads(void)
{
	static const gchar *query = "members | summarize n = count(), by: {room} | sort room";
	Fixture f;
	GAsyncResult *runs[8] = { NULL };
	g_autoptr(GAsyncResult) async = NULL;
	g_autoptr(GCancellable) cancel = NULL;
	g_autoptr(LatticeQueryResult) expected = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *want = NULL;
	guint done;
	guint i;

	fixture_init(&f);
	expected = run(&f, query);
	g_assert_cmpuint(lattice_query_result_get_n_rows(expected), >, 1);
	want = lattice_query_result_to_csv(expected);

	/* never synchronous: the answer waits for the main loop */
	lattice_query_engine_run_async(f.engine, query, NULL, on_run, &async);
	g_assert_null(async);
	while (async == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_clear_object(&async);

	/* runs at once each read their own copy and agree */
	for (i = 0; i < G_N_ELEMENTS(runs); i++)
		lattice_query_engine_run_async(f.engine, query, NULL, on_run, &runs[i]);
	do
	{
		g_main_context_iteration(NULL, TRUE);
		for (done = 0, i = 0; i < G_N_ELEMENTS(runs); i++)
			done += runs[i] != NULL;
	}
	while (done < G_N_ELEMENTS(runs));
	for (i = 0; i < G_N_ELEMENTS(runs); i++)
	{
		g_autoptr(LatticeQueryResult) result = lattice_query_engine_run_finish(f.engine, runs[i], &error);
		g_autofree gchar *got = NULL;

		g_assert_no_error(error);
		got = lattice_query_result_to_csv(result);
		g_assert_cmpstr(got, ==, want);
		g_object_unref(runs[i]);
	}

	/* cancelled while it waits for the main loop: cancelled or done,
	 * never a crash, and late main-loop answers find nothing to touch */
	for (i = 0; i < 20; i++)
	{
		g_autoptr(LatticeQueryResult) result = NULL;
		guint spins;

		cancel = g_cancellable_new();
		lattice_query_engine_run_async(f.engine, "members | filter user == user(\"nobody-at-all\")", cancel,
		                               on_run, &async);
		for (spins = 0; spins < i % 4; spins++)
			g_main_context_iteration(NULL, FALSE);
		g_cancellable_cancel(cancel);
		while (async == NULL)
			g_main_context_iteration(NULL, TRUE);
		result = lattice_query_engine_run_finish(f.engine, async, &error);
		g_assert_true(result != NULL || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
		              g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_QUERY));
		g_clear_error(&error);
		g_clear_object(&async);
		g_clear_object(&cancel);
	}
	while (g_main_context_iteration(NULL, FALSE))
		;
	fixture_clear(&f);
	while (g_main_context_iteration(NULL, FALSE))
		;
}

/* ── Quick search ────────────────────────────────────────────────────── */

static void
assert_quick(
	const gchar *text,
	const gchar *room_id,
	const gchar *expected_filter
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *query = NULL;
	g_autofree gchar *expected = NULL;

	query = lattice_query_quick_to_lql(text, room_id, &error);
	g_assert_no_error(error);
	expected = g_strdup_printf("messages%s%s | limit %d | fields ts, room, sender_name, body, kind, room_id, event_id",
	                           *expected_filter != '\0' ? " | filter " : "", expected_filter,
	                           LATTICE_QUERY_QUICK_LIMIT);
	g_assert_cmpstr(query, ==, expected);
}

static void
assert_quick_error(
	const gchar *text,
	const gchar *contains
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *query = NULL;

	query = lattice_query_quick_to_lql(text, NULL, &error);
	g_assert_null(query);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY);
	g_assert_nonnull(strstr(error->message, contains));
}

static void
test_quick(void)
{
	Fixture f;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *query = NULL;
	g_autoptr(LatticeQueryResult) result = NULL;

	assert_quick("", NULL, "");
	assert_quick("bacon", NULL, "contains(text, \"bacon\", TRUE)");
	assert_quick("bacon  eggs", NULL, "contains(text, \"bacon\", TRUE) and contains(text, \"eggs\", TRUE)");
	assert_quick("\"crispy bacon\" -burnt", NULL,
	             "contains(text, \"crispy bacon\", TRUE) and not contains(text, \"burnt\", TRUE)");
	assert_quick("say \\\"hi\\\"", NULL, "contains(text, \"say\", TRUE) and contains(text, \"\\\\hi\\\\\", TRUE)");
	assert_quick("from:alice", NULL, "sender == user(\"alice\")");
	assert_quick("in:\"Weekend plans\" hike", NULL, "room_id == room_id(\"Weekend plans\") and contains(text, \"hike\", TRUE)");
	assert_quick("type:images", NULL, "kind == \"image\"");
	assert_quick("has:photo", NULL, "kind == \"image\"");
	assert_quick("has:file", NULL, "kind == \"file\"");
	assert_quick("has:link", NULL, "contains(body, \"http\", TRUE)");
	assert_quick("has:media", NULL, "has_media");
	assert_quick("since:7d before:2w", NULL, "ts >= ago(7d) and ts < ago(14d)");
	assert_quick("since:1y", NULL, "ts >= ago(365d)");
	assert_quick("is:mine is:edited is:encrypted is:thread", NULL,
	             "mine and edited and encrypted and is_not_null(thread)");
	assert_quick("https://x.org", NULL, "contains(text, \"https://x.org\", TRUE)");
	/* the current room, unless in: names another */
	assert_quick("bacon", "!r:x.org", "room_id == \"!r:x.org\" and contains(text, \"bacon\", TRUE)");
	assert_quick("in:other", "!r:x.org", "room_id == room_id(\"other\")");

	assert_quick_error("\"unclosed", "quote");
	assert_quick_error("since:soon", "since:soon");
	assert_quick_error("type:pdf", "type:pdf");
	assert_quick_error("is:famous", "is:famous");

	/* a query passes through as it is */
	query = lattice_query_quick_to_lql("  messages | limit 1 ", NULL, &error);
	g_assert_cmpstr(query, ==, "messages | limit 1");
	g_assert_true(lattice_query_is_lql("attachments"));
	g_assert_true(lattice_query_is_lql("rooms|limit 1"));
	g_assert_true(lattice_query_is_lql("server_messages | filter contains(body, \"x\")"));
	g_assert_false(lattice_query_is_lql("server_messages_of_doom"));
	g_assert_false(lattice_query_is_lql("messages about bacon"));
	g_assert_false(lattice_query_is_lql("messagesbacon"));
	g_clear_pointer(&query, g_free);

	/* and it runs */
	fixture_init(&f);
	query = lattice_query_quick_to_lql("BUILD", NULL, &error);
	result = run(&f, query);
	g_assert_cmpuint(lattice_query_result_get_n_rows(result), ==, 3);
	g_assert_cmpstr(lattice_query_result_get_column_name(result, 0), ==, "ts");
	g_assert_nonnull(lattice_query_result_get_row_event_id(result, 0));
	g_clear_pointer(&query, g_free);
	g_clear_object(&result);
	query = lattice_query_quick_to_lql("from:alice has:image", NULL, &error);
	g_assert_cmpuint(count(&f, query), ==, count(&f, "attachments | filter sender == \"@alice:lattice.demo\" and kind == \"image\""));
	fixture_clear(&f);
}

/* ── Results ─────────────────────────────────────────────────────────── */

static void
test_result_output(void)
{
	Fixture f;
	g_autoptr(LatticeQueryResult) r = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *csv = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *chart = NULL;

	fixture_init(&f);
	r = run(&f, "data {name: \"a,b\", n: 3, ok: TRUE, note: \"say \\\"hi\\\"\"}, {name: \"line\\nbreak\", n: 1, ok: FALSE}");
	g_assert_cmpuint(lattice_query_result_get_n_columns(r), ==, 4);
	/* cells are one line */
	g_assert_cmpstr(lattice_query_result_get_cell(r, 1, 0), ==, "line break");
	g_assert_null(lattice_query_result_get_cell(r, 5, 0));
	g_assert_null(lattice_query_result_get_row_event_id(r, 0));
	text = lattice_query_result_to_text(r);
	g_assert_true(g_str_has_prefix(text, "name"));
	csv = lattice_query_result_to_csv(r);
	g_assert_nonnull(strstr(csv, "\"a,b\",3,TRUE,\"say \"\"hi\"\"\""));
	json = lattice_query_result_to_json(r);
	g_assert_nonnull(strstr(json, "\"n\" : 3"));
	g_assert_nonnull(strstr(json, "\"ok\" : true"));
	g_assert_nonnull(strstr(json, "\"note\" : null"));
	g_clear_object(&r);

	/* a chart: what the query asked for, drawn as text bars */
	r = run(&f, "messages | summarize n = count(), by: {room} | sort n DESC | chart hbar, x: room, y: n");
	g_assert_cmpstr(lattice_query_result_get_chart_kind(r), ==, "hbar");
	g_assert_cmpstr(lattice_query_result_get_chart_x(r), ==, "room");
	g_assert_cmpstr(lattice_query_result_get_chart_y(r)[0], ==, "n");
	chart = lattice_query_result_render_chart_text(r, 60, 3);
	g_assert_nonnull(chart);
	g_assert_true(g_str_has_prefix(chart, "Lattice Dev"));
	g_assert_nonnull(strstr(chart, "\xe2\x96\x88"));
	{
		g_auto(GStrv) lines = g_strsplit(chart, "\n", -1);

		g_assert_cmpuint(g_strv_length(lines), ==, 4);   /* three bars and the end */
	}
	g_clear_object(&r);
	r = run(&f, "messages | limit 1");
	g_assert_null(lattice_query_result_get_chart_kind(r));
	g_assert_null(lattice_query_result_render_chart_text(r, 60, 0));
	fixture_clear(&f);
}

/* ── History, saved queries, completion, highlighting ────────────────── */

static void
test_history_and_saved(void)
{
	Fixture f;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *config_path = NULL;
	g_auto(GStrv) history = NULL;
	g_autoptr(LatticeQueryEngine) again = NULL;
	g_autoptr(GPtrArray) saved = NULL;
	g_autoptr(GError) error = NULL;
	GStatBuf st;
	guint i;

	fixture_init(&f);
	dir = g_dir_make_tmp("lattice-query-XXXXXX", NULL);
	path = g_build_filename(dir, "state", "query-history", NULL);
	lattice_query_engine_set_history_file(f.engine, path);
	io_settle();
	lattice_query_engine_add_history(f.engine, "messages | limit 1");
	lattice_query_engine_add_history(f.engine, "rooms");
	lattice_query_engine_add_history(f.engine, "messages |\nlimit 1");   /* one line; moves up */
	lattice_query_engine_add_history(f.engine, "   ");
	history = lattice_query_engine_get_history(f.engine);
	g_assert_cmpuint(g_strv_length(history), ==, 2);
	g_assert_cmpstr(history[0], ==, "messages | limit 1");
	g_assert_cmpstr(history[1], ==, "rooms");
	io_settle();
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	for (i = 0; i < LATTICE_QUERY_HISTORY_MAX + 10; i++)
	{
		g_autofree gchar *q = g_strdup_printf("messages | limit %u", i + 2);

		lattice_query_engine_add_history(f.engine, q);
	}
	g_clear_pointer(&history, g_strfreev);

	/* read back by another engine (off the caller's thread), capped; a
	 * query added before the read is in lands after the file's */
	io_settle();
	again = lattice_query_engine_new(NULL);
	lattice_query_engine_set_history_file(again, path);
	lattice_query_engine_add_history(again, "rooms | limit 3");
	history = lattice_query_engine_get_history(again);
	g_assert_cmpuint(g_strv_length(history), ==, 1);
	g_clear_pointer(&history, g_strfreev);
	io_settle();
	history = lattice_query_engine_get_history(again);
	g_assert_cmpstr(history[0], ==, "rooms | limit 3");
	g_assert_cmpstr(history[1], ==, "messages | limit 111");
	g_clear_pointer(&history, g_strfreev);
	io_settle();
	g_clear_object(&again);
	again = lattice_query_engine_new(NULL);
	lattice_query_engine_set_history_file(again, path);
	io_settle();
	history = lattice_query_engine_get_history(again);
	g_assert_cmpuint(g_strv_length(history), ==, LATTICE_QUERY_HISTORY_MAX);
	g_assert_cmpstr(history[0], ==, "rooms | limit 3");
	g_assert_cmpstr(history[1], ==, "messages | limit 111");

	/* saved queries go to search.saved in the config file */
	config_path = g_build_filename(dir, "config.yaml", NULL);
	lattice_config_set_save_path(lattice_app_get_config(f.app), config_path);
	g_assert_true(lattice_query_engine_save(f.engine, "photos", "attachments | filter kind == \"image\"", &error));
	g_assert_no_error(error);
	g_assert_true(lattice_query_engine_save(f.engine, "links", "messages | filter contains(body, \"http\")", &error));
	g_assert_true(lattice_query_engine_save(f.engine, "photos", "attachments | filter kind == \"image\" | limit 5",
	                                        &error));
	g_assert_false(lattice_query_engine_save(f.engine, "a = b", "rooms", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	saved = lattice_query_engine_get_saved(f.engine);
	g_assert_cmpuint(saved->len, ==, 2);
	g_assert_cmpstr(lattice_query_completion_get_label(g_ptr_array_index(saved, 0)), ==, "links");
	g_assert_cmpstr(lattice_query_completion_get_insert_text(g_ptr_array_index(saved, 1)), ==,
	                "attachments | filter kind == \"image\" | limit 5");
	{
		g_autofree gchar *contents = NULL;

		io_settle();
		g_assert_true(g_file_get_contents(config_path, &contents, NULL, NULL));
		g_assert_nonnull(strstr(contents, "photos = attachments"));
		g_remove(config_path);
	}
	g_remove(path);
	{
		g_autofree gchar *state = g_path_get_dirname(path);

		g_rmdir(state);
	}
	g_rmdir(dir);
	fixture_clear(&f);
}

static gboolean
has_completion(
	GPtrArray   *found,
	const gchar *label
){
	guint i;

	for (i = 0; i < found->len; i++)
		if (g_strcmp0(lattice_query_completion_get_label(g_ptr_array_index(found, i)), label) == 0)
			return TRUE;
	return FALSE;
}

static void
test_assist(void)
{
	Fixture f;
	g_autoptr(GPtrArray) found = NULL;
	g_autoptr(GPtrArray) spans = NULL;
	g_autofree gchar *applied = NULL;
	g_autofree gchar *described = NULL;
	guint cursor;
	guint i;
	gboolean source_seen;

	fixture_init(&f);
	found = lattice_query_engine_complete(f.engine, "atta", 4);
	g_assert_true(has_completion(found, "attachments"));
	g_clear_pointer(&found, g_ptr_array_unref);
	found = lattice_query_engine_complete(f.engine, "messages | filter sen", 21);
	g_assert_true(has_completion(found, "sender"));
	g_assert_true(has_completion(found, "sender_name"));
	for (i = 0; i < found->len; i++)
		if (g_strcmp0(lattice_query_completion_get_label(g_ptr_array_index(found, i)), "sender_name") == 0)
			applied = lattice_query_completion_apply(g_ptr_array_index(found, i), "messages | filter sen", &cursor);
	g_assert_true(g_str_has_prefix(applied, "messages | filter sender_name"));
	g_assert_cmpuint(cursor, >=, strlen("messages | filter sender_name"));
	g_clear_pointer(&found, g_ptr_array_unref);
	found = lattice_query_engine_complete(f.engine, "messages | fields u = per", 25);
	g_assert_true(has_completion(found, "permalink"));

	spans = lattice_query_engine_highlight(f.engine, "messages | filter kind == \"image\"");
	g_assert_cmpuint(spans->len, >, 3);
	source_seen = FALSE;
	for (i = 0; i < spans->len; i++)
	{
		LatticeQuerySpan *span = g_ptr_array_index(spans, i);

		if (span->offset == 0)
			source_seen = TRUE;
		g_assert_nonnull(span->kind);
	}
	g_assert_true(source_seen);

	described = lattice_query_engine_describe(f.engine);
	g_assert_nonnull(strstr(described, "attachments"));
	g_assert_nonnull(strstr(described, "permalink"));
	fixture_clear(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/query/sources", test_sources);
	g_test_add_func("/query/pushdown-equivalence", test_pushdown_equivalence);
	g_test_add_func("/query/functions", test_functions);
	g_test_add_func("/query/sandbox", test_sandbox);
	g_test_add_func("/query/async", test_async);
	g_test_add_func("/query/threads", test_threads);
	g_test_add_func("/query/quick", test_quick);
	g_test_add_func("/query/result-output", test_result_output);
	g_test_add_func("/query/history-and-saved", test_history_and_saved);
	g_test_add_func("/query/assist", test_assist);
	return g_test_run();
}
