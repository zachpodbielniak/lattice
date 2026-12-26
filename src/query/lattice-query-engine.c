/* lattice-query-engine.c - searching history with LQL
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The engine runs LQL queries over the app's history and lists (see
 * lattice-query-sources.c), and helps type them: completion, highlighting,
 * a history of past queries and the saved queries of search.saved.
 *
 * Every run gets an environment of its own: liblql's built-in commands
 * and functions (which only compute on rows) plus lattice's sources and
 * functions.  No file, program or network provider is ever registered,
 * and every run is bounded (search.timeout_ms, search.max_rows, steps
 * and bytes), so a query can neither reach outside the app's data nor
 * hang it.
 *
 * Quick search (lattice_query_quick_to_lql()) turns plain words and a few
 * prefixes into a query, so a person never has to know LQL to search.
 */

#include "lattice.h"
#include "query/lattice-query-private.h"
#include "ipc/lattice-remote-private.h"

#include <string.h>

/* Bounds of one run besides time and rows (search.*). */
#define QUERY_MAX_STEPS (50000000)
#define QUERY_MAX_BYTES (64 * 1024 * 1024)
#define QUERY_MAX_CHARS (16 * 1024)

/* ── LatticeQueryCompletion ──────────────────────────────────────────── */

struct _LatticeQueryCompletion
{
	gatomicrefcount ref_count;
	gchar          *label;
	gchar          *detail;
	gchar          *insert_text;
	guint           offset;
	guint           length;
};

G_DEFINE_BOXED_TYPE(LatticeQueryCompletion, lattice_query_completion, lattice_query_completion_ref,
                    lattice_query_completion_unref)

static LatticeQueryCompletion *
completion_new(
	const gchar *label,
	const gchar *detail,
	const gchar *insert_text,
	guint        offset,
	guint        length
){
	LatticeQueryCompletion *self;

	self = g_new0(LatticeQueryCompletion, 1);
	g_atomic_ref_count_init(&self->ref_count);
	self->label = g_strdup(label);
	self->detail = g_strdup(detail);
	self->insert_text = g_strdup(insert_text);
	self->offset = offset;
	self->length = length;
	return self;
}

/**
 * lattice_query_completion_ref:
 * @self: a #LatticeQueryCompletion
 *
 * Returns: (transfer full): @self
 */
LatticeQueryCompletion *
lattice_query_completion_ref(
	LatticeQueryCompletion *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_ref_count_inc(&self->ref_count);
	return self;
}

/**
 * lattice_query_completion_unref:
 * @self: (transfer full): a #LatticeQueryCompletion
 *
 * Drops a reference.
 */
void
lattice_query_completion_unref(
	LatticeQueryCompletion *self
){
	g_return_if_fail(self != NULL);
	if (!g_atomic_ref_count_dec(&self->ref_count))
		return;
	g_free(self->label);
	g_free(self->detail);
	g_free(self->insert_text);
	g_free(self);
}

/**
 * lattice_query_completion_get_label:
 * @self: a #LatticeQueryCompletion
 *
 * Returns: (transfer none): what the list shows
 */
const gchar *
lattice_query_completion_get_label(
	LatticeQueryCompletion *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->label;
}

/**
 * lattice_query_completion_get_detail:
 * @self: a #LatticeQueryCompletion
 *
 * Returns: (transfer none) (nullable): one line beside it (a signature,
 *   a column's type, a saved query's text)
 */
const gchar *
lattice_query_completion_get_detail(
	LatticeQueryCompletion *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->detail;
}

/**
 * lattice_query_completion_get_insert_text:
 * @self: a #LatticeQueryCompletion
 *
 * Returns: (transfer none): the text that replaces the range
 */
const gchar *
lattice_query_completion_get_insert_text(
	LatticeQueryCompletion *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->insert_text;
}

/**
 * lattice_query_completion_get_offset:
 * @self: a #LatticeQueryCompletion
 *
 * Returns: the byte offset of the replaced range
 */
guint
lattice_query_completion_get_offset(
	LatticeQueryCompletion *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->offset;
}

/**
 * lattice_query_completion_get_length:
 * @self: a #LatticeQueryCompletion
 *
 * Returns: the byte length of the replaced range
 */
guint
lattice_query_completion_get_length(
	LatticeQueryCompletion *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->length;
}

/**
 * lattice_query_completion_apply:
 * @self: a #LatticeQueryCompletion
 * @text: the query it was made for
 * @cursor: (out) (optional): where the cursor goes (a byte offset)
 *
 * Returns: (transfer full): @text with the range replaced
 */
gchar *
lattice_query_completion_apply(
	LatticeQueryCompletion *self,
	const gchar            *text,
	guint                  *cursor
){
	gsize len;
	guint start;
	guint end;

	g_return_val_if_fail(self != NULL, NULL);
	g_return_val_if_fail(text != NULL, NULL);
	len = strlen(text);
	start = MIN(self->offset, (guint)len);
	end = MIN(self->offset + self->length, (guint)len);
	if (cursor != NULL)
		*cursor = start + (guint)strlen(self->insert_text);
	return g_strdup_printf("%.*s%s%s", (gint)start, text, self->insert_text, text + end);
}

/* ── LatticeQuerySpan ────────────────────────────────────────────────── */

/**
 * lattice_query_span_copy:
 * @self: a #LatticeQuerySpan
 *
 * Returns: (transfer full): a copy
 */
LatticeQuerySpan *
lattice_query_span_copy(
	const LatticeQuerySpan *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return g_memdup2(self, sizeof(*self));
}

/**
 * lattice_query_span_free:
 * @self: (transfer full): a #LatticeQuerySpan
 *
 * Frees a span.
 */
void
lattice_query_span_free(
	LatticeQuerySpan *self
){
	g_free(self);
}

G_DEFINE_BOXED_TYPE(LatticeQuerySpan, lattice_query_span, lattice_query_span_copy, lattice_query_span_free)

/* ── LatticeQueryEngine ──────────────────────────────────────────────── */

struct _LatticeQueryEngine
{
	GObject          parent_instance;

	LatticeApp      *app;          /* weak: the app owns the engine */
	gint64           now_usec;     /* 0: the clock */
	LqlEnvironment  *assist;       /* for completion and highlighting */
	LatticeQueryRun *assist_run;
	GPtrArray       *history;      /* gchar*, oldest first */
	gchar           *history_path; /* NULL: not persisted */
	guint            history_gen;  /* bumped by set_history_file: a stale read is dropped */
	gboolean         history_read; /* the file was read: writing it cannot lose entries */
	gboolean         history_dirty;/* added to while the file was being read */
};

G_DEFINE_FINAL_TYPE(LatticeQueryEngine, lattice_query_engine, G_TYPE_OBJECT)

static void
lattice_query_engine_finalize(
	GObject *object
){
	LatticeQueryEngine *self = LATTICE_QUERY_ENGINE(object);

	if (self->app != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->app), (gpointer *)&self->app);
	g_clear_object(&self->assist);
	if (self->assist_run != NULL)
		lattice_query_run_unref_internal(self->assist_run);
	g_ptr_array_unref(self->history);
	g_free(self->history_path);
	G_OBJECT_CLASS(lattice_query_engine_parent_class)->finalize(object);
}

static void
lattice_query_engine_class_init(
	LatticeQueryEngineClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_query_engine_finalize;
}

static void
lattice_query_engine_init(
	LatticeQueryEngine *self
){
	self->history = g_ptr_array_new_with_free_func(g_free);
}

/* The app's config, or NULL. */
static LatticeConfig *
engine_config(
	LatticeQueryEngine *self
){
	return self->app != NULL ? lattice_app_get_config(self->app) : NULL;
}

static gint64
config_int(
	LatticeQueryEngine *self,
	const gchar        *key,
	gint64              fallback
){
	LatticeConfig *config = engine_config(self);

	return config != NULL ? lattice_config_get_int(config, key) : fallback;
}

/* A fresh environment with the run's sources and the configured limits. */
static LqlEnvironment *
new_environment(
	LatticeQueryEngine *self,
	LatticeQueryRun    *run
){
	LqlEnvironment *environment;

	environment = lql_environment_new();
	lattice_query_register_internal(environment, run);
	lql_environment_set_limit(environment, LQL_LIMIT_TIMEOUT_MS, config_int(self, "search.timeout_ms", 5000));
	lql_environment_set_limit(environment, LQL_LIMIT_MAX_ROWS, MAX(run->max_rows, 1000));
	lql_environment_set_limit(environment, LQL_LIMIT_MAX_STEPS, QUERY_MAX_STEPS);
	lql_environment_set_limit(environment, LQL_LIMIT_MAX_BYTES, QUERY_MAX_BYTES);
	lql_environment_set_limit(environment, LQL_LIMIT_MAX_QUERY_CHARS, QUERY_MAX_CHARS);
	if (self->now_usec != 0)
		lql_environment_set_now(environment, self->now_usec);
	return environment;
}

/**
 * lattice_query_engine_new:
 * @app: the #LatticeApp whose history it searches
 *
 * Usually reached through lattice_app_get_query_engine().
 *
 * Returns: (transfer full): a new engine
 */
LatticeQueryEngine *
lattice_query_engine_new(
	LatticeApp *app
){
	LatticeQueryEngine *self;

	g_return_val_if_fail(app == NULL || LATTICE_IS_APP(app), NULL);
	self = g_object_new(LATTICE_TYPE_QUERY_ENGINE, NULL);
	self->app = app;
	if (app != NULL)
		g_object_add_weak_pointer(G_OBJECT(app), (gpointer *)&self->app);
	return self;
}

/**
 * lattice_query_engine_set_now:
 * @self: a #LatticeQueryEngine
 * @now_usec: the time now() and ago() count from, in microseconds since
 *   the epoch; 0 for the clock
 *
 * Pins the clock, so tests and documentation examples are repeatable.
 */
void
lattice_query_engine_set_now(
	LatticeQueryEngine *self,
	gint64              now_usec
){
	g_return_if_fail(LATTICE_IS_QUERY_ENGINE(self));
	self->now_usec = now_usec;
	g_clear_object(&self->assist);
}

/* The error as a person reads it: liblql's message pointing at the place. */
static GError *
query_error(
	const gchar *query,
	GError      *error
){
	g_autofree gchar *message = NULL;
	GError *out;

	if (error != NULL && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return error;
	message = error != NULL && error->domain == LQL_ERROR ? lql_error_format(query, error)
	                                                      : g_strdup(error != NULL ? error->message : "failed");
	out = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_QUERY, message);
	g_clear_error(&error);
	return out;
}

typedef struct
{
	gchar           *query;
	LatticeQueryRun *run;
	LqlEnvironment  *environment;
	LqlExecutor     *executor;
	LqlQuery        *prepared;
	gint64           started;
} RunData;

/* Freed wherever the task ends: holds nothing of the main loop's (the
 * context keeps only weak references to main-loop objects). */
static void
run_data_free(
	RunData *data
){
	g_free(data->query);
	if (data->prepared != NULL)
		lql_query_unref(data->prepared);
	lattice_query_run_unref_internal(data->run);
	g_clear_object(&data->environment);
	g_clear_object(&data->executor);
	g_free(data);
}

/* The note for a run whose source was cut short. */
static gchar *
truncated_warning(
	LatticeQueryRun *run
){
	if (!run->truncated)
		return NULL;
	return g_strdup_printf("read only the newest %u messages (search.max_rows); add a filter on a room, a sender "
	                       "or a time to reach further back", run->max_rows);
}

/*
 * prepare_run:
 * @with_data: gather the data context (a run), or not (a check)
 *
 * On the caller's (main) loop: parses and checks the query and, for a
 * run, copies what the run's thread will read (the rooms, the accounts;
 * lattice-query-data.c).  Cheap: no store is read here.
 */
static RunData *
prepare_run(
	LatticeQueryEngine *self,
	const gchar        *query,
	const gchar        *here,
	gboolean            with_data,
	gboolean            allow_server,
	GCancellable       *cancellable,
	GError            **error
){
	LatticeQueryContext *context;
	RunData *data;
	GError *local = NULL;

	data = g_new0(RunData, 1);
	data->query = g_strdup(query);
	data->started = g_get_monotonic_time();
	context = with_data && self->app != NULL ? lattice_query_context_new_internal(self->app, allow_server, cancellable) : NULL;
	data->run = lattice_query_run_new_internal(context, (guint)config_int(self, "search.max_rows", 50000));
	data->run->here = g_strdup(here);
	data->environment = new_environment(self, data->run);
	data->prepared = lql_environment_prepare(data->environment, query, NULL, &local);
	if (data->prepared == NULL)
	{
		g_propagate_error(error, query_error(query, local));
		run_data_free(data);
		return NULL;
	}
	data->executor = lql_executor_new();
	return data;
}

/*
 * execute_in_thread:
 *
 * The run's own thread: liblql executes the whole pipeline here (with
 * a private main context of its own), the sources read the event index
 * through matrix-glib's index thread and ask the main loop only for
 * quick copies (members, names).  The main loop never waits for a query.
 */
static void
execute_in_thread(
	GTask        *task,
	gpointer      source_object,
	gpointer      task_data,
	GCancellable *cancellable
){
	RunData *data = task_data;
	g_autoptr(LqlTable) table = NULL;
	g_autofree gchar *warning = NULL;
	GError *error = NULL;

	table = lql_executor_execute_sync(data->executor, data->prepared, cancellable, &error);
	if (table == NULL)
	{
		g_task_return_error(task, query_error(data->query, error));
		return;
	}
	warning = truncated_warning(data->run);
	g_task_return_pointer(task,
	                      lattice_query_result_new_internal(table, warning,
	                                                        (g_get_monotonic_time() - data->started) / 1000),
	                      g_object_unref);
}

static void start_run(LatticeQueryEngine *self, const gchar *query, const gchar *room_id, gboolean allow_server,
                      GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);

/**
 * lattice_query_engine_run_async:
 * @self: a #LatticeQueryEngine
 * @query: LQL text, e.g. `messages | filter sender == user("alice") | limit 20`
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the result
 * @user_data: data for @callback
 *
 * Runs a query on a thread of its own; @callback comes on the caller's
 * thread-default main context.  Call it on the main loop (it copies the
 * room lists there before the thread starts).  Errors are
 * %LATTICE_ERROR_QUERY with a message that points at the problem; a
 * cancelled run gives %G_IO_ERROR_CANCELLED.
 */
void
lattice_query_engine_run_async(
	LatticeQueryEngine  *self,
	const gchar         *query,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(LATTICE_IS_QUERY_ENGINE(self));
	g_return_if_fail(query != NULL);
	start_run(self, query, NULL, TRUE, cancellable, callback, user_data);
}

/**
 * lattice_query_engine_run_in_room_async:
 * @self: a #LatticeQueryEngine
 * @query: LQL text, e.g. `messages | filter room_id == here() | limit 20`
 * @room_id: (nullable): the room `here()` names (a room sidebar widget's)
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the result; finish with
 *   lattice_query_engine_run_in_room_finish()
 * @user_data: data for @callback
 *
 * lattice_query_engine_run_async() for a room: the query's `here()` is
 * @room_id (and NULL without one), so `filter room_id == here()` keeps
 * one room's history and reaches the index directly.
 *
 * This is the run for saved queries (dashboard widgets, smart folders,
 * watches): they run without the user choosing to, so the
 * `server_messages` source refuses here whatever search.server says, and
 * no search words ever leave the computer.  A query the user starts goes
 * through lattice_query_engine_run_async().
 */
void
lattice_query_engine_run_in_room_async(
	LatticeQueryEngine  *self,
	const gchar         *query,
	const gchar         *room_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(LATTICE_IS_QUERY_ENGINE(self));
	g_return_if_fail(query != NULL);
	start_run(self, query, room_id, FALSE, cancellable, callback, user_data);
}

static void
on_remote_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(JsonObject) reply = NULL;
	GError *error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, lattice_query_result_new_from_ipc_internal(reply), g_object_unref);
}

/*
 * start_run:
 *
 * Both runs: @allow_server says whether `server_messages` may ask the
 * homeserver (a run the user started) or always refuses (a saved query).
 */
static void
start_run(
	LatticeQueryEngine  *self,
	const gchar         *query,
	const gchar         *room_id,
	gboolean             allow_server,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error = NULL;
	RunData *data;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_query_engine_run_async);
	/* the index is in the account store: the daemon has it */
	if (self->app != NULL && lattice_app_get_daemon_client(self->app) != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "query", query);
		lattice_ipc_set_string(params, "room", room_id);
		json_object_set_boolean_member(params, "server", allow_server);
		lattice_daemon_client_request_internal((LatticeDaemonClient *)lattice_app_get_daemon_client(self->app), NULL,
		                                       "query.run", params, cancellable, on_remote_result,
		                                       g_steal_pointer(&task));
		return;
	}
	data = prepare_run(self, query, room_id, TRUE, allow_server, cancellable, &error);
	if (data == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	g_task_set_task_data(task, data, (GDestroyNotify)run_data_free);
	g_task_run_in_thread(task, execute_in_thread);
}

/**
 * lattice_query_engine_run_in_room_finish:
 * @self: a #LatticeQueryEngine
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * The same as lattice_query_engine_run_finish() (either finishes either
 * run).
 *
 * Returns: (transfer full) (nullable): the result
 */
LatticeQueryResult *
lattice_query_engine_run_in_room_finish(
	LatticeQueryEngine *self,
	GAsyncResult       *result,
	GError            **error
){
	return lattice_query_engine_run_finish(self, result, error);
}

/**
 * lattice_query_engine_run_finish:
 * @self: a #LatticeQueryEngine
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the result
 */
LatticeQueryResult *
lattice_query_engine_run_finish(
	LatticeQueryEngine *self,
	GAsyncResult       *result,
	GError            **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct
{
	GAsyncResult *result;
} SyncWait;

static void
on_sync_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SyncWait *wait = user_data;

	wait->result = g_object_ref(result);
}

/**
 * lattice_query_engine_run_sync:
 * @self: a #LatticeQueryEngine
 * @query: LQL text
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Runs a query and waits (for `lattice query` and tests; frontends use
 * lattice_query_engine_run_async()).  The query still runs on its own
 * thread; this iterates the caller's thread-default main context while
 * it waits, so the main-loop work the run asks for gets done.
 *
 * Returns: (transfer full) (nullable): the result
 */
LatticeQueryResult *
lattice_query_engine_run_sync(
	LatticeQueryEngine *self,
	const gchar        *query,
	GCancellable       *cancellable,
	GError            **error
){
	g_autoptr(GMainContext) context = NULL;
	SyncWait wait = { NULL };
	LatticeQueryResult *result;

	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(self), NULL);
	g_return_val_if_fail(query != NULL, NULL);
	context = g_main_context_ref_thread_default();
	lattice_query_engine_run_async(self, query, cancellable, on_sync_done, &wait);
	while (wait.result == NULL)
		g_main_context_iteration(context, TRUE);
	result = lattice_query_engine_run_finish(self, wait.result, error);
	g_object_unref(wait.result);
	return result;
}

/**
 * lattice_query_engine_check:
 * @self: a #LatticeQueryEngine
 * @query: LQL text
 * @error: return location for a #GError
 *
 * Checks a query without running it (syntax, commands, functions,
 * fields), e.g. to show an error while typing.
 *
 * Returns: whether it would run
 */
gboolean
lattice_query_engine_check(
	LatticeQueryEngine *self,
	const gchar        *query,
	GError            **error
){
	RunData *data;

	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(self), FALSE);
	g_return_val_if_fail(query != NULL, FALSE);
	data = prepare_run(self, query, NULL, FALSE, FALSE, NULL, error);
	if (data == NULL)
		return FALSE;
	run_data_free(data);
	return TRUE;
}

/* The long-lived environment completion and highlighting look at. */
static LqlEnvironment *
assist_environment(
	LatticeQueryEngine *self
){
	if (self->assist == NULL)
	{
		/* completion and highlighting read no data: no app (a run holds
		 * its app, and the app holds this engine) */
		if (self->assist_run == NULL)
			self->assist_run = lattice_query_run_new_internal(NULL, 1000);
		self->assist = new_environment(self, self->assist_run);
	}
	return self->assist;
}

/**
 * lattice_query_engine_complete:
 * @self: a #LatticeQueryEngine
 * @query: the query being typed
 * @cursor: the cursor, a byte offset in @query
 *
 * What may come at the cursor: commands, sources, fields (with lattice's
 * columns), functions, keywords.
 *
 * Returns: (transfer container) (element-type LatticeQueryCompletion):
 *   the candidates, best first
 */
GPtrArray *
lattice_query_engine_complete(
	LatticeQueryEngine *self,
	const gchar        *query,
	guint               cursor
){
	g_autoptr(GPtrArray) found = NULL;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(self), NULL);
	out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_query_completion_unref);
	if (query == NULL)
		return out;
	cursor = MIN(cursor, (guint)strlen(query));
	found = lql_assist_complete(assist_environment(self), query, cursor);
	for (i = 0; found != NULL && i < found->len; i++)
	{
		LqlCompletion *c = g_ptr_array_index(found, i);

		g_ptr_array_add(out, completion_new(c->label, c->detail, c->insert_text, c->offset, c->length));
	}
	return out;
}

/**
 * lattice_query_engine_highlight:
 * @self: a #LatticeQueryEngine
 * @query: a query
 *
 * Returns: (transfer container) (element-type LatticeQuerySpan): the
 *   highlighted stretches, in order
 */
GPtrArray *
lattice_query_engine_highlight(
	LatticeQueryEngine *self,
	const gchar        *query
){
	g_autoptr(GPtrArray) spans = NULL;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(self), NULL);
	out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_query_span_free);
	if (query == NULL)
		return out;
	spans = lql_highlight(assist_environment(self), query);
	for (i = 0; spans != NULL && i < spans->len; i++)
	{
		LqlHighlightSpan *s = g_ptr_array_index(spans, i);
		LatticeQuerySpan *span = g_new0(LatticeQuerySpan, 1);

		span->offset = s->offset;
		span->length = s->length;
		span->kind = lql_highlight_kind_to_string(s->kind);
		g_ptr_array_add(out, span);
	}
	return out;
}

/**
 * lattice_query_engine_describe:
 * @self: a #LatticeQueryEngine
 *
 * Returns: (transfer full): every source with its columns and every
 *   function, as text (`lattice query --describe`)
 */
gchar *
lattice_query_engine_describe(
	LatticeQueryEngine *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(self), NULL);
	return lql_environment_describe(assist_environment(self));
}

/* ── History ─────────────────────────────────────────────────────────── */

/* the file's queries, oldest first: the I/O thread */
static void
history_read_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;
	GPtrArray *found;
	guint i;

	(void)source;
	(void)cancellable;
	found = g_ptr_array_new_with_free_func(g_free);
	if (g_file_get_contents(data, &contents, NULL, NULL) && g_utf8_validate(contents, -1, NULL))
	{
		lines = g_strsplit(contents, "\n", -1);
		for (i = 0; lines[i] != NULL; i++)
			if (*lines[i] != '\0')
				g_ptr_array_add(found, g_strdup(lines[i]));
	}
	g_task_return_pointer(task, found, (GDestroyNotify)g_ptr_array_unref);
}

static void history_write(LatticeQueryEngine *self);

/* the read is in: the file's queries go before those added meanwhile */
static void
on_history_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeQueryEngine *self = LATTICE_QUERY_ENGINE(source);
	g_autoptr(GPtrArray) found = NULL;
	g_autoptr(GPtrArray) merged = NULL;
	guint gen = GPOINTER_TO_UINT(user_data);
	guint i;
	guint j;

	found = g_task_propagate_pointer(G_TASK(result), NULL);
	if (gen != self->history_gen || found == NULL)
		return;
	merged = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < found->len; i++)
	{
		gboolean newer = FALSE;

		for (j = 0; j < self->history->len && !newer; j++)
			newer = strcmp(g_ptr_array_index(found, i), g_ptr_array_index(self->history, j)) == 0;
		if (!newer)
			g_ptr_array_add(merged, g_strdup(g_ptr_array_index(found, i)));
	}
	for (j = 0; j < self->history->len; j++)
		g_ptr_array_add(merged, g_strdup(g_ptr_array_index(self->history, j)));
	while (merged->len > LATTICE_QUERY_HISTORY_MAX)
		g_ptr_array_remove_index(merged, 0);
	g_ptr_array_unref(self->history);
	self->history = g_steal_pointer(&merged);
	self->history_read = TRUE;
	if (self->history_dirty)
		history_write(self);
	self->history_dirty = FALSE;
}

/**
 * lattice_query_engine_set_history_file:
 * @self: a #LatticeQueryEngine
 * @path: (nullable): where past queries are kept (one per line, 0600);
 *   %NULL keeps them in memory only
 *
 * Reads the file's queries on lattice's I/O thread (never blocking the
 * caller); they join the history when the read is done, before any query
 * added meanwhile.  The app uses `$XDG_STATE_HOME/lattice/query-history`.
 */
void
lattice_query_engine_set_history_file(
	LatticeQueryEngine *self,
	const gchar        *path
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(LATTICE_IS_QUERY_ENGINE(self));
	g_free(self->history_path);
	self->history_path = g_strdup(path);
	g_ptr_array_set_size(self->history, 0);
	self->history_gen++;
	self->history_read = path == NULL;
	self->history_dirty = FALSE;
	if (path == NULL)
		return;
	task = g_task_new(self, NULL, on_history_read, GUINT_TO_POINTER(self->history_gen));
	g_task_set_task_data(task, g_strdup(path), g_free);
	lattice_io_run_in_thread(task, history_read_thread);
}

/**
 * lattice_query_engine_get_history:
 * @self: a #LatticeQueryEngine
 *
 * Returns: (transfer full): past queries, newest first
 */
GStrv
lattice_query_engine_get_history(
	LatticeQueryEngine *self
){
	GStrv out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(self), NULL);
	out = g_new0(gchar *, self->history->len + 1);
	for (i = 0; i < self->history->len; i++)
		out[i] = g_strdup(g_ptr_array_index(self->history, self->history->len - 1 - i));
	return out;
}

/**
 * lattice_query_engine_add_history:
 * @self: a #LatticeQueryEngine
 * @query: a query that ran
 *
 * Remembers @query as the newest (an earlier copy moves up), keeping
 * %LATTICE_QUERY_HISTORY_MAX, and writes the history file if there is one
 * (on lattice's I/O thread).
 * Queries are kept on one line each: line breaks become spaces.
 */
void
lattice_query_engine_add_history(
	LatticeQueryEngine *self,
	const gchar        *query
){
	g_autofree gchar *line = NULL;
	guint i;

	g_return_if_fail(LATTICE_IS_QUERY_ENGINE(self));
	if (query == NULL || !g_utf8_validate(query, -1, NULL))
		return;
	line = g_strstrip(g_strdelimit(g_strdup(query), "\r\n", ' '));
	if (*line == '\0' || strlen(line) > QUERY_MAX_CHARS)
		return;
	for (i = 0; i < self->history->len; i++)
		if (strcmp(g_ptr_array_index(self->history, i), line) == 0)
		{
			g_ptr_array_remove_index(self->history, i);
			break;
		}
	g_ptr_array_add(self->history, g_steal_pointer(&line));
	while (self->history->len > LATTICE_QUERY_HISTORY_MAX)
		g_ptr_array_remove_index(self->history, 0);
	if (self->history_path == NULL)
		return;
	/* written only once the file was read, so nothing in it is lost */
	if (!self->history_read)
	{
		self->history_dirty = TRUE;
		return;
	}
	history_write(self);
}

static void
on_history_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)user_data;
	if (!lattice_file_write_finish(result, &error))
		g_debug("Could not save the query history: %s", error->message);
}

/* the history to its file, on the I/O thread (0600, the folder 0700) */
static void
history_write(
	LatticeQueryEngine *self
){
	g_autoptr(GString) out = NULL;
	g_autoptr(GBytes) bytes = NULL;
	guint i;

	out = g_string_new(NULL);
	for (i = 0; i < self->history->len; i++)
		g_string_append_printf(out, "%s\n", (const gchar *)g_ptr_array_index(self->history, i));
	bytes = g_bytes_new(out->str, out->len);
	lattice_file_write_async(self->history_path, bytes, 0600, NULL, on_history_written, NULL);
}

/* ── Saved queries ───────────────────────────────────────────────────── */

/* Splits "NAME = QUERY"; FALSE if it is not one. */
static gboolean
split_saved(
	const gchar *entry,
	gchar      **name,
	gchar      **query
){
	const gchar *eq;

	eq = entry != NULL ? strstr(entry, " = ") : NULL;
	if (eq == NULL)
		return FALSE;
	*name = g_strstrip(g_strndup(entry, eq - entry));
	*query = g_strstrip(g_strdup(eq + 3));
	if (**name == '\0' || **query == '\0')
	{
		g_clear_pointer(name, g_free);
		g_clear_pointer(query, g_free);
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_query_engine_get_saved:
 * @self: a #LatticeQueryEngine
 *
 * The saved queries of search.saved.
 *
 * Returns: (transfer container) (element-type LatticeQueryCompletion):
 *   one entry per query: the label is its name, the insert text (and the
 *   detail) the query
 */
GPtrArray *
lattice_query_engine_get_saved(
	LatticeQueryEngine *self
){
	g_auto(GStrv) entries = NULL;
	LatticeConfig *config;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(self), NULL);
	out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_query_completion_unref);
	config = engine_config(self);
	entries = config != NULL ? lattice_config_get_string_list(config, "search.saved") : NULL;
	for (i = 0; entries != NULL && entries[i] != NULL; i++)
	{
		g_autofree gchar *name = NULL;
		g_autofree gchar *query = NULL;

		if (split_saved(entries[i], &name, &query))
			g_ptr_array_add(out, completion_new(name, query, query, 0, 0));
	}
	return out;
}

/**
 * lattice_query_engine_save:
 * @self: a #LatticeQueryEngine
 * @name: a name (no " = " in it)
 * @query: the query
 * @error: return location for a #GError
 *
 * Adds (or replaces, by name) a saved query in search.saved and writes
 * the config file, keeping its comments.
 *
 * Returns: whether it was saved
 */
gboolean
lattice_query_engine_save(
	LatticeQueryEngine *self,
	const gchar        *name,
	const gchar        *query,
	GError            **error
){
	g_auto(GStrv) entries = NULL;
	g_autoptr(GPtrArray) next = NULL;
	g_autofree gchar *clean_name = NULL;
	g_autofree gchar *clean_query = NULL;
	LatticeConfig *config;
	guint i;

	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(self), FALSE);
	config = engine_config(self);
	if (config == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "No configuration to save into");
		return FALSE;
	}
	clean_name = g_strstrip(g_strdelimit(g_strdup(name != NULL ? name : ""), "\r\n", ' '));
	clean_query = g_strstrip(g_strdelimit(g_strdup(query != NULL ? query : ""), "\r\n", ' '));
	if (*clean_name == '\0' || *clean_query == '\0' || strstr(clean_name, " = ") != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "A saved query needs a name (without \" = \") and a query");
		return FALSE;
	}
	entries = lattice_config_get_string_list(config, "search.saved");
	next = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; entries != NULL && entries[i] != NULL; i++)
	{
		g_autofree gchar *old_name = NULL;
		g_autofree gchar *old_query = NULL;

		if (split_saved(entries[i], &old_name, &old_query) && strcmp(old_name, clean_name) == 0)
			continue;
		g_ptr_array_add(next, g_strdup(entries[i]));
	}
	g_ptr_array_add(next, g_strconcat(clean_name, " = ", clean_query, NULL));
	g_ptr_array_add(next, NULL);
	if (!lattice_config_set_string_list(config, "search.saved", (const gchar * const *)next->pdata, error))
		return FALSE;
	/* written on the I/O thread; a failure there is logged */
	lattice_config_save_in_background(config);
	return TRUE;
}

/* ── Quick search ────────────────────────────────────────────────────── */

/**
 * lattice_query_is_lql:
 * @text: what was typed
 *
 * Whether @text is a query rather than quick-search words: a source
 * (`messages`, `attachments`, `server_messages`, `rooms`, `members`)
 * alone or followed by `|`, or `fetch ...` / `data ...`.  "messages about bacon" is words.
 *
 * Returns: %TRUE for LQL
 */
gboolean
lattice_query_is_lql(
	const gchar *text
){
	static const gchar *const sources[] = { "messages", "attachments", "server_messages", "rooms", "members" };
	guint i;

	if (text == NULL)
		return FALSE;
	while (g_ascii_isspace(*text))
		text++;
	if ((g_str_has_prefix(text, "fetch") || g_str_has_prefix(text, "data")) &&
	    g_ascii_isspace(text[g_str_has_prefix(text, "fetch") ? 5 : 4]))
		return TRUE;
	for (i = 0; i < G_N_ELEMENTS(sources); i++)
	{
		gsize len = strlen(sources[i]);
		const gchar *rest;

		if (strncmp(text, sources[i], len) != 0)
			continue;
		rest = text + len;
		while (g_ascii_isspace(*rest))
			rest++;
		if (*rest == '\0' || *rest == '|')
			return TRUE;
	}
	return FALSE;
}

/* @text as an LQL string literal. */
static gchar *
lql_string(
	const gchar *text
){
	GString *out;
	const gchar *p;

	out = g_string_new("\"");
	for (p = text; *p != '\0'; p++)
	{
		if (*p == '"' || *p == '\\')
			g_string_append_c(out, '\\');
		if (*p == '\n')
			g_string_append(out, "\\n");
		else if (*p == '\t')
			g_string_append(out, "\\t");
		else if ((guchar)*p >= 0x20)
			g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
	return g_string_free(out, FALSE);
}

/* Splits quick-search text into words; "quoted phrases" stay whole. */
static GPtrArray *
quick_words(
	const gchar *text,
	GError     **error
){
	GPtrArray *words;
	const gchar *p;

	words = g_ptr_array_new_with_free_func(g_free);
	p = text;
	while (*p != '\0')
	{
		GString *word;
		gboolean quoted;

		while (g_ascii_isspace(*p))
			p++;
		if (*p == '\0')
			break;
		word = g_string_new(NULL);
		quoted = FALSE;
		while (*p != '\0' && (quoted || !g_ascii_isspace(*p)))
		{
			if (*p == '"')
				quoted = !quoted;
			else
				g_string_append_c(word, *p);
			p++;
		}
		if (quoted)
		{
			g_string_free(word, TRUE);
			g_ptr_array_unref(words);
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_QUERY, "A quote is not closed");
			return NULL;
		}
		if (word->len > 0)
			g_ptr_array_add(words, g_string_free(word, FALSE));
		else
			g_string_free(word, TRUE);
	}
	return words;
}

/* A duration as typed ("7d", "12h", "30m", "2w") in LQL, or NULL. */
static gchar *
quick_duration(
	const gchar *text
){
	gchar *end;
	gint64 n;

	n = g_ascii_strtoll(text, &end, 10);
	if (end == text || n <= 0 || n > 100000)
		return NULL;
	if (strcmp(end, "w") == 0)
		return g_strdup_printf("%" G_GINT64_FORMAT "d", n * 7);
	if (strcmp(end, "d") == 0 || strcmp(end, "h") == 0 || strcmp(end, "m") == 0)
		return g_strdup_printf("%" G_GINT64_FORMAT "%s", n, end);
	if (strcmp(end, "y") == 0)
		return g_strdup_printf("%" G_GINT64_FORMAT "d", n * 365);
	return NULL;
}

/* The `kind` a type:/has: word names. */
static const gchar *
quick_kind(
	const gchar *word
){
	static const gchar *const kinds[] = { "image", "video", "audio", "file", "sticker" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
		if (g_ascii_strcasecmp(word, kinds[i]) == 0 ||
		    (g_str_has_suffix(word, "s") && g_ascii_strncasecmp(word, kinds[i], strlen(word) - 1) == 0 &&
		     strlen(word) - 1 == strlen(kinds[i])))
			return kinds[i];
	if (g_ascii_strcasecmp(word, "photo") == 0 || g_ascii_strcasecmp(word, "photos") == 0 ||
	    g_ascii_strcasecmp(word, "picture") == 0 || g_ascii_strcasecmp(word, "pictures") == 0)
		return "image";
	return NULL;
}

/**
 * lattice_query_quick_to_lql:
 * @text: quick-search text, or a query
 * @room_id: (nullable): search only this room (unless the text says `in:`)
 * @error: return location for a #GError
 *
 * Turns quick-search text into a query.  Words must all occur in the
 * message (text or file name, ignoring case); "quoted phrases" occur
 * whole.  Prefixes:
 *
 * - `from:alice` — sent by this person (user name, display name or id)
 * - `in:"room name"`, `in:#alias` — in this room
 * - `type:image` (or video, audio, file, sticker), `has:file` — attachments
 * - `has:link` — messages with a link
 * - `since:7d`, `before:2d` — newer or older than (m, h, d, w, y)
 * - `is:mine`, `is:edited`, `is:encrypted`, `is:thread`
 * - `-word` — must not occur
 *
 * Text that already is a query (lattice_query_is_lql()) is returned as
 * it is.  The query lists the newest %LATTICE_QUERY_QUICK_LIMIT matches
 * with the columns a result list shows, plus room_id and event_id to
 * jump to each.
 *
 * Returns: (transfer full) (nullable): the query
 */
gchar *
lattice_query_quick_to_lql(
	const gchar *text,
	const gchar *room_id,
	GError     **error
){
	g_autoptr(GPtrArray) words = NULL;
	g_autoptr(GPtrArray) terms = NULL;
	g_autofree gchar *conditions = NULL;
	gboolean room_given;
	guint i;

	g_return_val_if_fail(text != NULL, NULL);
	if (!g_utf8_validate(text, -1, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_QUERY, "The search is not valid UTF-8");
		return NULL;
	}
	if (lattice_query_is_lql(text))
		return g_strstrip(g_strdup(text));
	words = quick_words(text, error);
	if (words == NULL)
		return NULL;

	terms = g_ptr_array_new_with_free_func(g_free);
	room_given = FALSE;
	for (i = 0; i < words->len; i++)
	{
		const gchar *word = g_ptr_array_index(words, i);
		const gchar *colon = strchr(word, ':');
		g_autofree gchar *prefix = colon != NULL ? g_ascii_strdown(word, colon - word) : NULL;
		const gchar *value = colon != NULL ? colon + 1 : NULL;
		g_autofree gchar *literal = NULL;

		if (prefix != NULL && *value != '\0')
		{
			literal = lql_string(value);
			if (strcmp(prefix, "from") == 0)
			{
				g_ptr_array_add(terms, g_strdup_printf("sender == user(%s)", literal));
				continue;
			}
			if (strcmp(prefix, "in") == 0)
			{
				g_ptr_array_add(terms, g_strdup_printf("room_id == room_id(%s)", literal));
				room_given = TRUE;
				continue;
			}
			if (strcmp(prefix, "type") == 0 || strcmp(prefix, "has") == 0)
			{
				const gchar *kind = quick_kind(value);

				if (kind != NULL)
					g_ptr_array_add(terms, g_strdup_printf("kind == \"%s\"", kind));
				else if (g_ascii_strcasecmp(value, "link") == 0 || g_ascii_strcasecmp(value, "links") == 0)
					g_ptr_array_add(terms, g_strdup("contains(body, \"http\", TRUE)"));
				else if (g_ascii_strcasecmp(value, "attachment") == 0 || g_ascii_strcasecmp(value, "media") == 0)
					g_ptr_array_add(terms, g_strdup("has_media"));
				else
				{
					g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY,
					            "%s:%s: say image, video, audio, file, sticker, link or media", prefix, value);
					return NULL;
				}
				continue;
			}
			if (strcmp(prefix, "since") == 0 || strcmp(prefix, "before") == 0)
			{
				g_autofree gchar *duration = quick_duration(value);

				if (duration == NULL)
				{
					g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY,
					            "%s:%s: say a number and m, h, d, w or y (since:7d)", prefix, value);
					return NULL;
				}
				g_ptr_array_add(terms, g_strdup_printf("ts %s ago(%s)", strcmp(prefix, "since") == 0 ? ">=" : "<",
				                                       duration));
				continue;
			}
			if (strcmp(prefix, "is") == 0)
			{
				if (g_ascii_strcasecmp(value, "mine") == 0)
					g_ptr_array_add(terms, g_strdup("mine"));
				else if (g_ascii_strcasecmp(value, "edited") == 0)
					g_ptr_array_add(terms, g_strdup("edited"));
				else if (g_ascii_strcasecmp(value, "encrypted") == 0)
					g_ptr_array_add(terms, g_strdup("encrypted"));
				else if (g_ascii_strcasecmp(value, "thread") == 0)
					g_ptr_array_add(terms, g_strdup("is_not_null(thread)"));
				else
				{
					g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_QUERY,
					            "is:%s: say mine, edited, encrypted or thread", value);
					return NULL;
				}
				continue;
			}
			/* an unknown prefix ("http://x", "ratio:2") is just a word */
			g_clear_pointer(&literal, g_free);
		}
		if (word[0] == '-' && word[1] != '\0')
		{
			literal = lql_string(word + 1);
			g_ptr_array_add(terms, g_strdup_printf("not contains(text, %s, TRUE)", literal));
			continue;
		}
		literal = lql_string(word);
		g_ptr_array_add(terms, g_strdup_printf("contains(text, %s, TRUE)", literal));
	}
	if (room_id != NULL && !room_given)
	{
		g_autofree gchar *literal = lql_string(room_id);

		g_ptr_array_insert(terms, 0, g_strdup_printf("room_id == %s", literal));
	}
	g_ptr_array_add(terms, NULL);
	conditions = g_strjoinv(" and ", (gchar **)terms->pdata);
	return g_strdup_printf("messages%s%s | limit %d | fields ts, room, sender_name, body, kind, room_id, event_id",
	                       *conditions != '\0' ? " | filter " : "", conditions, LATTICE_QUERY_QUICK_LIMIT);
}
