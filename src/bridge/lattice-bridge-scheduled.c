/* lattice-bridge-scheduled.c - send later, for one account
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The chat controller prepares a message to send later
 * (lattice_chat_controller_schedule_text()); the bridge hands it here.
 * Where it waits:
 *
 *   - On the homeserver (MSC4140 delayed events), when it advertises them
 *     and composer.send_later.server is auto: the content is built now
 *     (encrypted now in an encrypted room, by matrix-glib) and the server
 *     sends it at its time, even while lattice is closed.  We keep its
 *     delay_id to cancel it or send it now.  A server that refuses (a delay
 *     over its limit, an error) leaves the message here instead.
 *   - Here, otherwise: a timer sends it through the normal send path (the
 *     room's chat controller when the room is open, with its echo and the
 *     unverified-session check) while lattice runs.  A message whose time
 *     passed while lattice was closed becomes OVERDUE: it waits for the
 *     user to send it now or cancel it, and is never sent by surprise.
 *
 * The list is kept in the account's encrypted store (key
 * lattice.scheduled), read and written on lattice's I/O thread through a
 * handle of our own: nothing touches the disk on the main loop.  At start
 * the server is asked which delay_ids it still holds; the others were
 * sent while lattice was closed and leave the list.
 */

#include "bridge/lattice-bridge-scheduled-private.h"
#include "model/lattice-scheduled-private.h"
#include "util/lattice-io.h"

#include <string.h>

#define STORE_KEY      "lattice.scheduled"
#define JSON_MAX       (4 * 1024 * 1024)
#define SAVE_DELAY_MS  (200)

struct _LatticeBridgeScheduled
{
	LatticeMatrixBridge *bridge;     /* owner, not a reference */
	MatrixClient        *client;     /* ref */
	LatticeConfig       *config;     /* ref, nullable */
	GListStore          *items;      /* LatticeScheduledMessage */
	GCancellable        *cancel;
	guint                timer;      /* the next local message, or 0 */
	guint                save_id;
	gboolean             loaded;
	GHashTable          *handing;    /* id: the server was asked to hold it, no answer yet */
	GHashTable          *now;        /* id: "send now", as soon as its room is ready */
	GPtrArray           *leaving;    /* Leaving: out of the list, not settled with the server */
};

/* A message the user cancelled or sent now, until the server agreed: it is
 * out of the list and still in the store, and comes back when it did not. */
typedef struct
{
	LatticeScheduledMessage *message;
	MatrixDelayedAction      action;
} Leaving;

static void
leaving_free(
	gpointer data
){
	Leaving *l = data;

	g_object_unref(l->message);
	g_free(l);
}

/* The one with @id, or NULL. */
static Leaving *
find_leaving(
	LatticeBridgeScheduled *self,
	const gchar            *id
){
	guint i;

	for (i = 0; i < self->leaving->len; i++)
		if (g_strcmp0(lattice_scheduled_message_get_id(((Leaving *)self->leaving->pdata[i])->message), id) == 0)
			return self->leaving->pdata[i];
	return NULL;
}

/*
 * scheduled_now_ms:
 *
 * The time the scheduler goes by, in Unix ms.  The test suite moves it
 * with LATTICE_TEST_CLOCK_OFFSET_MS (a restart "a day later" without
 * waiting a day); it only ever changes when lattice thinks a kept message
 * is due, never what is sent or to whom.
 */
static gint64
scheduled_now_ms(void)
{
	const gchar *offset = g_getenv("LATTICE_TEST_CLOCK_OFFSET_MS");

	return g_get_real_time() / 1000 + (offset != NULL ? g_ascii_strtoll(offset, NULL, 10) : 0);
}

/* ── finding ─────────────────────────────────────────────────────────── */

static LatticeScheduledMessage *
find(
	LatticeBridgeScheduled *self,
	const gchar            *id,
	guint                  *position
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->items));
	guint i;

	for (i = 0; id != NULL && i < n; i++)
	{
		LatticeScheduledMessage *m = g_list_model_get_item(G_LIST_MODEL(self->items), i);

		g_object_unref(m);   /* the store keeps it */
		if (g_strcmp0(lattice_scheduled_message_get_id(m), id) == 0)
		{
			if (position != NULL)
				*position = i;
			return m;
		}
	}
	return NULL;
}

/* An item changed in place: tell the list's readers. */
static void
changed(
	LatticeBridgeScheduled  *self,
	LatticeScheduledMessage *m
){
	guint position;

	if (find(self, lattice_scheduled_message_get_id(m), &position) != NULL)
		g_list_model_items_changed(G_LIST_MODEL(self->items), position, 1, 1);
}

static void
remove_item(
	LatticeBridgeScheduled  *self,
	LatticeScheduledMessage *m
){
	guint position;

	g_hash_table_remove(self->now, lattice_scheduled_message_get_id(m));
	if (find(self, lattice_scheduled_message_get_id(m), &position) != NULL)
		g_list_store_remove(self->items, position);
}

/* earliest first */
static gint
by_time(
	gconstpointer a,
	gconstpointer b,
	gpointer      user_data
){
	gint64 x = lattice_scheduled_message_get_send_at((LatticeScheduledMessage *)a);
	gint64 y = lattice_scheduled_message_get_send_at((LatticeScheduledMessage *)b);

	(void)user_data;
	return x < y ? -1 : x > y;
}

/* ── the store (lattice's I/O thread) ────────────────────────────────── */

typedef struct
{
	MatrixStore *store;
	gchar       *json;   /* to write; NULL to read */
} StoreJob;

static void
store_job_free(
	gpointer data
){
	StoreJob *job = data;

	g_clear_object(&job->store);
	g_free(job->json);
	g_free(job);
}

static void
store_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	StoreJob *job = task_data;
	g_autoptr(MatrixStore) handle = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)cancellable;
	handle = matrix_store_open_thread_handle(job->store, &error);
	if (handle == NULL)
	{
		/* a memory store (tests, the demo): nothing kept across starts */
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	if (job->json != NULL)
	{
		if (!matrix_store_set_value(handle, STORE_KEY, *job->json != '\0' ? job->json : NULL, &error))
			g_warning("could not keep the scheduled messages: %s", error->message);
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	g_task_return_pointer(task, matrix_store_get_value(handle, STORE_KEY, NULL), g_free);
}

static gboolean
on_save_timeout(
	gpointer user_data
){
	LatticeBridgeScheduled *self = user_data;
	g_autoptr(JsonArray) list = json_array_new();
	g_autoptr(JsonNode) root = json_node_new(JSON_NODE_ARRAY);
	g_autoptr(GTask) task = NULL;
	MatrixStore *store = matrix_client_get_store(self->client);
	StoreJob *job;
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->items));
	guint i;

	self->save_id = 0;
	if (store == NULL)
		return G_SOURCE_REMOVE;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeScheduledMessage) m = g_list_model_get_item(G_LIST_MODEL(self->items), i);

		json_array_add_object_element(list, lattice_scheduled_message_to_json_internal(m));
	}
	/* what the server has not let go of yet: lattice asks which ones it
	 * still holds at the next start, and those are listed again */
	for (i = 0; i < self->leaving->len; i++)
	{
		LatticeScheduledMessage *m = ((Leaving *)self->leaving->pdata[i])->message;

		if (lattice_scheduled_message_get_on_server(m))
			json_array_add_object_element(list, lattice_scheduled_message_to_json_internal(m));
	}
	n = json_array_get_length(list);
	json_node_set_array(root, list);
	job = g_new0(StoreJob, 1);
	job->store = g_object_ref(store);
	job->json = n > 0 ? json_to_string(root, FALSE) : g_strdup("");
	task = g_task_new(NULL, NULL, NULL, NULL);
	g_task_set_task_data(task, job, store_job_free);
	lattice_io_run_in_thread(task, store_in_thread);
	return G_SOURCE_REMOVE;
}

/* The list changed: write it soon (coalesced). */
static void
save(
	LatticeBridgeScheduled *self
){
	if (!self->loaded)
		return;   /* never overwrite what was not read yet */
	g_clear_handle_id(&self->save_id, g_source_remove);
	self->save_id = g_timeout_add(SAVE_DELAY_MS, on_save_timeout, self);
}

/* ── sending (here) ──────────────────────────────────────────────────── */

static void arm(LatticeBridgeScheduled *self);
static gboolean on_due(gpointer user_data);

/* An encrypted room that is not ready (encryption starts, its members are
 * loaded): a message for it waits this long and is looked at again. */
#define NOT_READY_MS (1000)

/* The message as the send path takes it. */
static LatticeEventData *
event_data_of(
	LatticeBridgeScheduled  *self,
	LatticeScheduledMessage *m
){
	LatticeEventData *data;

	data = lattice_event_data_new(NULL, lattice_matrix_bridge_own_user_id_internal(self->bridge),
	                              g_get_real_time() / 1000, lattice_scheduled_message_get_kind(m));
	lattice_event_data_set_body(data, lattice_scheduled_message_get_body(m),
	                            lattice_scheduled_message_get_formatted_body(m));
	lattice_event_data_set_mentions(data, lattice_scheduled_message_get_mentions(m));
	lattice_event_data_set_reply(data, lattice_scheduled_message_get_reply_to(m),
	                             lattice_scheduled_message_get_thread_root(m));
	return data;
}

/* Sends a message kept here now; it leaves the list when it is queued. */
static gboolean
send_here(
	LatticeBridgeScheduled  *self,
	LatticeScheduledMessage *m,
	GError                 **error
){
	g_autoptr(LatticeEventData) data = event_data_of(self, m);
	g_autoptr(GError) local = NULL;

	/* in a moment: the timer sends it as soon as the room is ready */
	if (lattice_matrix_bridge_not_ready_internal(self->bridge, lattice_scheduled_message_get_room_id(m)))
	{
		g_hash_table_add(self->now, g_strdup(lattice_scheduled_message_get_id(m)));
		lattice_scheduled_message_set_state_internal(m, LATTICE_SCHEDULED_STATE_SENDING, NULL);
		changed(self, m);
		g_clear_handle_id(&self->timer, g_source_remove);
		self->timer = g_timeout_add(NOT_READY_MS, on_due, self);
		return TRUE;
	}
	g_hash_table_remove(self->now, lattice_scheduled_message_get_id(m));
	if (!lattice_matrix_bridge_send_scheduled_internal(self->bridge, lattice_scheduled_message_get_room_id(m),
	                                                   data, &local))
	{
		lattice_scheduled_message_set_state_internal(m, LATTICE_SCHEDULED_STATE_FAILED, local->message);
		changed(self, m);
		save(self);
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}
	remove_item(self, m);
	save(self);
	return TRUE;
}

/* The timer: every message kept here whose time has come is sent. */
static gboolean
on_due(
	gpointer user_data
){
	LatticeBridgeScheduled *self = user_data;
	gint64 now = scheduled_now_ms();
	g_autoptr(GPtrArray) due = g_ptr_array_new_with_free_func(g_object_unref);
	gboolean starting = FALSE;
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->items));
	guint i;

	self->timer = 0;
	for (i = 0; i < n; i++)
	{
		LatticeScheduledMessage *m = g_list_model_get_item(G_LIST_MODEL(self->items), i);

		if (g_hash_table_contains(self->now, lattice_scheduled_message_get_id(m)) ||
		    (!lattice_scheduled_message_get_on_server(m) &&
		     lattice_scheduled_message_get_state(m) == LATTICE_SCHEDULED_STATE_WAITING &&
		     lattice_scheduled_message_get_send_at(m) <= now))
			g_ptr_array_add(due, m);
		else
			g_object_unref(m);
	}
	for (i = 0; i < due->len; i++)
		if (lattice_matrix_bridge_not_ready_internal(self->bridge,
		                                                   lattice_scheduled_message_get_room_id(due->pdata[i])))
			starting = TRUE;
		else if (!send_here(self, due->pdata[i], NULL))
			g_message("a scheduled message could not be sent: %s",
			          lattice_scheduled_message_get_error(due->pdata[i]));
	if (starting)
	{
		g_clear_handle_id(&self->timer, g_source_remove);
		self->timer = g_timeout_add(NOT_READY_MS, on_due, self);
	}
	else
		arm(self);
	return G_SOURCE_REMOVE;
}

/* (Re)starts the timer for the next message kept here. */
static void
arm(
	LatticeBridgeScheduled *self
){
	gint64 next = G_MAXINT64;
	gint64 now = scheduled_now_ms();
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->items));
	guint i;

	g_clear_handle_id(&self->timer, g_source_remove);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeScheduledMessage) m = g_list_model_get_item(G_LIST_MODEL(self->items), i);

		if (!lattice_scheduled_message_get_on_server(m) &&
		    lattice_scheduled_message_get_state(m) == LATTICE_SCHEDULED_STATE_WAITING)
			next = MIN(next, lattice_scheduled_message_get_send_at(m));
	}
	/* "send now" of a room that was not ready yet: looked at again soon,
	 * whenever it was meant to go, and by whoever set the timer last */
	if (g_hash_table_size(self->now) > 0)
		next = MIN(next, now + NOT_READY_MS);
	if (next == G_MAXINT64)
		return;
	/* at most a minute at a time: a suspended machine wakes up on time */
	self->timer = g_timeout_add((guint)CLAMP(next - now, 0, 60 * 1000), on_due, self);
}

/* ── the server (MSC4140) ────────────────────────────────────────────── */

typedef struct
{
	LatticeBridgeScheduled *self;
	GCancellable           *cancel;   /* cancelled when @self is gone */
	gchar                  *id;
} ServerAsk;

static ServerAsk *
server_ask_new(
	LatticeBridgeScheduled  *self,
	LatticeScheduledMessage *m
){
	ServerAsk *ask = g_new0(ServerAsk, 1);

	ask->self = self;
	ask->cancel = g_object_ref(self->cancel);
	ask->id = g_strdup(lattice_scheduled_message_get_id(m));
	return ask;
}

static void
server_ask_free(
	ServerAsk *ask
){
	g_object_unref(ask->cancel);
	g_free(ask->id);
	g_free(ask);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ServerAsk, server_ask_free)

/*
 * on_server_settled:
 *
 * The server's answer to "cancel" or "send now".  Agreed: the message is
 * gone.  Refused, or no answer: it is still there and will be sent at its
 * time, so it is listed again and the user is told.
 */
static void
on_server_settled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(ServerAsk) ask = user_data;
	g_autoptr(GError) error = NULL;
	LatticeBridgeScheduled *self;
	Leaving *l;
	gboolean cancel;
	gboolean ok;

	ok = matrix_client_update_delayed_event_finish(MATRIX_CLIENT(source), result, &error);
	if (g_cancellable_is_cancelled(ask->cancel))
		return;
	self = ask->self;
	l = find_leaving(self, ask->id);
	if (l == NULL)
		return;
	cancel = l->action == MATRIX_DELAYED_ACTION_CANCEL;
	if (!ok && g_error_matches(error, MATRIX_SERVER_ERROR, MATRIX_SERVER_ERROR_NOT_FOUND))
	{
		/* not there: its time had come */
		if (cancel)
			lattice_matrix_bridge_report_internal(self->bridge, "Could not cancel the scheduled message",
			                                      "it had already been sent");
	}
	else if (!ok)
	{
		g_autofree gchar *why = g_strdup_printf(cancel ? "not cancelled (%s): it will be sent at its time"
		                                               : "not sent now (%s): it will be sent at its time",
		                                        error->message);

		lattice_scheduled_message_set_state_internal(l->message, LATTICE_SCHEDULED_STATE_FAILED, why);
		g_list_store_insert_sorted(self->items, l->message, by_time, NULL);
		lattice_matrix_bridge_report_internal(self->bridge, "The scheduled message", why);
	}
	g_ptr_array_remove(self->leaving, l);
	save(self);
}

/* Asks the server to do what the user wants with a message it holds. */
static void
ask_server(
	LatticeBridgeScheduled *self,
	Leaving                *l
){
	matrix_client_update_delayed_event_async(self->client, lattice_scheduled_message_get_delay_id_internal(l->message),
	                                         l->action, self->cancel, on_server_settled,
	                                         server_ask_new(self, l->message));
}

/* Out of the list, until the server agreed (or was not asked after all). */
static void
leave(
	LatticeBridgeScheduled  *self,
	LatticeScheduledMessage *m,
	MatrixDelayedAction      action
){
	Leaving *l = g_new0(Leaving, 1);

	l->message = g_object_ref(m);
	l->action = action;
	g_ptr_array_add(self->leaving, l);
	remove_item(self, l->message);
	/* no delay id yet: on_server_holds() goes on */
	if (lattice_scheduled_message_get_on_server(l->message))
		ask_server(self, l);
	save(self);
	arm(self);
}

static gboolean
use_server(
	LatticeBridgeScheduled *self
){
	g_autofree gchar *policy = self->config != NULL
	                           ? lattice_config_get_string(self->config, "composer.send_later.server") : NULL;

	return g_strcmp0(policy, "never") != 0 && matrix_client_supports_delayed_events(self->client);
}

static void
on_server_holds(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(ServerAsk) ask = user_data;
	g_autofree gchar *delay_id = NULL;
	g_autoptr(GError) error = NULL;
	LatticeBridgeScheduled *self;
	LatticeScheduledMessage *m;
	Leaving *l;

	delay_id = matrix_client_send_delayed_event_finish(MATRIX_CLIENT(source), result, &error);
	if (g_cancellable_is_cancelled(ask->cancel))
		return;
	self = ask->self;
	g_hash_table_remove(self->handing, ask->id);
	l = find_leaving(self, ask->id);
	if (l != NULL)
	{
		/* cancelled or sent now meanwhile: the server has it all the same */
		if (delay_id != NULL)
		{
			lattice_scheduled_message_set_delay_id_internal(l->message, delay_id);
			ask_server(self, l);
			save(self);
			return;
		}
		/* it never had it */
		if (l->action == MATRIX_DELAYED_ACTION_SEND)
		{
			g_autoptr(GError) refused = NULL;

			g_list_store_insert_sorted(self->items, l->message, by_time, NULL);
			if (!send_here(self, l->message, &refused))
				lattice_matrix_bridge_report_internal(self->bridge, "The scheduled message was not sent",
				                                      refused->message);
		}
		g_ptr_array_remove(self->leaving, l);
		return;
	}
	m = find(self, ask->id, NULL);
	if (m == NULL)
		return;
	if (delay_id == NULL)
	{
		/* the server would not hold it: kept here instead */
		g_message("the server did not take a scheduled message (%s); lattice keeps it", error->message);
		lattice_scheduled_message_set_state_internal(m, LATTICE_SCHEDULED_STATE_WAITING, NULL);
	}
	else
	{
		lattice_scheduled_message_set_delay_id_internal(m, delay_id);
		lattice_scheduled_message_set_state_internal(m, LATTICE_SCHEDULED_STATE_WAITING, NULL);
	}
	changed(self, m);
	save(self);
	arm(self);
}

/* Hands @m to the server; the timer keeps it meanwhile. */
static void
hand_to_server(
	LatticeBridgeScheduled  *self,
	LatticeScheduledMessage *m
){
	g_autoptr(LatticeEventData) data = event_data_of(self, m);
	g_autoptr(JsonObject) content = NULL;
	gint64 delay = lattice_scheduled_message_get_send_at(m) - scheduled_now_ms();

	content = lattice_matrix_bridge_scheduled_content_internal(self->bridge, lattice_scheduled_message_get_room_id(m),
	                                                           data);
	if (content == NULL || delay < 1000 || (guint64)delay > MATRIX_DELAYED_EVENTS_MAX_DELAY_MS)
		return;
	g_hash_table_add(self->handing, g_strdup(lattice_scheduled_message_get_id(m)));
	lattice_scheduled_message_set_state_internal(m, LATTICE_SCHEDULED_STATE_SENDING, NULL);
	changed(self, m);
	matrix_client_send_delayed_event_async(self->client, lattice_scheduled_message_get_room_id(m), "m.room.message",
	                                       content, (guint64)delay, self->cancel, on_server_holds,
	                                       server_ask_new(self, m));
}

/* ── loading ─────────────────────────────────────────────────────────── */

static void
on_held_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeBridgeScheduled *self = user_data;
	g_auto(GStrv) held = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) gone = g_ptr_array_new_with_free_func(g_object_unref);
	guint n;
	guint i;

	held = matrix_client_get_delayed_events_finish(MATRIX_CLIENT(source), result, &error);
	if (held == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_debug("which scheduled messages the server still holds: %s", error->message);
		return;
	}
	/* a delay_id the server no longer holds was sent while we were away */
	n = g_list_model_get_n_items(G_LIST_MODEL(self->items));
	for (i = 0; i < n; i++)
	{
		LatticeScheduledMessage *m = g_list_model_get_item(G_LIST_MODEL(self->items), i);
		const gchar *id = lattice_scheduled_message_get_delay_id_internal(m);

		if (id != NULL && !g_strv_contains((const gchar * const *)held, id))
			g_ptr_array_add(gone, m);
		else
			g_object_unref(m);
	}
	for (i = 0; i < gone->len; i++)
		remove_item(self, gone->pdata[i]);
	if (gone->len > 0)
		save(self);
}

static void
on_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree gchar *json = g_task_propagate_pointer(G_TASK(result), NULL);
	g_autoptr(GCancellable) cancel = user_data;   /* ours, from lattice_bridge_scheduled_new() */
	LatticeBridgeScheduled *self;
	g_autoptr(JsonNode) root = NULL;
	gint64 now = scheduled_now_ms();
	gboolean held_here = FALSE;

	(void)source;
	if (g_cancellable_is_cancelled(cancel))
		return;   /* the scheduler went away */
	self = g_object_get_data(G_OBJECT(cancel), "lattice-scheduled");
	if (self == NULL)
		return;
	self->loaded = TRUE;
	root = (json != NULL && strlen(json) <= JSON_MAX) ? json_from_string(json, NULL) : NULL;
	if (root != NULL && JSON_NODE_HOLDS_ARRAY(root))
	{
		JsonArray *list = json_node_get_array(root);
		guint n = MIN(json_array_get_length(list), LATTICE_SCHEDULED_MAX);
		guint i;

		for (i = 0; i < n; i++)
		{
			JsonNode *node = json_array_get_element(list, i);
			g_autoptr(LatticeScheduledMessage) m = NULL;

			if (!JSON_NODE_HOLDS_OBJECT(node))
				continue;
			m = lattice_scheduled_message_from_json_internal(json_node_get_object(node));
			if (m == NULL || find(self, lattice_scheduled_message_get_id(m), NULL) != NULL)
				continue;
			/* kept here and its time passed while lattice was closed */
			if (!lattice_scheduled_message_get_on_server(m) &&
			    lattice_scheduled_message_get_state(m) == LATTICE_SCHEDULED_STATE_WAITING &&
			    lattice_scheduled_message_get_send_at(m) <= now)
				lattice_scheduled_message_set_state_internal(m, LATTICE_SCHEDULED_STATE_OVERDUE, NULL);
			held_here = held_here || lattice_scheduled_message_get_on_server(m);
			g_list_store_insert_sorted(self->items, m, by_time, NULL);
		}
	}
	if (held_here)
		matrix_client_get_delayed_events_async(self->client, self->cancel, on_held_listed, self);
	arm(self);
}

/* ── public (to the bridge) ──────────────────────────────────────────── */

LatticeBridgeScheduled *
lattice_bridge_scheduled_new(
	LatticeMatrixBridge *bridge,
	MatrixClient        *client,
	LatticeConfig       *config
){
	LatticeBridgeScheduled *self = g_new0(LatticeBridgeScheduled, 1);
	MatrixStore *store = matrix_client_get_store(client);

	self->bridge = bridge;
	self->client = g_object_ref(client);
	self->config = config != NULL ? g_object_ref(config) : NULL;
	self->items = g_list_store_new(LATTICE_TYPE_SCHEDULED_MESSAGE);
	self->cancel = g_cancellable_new();
	self->handing = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->now = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->leaving = g_ptr_array_new_with_free_func(leaving_free);
	/* the load's callback finds us through the cancellable (it outlives us) */
	g_object_set_data(G_OBJECT(self->cancel), "lattice-scheduled", self);
	if (store != NULL)
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, on_loaded, g_object_ref(self->cancel));
		StoreJob *job = g_new0(StoreJob, 1);

		g_task_set_task_data(task, job, store_job_free);
		job->store = g_object_ref(store);
		lattice_io_run_in_thread(task, store_in_thread);
	}
	else
		self->loaded = TRUE;
	return self;
}

/*
 * lattice_bridge_scheduled_flush:
 *
 * A write still waiting out its 200 ms goes to the I/O thread now (the
 * account is stopping or lattice is quitting; lattice_io_flush() then
 * waits for it).  Nothing waiting: nothing happens.
 */
void
lattice_bridge_scheduled_flush(
	LatticeBridgeScheduled *self
){
	if (self == NULL || self->save_id == 0)
		return;
	g_clear_handle_id(&self->save_id, g_source_remove);
	on_save_timeout(self);
}

void
lattice_bridge_scheduled_free(
	LatticeBridgeScheduled *self
){
	if (self == NULL)
		return;
	/* a pending write goes out now: nothing scheduled is lost on quit */
	lattice_bridge_scheduled_flush(self);
	g_clear_handle_id(&self->timer, g_source_remove);
	g_object_set_data(G_OBJECT(self->cancel), "lattice-scheduled", NULL);
	g_cancellable_cancel(self->cancel);
	g_clear_object(&self->cancel);
	g_clear_object(&self->items);
	g_hash_table_unref(self->handing);
	g_hash_table_unref(self->now);
	g_ptr_array_unref(self->leaving);
	g_clear_object(&self->client);
	g_clear_object(&self->config);
	g_free(self);
}

GListModel *
lattice_bridge_scheduled_get_model(
	LatticeBridgeScheduled *self
){
	return G_LIST_MODEL(self->items);
}

/* A prepared message to send at @send_at (unix ms). */
gboolean
lattice_bridge_scheduled_add(
	LatticeBridgeScheduled *self,
	const gchar            *room_id,
	LatticeEventData       *data,
	gint64                  send_at,
	GError                **error
){
	g_autoptr(LatticeScheduledMessage) m = NULL;

	if (g_list_model_get_n_items(G_LIST_MODEL(self->items)) >= LATTICE_SCHEDULED_MAX)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "at most %d messages can wait to be sent",
		            LATTICE_SCHEDULED_MAX);
		return FALSE;
	}
	if (data->kind != LATTICE_TIMELINE_ITEM_KIND_TEXT && data->kind != LATTICE_TIMELINE_ITEM_KIND_EMOTE &&
	    data->kind != LATTICE_TIMELINE_ITEM_KIND_NOTICE)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "only messages can be sent later");
		return FALSE;
	}
	m = lattice_scheduled_message_new_internal(room_id, send_at, data->kind, data->body, data->formatted_body,
	                                           data->reply_to, data->thread_root,
	                                           (const gchar * const *)data->mentions);
	g_list_store_insert_sorted(self->items, m, by_time, NULL);
	if (use_server(self))
		hand_to_server(self, m);
	save(self);
	arm(self);
	return TRUE;
}

/* Sends @id now: here, or by asking the server to. */
gboolean
lattice_bridge_scheduled_send_now(
	LatticeBridgeScheduled *self,
	const gchar            *id,
	GError                **error
){
	LatticeScheduledMessage *m = find(self, id, NULL);
	g_autoptr(LatticeScheduledMessage) keep = NULL;

	if (m == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such scheduled message");
		return FALSE;
	}
	keep = g_object_ref(m);
	if (lattice_scheduled_message_get_on_server(m) ||
	    g_hash_table_contains(self->handing, lattice_scheduled_message_get_id(m)))
	{
		leave(self, m, MATRIX_DELAYED_ACTION_SEND);
		return TRUE;
	}
	return send_here(self, m, error);
}

/* Cancels @id; returns its text (for "edit": back to the composer). */
gchar *
lattice_bridge_scheduled_cancel(
	LatticeBridgeScheduled *self,
	const gchar            *id,
	GError                **error
){
	LatticeScheduledMessage *m = find(self, id, NULL);
	gchar *text;

	if (m == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such scheduled message");
		return NULL;
	}
	text = g_strdup(lattice_scheduled_message_get_body(m));
	if (lattice_scheduled_message_get_on_server(m) ||
	    g_hash_table_contains(self->handing, lattice_scheduled_message_get_id(m)))
	{
		leave(self, m, MATRIX_DELAYED_ACTION_CANCEL);
		return text;
	}
	g_hash_table_remove(self->now, id);
	remove_item(self, m);
	save(self);
	arm(self);
	return text;
}
