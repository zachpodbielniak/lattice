/* lattice-timeline-journal.c - what a timeline model was fed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeTimelineModel keeps rows, not the events they came from: once
 * an edit or a reaction is applied, the event is gone.  The daemon needs
 * the events, because a client builds a model of its own from them.  So a
 * model made in the daemon also keeps a journal: the smallest list of
 * changes that gives an empty model the same rows (a client that connects
 * gets it as a snapshot), and one observer that is told of every change as
 * it happens (a connected client gets it live).
 *
 * Outside the daemon there is no journal and a model costs nothing more.
 */

#include "lattice.h"
#include "model/lattice-timeline-journal-private.h"

/* an echo's state, kept apart from the event */
typedef struct
{
	LatticeSendState  state;
	gchar            *reason;
	LatticeHeldState  held;
} EchoState;

struct _LatticeTimelineJournal
{
	GPtrArray               *events;     /* LatticeEventData, timeline order, relations too */
	GHashTable              *by_id;      /* event id -> its entry in events (borrowed) */
	GHashTable              *echoes;     /* txn id -> entry without an event id (borrowed) */
	GHashTable              *states;     /* txn id -> EchoState */
	GHashTable              *receipts;   /* user id -> event id */
	GHashTable              *threads;    /* root id -> LatticeThread */
	GHashTable              *polls;      /* event id -> LatticePoll */
	GHashTable              *games;      /* start event id -> LatticeGame */
	GHashTable              *previews;   /* event id -> LatticeUrlPreview */
	gchar                   *fully_read;
	LatticeTimelineObserver  observer;
	gpointer                 user_data;
};

static gboolean journals_enabled = FALSE;

void
lattice_timeline_journal_set_enabled(
	gboolean enabled
){
	journals_enabled = enabled;
}

gboolean
lattice_timeline_journal_get_enabled(void)
{
	return journals_enabled;
}

static void
echo_state_free(
	gpointer data
){
	EchoState *state = data;

	g_free(state->reason);
	g_free(state);
}

LatticeTimelineJournal *
lattice_timeline_journal_new(void)
{
	LatticeTimelineJournal *self = g_new0(LatticeTimelineJournal, 1);

	self->events = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_event_data_free);
	/* the keys are the entries' own strings: an entry leaves the tables
	 * before it is freed (drop_entry()) */
	self->by_id = g_hash_table_new(g_str_hash, g_str_equal);
	self->echoes = g_hash_table_new(g_str_hash, g_str_equal);
	self->states = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, echo_state_free);
	self->receipts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->threads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->games = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->polls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->previews = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	return self;
}

void
lattice_timeline_journal_free(
	LatticeTimelineJournal *self
){
	if (self == NULL)
		return;
	g_hash_table_unref(self->by_id);
	g_hash_table_unref(self->echoes);
	g_hash_table_unref(self->states);
	g_hash_table_unref(self->receipts);
	g_hash_table_unref(self->threads);
	g_hash_table_unref(self->polls);
	g_hash_table_unref(self->games);
	g_hash_table_unref(self->previews);
	g_ptr_array_unref(self->events);
	g_free(self->fully_read);
	g_free(self);
}

void
lattice_timeline_journal_set_observer(
	LatticeTimelineJournal  *self,
	LatticeTimelineObserver  observer,
	gpointer                 user_data
){
	self->observer = observer;
	self->user_data = user_data;
}

/* Takes @entry out of the lookup tables. */
static void
forget_entry(
	LatticeTimelineJournal *self,
	LatticeEventData       *entry
){
	if (entry->event_id != NULL && g_hash_table_lookup(self->by_id, entry->event_id) == entry)
		g_hash_table_remove(self->by_id, entry->event_id);
	if (entry->txn_id != NULL && g_hash_table_lookup(self->echoes, entry->txn_id) == entry)
		g_hash_table_remove(self->echoes, entry->txn_id);
}

static void
drop_entry(
	LatticeTimelineJournal *self,
	LatticeEventData       *entry
){
	guint position;

	if (entry == NULL)
		return;
	forget_entry(self, entry);
	if (g_ptr_array_find(self->events, entry, &position))
		g_ptr_array_remove_index(self->events, position);
}

static void
index_entry(
	LatticeTimelineJournal *self,
	LatticeEventData       *entry
){
	if (entry->event_id != NULL)
		g_hash_table_replace(self->by_id, entry->event_id, entry);
	else if (entry->txn_id != NULL)
		g_hash_table_replace(self->echoes, entry->txn_id, entry);
}

/* A new version of @old, in its place. */
static void
swap_entry(
	LatticeTimelineJournal *self,
	LatticeEventData       *old,
	const LatticeEventData *data
){
	LatticeEventData *entry;
	guint position;

	if (!g_ptr_array_find(self->events, old, &position))
		return;
	forget_entry(self, old);
	entry = lattice_event_data_copy(data);
	lattice_event_data_free(old);
	self->events->pdata[position] = entry;
	index_entry(self, entry);
}

/* An event at either end, or in the place of its older version or echo. */
static void
add_entry(
	LatticeTimelineJournal *self,
	const LatticeEventData *data,
	gboolean                at_start
){
	LatticeEventData *seen;
	LatticeEventData *echo;
	LatticeEventData *entry;

	seen = data->event_id != NULL ? g_hash_table_lookup(self->by_id, data->event_id) : NULL;
	echo = !at_start && data->txn_id != NULL ? g_hash_table_lookup(self->echoes, data->txn_id) : NULL;
	if (echo != NULL && data->event_id != NULL)
		g_hash_table_remove(self->states, data->txn_id);
	if (seen != NULL)
	{
		if (echo != NULL)
			drop_entry(self, echo);
		swap_entry(self, seen, data);
		return;
	}
	if (echo != NULL)
	{
		swap_entry(self, echo, data);
		return;
	}
	entry = lattice_event_data_copy(data);
	if (at_start)
		g_ptr_array_insert(self->events, 0, entry);
	else
		g_ptr_array_add(self->events, entry);
	index_entry(self, entry);
}

static void
add_echo(
	LatticeTimelineJournal *self,
	const LatticeEventData *data
){
	LatticeEventData *entry;

	if (data->txn_id == NULL || g_hash_table_contains(self->echoes, data->txn_id))
		return;
	entry = lattice_event_data_copy(data);
	g_clear_pointer(&entry->event_id, g_free);
	g_ptr_array_add(self->events, entry);
	index_entry(self, entry);
}

static void
set_state(
	LatticeTimelineJournal *self,
	const gchar            *txn_id,
	LatticeSendState        state,
	const gchar            *reason
){
	EchoState *kept;

	if (txn_id == NULL || !g_hash_table_contains(self->echoes, txn_id))
		return;
	kept = g_new0(EchoState, 1);
	kept->state = state;
	kept->reason = g_strdup(reason);
	g_hash_table_replace(self->states, g_strdup(txn_id), kept);
}

static void
clear_events(
	LatticeTimelineJournal *self
){
	g_hash_table_remove_all(self->by_id);
	g_hash_table_remove_all(self->echoes);
	g_hash_table_remove_all(self->states);
	g_hash_table_remove_all(self->receipts);
	g_hash_table_remove_all(self->previews);
	g_ptr_array_set_size(self->events, 0);
}

/*
 * lattice_timeline_journal_record:
 *
 * A mutator of the model ran: keep what a snapshot needs of it and tell
 * the observer.
 */
void
lattice_timeline_journal_record(
	LatticeTimelineJournal      *self,
	const LatticeTimelineChange *change
){
	switch (change->op)
	{
	case LATTICE_TIMELINE_OP_APPEND:
		add_entry(self, change->data, FALSE);
		break;
	case LATTICE_TIMELINE_OP_PREPEND:
		add_entry(self, change->data, TRUE);
		break;
	case LATTICE_TIMELINE_OP_ECHO:
		add_echo(self, change->data);
		break;
	case LATTICE_TIMELINE_OP_SEND_STATE:
		set_state(self, change->id, (LatticeSendState)change->state, NULL);
		break;
	case LATTICE_TIMELINE_OP_SEND_FAILED:
		set_state(self, change->id, LATTICE_SEND_STATE_FAILED, change->text);
		break;
	case LATTICE_TIMELINE_OP_HELD:
	{
		EchoState *state = change->id != NULL ? g_hash_table_lookup(self->states, change->id) : NULL;

		if (state != NULL)
			state->held = (LatticeHeldState)change->state;
		break;
	}
	case LATTICE_TIMELINE_OP_REMOVE_ECHO:
		g_hash_table_remove(self->states, change->id);
		drop_entry(self, g_hash_table_lookup(self->echoes, change->id));
		break;
	case LATTICE_TIMELINE_OP_REPLACE:
	{
		LatticeEventData *seen = change->data->event_id != NULL
			? g_hash_table_lookup(self->by_id, change->data->event_id) : NULL;

		if (seen != NULL)
			swap_entry(self, seen, change->data);
		break;
	}
	case LATTICE_TIMELINE_OP_REMOVE:
		drop_entry(self, g_hash_table_lookup(self->by_id, change->id));
		break;
	case LATTICE_TIMELINE_OP_FULLY_READ:
		g_free(self->fully_read);
		self->fully_read = g_strdup(change->id);
		break;
	case LATTICE_TIMELINE_OP_RECEIPT:
		if (change->id != NULL)
			g_hash_table_replace(self->receipts, g_strdup(change->text), g_strdup(change->id));
		else
			g_hash_table_remove(self->receipts, change->text);
		break;
	case LATTICE_TIMELINE_OP_CLEAR:
		clear_events(self);
		break;
	case LATTICE_TIMELINE_OP_THREAD:
		g_hash_table_replace(self->threads,
		                     g_strdup(lattice_thread_get_root_id(LATTICE_THREAD(change->object))),
		                     g_object_ref(change->object));
		break;
	case LATTICE_TIMELINE_OP_POLL:
		g_hash_table_replace(self->polls, g_strdup(lattice_poll_get_event_id(LATTICE_POLL(change->object))),
		                     g_object_ref(change->object));
		break;
	case LATTICE_TIMELINE_OP_GAME:
		g_hash_table_replace(self->games, g_strdup(lattice_game_get_event_id(LATTICE_GAME(change->object))),
		                     g_object_ref(change->object));
		break;
	case LATTICE_TIMELINE_OP_PREVIEW:
		if (change->object != NULL)
			g_hash_table_replace(self->previews, g_strdup(change->id), g_object_ref(change->object));
		else
			g_hash_table_remove(self->previews, change->id);
		break;
	default:
		break;
	}
	if (self->observer != NULL)
		self->observer(change, self->user_data);
}

/* Tells @observer of every object of @table, as changes of kind @op. */
static void
replay_objects(
	GHashTable              *table,
	LatticeTimelineOp        op,
	LatticeTimelineObserver  observer,
	gpointer                 user_data
){
	GHashTableIter it;
	gpointer key;
	gpointer value;

	g_hash_table_iter_init(&it, table);
	while (g_hash_table_iter_next(&it, &key, &value))
	{
		LatticeTimelineChange change = { 0 };

		change.op = op;
		change.id = key;
		change.object = value;
		observer(&change, user_data);
	}
}

/*
 * lattice_timeline_journal_replay:
 *
 * The changes that give an empty model the rows of this one: threads and
 * polls first (rows take theirs up as they arrive), then the events, then
 * what hangs on them.
 */
void
lattice_timeline_journal_replay(
	LatticeTimelineJournal  *self,
	LatticeTimelineObserver  observer,
	gpointer                 user_data
){
	GHashTableIter it;
	gpointer key;
	gpointer value;
	guint i;

	replay_objects(self->threads, LATTICE_TIMELINE_OP_THREAD, observer, user_data);
	replay_objects(self->polls, LATTICE_TIMELINE_OP_POLL, observer, user_data);
	g_hash_table_iter_init(&it, self->games);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		LatticeTimelineChange change = { 0 };

		change.op = LATTICE_TIMELINE_OP_GAME;
		change.object = value;
		change.text = "";
		observer(&change, user_data);
	}
	for (i = 0; i < self->events->len; i++)
	{
		LatticeTimelineChange change = { 0 };
		EchoState *state;

		change.data = self->events->pdata[i];
		change.op = change.data->event_id == NULL && change.data->txn_id != NULL &&
		            change.data->relation == LATTICE_EVENT_RELATION_NONE
			? LATTICE_TIMELINE_OP_ECHO : LATTICE_TIMELINE_OP_APPEND;
		observer(&change, user_data);
		state = change.op == LATTICE_TIMELINE_OP_ECHO
			? g_hash_table_lookup(self->states, change.data->txn_id) : NULL;
		if (state != NULL)
		{
			LatticeTimelineChange echo = { 0 };

			echo.op = state->state == LATTICE_SEND_STATE_FAILED ? LATTICE_TIMELINE_OP_SEND_FAILED
			                                                    : LATTICE_TIMELINE_OP_SEND_STATE;
			echo.id = change.data->txn_id;
			echo.text = state->reason;
			echo.state = (gint)state->state;
			observer(&echo, user_data);
			if (state->held != LATTICE_HELD_STATE_NONE)
			{
				echo.op = LATTICE_TIMELINE_OP_HELD;
				echo.text = NULL;
				echo.state = (gint)state->held;
				observer(&echo, user_data);
			}
		}
	}
	replay_objects(self->previews, LATTICE_TIMELINE_OP_PREVIEW, observer, user_data);
	g_hash_table_iter_init(&it, self->receipts);
	while (g_hash_table_iter_next(&it, &key, &value))
	{
		LatticeTimelineChange change = { 0 };

		change.op = LATTICE_TIMELINE_OP_RECEIPT;
		change.text = key;
		change.id = value;
		observer(&change, user_data);
	}
	if (self->fully_read != NULL)
	{
		LatticeTimelineChange change = { 0 };

		change.op = LATTICE_TIMELINE_OP_FULLY_READ;
		change.id = self->fully_read;
		observer(&change, user_data);
	}
}

/*
 * lattice_timeline_model_apply_change_internal:
 *
 * The other end: @change through the model's own mutators, so a model fed
 * by the daemon and one fed by the bridge are the same model.
 */
void
lattice_timeline_model_apply_change_internal(
	LatticeTimelineModel        *self,
	const LatticeTimelineChange *change
){
	switch (change->op)
	{
	case LATTICE_TIMELINE_OP_APPEND:
		lattice_timeline_model_append_event(self, change->data);
		break;
	case LATTICE_TIMELINE_OP_PREPEND:
		lattice_timeline_model_prepend_event(self, change->data);
		break;
	case LATTICE_TIMELINE_OP_ECHO:
		/* refused when this client made the echo itself */
		lattice_timeline_model_add_local_echo(self, change->data);
		break;
	case LATTICE_TIMELINE_OP_SEND_STATE:
		lattice_timeline_model_set_send_state(self, change->id, (LatticeSendState)change->state);
		break;
	case LATTICE_TIMELINE_OP_SEND_FAILED:
		lattice_timeline_model_set_send_failed(self, change->id, change->text);
		break;
	case LATTICE_TIMELINE_OP_HELD:
		lattice_timeline_model_set_held(self, change->id, (LatticeHeldState)change->state);
		break;
	case LATTICE_TIMELINE_OP_REMOVE_ECHO:
		lattice_timeline_model_remove_local_echo(self, change->id);
		break;
	case LATTICE_TIMELINE_OP_REPLACE:
		lattice_timeline_model_replace_event(self, change->data);
		break;
	case LATTICE_TIMELINE_OP_REMOVE:
		lattice_timeline_model_remove_event(self, change->id);
		break;
	case LATTICE_TIMELINE_OP_FULLY_READ:
		lattice_timeline_model_set_fully_read(self, change->id);
		break;
	case LATTICE_TIMELINE_OP_RECEIPT:
		lattice_timeline_model_set_receipt(self, change->text, change->id);
		break;
	case LATTICE_TIMELINE_OP_CLEAR:
		lattice_timeline_model_clear(self);
		break;
	case LATTICE_TIMELINE_OP_THREAD:
		lattice_timeline_model_set_thread(self, LATTICE_THREAD(change->object));
		break;
	case LATTICE_TIMELINE_OP_POLL:
		lattice_timeline_model_set_poll(self, LATTICE_POLL(change->object));
		break;
	case LATTICE_TIMELINE_OP_GAME:
		lattice_timeline_model_set_game(self, LATTICE_GAME(change->object));
		break;
	case LATTICE_TIMELINE_OP_PREVIEW:
		lattice_timeline_model_set_url_preview(self, change->id, (LatticeUrlPreview *)change->object);
		break;
	default:
		break;
	}
}
