/* lattice-bridge-threads.c - one room's threads, from matrix-glib
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * matrix-glib keeps one MatrixThread per thread root a room has seen
 * (matrix_room_get_threads(): live replies, history, bundled summaries,
 * /threads).  This file is the bridge's half of threads
 * (docs/bridge/index.org, "Threads"):
 *
 *   MatrixThread       -> LatticeThread: root sender and preview, reply
 *                         count, newest reply, participation, unread and
 *                         highlight counts (matrix_thread_get_unread_counts():
 *                         local push-rule counts in encrypted rooms)
 *   the room's threads -> a GListStore of LatticeThread, newest activity
 *                         first (lattice_app_get_threads())
 *   the main timeline  -> each root row carries its LatticeThread
 *                         (lattice_timeline_model_set_thread())
 *   a thread view      -> a LatticeTimelineModel of the root, then its
 *                         replies oldest first, kept in step with the
 *                         MatrixThread (new replies, pagination) and with
 *                         the main timeline's re-announcements (edits,
 *                         reactions, redactions, decryption)
 *
 * Previews are made by lattice_convert_preview() (control-stripped,
 * bounded plain text) and LatticeThread cleans them again.
 */

#include "lattice.h"
#include "bridge/lattice-bridge-threads-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

typedef struct _ThreadEntry ThreadEntry;

struct _LatticeBridgeThreads
{
	LatticeMatrixBridge  *bridge;        /* owner, not a reference */
	MatrixRoom           *room;          /* ref */
	gchar                *room_id;
	GListStore           *list;          /* LatticeThread, newest activity first */
	GHashTable           *entries;       /* root id -> ThreadEntry */
	GListModel           *mthreads;      /* matrix_room_get_threads() (ref) */
	gulong                mthreads_id;
	LatticeTimelineModel *main_timeline; /* ref, NULL until the room is opened */
};

struct _ThreadEntry
{
	LatticeBridgeThreads *owner;
	gchar                *root_id;
	MatrixThread         *mthread;       /* ref */
	LatticeThread        *thread;        /* ref */
	gulong                notify_id;
	LatticeTimelineModel *view;          /* NULL until asked for */
	GHashTable           *fed_reactions; /* target id -> (reaction id -> "sender\nkey") */
	gulong                items_id;
	gchar                *last_read;     /* the reply our last receipt went to */
};

static void entry_refresh(ThreadEntry *e);

/* ── helpers ─────────────────────────────────────────────────────────── */

/*
 * lattice_bridge_thread_root_of:
 *
 * The thread root an event replies to (`m.thread`, read from the clear
 * relation, so it works before decryption), or %NULL.
 */
const gchar *
lattice_bridge_thread_root_of(
	MatrixEvent *event
){
	MatrixRelation *relation;

	if (event == NULL)
		return NULL;
	relation = matrix_event_get_relation(event);
	if (relation == NULL || matrix_relation_get_relation_type(relation) != MATRIX_RELATION_TYPE_THREAD)
		return NULL;
	return matrix_relation_get_event_id(relation);
}

/* The root event: what the thread holds, else the main timeline's copy. */
static MatrixEvent *
root_event(
	ThreadEntry *e
){
	MatrixEvent *root;

	root = matrix_thread_get_root_event(e->mthread);
	if (root == NULL)
		root = matrix_timeline_lookup_event(matrix_room_get_timeline(e->owner->room), e->root_id);
	return root;
}

/* Keeps the list in activity order (only when it is out of order). */
static void
resort(
	LatticeBridgeThreads *self
){
	guint n;
	guint i;

	n = g_list_model_get_n_items(G_LIST_MODEL(self->list));
	for (i = 1; i < n; i++)
	{
		g_autoptr(LatticeThread) a = g_list_model_get_item(G_LIST_MODEL(self->list), i - 1);
		g_autoptr(LatticeThread) b = g_list_model_get_item(G_LIST_MODEL(self->list), i);

		if (lattice_thread_compare_activity(a, b, NULL) > 0)
		{
			g_list_store_sort(self->list, lattice_thread_compare_activity, NULL);
			return;
		}
	}
}

/* The unread counts of one thread (local in encrypted rooms). */
static void
entry_counts(
	ThreadEntry *e
){
	guint notifications;
	guint highlights;

	notifications = 0;
	highlights = 0;
	matrix_thread_get_unread_counts(e->mthread, &notifications, &highlights);
	lattice_thread_set_unread(e->thread, notifications, highlights);
}

/* Everything the summary shows, from the MatrixThread. */
static void
entry_refresh(
	ThreadEntry *e
){
	LatticeBridgeThreads *self;
	MatrixEvent *root;
	MatrixEvent *latest;
	const gchar *own;

	self = e->owner;
	own = lattice_matrix_bridge_own_user_id_internal(self->bridge);
	root = root_event(e);
	if (root != NULL)
	{
		g_autofree gchar *name = lattice_convert_sender_name(self->room, matrix_event_get_sender(root));
		g_autofree gchar *preview = lattice_convert_preview(self->room, root, own);

		lattice_thread_set_root(e->thread, name, preview, matrix_event_get_origin_server_ts(root));
	}
	lattice_thread_set_summary(e->thread, matrix_thread_get_count(e->mthread),
	                           matrix_thread_get_participated(e->mthread));
	latest = matrix_thread_get_latest_event(e->mthread);
	if (latest != NULL)
	{
		g_autofree gchar *name = lattice_convert_sender_name(self->room, matrix_event_get_sender(latest));
		g_autofree gchar *preview = lattice_convert_preview(self->room, latest, own);

		lattice_thread_set_latest(e->thread, name, preview, matrix_event_get_origin_server_ts(latest));
	}
	entry_counts(e);
	resort(self);
}

static void
on_mthread_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	entry_refresh(user_data);
}

/* ── thread views ────────────────────────────────────────────────────── */

/* Brings the view's reactions on @event in line with matrix-glib's. */
static void
view_sync_reactions(
	ThreadEntry *e,
	MatrixEvent *event
){
	MatrixReactionSummary *summary;
	const gchar *target;
	GHashTable *fed;
	g_autoptr(GHashTable) now = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	target = matrix_event_get_event_id(event);
	if (target == NULL)
		return;
	summary = matrix_event_get_reactions(event);
	now = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	if (summary != NULL && !matrix_event_is_redacted(event))
	{
		g_auto(GStrv) keys = matrix_reaction_summary_get_keys(summary);
		guint i;

		for (i = 0; keys != NULL && keys[i] != NULL; i++)
		{
			g_auto(GStrv) senders = matrix_reaction_summary_get_senders(summary, keys[i]);
			guint j;

			for (j = 0; senders != NULL && senders[j] != NULL; j++)
			{
				const gchar *rid;
				gchar *id;

				rid = matrix_reaction_summary_get_reaction_event_id(summary, keys[i], senders[j]);
				id = (rid != NULL) ? g_strdup(rid) : g_strdup_printf("~pending\n%s\n%s", keys[i], senders[j]);
				/* the sender first: a user id has no newline, a key may */
				g_hash_table_replace(now, id, g_strdup_printf("%s\n%s", senders[j], keys[i]));
			}
		}
	}
	fed = g_hash_table_lookup(e->fed_reactions, target);
	if (fed == NULL)
	{
		fed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		g_hash_table_insert(e->fed_reactions, g_strdup(target), fed);
	}

	/* gone: redactions in the view */
	g_hash_table_iter_init(&iter, fed);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		g_autoptr(LatticeEventData) data = NULL;

		if (g_hash_table_contains(now, key))
			continue;
		data = lattice_event_data_new(NULL, NULL, matrix_event_get_origin_server_ts(event),
		                              LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_REDACTION, key, NULL);
		lattice_timeline_model_append_event(e->view, data);
		g_hash_table_iter_remove(&iter);
	}

	/* new: annotations */
	g_hash_table_iter_init(&iter, now);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		g_autoptr(LatticeEventData) data = NULL;
		g_auto(GStrv) parts = NULL;

		if (g_hash_table_contains(fed, key))
			continue;
		parts = g_strsplit(value, "\n", 2);
		if (parts[0] == NULL || parts[1] == NULL)
			continue;
		data = lattice_event_data_new(key, parts[0], matrix_event_get_origin_server_ts(event),
		                              LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_ANNOTATION, target, parts[1]);
		lattice_convert_reaction_name(data, matrix_room_get_timeline(e->owner->room), key);
		lattice_timeline_model_append_event(e->view, data);
		g_hash_table_insert(fed, g_strdup(key), g_strdup(value));
	}
}

/* One event into the view (appended, or reloaded in place), then its
 * edit and reactions. */
static void
view_feed(
	ThreadEntry *e,
	MatrixEvent *event
){
	LatticeBridgeThreads *self;
	g_autoptr(LatticeEventData) data = NULL;
	g_autoptr(LatticeEventData) edit = NULL;
	const gchar *txn;

	self = e->owner;
	if (e->view == NULL || matrix_event_get_event_id(event) == NULL ||
	    (matrix_event_is_local_echo(event) && matrix_event_get_send_state(event) != MATRIX_SEND_STATE_SENT))
		return;
	data = lattice_convert_event(self->room, event,
	                             lattice_matrix_bridge_config_bool_internal(self->bridge, "ui.show_hidden_events"));
	if (data == NULL)
		return;
	/* an older reply is in no timeline but this one */
	lattice_matrix_bridge_register_media_internal(self->bridge, event);
	if (lattice_matrix_bridge_is_cleartext_internal(self->bridge, self->room_id, matrix_event_get_event_id(event)))
		lattice_convert_warn_cleartext(data);
	txn = lattice_matrix_bridge_txn_for_internal(self->bridge, event);
	if (txn != NULL)
		lattice_event_data_set_txn_id(data, txn);
	lattice_timeline_model_append_event(e->view, data);
	edit = lattice_convert_edit(self->room, event);
	if (edit != NULL)
		lattice_timeline_model_append_event(e->view, edit);
	view_sync_reactions(e, event);
}

/* Fills the view from scratch: the root, then every loaded reply. */
static void
view_fill(
	ThreadEntry *e
){
	MatrixEvent *root;
	guint n;
	guint i;

	lattice_timeline_model_clear(e->view);
	g_hash_table_remove_all(e->fed_reactions);
	root = root_event(e);
	if (root != NULL)
		view_feed(e, root);
	n = g_list_model_get_n_items(G_LIST_MODEL(e->mthread));
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixEvent) reply = g_list_model_get_item(G_LIST_MODEL(e->mthread), i);

		view_feed(e, reply);
	}
}

/*
 * on_mthread_items_changed:
 *
 * New replies at the end are appended; replies re-announced in place are
 * reloaded; anything else (older replies from pagination, which belong
 * between the root and the loaded replies) refills the view.
 */
static void
on_mthread_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	ThreadEntry *e;
	guint i;

	e = user_data;
	if (e->view == NULL)
		return;
	if (removed == 0 && position + added == g_list_model_get_n_items(model) && position > 0)
	{
		for (i = 0; i < added; i++)
		{
			g_autoptr(MatrixEvent) reply = g_list_model_get_item(model, position + i);

			view_feed(e, reply);
		}
	}
	else if (removed == added)
	{
		for (i = 0; i < added; i++)
		{
			g_autoptr(MatrixEvent) reply = g_list_model_get_item(model, position + i);

			view_feed(e, reply);
		}
	}
	else
		view_fill(e);
}

/* ── entries ─────────────────────────────────────────────────────────── */

static void
entry_free(
	gpointer data
){
	ThreadEntry *e;

	e = data;
	g_clear_signal_handler(&e->notify_id, e->mthread);
	g_clear_signal_handler(&e->items_id, e->mthread);
	g_clear_object(&e->mthread);
	g_clear_object(&e->thread);
	g_clear_object(&e->view);
	g_clear_pointer(&e->fed_reactions, g_hash_table_unref);
	g_free(e->root_id);
	g_free(e->last_read);
	g_free(e);
}

/* A MatrixThread the room learned about becomes a LatticeThread. */
static void
adopt(
	LatticeBridgeThreads *self,
	MatrixThread         *mthread
){
	ThreadEntry *e;
	const gchar *root_id;

	root_id = matrix_thread_get_root_id(mthread);
	if (root_id == NULL || g_hash_table_contains(self->entries, root_id))
		return;
	e = g_new0(ThreadEntry, 1);
	e->owner = self;
	e->root_id = g_strdup(root_id);
	e->mthread = g_object_ref(mthread);
	e->thread = lattice_thread_new(self->room_id, root_id);
	e->fed_reactions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                         (GDestroyNotify)g_hash_table_unref);
	g_hash_table_insert(self->entries, g_strdup(root_id), e);
	e->notify_id = g_signal_connect(mthread, "notify", G_CALLBACK(on_mthread_notify), e);
	g_list_store_append(self->list, e->thread);
	if (self->main_timeline != NULL)
		lattice_timeline_model_set_thread(self->main_timeline, e->thread);
	entry_refresh(e);
}

static void
on_mthreads_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	guint i;

	(void)removed;
	for (i = 0; i < added; i++)
	{
		g_autoptr(MatrixThread) mthread = g_list_model_get_item(model, position + i);

		adopt(user_data, mthread);
	}
}

/* ── the room's threads ──────────────────────────────────────────────── */

/* Made with its room; adopts the threads matrix-glib already knows. */
LatticeBridgeThreads *
lattice_bridge_threads_new(
	LatticeMatrixBridge *bridge,
	MatrixRoom          *room
){
	LatticeBridgeThreads *self;

	self = g_new0(LatticeBridgeThreads, 1);
	self->bridge = bridge;
	self->room = g_object_ref(room);
	self->room_id = g_strdup(matrix_room_get_room_id(room));
	self->list = g_list_store_new(LATTICE_TYPE_THREAD);
	self->entries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, entry_free);
	self->mthreads = g_object_ref(matrix_room_get_threads(room));
	self->mthreads_id = g_signal_connect(self->mthreads, "items-changed", G_CALLBACK(on_mthreads_changed), self);
	on_mthreads_changed(self->mthreads, 0, 0, g_list_model_get_n_items(self->mthreads), self);
	return self;
}

void
lattice_bridge_threads_free(
	LatticeBridgeThreads *self
){
	if (self == NULL)
		return;
	g_clear_signal_handler(&self->mthreads_id, self->mthreads);
	g_clear_object(&self->mthreads);
	g_hash_table_unref(self->entries);
	g_clear_object(&self->list);
	g_clear_object(&self->main_timeline);
	g_clear_object(&self->room);
	g_free(self->room_id);
	g_free(self);
}

GListModel *
lattice_bridge_threads_get_list(
	LatticeBridgeThreads *self
){
	return G_LIST_MODEL(self->list);
}

LatticeThread *
lattice_bridge_threads_lookup(
	LatticeBridgeThreads *self,
	const gchar          *root_id
){
	ThreadEntry *e;

	e = (root_id != NULL) ? g_hash_table_lookup(self->entries, root_id) : NULL;
	return (e != NULL) ? e->thread : NULL;
}

/* The room's main timeline exists: its root rows get their summaries. */
void
lattice_bridge_threads_attach_main(
	LatticeBridgeThreads *self,
	LatticeTimelineModel *main_timeline
){
	GHashTableIter iter;
	gpointer value;

	if (self->main_timeline == main_timeline)
		return;
	g_set_object(&self->main_timeline, main_timeline);
	g_hash_table_iter_init(&iter, self->entries);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		lattice_timeline_model_set_thread(main_timeline, ((ThreadEntry *)value)->thread);
}

/*
 * Replies of an earlier run that were not sent: no controller put their
 * echoes into this view, so they come from the send queue.
 */
static void
add_held(
	ThreadEntry *e
){
	LatticeBridgeThreads *self = e->owner;
	g_autoptr(GPtrArray) echoes = lattice_matrix_bridge_get_held_internal(self->bridge, self->room_id);
	guint i;

	for (i = 0; i < echoes->len; i++)
	{
		MatrixEvent *echo = echoes->pdata[i];
		const gchar *txn = lattice_matrix_bridge_txn_for_internal(self->bridge, echo);
		g_autoptr(LatticeEventData) data = NULL;

		if (txn == NULL || g_strcmp0(lattice_bridge_thread_root_of(echo), e->root_id) != 0)
			continue;
		data = lattice_convert_event(self->room, echo, TRUE);
		if (data == NULL)
			continue;
		g_clear_pointer(&data->event_id, g_free);
		lattice_event_data_set_txn_id(data, txn);
		lattice_timeline_model_add_local_echo(e->view, data);
		lattice_bridge_threads_apply_echo(self, echo, txn);
	}
}

/*
 * lattice_bridge_threads_get_timeline:
 *
 * The thread view of @root_id, made on first use (matrix-glib makes the
 * MatrixThread on demand too, so a root without replies yet works).
 */
LatticeTimelineModel *
lattice_bridge_threads_get_timeline(
	LatticeBridgeThreads *self,
	const gchar          *root_id
){
	ThreadEntry *e;

	if (root_id == NULL || !g_str_has_prefix(root_id, "$"))
		return NULL;
	e = g_hash_table_lookup(self->entries, root_id);
	if (e == NULL)
	{
		MatrixThread *mthread = matrix_room_get_thread(self->room, root_id);

		if (mthread == NULL)
			return NULL;
		adopt(self, mthread);
		e = g_hash_table_lookup(self->entries, root_id);
		if (e == NULL)
			return NULL;
	}
	if (e->view == NULL)
	{
		e->view = lattice_timeline_model_new(lattice_matrix_bridge_own_user_id_internal(self->bridge));
		e->items_id = g_signal_connect(e->mthread, "items-changed", G_CALLBACK(on_mthread_items_changed), e);
		view_fill(e);
		add_held(e);
	}
	return e->view;
}

/*
 * lattice_bridge_threads_feed:
 *
 * The main timeline (re)announced @event: a root or a reply of a thread
 * whose view is open is (re)loaded there too, and the summary follows
 * (an edited root, a decrypted reply).
 */
void
lattice_bridge_threads_feed(
	LatticeBridgeThreads *self,
	MatrixEvent          *event
){
	ThreadEntry *e;
	const gchar *event_id;
	const gchar *root_id;

	event_id = matrix_event_get_event_id(event);
	e = (event_id != NULL) ? g_hash_table_lookup(self->entries, event_id) : NULL;
	if (e == NULL)
	{
		root_id = lattice_bridge_thread_root_of(event);
		e = (root_id != NULL) ? g_hash_table_lookup(self->entries, root_id) : NULL;
	}
	if (e == NULL)
		return;
	if (e->view != NULL)
		view_feed(e, event);
	entry_refresh(e);
}

/*
 * lattice_bridge_threads_apply_echo:
 *
 * A thread reply's send state, into its thread view (the controller put
 * the local echo there): failed, cancelled, or sent (the row becomes the
 * server's event in place).
 */
void
lattice_bridge_threads_apply_echo(
	LatticeBridgeThreads *self,
	MatrixEvent          *echo,
	const gchar          *txn
){
	ThreadEntry *e;
	const gchar *root_id;

	root_id = lattice_bridge_thread_root_of(echo);
	e = (root_id != NULL) ? g_hash_table_lookup(self->entries, root_id) : NULL;
	if (e == NULL || e->view == NULL || txn == NULL)
		return;
	switch (matrix_event_get_send_state(echo))
	{
	case MATRIX_SEND_STATE_FAILED:
	{
		g_autofree gchar *reason = lattice_matrix_bridge_describe_send_error(matrix_event_get_send_error(echo));

		lattice_timeline_model_set_send_failed(e->view, txn, reason);
		lattice_timeline_model_set_held(e->view, txn, lattice_matrix_bridge_held_state_internal(self->bridge, echo));
		break;
	}
	case MATRIX_SEND_STATE_CANCELLED:
		lattice_timeline_model_remove_local_echo(e->view, txn);
		break;
	case MATRIX_SEND_STATE_SENT:
		/* not while the echo still has its "$local." id: the server's
		 * copy is taking the row over (lattice-matrix-bridge.c,
		 * apply_echo_state()) */
		if (matrix_event_get_event_id(echo) != NULL && !g_str_has_prefix(matrix_event_get_event_id(echo), "$local."))
		{
			g_autoptr(LatticeEventData) data = lattice_convert_event(self->room, echo, TRUE);

			if (data != NULL)
			{
				lattice_event_data_set_txn_id(data, txn);
				lattice_timeline_model_append_event(e->view, data);
			}
		}
		break;
	case MATRIX_SEND_STATE_QUEUED:
	case MATRIX_SEND_STATE_SENDING:
	case MATRIX_SEND_STATE_NONE:
	default:
		lattice_timeline_model_set_send_state(e->view, txn, LATTICE_SEND_STATE_SENDING);
		break;
	}
}

/* Receipts or push rules changed: every thread's unread counts again. */
void
lattice_bridge_threads_update_counts(
	LatticeBridgeThreads *self
){
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->entries);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		entry_counts(value);
}

static void
on_threads_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GListModel) threads = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *next = NULL;

	(void)user_data;
	/* the threads are the room's own: the list follows matrix_room_get_threads() */
	threads = matrix_room_list_threads_finish(MATRIX_ROOM(source), result, &next, &error);
	if (threads == NULL)
		g_debug("threads not listed: %s", error->message);
}

/* Asks the server for the room's threads (GET /threads, newest first). */
void
lattice_bridge_threads_refresh(
	LatticeBridgeThreads *self
){
	matrix_room_list_threads_async(self->room, MATRIX_THREAD_INCLUDE_ALL, NULL, LATTICE_BRIDGE_THREAD_LIST_LIMIT,
	                               NULL, on_threads_listed, NULL);
}

gboolean
lattice_bridge_threads_can_paginate(
	LatticeBridgeThreads *self,
	const gchar          *root_id
){
	ThreadEntry *e;

	e = (root_id != NULL) ? g_hash_table_lookup(self->entries, root_id) : NULL;
	return e != NULL && matrix_thread_can_paginate(e->mthread);
}

static void
on_thread_paginated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = matrix_thread_paginate_finish(MATRIX_THREAD(source), result, &error);

	if (!ok)
		g_debug("thread history not loaded: %s", error->message);
	if (task == NULL)
		return;
	/* a page that is loading already is as good as this one */
	if (ok || g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_INVALID_ARGUMENT))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, g_steal_pointer(&error));
}

/* Older replies (/relations/{root}/m.thread); the view follows. */
void
lattice_bridge_threads_paginate(
	LatticeBridgeThreads *self,
	const gchar          *root_id,
	GTask                *task
){
	ThreadEntry *e;

	e = (root_id != NULL) ? g_hash_table_lookup(self->entries, root_id) : NULL;
	if (e == NULL || !matrix_thread_can_paginate(e->mthread))
	{
		if (task != NULL)
		{
			g_task_return_boolean(task, TRUE);
			g_object_unref(task);
		}
		return;
	}
	matrix_thread_paginate_async(e->mthread, LATTICE_BRIDGE_THREAD_PAGE_SIZE,
	                             task != NULL ? g_task_get_cancellable(task) : NULL, on_thread_paginated, task);
}

static void
on_thread_receipt(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_room_send_read_receipt_finish(MATRIX_ROOM(source), result, &error))
		g_debug("thread receipt not sent: %s", error->message);
}

/*
 * lattice_bridge_threads_mark_read:
 *
 * The thread is on screen: a threaded receipt (thread_id = the root) on
 * its newest reply from the server, m.read or m.read.private.  When no
 * reply is loaded yet (a thread known from its bundled summary or from
 * GET /threads, its replies still on their way), the summary's newest
 * reply is the one: the thread was otherwise never marked read and kept
 * its unread badge however often it was opened.
 */
void
lattice_bridge_threads_mark_read(
	LatticeBridgeThreads *self,
	const gchar          *root_id,
	gboolean              public_receipt
){
	ThreadEntry *e;
	const gchar *event_id;
	guint i;

	e = (root_id != NULL) ? g_hash_table_lookup(self->entries, root_id) : NULL;
	if (e == NULL || matrix_room_get_membership(self->room) != MATRIX_MEMBERSHIP_JOIN)
		return;
	event_id = NULL;
	for (i = g_list_model_get_n_items(G_LIST_MODEL(e->mthread)); i > 0 && event_id == NULL; i--)
	{
		g_autoptr(MatrixEvent) reply = g_list_model_get_item(G_LIST_MODEL(e->mthread), i - 1);

		if (!matrix_event_is_local_echo(reply))
			event_id = matrix_event_get_event_id(reply);
	}
	if (event_id == NULL)
	{
		MatrixEvent *latest = matrix_thread_get_latest_event(e->mthread);

		if (latest != NULL && !matrix_event_is_local_echo(latest))
			event_id = matrix_event_get_event_id(latest);
	}
	if (event_id == NULL)
		return;
	/* already sent there and nothing shows unread: nothing to do (the
	 * view calls this whenever its bottom is seen again) */
	if (g_strcmp0(event_id, e->last_read) == 0 && lattice_thread_get_unread_count(e->thread) == 0 &&
	    lattice_thread_get_highlight_count(e->thread) == 0)
		return;
	g_free(e->last_read);
	e->last_read = g_strdup(event_id);
	matrix_room_send_read_receipt_async(self->room, event_id,
	                                    public_receipt ? MATRIX_RECEIPT_TYPE_READ : MATRIX_RECEIPT_TYPE_READ_PRIVATE,
	                                    root_id, NULL, on_thread_receipt, NULL);
	/* the local counts follow once the receipt is in the room */
	lattice_thread_set_unread(e->thread, 0, 0);
}
