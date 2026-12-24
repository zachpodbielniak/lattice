/* lattice-query-reveal.c - bringing a search result into its room's timeline
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A search result can be far back in a room's history.  Revealing it
 * loads older history (lattice_app_load_older(): the store first, then
 * the homeserver) until the message is in the timeline model, so a
 * frontend can scroll to its row.  It gives up when history ends, when
 * the oldest loaded message is already older than the result (it was
 * redacted, or is in a thread), after LATTICE_REVEAL_MAX_PAGES pages of
 * LATTICE_REVEAL_PAGE events, or after LATTICE_REVEAL_TIMEOUT_S seconds.
 * What was loaded until then stays loaded, so revealing the message
 * again goes on from there.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"

#include <string.h>

#define LATTICE_REVEAL_PAGE       (100)
#define LATTICE_REVEAL_MAX_PAGES  (40)
#define LATTICE_REVEAL_TIMEOUT_S  (30)
#define LATTICE_REVEAL_BUSY_MS    (100)

/* Not there yet, but not missing either. */
#define REVEAL_FAR_BACK \
	"That message is far back and is not loaded yet: choose it again to go on from here"

typedef struct
{
	LatticeApp           *app;
	gchar                *room_id;
	gchar                *event_id;
	gint64                ts_ms;
	LatticeTimelineModel *timeline;
	gulong                changed_id;
	guint                 timeout_id;
	guint                 idle_id;
	guint                 pages;
} Reveal;

static void
reveal_free(
	Reveal *reveal
){
	if (reveal->changed_id != 0)
		g_signal_handler_disconnect(reveal->timeline, reveal->changed_id);
	if (reveal->timeout_id != 0)
		g_source_remove(reveal->timeout_id);
	if (reveal->idle_id != 0)
		g_source_remove(reveal->idle_id);
	g_clear_object(&reveal->timeline);
	g_clear_object(&reveal->app);
	g_free(reveal->room_id);
	g_free(reveal->event_id);
	g_free(reveal);
}

/* The oldest loaded event's time (ms), or G_MAXINT64. */
static gint64
oldest_ts(
	LatticeTimelineModel *timeline
){
	guint n;
	guint i;

	n = g_list_model_get_n_items(G_LIST_MODEL(timeline));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		if (lattice_timeline_item_get_event_id(item) != NULL && lattice_timeline_item_get_timestamp(item) > 0)
			return lattice_timeline_item_get_timestamp(item);
	}
	return G_MAXINT64;
}

/*
 * has_older:
 *
 * Whether the room has history that is not loaded, also while a page of it
 * is on its way (lattice_app_can_load_older() is FALSE then).
 */
static gboolean
has_older(
	Reveal *reveal
){
	LatticeAccount *account = lattice_app_get_active_account(reveal->app);
	MatrixClient *client = account != NULL ? lattice_account_get_client_internal(account) : NULL;
	MatrixRoom *room = client != NULL ? matrix_client_get_room(client, reveal->room_id) : NULL;

	if (account != NULL && lattice_account_get_remote_internal(account) != NULL)
		return lattice_remote_account_has_older(lattice_account_get_remote_internal(account), reveal->room_id);
	return room != NULL && matrix_timeline_can_paginate_backwards(matrix_room_get_timeline(room));
}

/* Finishes @task if the event is here, or if it cannot come; TRUE when done. */
static gboolean
reveal_check(
	GTask *task
){
	Reveal *reveal = g_task_get_task_data(task);
	guint position;

	if (g_task_return_error_if_cancelled(task))
		return TRUE;
	if (lattice_timeline_model_lookup(reveal->timeline, reveal->event_id, &position) != NULL)
	{
		g_task_return_int(task, position);
		return TRUE;
	}
	if (!has_older(reveal) || (reveal->ts_ms > 0 && oldest_ts(reveal->timeline) < reveal->ts_ms))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                        "That message is not in the room's history any more");
		return TRUE;
	}
	if (reveal->pages >= LATTICE_REVEAL_MAX_PAGES)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, REVEAL_FAR_BACK);
		return TRUE;
	}
	return FALSE;
}

/*
 * reveal_done:
 *
 * The task has its answer: stop listening (no handler may run again) and
 * drop the reference the task held on itself while it waited.
 */
static void
reveal_done(
	GTask *task
){
	Reveal *reveal = g_task_get_task_data(task);

	if (reveal->changed_id != 0)
	{
		g_signal_handler_disconnect(reveal->timeline, reveal->changed_id);
		reveal->changed_id = 0;
	}
	g_clear_handle_id(&reveal->timeout_id, g_source_remove);
	g_clear_handle_id(&reveal->idle_id, g_source_remove);
	g_object_unref(task);
}

static gboolean on_reveal_start(gpointer user_data);
static void reveal_next(GTask *task);

/* A page landed (or failed): look, and ask for the next one.  A page may
 * hold nothing that shows, so the model's items-changed is not enough. */
static void
on_reveal_page(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	Reveal *reveal = g_task_get_task_data(task);
	GError *error = NULL;
	gboolean ok;

	ok = lattice_account_load_older_finish(LATTICE_ACCOUNT(source), result, &error);
	if (reveal->changed_id == 0)
	{
		/* answered meanwhile */
		g_clear_error(&error);
		return;
	}
	if (!ok)
	{
		g_task_return_error(task, error);
		reveal_done(task);
		return;
	}
	reveal_next(task);
}

/* Asks for one more page, unless the message is here or cannot come. */
static void
reveal_next(
	GTask *task
){
	Reveal *reveal = g_task_get_task_data(task);

	if (reveal_check(task))
	{
		reveal_done(task);
		return;
	}
	if (!lattice_app_can_load_older(reveal->app, reveal->room_id))
	{
		/* the chat loads a page itself: after it */
		if (reveal->idle_id == 0)
			reveal->idle_id = g_timeout_add(LATTICE_REVEAL_BUSY_MS, on_reveal_start, task);
		return;
	}
	reveal->pages++;
	lattice_account_load_older_async(lattice_app_get_active_account(reveal->app), reveal->room_id,
	                                 LATTICE_REVEAL_PAGE, g_task_get_cancellable(task), on_reveal_page,
	                                 g_object_ref(task));
}

/* The message may have arrived, from a page of ours or any other. */
static void
on_timeline_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	GTask *task = G_TASK(user_data);
	Reveal *reveal = g_task_get_task_data(task);

	(void)model;
	(void)position;
	(void)removed;
	if (added > 0 && lattice_timeline_model_lookup(reveal->timeline, reveal->event_id, NULL) != NULL &&
	    reveal_check(task))
		reveal_done(task);
}

static gboolean
on_reveal_timeout(
	gpointer user_data
){
	GTask *task = G_TASK(user_data);
	Reveal *reveal = g_task_get_task_data(task);

	reveal->timeout_id = 0;
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, REVEAL_FAR_BACK);
	reveal_done(task);
	return G_SOURCE_REMOVE;
}

static gboolean
on_reveal_start(
	gpointer user_data
){
	GTask *task = G_TASK(user_data);
	Reveal *reveal = g_task_get_task_data(task);

	reveal->idle_id = 0;
	reveal_next(task);
	return G_SOURCE_REMOVE;
}

/**
 * lattice_app_reveal_event_async:
 * @self: a #LatticeApp
 * @room_id: the room
 * @event_id: the message
 * @ts_ms: when it was sent (milliseconds), to stop early; 0 if unknown
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when the message is in the room's timeline (or not)
 * @user_data: data for @callback
 *
 * Loads older history of @room_id until @event_id is in its timeline
 * model, so a frontend can scroll to it (a search result, a reply's
 * target, a pinned message).
 */
void
lattice_app_reveal_event_async(
	LatticeApp          *self,
	const gchar         *room_id,
	const gchar         *event_id,
	gint64               ts_ms,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	LatticeTimelineModel *timeline;
	Reveal *reveal;

	g_return_if_fail(LATTICE_IS_APP(self));
	g_return_if_fail(room_id != NULL);
	g_return_if_fail(event_id != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_reveal_event_async);
	timeline = lattice_app_get_timeline(self, room_id);
	if (timeline == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "No such room");
		return;
	}
	reveal = g_new0(Reveal, 1);
	reveal->app = g_object_ref(self);
	reveal->room_id = g_strdup(room_id);
	reveal->event_id = g_strdup(event_id);
	reveal->ts_ms = ts_ms;
	reveal->timeline = g_object_ref(timeline);
	g_task_set_task_data(task, reveal, (GDestroyNotify)reveal_free);
	/* the task holds itself while it waits; reveal_done() lets go and
	 * disconnects every handler first, so none sees a freed task */
	g_object_ref(task);
	reveal->changed_id = g_signal_connect(timeline, "items-changed", G_CALLBACK(on_timeline_changed), task);
	reveal->timeout_id = g_timeout_add_seconds(LATTICE_REVEAL_TIMEOUT_S, on_reveal_timeout, task);
	/* answer on the main loop, never inside this call */
	reveal->idle_id = g_idle_add(on_reveal_start, task);
}

/**
 * lattice_app_reveal_event_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: the message's position in the room's timeline model, or -1
 *   (%LATTICE_ERROR_NOT_FOUND when it could not be loaded)
 */
gint
lattice_app_reveal_event_finish(
	LatticeApp   *self,
	GAsyncResult *result,
	GError      **error
){
	gssize position;

	g_return_val_if_fail(g_task_is_valid(result, self), -1);
	position = g_task_propagate_int(G_TASK(result), error);
	return position >= 0 ? (gint)position : -1;
}

/* ── Indexing one room on request ────────────────────────────────────── */

static void
on_room_indexed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	GError *error = NULL;
	gint64 rows;

	rows = lattice_account_index_room_finish_internal(LATTICE_ACCOUNT(source), result, &error);
	if (rows < 0)
		g_task_return_error(task, error);
	else
		g_task_return_int(task, rows);
}

/**
 * lattice_app_index_room_async:
 * @self: a #LatticeApp
 * @room_id: the room
 * @backfill_days: first fetch this many days of older history from the
 *   homeserver (slowly, see search.backfill_days); 0 for none
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when done
 * @user_data: data for @callback
 *
 * Rebuilds one room's search index from what is stored (the
 * `reindex-room` and `backfill-room` commands).  The demo has no index
 * to build (%LATTICE_ERROR_NOT_SUPPORTED).
 */
void
lattice_app_index_room_async(
	LatticeApp          *self,
	const gchar         *room_id,
	guint                backfill_days,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	LatticeAccountManager *manager;
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	g_return_if_fail(room_id != NULL);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_index_room_async);
	if (lattice_app_get_demo(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "The demo searches its timelines directly; there is no index to build");
		return;
	}
	manager = lattice_app_get_accounts(self);
	account = manager != NULL ? lattice_account_manager_find_room_account(manager, room_id) : NULL;
	if (account == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "No account has that room");
		return;
	}
	lattice_account_index_room_async_internal(account, room_id, backfill_days, cancellable, on_room_indexed,
	                                          g_object_ref(task));
}

/**
 * lattice_app_index_room_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: how many messages the room's index now holds from stored
 *   history, or -1 on error
 */
gint64
lattice_app_index_room_finish(
	LatticeApp   *self,
	GAsyncResult *result,
	GError      **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), -1);
	return (gint64)g_task_propagate_int(G_TASK(result), error);
}
