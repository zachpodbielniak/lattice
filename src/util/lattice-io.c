/* lattice-io.c - lattice's ordered I/O thread: file work off the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Nothing that can wait on the disk runs on the main loop.  Work on files
 * lattice owns (the configuration, drafts, query history, the account
 * list, ...) runs here, on one thread, in the order it was asked for: a
 * write and a later read of the same file can never be reordered, and two
 * saves never race.  Work with no ordering need (decoding an image,
 * scanning a folder) uses g_task_run_in_thread() instead.
 *
 * The thread lives as long as the process.  A host flushes it on the way
 * out (lattice_io_flush(), once its main loop ended) so nothing queued is
 * lost.
 */

#include "lattice.h"

#include <string.h>

typedef struct
{
	GTask           *task;
	GTaskThreadFunc  func;
} IoJob;

static gboolean
let_go(
	gpointer data
){
	(void)data;
	return G_SOURCE_REMOVE;
}

/*
 * drop_task:
 *
 * Gives up the I/O thread's reference to @task in the task's own context.
 * It may be the last one: the answer is delivered as soon as the job
 * returned it.  Dropped on this thread it took the source object along,
 * and with that whatever only the main loop may touch: an account's data
 * let go of its account here while the main loop was disposing it.
 */
static void
drop_task(
	GTask *task
){
	GSource *source;

	if (g_task_get_source_object(task) == NULL)
	{
		g_object_unref(task);
		return;
	}
	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, let_go, task, g_object_unref);
	g_source_attach(source, g_task_get_context(task));
	g_source_unref(source);
}

static void
io_job_run(
	gpointer data,
	gpointer user_data
){
	IoJob *job = data;

	(void)user_data;
	job->func(job->task, g_task_get_source_object(job->task), g_task_get_task_data(job->task),
	          g_task_get_cancellable(job->task));
	drop_task(job->task);
	g_free(job);
}

static GThreadPool *
io_pool(void)
{
	static GThreadPool *pool;

	if (g_once_init_enter_pointer(&pool))
	{
		GThreadPool *made;

		/* max one thread: jobs run one after another, in push order */
		made = g_thread_pool_new(io_job_run, NULL, 1, FALSE, NULL);
		g_once_init_leave_pointer(&pool, made);
	}
	return pool;
}

/**
 * lattice_io_run_in_thread:
 * @task: the #GTask to complete
 * @func: (scope async): runs on the I/O thread and returns @task's result
 *
 * Like g_task_run_in_thread(), but on lattice's ordered I/O thread: @func
 * runs after every job queued before it and before every job queued after
 * it.  For work on lattice's own files; @task answers in its own context.
 */
void
lattice_io_run_in_thread(
	GTask           *task,
	GTaskThreadFunc  func
){
	IoJob *job;

	g_return_if_fail(G_IS_TASK(task));
	g_return_if_fail(func != NULL);

	job = g_new0(IoJob, 1);
	job->task = g_object_ref(task);
	job->func = func;
	g_thread_pool_push(io_pool(), job, NULL);
}

/* ── flush ───────────────────────────────────────────────────────────── */

typedef struct
{
	GMutex   mutex;
	GCond    cond;
	gboolean done;
} Barrier;

static void
barrier_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Barrier *barrier = data;

	(void)source;
	(void)cancellable;
	if (barrier != NULL)
	{
		g_mutex_lock(&barrier->mutex);
		barrier->done = TRUE;
		g_cond_signal(&barrier->cond);
		g_mutex_unlock(&barrier->mutex);
	}
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_io_flush:
 *
 * Waits until every job queued on the I/O thread so far has run.  This
 * blocks: it is for a host's exit path once its main loop ended, command-
 * line tools and tests, never a UI thread (use lattice_io_flush_async()).
 */
void
lattice_io_flush(void)
{
	g_autoptr(GTask) task = NULL;
	Barrier barrier;

	g_mutex_init(&barrier.mutex);
	g_cond_init(&barrier.cond);
	barrier.done = FALSE;
	task = g_task_new(NULL, NULL, NULL, NULL);
	g_task_set_task_data(task, &barrier, NULL);
	lattice_io_run_in_thread(task, barrier_thread);
	g_mutex_lock(&barrier.mutex);
	while (!barrier.done)
		g_cond_wait(&barrier.cond, &barrier.mutex);
	g_mutex_unlock(&barrier.mutex);
	g_mutex_clear(&barrier.mutex);
	g_cond_clear(&barrier.cond);
}

/**
 * lattice_io_flush_async:
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called once every job queued so far has run
 * @user_data: data for @callback
 *
 * The flush without blocking.
 */
void
lattice_io_flush_async(
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_io_flush_async);
	lattice_io_run_in_thread(task, barrier_thread);
}

/**
 * lattice_io_flush_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE once the jobs queued before the flush have run
 */
gboolean
lattice_io_flush_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── files ───────────────────────────────────────────────────────────── */

typedef struct
{
	gchar  *path;
	GBytes *contents;
	gint    mode;
} WriteJob;

static void
write_job_free(
	gpointer data
){
	WriteJob *job = data;

	g_free(job->path);
	g_bytes_unref(job->contents);
	g_free(job);
}

static void
write_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	WriteJob *job = data;
	GError *error = NULL;
	gsize len;
	const gchar *bytes;

	(void)source;
	(void)cancellable;
	bytes = g_bytes_get_data(job->contents, &len);
	if (lattice_file_write_atomic(job->path, bytes != NULL ? bytes : "", (gssize)len, job->mode, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/**
 * lattice_file_write_async:
 * @path: the file
 * @contents: what it will hold
 * @mode: its permissions when created (0600 for anything private)
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called once it is on disk
 * @user_data: data for @callback
 *
 * lattice_file_write_atomic() on the ordered I/O thread: a later write or
 * read of @path queued through it sees this one.
 */
void
lattice_file_write_async(
	const gchar         *path,
	GBytes              *contents,
	gint                 mode,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	WriteJob *job;

	g_return_if_fail(path != NULL);
	g_return_if_fail(contents != NULL);

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_file_write_async);
	job = g_new0(WriteJob, 1);
	job->path = g_strdup(path);
	job->contents = g_bytes_ref(contents);
	job->mode = mode;
	g_task_set_task_data(task, job, write_job_free);
	lattice_io_run_in_thread(task, write_thread);
}

/**
 * lattice_file_write_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the file was written
 */
gboolean
lattice_file_write_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
wipe_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	lattice_file_wipe_dir(data);
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_file_wipe_dir_async:
 * @dir: a private directory lattice made
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called once it is gone
 * @user_data: data for @callback
 *
 * lattice_file_wipe_dir() (each file overwritten, synced and removed, then
 * the directory) on the I/O thread.
 */
void
lattice_file_wipe_dir_async(
	const gchar         *dir,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(dir != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_file_wipe_dir_async);
	g_task_set_task_data(task, g_strdup(dir), g_free);
	lattice_io_run_in_thread(task, wipe_thread);
}

/**
 * lattice_file_wipe_dir_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE
 */
gboolean
lattice_file_wipe_dir_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}
