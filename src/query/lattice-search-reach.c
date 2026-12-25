/* lattice-search-reach.c - how far back a chat can be searched, and further
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Search reads an index of the messages this computer has had.  A chat is
 * usually longer than that, and a search that does not say so reads as
 * "it was never said".  LatticeSearchReach answers, for one room: back to
 * which day was everything searched, is there more on the homeserver,
 * how many messages could not be read; and it fetches older messages
 * while the search stays open.
 *
 * How far back.  The date is the far end of the unbroken run of messages
 * that ends with the newest one, never just the oldest message in the
 * index: after time offline the homeserver skips messages (a limited
 * sync), so older messages can be here with a hole after them.  The run
 * is put together from three places:
 *
 *   1. the room's loaded timeline (unbroken, but for the rare case
 *      lattice_matrix_bridge_get_timeline_holed() tells);
 *   2. the stored events.  matrix-glib marks every hole in them (the gap
 *      markers of its rooms-timeline documentation), so they fall into
 *      segments, the newest first;
 *   3. what was fetched past a hole earlier.  matrix-glib indexes those
 *      messages but does not store them, so this file keeps a short record
 *      per gap marker in the account's encrypted store (event ids and
 *      times, nothing else): fetched back to here, or all the way across
 *      to the next segment.
 *
 * A record is believed only while one of the messages it stands for is
 * still in the index, so anything that empties the index (a switch turned
 * off, reindex-room, leaving the room) makes the claim shorter, never
 * wrong.  The same test covers the loaded timeline: its messages are put
 * back in the index when they are missing from it.
 *
 * Fetching.  One page of LATTICE_REACH_PAGE events after the other
 * through the bridge's back-pagination (the same one scrolling up uses,
 * so the two never collide), LATTICE_REACH_PAGE_DELAY_MS apart once the
 * homeserver is asked: it never sees a burst.  ::fetched after each page
 * lets the search run again.  It ends at the start of the chat, when
 * stopped, on an error, or pauses after LATTICE_SEARCH_REACH_MAX_MESSAGES.
 * Nothing is fetched before lattice_search_reach_fetch(), which is only
 * ever the user's choice.
 *
 * Threads: the stored events are read and the records read and written on
 * lattice's I/O thread with a store handle of its own; the index answers
 * on matrix-glib's index thread.  The main loop only looks at what is
 * loaded.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-matrix-bridge-private.h"
#include "util/lattice-io.h"

#include <string.h>

/* Events per page, the most matrix-glib asks for at once. */
#define LATTICE_REACH_PAGE           (100)
/* The pause before each page asked of the homeserver, as matrix-glib's
 * own backfill keeps it. */
#define LATTICE_REACH_PAGE_DELAY_MS  (500)
/* How soon to try again while scrolling up loads a page itself. */
#define LATTICE_REACH_BUSY_MS        (200)
/* Give up when that other page never ends. */
#define LATTICE_REACH_BUSY_MAX       (600)
/* Stored events read at once, and the most read in all. */
#define LATTICE_REACH_CHUNK          (1000)
#define LATTICE_REACH_MAX_STORED     (200000)
/* The first look for keys that arrived late, and the longest wait. */
#define LATTICE_REACH_SETTLE_MS      (1500)
#define LATTICE_REACH_SETTLE_MAX_MS  (60000)
/* Records kept per room: one per hole that was fetched across. */
#define LATTICE_REACH_MAX_RECORDS    (32)
/* How many of the oldest events decide the date (their median). */
#define LATTICE_REACH_DATE_EVENTS    (5)

#define LATTICE_REACH_KEY            "lattice.search.reach."
/* matrix-glib's gap marker, as its stored timeline (matrix_store_get_timeline())
 * holds it: documented in matrix-glib's docs/rooms-timeline/index.org, but the
 * define itself is private there (MATRIX_GAP_MARKER_TYPE), so it is copied.
 * A change of matrix-glib's storage format must be checked here on every
 * submodule bump; a public extent API in matrix-glib would remove this. */
#define LATTICE_REACH_GAP_TYPE       "org.matrix-glib.timeline_gap"

/* An unbroken run of stored events. */
typedef struct
{
	gchar    *oldest;      /* event id, NULL: empty */
	gint64    oldest_ts;   /* ms: see ReachDate */
	gboolean  has_create;  /* it begins with the room's creation */
	gchar    *gap;         /* the marker of the hole before it, or NULL */
	guint     count;
} Segment;

/* What was fetched past one hole. */
typedef struct
{
	gchar    *gap;         /* the hole's marker */
	gboolean  joined;      /* fetched all the way to the next segment */
	gchar    *id;          /* else: back to this event ... */
	gint64    ts;          /* ... and this time (ms) */
	gboolean  start;       /* that is the chat's first event */
	gboolean  end;         /* the homeserver had nothing older */
	guint     unreadable;  /* of what was fetched */
	gchar    *witness;     /* one of its messages, or NULL: it has none */
	gint64    witness_ts;
} Record;

struct _LatticeSearchReach
{
	GObject                  parent_instance;

	LatticeApp              *app;
	gchar                   *room_id;
	LatticeAccount          *account;     /* NULL: the demo, or no such room */
	MatrixTimeline          *timeline;
	gulong                   changed_id;

	/* the answer */
	LatticeSearchReachState  state;
	gint64                   oldest;       /* ms, 0: unknown */
	guint                    unreadable;
	gboolean                 unreadable_exact;

	/* the stored part */
	GPtrArray               *segments;     /* Segment*, newest first; NULL: not read yet */
	GHashTable              *stored;       /* event id -> segment index + 1 */
	GPtrArray               *records;      /* Record* */
	gboolean                 has_token;    /* the stored events do not begin the chat */
	guint                    probe;        /* the current read; older ones are dropped */
	gboolean                 probing;      /* it has not answered yet */
	guint                    checks;       /* index lookups it still waits for */
	gboolean                 records_dirty; /* a record was dropped: save the rest */

	/* fetching */
	gboolean                 fetching;
	gboolean                 in_flight;
	gboolean                 from_store;   /* the page in flight is read from the store */
	gboolean                 paused;       /* at LATTICE_SEARCH_REACH_MAX_MESSAGES */
	guint                    fetched;      /* from the homeserver, in this run */
	guint                    loaded;       /* all, in this run */
	guint                    before_page;  /* items loaded before the page */
	guint                    store_pages;  /* pages that may still come from the store */
	guint                    busy;
	gint64                   last_page;    /* monotonic µs: the last answer of the homeserver */
	GCancellable            *cancel;
	guint                    timer_id;
	guint                    settle_id;
	guint                    settle_ms;
	gchar                   *error;

	/* a client of the daemon, which does all of the above */
	gchar                   *id;           /* what both sides call it, or NULL */
	gboolean                 remote_can_fetch;
	gboolean                 remote_holed;
	gboolean                 remote_indexing;
};

G_DEFINE_FINAL_TYPE(LatticeSearchReach, lattice_search_reach, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	SIGNAL_FETCHED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void schedule_page(LatticeSearchReach *self, guint delay_ms);
static void remote_tell(LatticeSearchReach *self, const gchar *method);

GType
lattice_search_reach_state_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_SEARCH_REACH_UNKNOWN, "LATTICE_SEARCH_REACH_UNKNOWN", "unknown" },
		{ LATTICE_SEARCH_REACH_PARTIAL, "LATTICE_SEARCH_REACH_PARTIAL", "partial" },
		{ LATTICE_SEARCH_REACH_START, "LATTICE_SEARCH_REACH_START", "start" },
		{ LATTICE_SEARCH_REACH_END, "LATTICE_SEARCH_REACH_END", "end" },
		{ LATTICE_SEARCH_REACH_OFF, "LATTICE_SEARCH_REACH_OFF", "off" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeSearchReachState"), values));
	return type_id;
}

/* ── small parts ─────────────────────────────────────────────────────── */

static void
segment_free(
	gpointer data
){
	Segment *segment = data;

	g_free(segment->oldest);
	g_free(segment->gap);
	g_free(segment);
}

static void
record_free(
	gpointer data
){
	Record *record = data;

	if (record == NULL)
		return;
	g_free(record->gap);
	g_free(record->id);
	g_free(record->witness);
	g_free(record);
}

/*
 * ReachDate:
 * The time of the oldest events seen so far.  A timestamp is whatever
 * its sender's server wrote, so one absurd value must not become "searched
 * back to 1970": the median of the oldest few decides.
 */
typedef struct
{
	gint64 ts[LATTICE_REACH_DATE_EVENTS];
	guint  n;      /* in the ring so far */
	guint  next;
} ReachDate;

/* Takes the next older event's time. */
static void
reach_date_add(
	ReachDate *date,
	gint64     ts
){
	if (ts <= 0)
		return;
	date->ts[date->next] = ts;
	date->next = (date->next + 1) % LATTICE_REACH_DATE_EVENTS;
	date->n = MIN(date->n + 1, LATTICE_REACH_DATE_EVENTS);
}

/* The median, the older of the two in the middle; 0 with none. */
static gint64
reach_date_get(
	const ReachDate *date
){
	gint64 sorted[LATTICE_REACH_DATE_EVENTS];
	guint i;
	guint j;

	if (date->n == 0)
		return 0;
	for (i = 0; i < date->n; i++)
	{
		gint64 ts = date->ts[i];

		for (j = i; j > 0 && sorted[j - 1] > ts; j--)
			sorted[j] = sorted[j - 1];
		sorted[j] = ts;
	}
	return sorted[(date->n - 1) / 2];
}

static Record *
find_record(
	LatticeSearchReach *self,
	const gchar        *gap
){
	guint i;

	for (i = 0; self->records != NULL && i < self->records->len; i++)
	{
		Record *record = g_ptr_array_index(self->records, i);

		if (strcmp(record->gap, gap) == 0)
			return record;
	}
	return NULL;
}

/* The plaintext of @event, or NULL when it could not be decrypted. */
static MatrixEvent *
readable(
	MatrixEvent *event
){
	if (MATRIX_IS_ENCRYPTED_EVENT(event))
		return matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(event));
	return event;
}

/* Whether the index has a row for @event (if it is kept at all). */
static gboolean
indexable(
	MatrixEvent *event
){
	g_autoptr(MatrixIndexedEvent) row = NULL;

	if (readable(event) == NULL || matrix_event_is_redacted(event))
		return FALSE;
	row = matrix_indexed_event_new_from_event(event);
	return row != NULL;
}

static MatrixClient *
get_client(
	LatticeSearchReach *self
){
	return self->account != NULL ? lattice_account_get_client_internal(self->account) : NULL;
}

/* Whether the loaded timeline has an unmarked hole: it proves nothing then. */
static gboolean
is_holed(
	LatticeSearchReach *self
){
	LatticeMatrixBridge *bridge;

	if (self->id != NULL)
		return self->remote_holed;
	bridge = self->account != NULL ? lattice_account_get_bridge_internal(self->account) : NULL;
	return bridge != NULL && lattice_matrix_bridge_get_timeline_holed(bridge, self->room_id);
}

/* ── the records: reading and writing ────────────────────────────────── */

static Record *
record_from_json(
	JsonObject *object
){
	Record *record;
	const gchar *gap;
	const gchar *id;
	const gchar *witness;

	gap = json_object_get_string_member_with_default(object, "gap", NULL);
	if (gap == NULL)
		return NULL;
	id = json_object_get_string_member_with_default(object, "id", NULL);
	witness = json_object_get_string_member_with_default(object, "witness", NULL);
	record = g_new0(Record, 1);
	record->gap = g_strdup(gap);
	record->joined = json_object_get_boolean_member_with_default(object, "joined", FALSE);
	record->id = g_strdup(id);
	record->ts = json_object_get_int_member_with_default(object, "ts", 0);
	record->start = json_object_get_boolean_member_with_default(object, "start", FALSE);
	record->end = json_object_get_boolean_member_with_default(object, "end", FALSE);
	record->unreadable = (guint)CLAMP(json_object_get_int_member_with_default(object, "unreadable", 0), 0,
	                                  G_MAXINT32);
	record->witness = g_strdup(witness);
	record->witness_ts = json_object_get_int_member_with_default(object, "witness_ts", 0);
	if (!record->joined && (record->id == NULL || record->ts <= 0))
	{
		record_free(record);
		return NULL;
	}
	return record;
}

/* The records of @json (NULL or malformed: none). */
static GPtrArray *
records_from_json(
	const gchar *json
){
	GPtrArray *records = g_ptr_array_new_with_free_func(record_free);
	g_autoptr(JsonNode) root = NULL;
	JsonArray *array;
	guint i;

	root = json != NULL ? json_from_string(json, NULL) : NULL;
	if (root == NULL || !JSON_NODE_HOLDS_ARRAY(root))
		return records;
	array = json_node_get_array(root);
	for (i = 0; i < json_array_get_length(array) && records->len < LATTICE_REACH_MAX_RECORDS; i++)
	{
		JsonNode *item = json_array_get_element(array, i);
		Record *record = JSON_NODE_HOLDS_OBJECT(item) ? record_from_json(json_node_get_object(item)) : NULL;

		if (record != NULL)
			g_ptr_array_add(records, record);
	}
	return records;
}

static gchar *
records_to_json(
	GPtrArray *records
){
	g_autoptr(JsonArray) array = json_array_new();
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_ARRAY);
	guint i;

	for (i = 0; i < records->len; i++)
	{
		Record *record = g_ptr_array_index(records, i);
		JsonObject *object = json_object_new();

		json_object_set_string_member(object, "gap", record->gap);
		json_object_set_boolean_member(object, "joined", record->joined);
		if (record->id != NULL)
		{
			json_object_set_string_member(object, "id", record->id);
			json_object_set_int_member(object, "ts", record->ts);
		}
		json_object_set_boolean_member(object, "start", record->start);
		json_object_set_boolean_member(object, "end", record->end);
		json_object_set_int_member(object, "unreadable", record->unreadable);
		if (record->witness != NULL)
		{
			json_object_set_string_member(object, "witness", record->witness);
			json_object_set_int_member(object, "witness_ts", record->witness_ts);
		}
		json_array_add_object_element(array, object);
	}
	json_node_set_array(node, array);
	return json_to_string(node, FALSE);
}

/* ── the stored events, on the I/O thread ────────────────────────────── */

typedef struct
{
	LatticeSearchReach *self;       /* ref (main loop only) */
	guint               probe;
	MatrixStore        *store;
	gchar              *room_id;
	gchar              *write;      /* records to write; NULL: read everything */

	/* what was read */
	GPtrArray          *segments;
	GHashTable         *stored;
	gchar              *records;
	gboolean            has_token;
} ReachJob;

static void
reach_job_free(
	gpointer data
){
	ReachJob *job = data;

	g_clear_object(&job->self);
	g_clear_object(&job->store);
	g_free(job->room_id);
	g_free(job->write);
	g_clear_pointer(&job->segments, g_ptr_array_unref);
	g_clear_pointer(&job->stored, g_hash_table_unref);
	g_free(job->records);
	g_free(job);
}

/* Reads the stored events, newest first, into segments. */
static void
read_segments(
	ReachJob    *job,
	MatrixStore *handle
){
	g_autoptr(JsonParser) parser = json_parser_new();
	Segment *segment = g_new0(Segment, 1);
	ReachDate date = { { 0 }, 0, 0 };
	gint64 before = G_MAXINT64;
	guint total = 0;

	for (;;)
	{
		g_autoptr(GError) error = NULL;
		g_auto(GStrv) rows = NULL;
		gint64 oldest = 0;
		guint n;
		guint i;

		rows = matrix_store_get_timeline(handle, job->room_id, before, LATTICE_REACH_CHUNK, &oldest, &error);
		if (rows == NULL)
		{
			g_debug("Search reach: the stored events could not be read: %s", error->message);
			break;
		}
		n = g_strv_length(rows);
		for (i = n; i > 0; i--)
		{
			JsonNode *root;
			JsonObject *event;
			const gchar *id;
			const gchar *type;

			if (!json_parser_load_from_data(parser, rows[i - 1], -1, NULL))
				continue;
			root = json_parser_get_root(parser);
			if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
				continue;
			event = json_node_get_object(root);
			id = json_object_get_string_member_with_default(event, "event_id", NULL);
			type = json_object_get_string_member_with_default(event, "type", NULL);
			if (id == NULL || type == NULL)
				continue;
			if (strcmp(type, LATTICE_REACH_GAP_TYPE) == 0)
			{
				/* two holes with nothing between them are one */
				if (segment->count == 0 && job->segments->len > 0)
					continue;
				segment->gap = g_strdup(id);
				segment->oldest_ts = reach_date_get(&date);
				g_ptr_array_add(job->segments, segment);
				segment = g_new0(Segment, 1);
				date.n = 0;
				date.next = 0;
				continue;
			}
			g_free(segment->oldest);
			segment->oldest = g_strdup(id);
			segment->has_create = strcmp(type, "m.room.create") == 0;
			segment->count++;
			reach_date_add(&date, json_object_get_int_member_with_default(event, "origin_server_ts", 0));
			g_hash_table_insert(job->stored, g_strdup(id), GUINT_TO_POINTER(job->segments->len + 1));
		}
		total += n;
		before = oldest;
		if (n < LATTICE_REACH_CHUNK)
			break;
		if (total >= LATTICE_REACH_MAX_STORED)
		{
			/* not read to the end: never claim the chat's start */
			segment->has_create = FALSE;
			job->has_token = TRUE;
			break;
		}
	}
	if (segment->count > 0 || job->segments->len == 0)
	{
		segment->oldest_ts = reach_date_get(&date);
		g_ptr_array_add(job->segments, segment);
	}
	else
		segment_free(segment);
}

/* Runs on lattice's I/O thread with a store handle of its own. */
static void
reach_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	ReachJob *job = task_data;
	g_autoptr(MatrixStore) handle = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *token = NULL;

	(void)source;
	(void)cancellable;
	handle = matrix_store_open_thread_handle(job->store, NULL);
	if (handle == NULL)
	{
		/* a memory store: only what is loaded counts */
		g_task_return_boolean(task, TRUE);
		return;
	}
	key = g_strconcat(LATTICE_REACH_KEY, job->room_id, NULL);
	if (job->write != NULL)
	{
		g_autoptr(GError) error = NULL;

		if (!matrix_store_set_value(handle, key, job->write, &error))
			g_debug("Search reach: not kept: %s", error->message);
		g_task_return_boolean(task, TRUE);
		return;
	}
	token = matrix_store_get_pagination_token(handle, job->room_id, NULL);
	job->has_token = token != NULL;
	read_segments(job, handle);
	job->records = matrix_store_get_value(handle, key, NULL);
	g_task_return_boolean(task, TRUE);
}

/* Keeps the records for the next search (ordered on the I/O thread, so a
 * search opened right after reads them). */
static void
save_records(
	LatticeSearchReach *self
){
	MatrixClient *client = get_client(self);
	MatrixStore *store = client != NULL ? matrix_client_get_store(client) : NULL;
	g_autoptr(GTask) task = NULL;
	ReachJob *job;

	if (store == NULL)
		return;
	job = g_new0(ReachJob, 1);
	job->store = g_object_ref(store);
	job->room_id = g_strdup(self->room_id);
	job->write = records_to_json(self->records);
	task = g_task_new(NULL, NULL, NULL, NULL);
	g_task_set_task_data(task, job, reach_job_free);
	lattice_io_run_in_thread(task, reach_in_thread);
}

/* ── what is loaded ──────────────────────────────────────────────────── */

/* A run of loaded events that are not stored: what was fetched past a hole. */
typedef struct
{
	guint        count;
	guint        unreadable;
	const gchar *oldest;     /* event id (the timeline's) */
	const gchar *witness;
	gint64       witness_ts;
} Run;

/* The loaded timeline seen next to the stored segments. */
typedef struct
{
	gint      segment;      /* the oldest segment it reaches, or -1 */
	Run       front;        /* loaded before (older than) that segment's events */
	guint     unreadable;   /* in all of it */
	guint     items;
	gint64    oldest_ts;
	gboolean  has_create;
	gboolean  complete;     /* nothing older exists */
	Run      *between;      /* per segment: the run before it, if joined */
	gboolean *joined;       /* per segment: unbroken to the next older one */
} Loaded;

static void
loaded_clear(
	Loaded *loaded
){
	g_free(loaded->between);
	g_free(loaded->joined);
}

/*
 * scan_loaded:
 *
 * One pass over the loaded events, oldest first, telling stored ones from
 * ones that were only fetched, and counting those that stayed encrypted.
 */
static void
scan_loaded(
	LatticeSearchReach *self,
	Loaded             *out
){
	ReachDate date = { { 0 }, 0, 0 };
	Run run = { 0 };
	gint current = -1;
	guint segments = self->segments != NULL ? self->segments->len : 0;
	guint n;
	guint i;

	memset(out, 0, sizeof *out);
	out->segment = -1;
	out->between = g_new0(Run, MAX(segments, 1));
	out->joined = g_new0(gboolean, MAX(segments, 1));
	out->complete = !matrix_timeline_can_paginate_backwards(self->timeline);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->timeline));
	out->items = n;
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixEvent) event = g_list_model_get_item(G_LIST_MODEL(self->timeline), i);
		const gchar *id = matrix_event_get_event_id(event);
		gint segment;

		if (id == NULL || matrix_event_is_local_echo(event))
			continue;
		if (i < LATTICE_REACH_DATE_EVENTS)
		{
			reach_date_add(&date, matrix_event_get_origin_server_ts(event));
			if (g_strcmp0(matrix_event_get_event_type(event), "m.room.create") == 0)
				out->has_create = TRUE;
		}
		if (readable(event) == NULL && !matrix_event_is_redacted(event))
		{
			out->unreadable++;
			run.unreadable++;
		}
		segment = self->stored != NULL ? GPOINTER_TO_INT(g_hash_table_lookup(self->stored, id)) - 1 : -1;
		if (segment < 0)
		{
			run.count++;
			if (run.oldest == NULL)
				run.oldest = id;
			if (run.witness == NULL && indexable(event))
			{
				run.witness = id;
				run.witness_ts = matrix_event_get_origin_server_ts(event);
			}
			continue;
		}
		if (out->segment < 0)
		{
			/* the first stored event from the old end */
			out->segment = segment;
			out->front = run;
		}
		else if (segment < current)
		{
			gint k;

			/* from one segment into a newer one: no hole between them */
			for (k = segment; k < current; k++)
				out->joined[k] = TRUE;
			out->between[segment] = run;
		}
		current = segment;
		memset(&run, 0, sizeof run);
	}
	if (out->segment < 0)
		out->front = run;
	out->oldest_ts = reach_date_get(&date);
}

/* ── working it out ──────────────────────────────────────────────────── */

/* Puts @record in place of the one for the same hole. */
static void
put_record(
	LatticeSearchReach *self,
	Record             *record
){
	Record *old = find_record(self, record->gap);

	if (old != NULL)
		g_ptr_array_remove(self->records, old);
	while (self->records->len >= LATTICE_REACH_MAX_RECORDS)
		g_ptr_array_remove_index(self->records, 0);
	g_ptr_array_add(self->records, record);
}

/*
 * update_records:
 *
 * Writes down what the loaded timeline proves about the holes in the
 * stored events.  A record that goes further than what is loaded now
 * stays.  Returns whether anything changed.
 */
static gboolean
update_records(
	LatticeSearchReach *self,
	const Loaded       *loaded
){
	gboolean dirty = FALSE;
	gint at = MAX(loaded->segment, 0);
	Segment *segment;
	Record *old;
	Record *record;
	gint i;

	if (self->segments == NULL || is_holed(self))
		return FALSE;
	for (i = 0; i < at; i++)
	{
		segment = g_ptr_array_index(self->segments, i);
		if (!loaded->joined[i] || segment->gap == NULL)
			continue;
		old = find_record(self, segment->gap);
		if (old != NULL && old->joined && old->unreadable == loaded->between[i].unreadable)
			continue;
		record = g_new0(Record, 1);
		record->gap = g_strdup(segment->gap);
		record->joined = TRUE;
		record->unreadable = loaded->between[i].unreadable;
		record->witness = g_strdup(loaded->between[i].witness);
		record->witness_ts = loaded->between[i].witness_ts;
		put_record(self, record);
		dirty = TRUE;
	}
	segment = g_ptr_array_index(self->segments, at);
	if (segment->gap == NULL || (loaded->front.count == 0 && !loaded->complete))
		return dirty;
	old = find_record(self, segment->gap);
	if (old != NULL && !loaded->complete &&
	    (old->joined || matrix_timeline_lookup_event(self->timeline, old->id) == NULL))
		return dirty;
	if (old != NULL && !old->joined && g_strcmp0(old->id, loaded->front.oldest) == 0 &&
	    old->unreadable == loaded->front.unreadable && old->end == loaded->complete)
		return dirty;
	if (loaded->front.oldest == NULL && segment->oldest == NULL)
		return dirty;
	record = g_new0(Record, 1);
	record->gap = g_strdup(segment->gap);
	record->id = g_strdup(loaded->front.oldest != NULL ? loaded->front.oldest : segment->oldest);
	record->ts = MAX(loaded->oldest_ts, 1);
	record->start = loaded->complete && loaded->has_create;
	record->end = loaded->complete;
	record->unreadable = loaded->front.unreadable;
	record->witness = g_strdup(loaded->front.witness);
	record->witness_ts = loaded->front.witness_ts;
	put_record(self, record);
	return TRUE;
}

/*
 * follow_stored:
 *
 * From the stored segment @at, as far as it goes unbroken: across every
 * hole a record says was fetched.
 */
static void
follow_stored(
	LatticeSearchReach *self,
	guint               at
){
	for (; at < self->segments->len; at++)
	{
		Segment *segment = g_ptr_array_index(self->segments, at);
		Record *record;

		if (segment->oldest_ts > 0)
			self->oldest = segment->oldest_ts;
		self->state = LATTICE_SEARCH_REACH_PARTIAL;
		if (segment->gap == NULL)
		{
			if (segment->has_create && !self->has_token)
				self->state = LATTICE_SEARCH_REACH_START;
			return;
		}
		record = find_record(self, segment->gap);
		if (record == NULL)
			return;
		self->unreadable += record->unreadable;
		if (!record->joined)
		{
			self->oldest = record->ts;
			if (record->end)
				self->state = record->start ? LATTICE_SEARCH_REACH_START : LATTICE_SEARCH_REACH_END;
			return;
		}
	}
}

/*
 * compute:
 *
 * The answer, from what is loaded, stored and recorded (see the top of
 * this file); keeps the records up to date on the way.
 */
static void
compute(
	LatticeSearchReach *self
){
	Loaded loaded;
	Segment *segment;
	Record *record;
	guint at;

	if (self->timeline == NULL || self->segments == NULL || self->probing)
		return;
	scan_loaded(self, &loaded);
	if (update_records(self, &loaded))
		save_records(self);
	self->unreadable = loaded.unreadable;
	self->unreadable_exact = TRUE;
	at = (guint)MAX(loaded.segment, 0);
	segment = g_ptr_array_index(self->segments, at);
	if (is_holed(self))
	{
		/* only the newest stored run is certain */
		self->state = LATTICE_SEARCH_REACH_PARTIAL;
		self->oldest = ((Segment *)g_ptr_array_index(self->segments, 0))->oldest_ts;
		self->unreadable_exact = FALSE;
	}
	else if (loaded.complete)
	{
		/* everything there is, is loaded */
		self->oldest = loaded.oldest_ts;
		self->state = loaded.has_create ? LATTICE_SEARCH_REACH_START : LATTICE_SEARCH_REACH_END;
	}
	else if (loaded.front.count > 0 || segment->count == 0)
	{
		/* loaded past the stored events; an earlier search may have
		 * gone further still */
		self->oldest = loaded.oldest_ts;
		self->state = LATTICE_SEARCH_REACH_PARTIAL;
		record = segment->gap != NULL ? find_record(self, segment->gap) : NULL;
		if (record != NULL && (record->joined ||
		                       matrix_timeline_lookup_event(self->timeline, record->id) == NULL))
		{
			self->unreadable -= MIN(self->unreadable, loaded.front.unreadable);
			self->unreadable_exact = FALSE;
			follow_stored(self, at);
		}
	}
	else
	{
		self->unreadable_exact = FALSE;
		follow_stored(self, at);
	}
	loaded_clear(&loaded);
}

static void
emit_changed(
	LatticeSearchReach *self
){
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* ── checking the index ──────────────────────────────────────────────── */

/* Whether one message still is in the index. */
typedef struct
{
	LatticeSearchReach *self;   /* ref */
	guint               probe;
	gchar              *id;
	gchar              *gap;    /* the record it vouches for; NULL: the loaded events */
} WitnessJob;

/* One lookup less to wait for; the answer after the last. */
static void
witness_done(
	LatticeSearchReach *self
){
	if (--self->checks > 0)
		return;
	self->probing = FALSE;
	/* a record the index no longer vouches for leaves the store too */
	if (self->records_dirty)
	{
		self->records_dirty = FALSE;
		save_records(self);
	}
	compute(self);
	emit_changed(self);
}

static void
on_witness(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	WitnessJob *job = user_data;
	LatticeSearchReach *self = job->self;
	g_autoptr(GPtrArray) rows = NULL;
	gboolean found = FALSE;
	guint i;

	rows = matrix_client_query_events_finish(MATRIX_CLIENT(source), result, NULL);
	for (i = 0; rows != NULL && i < rows->len && !found; i++)
		found = g_strcmp0(matrix_indexed_event_get_event_id(g_ptr_array_index(rows, i)), job->id) == 0;
	if (job->probe == self->probe)
	{
		if (!found && job->gap != NULL)
		{
			/* the index was emptied since: what it stood for is gone */
			Record *record = find_record(self, job->gap);

			if (record != NULL)
			{
				g_ptr_array_remove(self->records, record);
				self->records_dirty = TRUE;
			}
		}
		else if (!found && self->account != NULL)
			lattice_account_index_loaded_internal(self->account, self->room_id);
		witness_done(self);
	}
	g_free(job->id);
	g_free(job->gap);
	g_object_unref(job->self);
	g_free(job);
}

static void
check_witness(
	LatticeSearchReach *self,
	MatrixClient       *client,
	const gchar        *id,
	gint64              ts,
	const gchar        *gap
){
	g_autoptr(MatrixEventQuery) query = matrix_event_query_new();
	WitnessJob *job = g_new0(WitnessJob, 1);

	job->self = g_object_ref(self);
	job->probe = self->probe;
	job->id = g_strdup(id);
	job->gap = g_strdup(gap);
	matrix_event_query_add_room(query, self->room_id);
	matrix_event_query_set_since(query, ts);
	matrix_event_query_set_until(query, ts + 1);
	self->checks++;
	matrix_client_query_events_async(client, query, NULL, on_witness, job);
}

/*
 * on_probed:
 *
 * The stored events were read.  Each record, and the loaded events that
 * are not stored, must still be in the index; then the answer is worked
 * out.
 */
static void
on_probed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ReachJob *job = g_task_get_task_data(G_TASK(result));
	LatticeSearchReach *self = job->self;
	MatrixClient *client = get_client(self);
	g_autoptr(GPtrArray) records = NULL;
	Loaded loaded;
	guint i;

	(void)source;
	(void)user_data;
	if (job->probe != self->probe)
		return;
	if (client == NULL)
	{
		/* signed out while reading: no answer will come, so say what is
		 * known (only what is loaded) rather than wait for ever */
		self->probing = FALSE;
		self->state = LATTICE_SEARCH_REACH_PARTIAL;
		emit_changed(self);
		return;
	}
	g_clear_pointer(&self->segments, g_ptr_array_unref);
	g_clear_pointer(&self->stored, g_hash_table_unref);
	g_clear_pointer(&self->records, g_ptr_array_unref);
	self->segments = g_steal_pointer(&job->segments);
	self->stored = g_steal_pointer(&job->stored);
	self->has_token = job->has_token;
	self->records = records_from_json(job->records);
	if (self->segments->len == 0)
		g_ptr_array_add(self->segments, g_new0(Segment, 1));

	/* one check more than needed, so the answer comes once at the end */
	self->checks = 1;
	records = g_ptr_array_ref(self->records);
	for (i = 0; i < records->len; i++)
	{
		Record *record = g_ptr_array_index(records, i);

		if (record->witness != NULL)
			check_witness(self, client, record->witness, record->witness_ts, record->gap);
	}
	scan_loaded(self, &loaded);
	if (loaded.front.witness != NULL)
		check_witness(self, client, loaded.front.witness, loaded.front.witness_ts, NULL);
	loaded_clear(&loaded);
	witness_done(self);
}

static void
on_store_flushed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	g_autoptr(GError) error = NULL;

	if (!matrix_store_flush_finish(MATRIX_STORE(source), result, &error))
		g_debug("Search reach: %s", error->message);
	lattice_io_run_in_thread(task, reach_in_thread);
}

/* Asks for the store's word that everything is written, once whatever
 * started the probe has returned (probe_start()). */
static gboolean
on_probe_idle(
	gpointer user_data
){
	GTask *task = user_data;
	ReachJob *job = g_task_get_task_data(task);

	matrix_store_flush_async(job->store, NULL, on_store_flushed, g_object_ref(task));
	return G_SOURCE_REMOVE;
}

/*
 * probe_start:
 *
 * Reads the room's stored events and records off the main loop, once the
 * store has written what the sync queued (a hole just found must be in
 * what is read).  The timeline says that it was emptied while the sync's
 * batch is still open, and a flush asked for then does not include it: the
 * batch is queued when it is committed, before the main loop turns again.
 */
static void
probe_start(
	LatticeSearchReach *self
){
	MatrixClient *client = get_client(self);
	MatrixStore *store = client != NULL ? matrix_client_get_store(client) : NULL;
	ReachJob *job;
	GTask *task;

	self->probe++;
	self->probing = TRUE;
	self->state = LATTICE_SEARCH_REACH_UNKNOWN;
	job = g_new0(ReachJob, 1);
	job->self = g_object_ref(self);
	job->probe = self->probe;
	job->room_id = g_strdup(self->room_id);
	job->segments = g_ptr_array_new_with_free_func(segment_free);
	job->stored = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	task = g_task_new(NULL, NULL, on_probed, NULL);
	g_task_set_task_data(task, job, reach_job_free);
	if (store == NULL)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	job->store = g_object_ref(store);
	g_idle_add_full(G_PRIORITY_DEFAULT, on_probe_idle, task, g_object_unref);
}

/* ── fetching ────────────────────────────────────────────────────────── */

/* The end of a run, with @error (taken) when it ended badly. */
static void
fetch_ended(
	LatticeSearchReach *self,
	gchar              *error
){
	self->fetching = FALSE;
	g_clear_handle_id(&self->timer_id, g_source_remove);
	g_clear_object(&self->cancel);
	g_free(self->error);
	self->error = error;
}

/*
 * on_settle:
 *
 * Keys can arrive a while after the messages they open.  Looks again,
 * less and less often, while some could not be read.
 */
static gboolean
on_settle(
	gpointer user_data
){
	LatticeSearchReach *self = user_data;
	guint before = self->unreadable;

	self->settle_id = 0;
	if (self->probing || self->in_flight)
		return G_SOURCE_REMOVE;   /* the answer or the page looks again */
	compute(self);
	if (self->unreadable != before)
	{
		g_signal_emit(self, signals[SIGNAL_FETCHED], 0);
		emit_changed(self);
	}
	if (self->unreadable > 0)
	{
		self->settle_ms = MIN(self->settle_ms * 2, LATTICE_REACH_SETTLE_MAX_MS);
		self->settle_id = g_timeout_add(self->settle_ms, on_settle, self);
	}
	return G_SOURCE_REMOVE;
}

static void
settle_later(
	LatticeSearchReach *self
){
	g_clear_handle_id(&self->settle_id, g_source_remove);
	self->settle_ms = LATTICE_REACH_SETTLE_MS;
	if (self->unreadable > 0)
		self->settle_id = g_timeout_add(self->settle_ms, on_settle, self);
}

static void
on_page(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeSearchReach) self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok;
	guint n;
	guint added;

	ok = lattice_matrix_bridge_paginate_finish(LATTICE_MATRIX_BRIDGE(source), result, &error);
	self->in_flight = FALSE;
	if (!self->from_store)
		self->last_page = g_get_monotonic_time();
	n = g_list_model_get_n_items(G_LIST_MODEL(self->timeline));
	added = n > self->before_page ? n - self->before_page : 0;
	compute(self);
	if (ok)
	{
		self->loaded += added;
		if (!self->from_store)
			self->fetched += added;
	}
	/* stopped meanwhile: what arrived still counts, nothing more is asked */
	if (self->fetching)
	{
		if (!ok)
			fetch_ended(self, g_strdup(error->message));
		else if (!matrix_timeline_can_paginate_backwards(self->timeline) || is_holed(self))
			fetch_ended(self, NULL);
		else if (self->loaded >= LATTICE_SEARCH_REACH_MAX_MESSAGES)
		{
			fetch_ended(self, NULL);
			self->paused = TRUE;
		}
		else
			schedule_page(self, 0);
	}
	if (ok)
	{
		settle_later(self);
		g_signal_emit(self, signals[SIGNAL_FETCHED], 0);
	}
	emit_changed(self);
}

/* Whether the next page is read from the store: no pause needed. */
static gboolean
next_is_stored(
	LatticeSearchReach *self
){
	Segment *newest;

	if (self->store_pages == 0 || self->segments == NULL)
		return FALSE;
	newest = g_ptr_array_index(self->segments, 0);
	return newest->oldest != NULL && matrix_timeline_lookup_event(self->timeline, newest->oldest) == NULL;
}

static gboolean
on_page_time(
	gpointer user_data
){
	LatticeSearchReach *self = user_data;
	LatticeMatrixBridge *bridge;

	self->timer_id = 0;
	bridge = lattice_account_get_bridge_internal(self->account);
	if (bridge == NULL)
	{
		fetch_ended(self, g_strdup("You are signed out"));
		emit_changed(self);
		return G_SOURCE_REMOVE;
	}
	if (!matrix_timeline_can_paginate_backwards(self->timeline))
	{
		compute(self);
		fetch_ended(self, NULL);
		emit_changed(self);
		return G_SOURCE_REMOVE;
	}
	if (!lattice_matrix_bridge_can_paginate(bridge, self->room_id))
	{
		/* scrolling up loads a page right now: after it */
		if (++self->busy > LATTICE_REACH_BUSY_MAX)
		{
			fetch_ended(self, g_strdup("The chat is busy loading"));
			emit_changed(self);
		}
		else
			self->timer_id = g_timeout_add(LATTICE_REACH_BUSY_MS, on_page_time, self);
		return G_SOURCE_REMOVE;
	}
	self->busy = 0;
	self->from_store = next_is_stored(self);
	if (self->from_store)
		self->store_pages--;
	else if (self->last_page != 0)
	{
		gint64 wait = self->last_page + LATTICE_REACH_PAGE_DELAY_MS * G_TIME_SPAN_MILLISECOND -
		              g_get_monotonic_time();

		if (wait > 0)
		{
			schedule_page(self, (guint)(wait / G_TIME_SPAN_MILLISECOND) + 1);
			return G_SOURCE_REMOVE;
		}
	}
	self->in_flight = TRUE;
	self->before_page = g_list_model_get_n_items(G_LIST_MODEL(self->timeline));
	lattice_matrix_bridge_paginate_async(bridge, self->room_id, LATTICE_REACH_PAGE, self->cancel, on_page,
	                                     g_object_ref(self));
	return G_SOURCE_REMOVE;
}

static void
schedule_page(
	LatticeSearchReach *self,
	guint               delay_ms
){
	g_clear_handle_id(&self->timer_id, g_source_remove);
	self->timer_id = g_timeout_add(delay_ms, on_page_time, self);
}

/*
 * on_timeline_changed:
 *
 * A homeserver that skipped messages makes matrix-glib empty the timeline
 * and start it again: what was known about the room no longer holds.
 */
static void
on_timeline_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeSearchReach *self = user_data;

	if (position != 0 || removed == 0 || added != 0 || g_list_model_get_n_items(model) > 0)
		return;
	self->store_pages = 0;
	probe_start(self);
}

/* ── a client of the daemon ──────────────────────────────────────────── */

static void
remote_tell(
	LatticeSearchReach *self,
	const gchar        *method
){
	JsonObject *params;

	if (self->account == NULL || lattice_account_get_remote_internal(self->account) == NULL)
		return;
	params = json_object_new();
	lattice_ipc_set_string(params, "id", self->id);
	lattice_remote_account_tell(lattice_account_get_remote_internal(self->account), method, params);
}

const gchar *
lattice_search_reach_get_id_internal(
	LatticeSearchReach *self
){
	return self->id;
}

JsonObject *
lattice_search_reach_to_json_internal(
	LatticeSearchReach *self
){
	JsonObject *object = json_object_new();

	lattice_ipc_set_enum(object, "state", LATTICE_TYPE_SEARCH_REACH_STATE, (gint)self->state);
	json_object_set_int_member(object, "oldest", self->oldest);
	json_object_set_int_member(object, "unreadable", self->unreadable);
	json_object_set_boolean_member(object, "unreadable_exact", self->unreadable_exact);
	json_object_set_boolean_member(object, "fetching", self->fetching);
	json_object_set_int_member(object, "fetched", self->fetched);
	json_object_set_int_member(object, "loaded", self->loaded);
	json_object_set_boolean_member(object, "paused", self->paused);
	json_object_set_boolean_member(object, "holed", self->timeline != NULL && is_holed(self));
	json_object_set_boolean_member(object, "can_fetch", lattice_search_reach_can_fetch(self));
	json_object_set_boolean_member(object, "indexing", self->account != NULL &&
	                               lattice_account_get_search_indexing_internal(self->account));
	lattice_ipc_set_string(object, "error", self->error);
	return object;
}

void
lattice_search_reach_remote_event_internal(
	LatticeSearchReach *self,
	const gchar        *event,
	JsonObject         *params
){
	JsonObject *o = lattice_ipc_get_object(params, "reach");

	if (o != NULL)
	{
		self->state = (LatticeSearchReachState)lattice_ipc_get_enum(o, "state", LATTICE_TYPE_SEARCH_REACH_STATE,
		                                                            LATTICE_SEARCH_REACH_UNKNOWN);
		self->oldest = lattice_ipc_get_int(o, "oldest", 0);
		self->unreadable = (guint)CLAMP(lattice_ipc_get_int(o, "unreadable", 0), 0, G_MAXINT);
		self->unreadable_exact = lattice_ipc_get_bool(o, "unreadable_exact");
		self->fetching = lattice_ipc_get_bool(o, "fetching");
		self->fetched = (guint)CLAMP(lattice_ipc_get_int(o, "fetched", 0), 0, G_MAXINT);
		self->loaded = (guint)CLAMP(lattice_ipc_get_int(o, "loaded", 0), 0, G_MAXINT);
		self->paused = lattice_ipc_get_bool(o, "paused");
		self->remote_holed = lattice_ipc_get_bool(o, "holed");
		self->remote_can_fetch = lattice_ipc_get_bool(o, "can_fetch");
		self->remote_indexing = lattice_ipc_get_bool(o, "indexing");
		g_free(self->error);
		self->error = g_strdup(lattice_ipc_get_string(o, "error"));
	}
	g_signal_emit(self, signals[strcmp(event, "fetched") == 0 ? SIGNAL_FETCHED : SIGNAL_CHANGED], 0);
}

/* ── the object ──────────────────────────────────────────────────────── */

static void
lattice_search_reach_dispose(
	GObject *object
){
	LatticeSearchReach *self = LATTICE_SEARCH_REACH(object);

	if (self->id != NULL && self->account != NULL && lattice_account_get_remote_internal(self->account) != NULL)
		lattice_remote_account_close_reach(lattice_account_get_remote_internal(self->account), self);
	g_clear_pointer(&self->id, g_free);

	if (self->cancel != NULL)
		g_cancellable_cancel(self->cancel);
	g_clear_object(&self->cancel);
	g_clear_handle_id(&self->timer_id, g_source_remove);
	g_clear_handle_id(&self->settle_id, g_source_remove);
	if (self->changed_id != 0)
		g_signal_handler_disconnect(self->timeline, self->changed_id);
	self->changed_id = 0;
	g_clear_object(&self->timeline);
	g_clear_object(&self->account);
	g_clear_object(&self->app);
	G_OBJECT_CLASS(lattice_search_reach_parent_class)->dispose(object);
}

static void
lattice_search_reach_finalize(
	GObject *object
){
	LatticeSearchReach *self = LATTICE_SEARCH_REACH(object);

	g_free(self->room_id);
	g_free(self->error);
	g_clear_pointer(&self->segments, g_ptr_array_unref);
	g_clear_pointer(&self->stored, g_hash_table_unref);
	g_clear_pointer(&self->records, g_ptr_array_unref);
	G_OBJECT_CLASS(lattice_search_reach_parent_class)->finalize(object);
}

static void
lattice_search_reach_class_init(
	LatticeSearchReachClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_search_reach_dispose;
	object_class->finalize = lattice_search_reach_finalize;

	/**
	 * LatticeSearchReach::changed:
	 * @self: the reach
	 *
	 * Anything a getter returns changed: show it again.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);

	/**
	 * LatticeSearchReach::fetched:
	 * @self: the reach
	 *
	 * More messages can be searched now: run the search again.
	 */
	signals[SIGNAL_FETCHED] = g_signal_new("fetched", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
}

static void
lattice_search_reach_init(
	LatticeSearchReach *self
){
	self->unreadable_exact = TRUE;
}

/* The demo has no homeserver: what its timeline holds is all there is. */
static void
adopt_demo(
	LatticeSearchReach *self
){
	LatticeTimelineModel *timeline = lattice_app_get_timeline(self->app, self->room_id);
	guint n = timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(timeline)) : 0;
	guint i;

	self->state = LATTICE_SEARCH_REACH_START;
	for (i = 0; i < n && self->oldest == 0; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		if (lattice_timeline_item_get_event_id(item) != NULL)
			self->oldest = lattice_timeline_item_get_timestamp(item);
	}
}

/**
 * lattice_search_reach_new:
 * @app: a #LatticeApp
 * @room_id: the room being searched
 *
 * Starts working out how far back a search of @room_id reaches; the
 * answer comes with #LatticeSearchReach::changed.  Nothing is fetched
 * before lattice_search_reach_fetch().  Dropping the last reference ends
 * a fetch that is running.
 *
 * Returns: (transfer full): the reach
 */
LatticeSearchReach *
lattice_search_reach_new(
	LatticeApp  *app,
	const gchar *room_id
){
	LatticeSearchReach *self;
	LatticeAccountManager *manager;
	LatticeConfig *config;
	MatrixClient *client;
	MatrixRoom *room;

	g_return_val_if_fail(LATTICE_IS_APP(app), NULL);
	g_return_val_if_fail(room_id != NULL, NULL);
	self = g_object_new(LATTICE_TYPE_SEARCH_REACH, NULL);
	self->app = g_object_ref(app);
	self->room_id = g_strdup(room_id);
	if (lattice_app_get_demo(app))
	{
		adopt_demo(self);
		return self;
	}
	manager = lattice_app_get_accounts(app);
	self->account = manager != NULL ? lattice_account_manager_find_room_account(manager, room_id) : NULL;
	if (self->account != NULL)
		g_object_ref(self->account);
	if (self->account != NULL && lattice_account_get_remote_internal(self->account) != NULL)
	{
		self->id = g_uuid_string_random();
		lattice_remote_account_open_reach(lattice_account_get_remote_internal(self->account), self);
		return self;
	}
	client = get_client(self);
	room = client != NULL ? matrix_client_get_room(client, room_id) : NULL;
	if (room == NULL)
		return self;
	config = lattice_app_get_config(app);
	if (config != NULL && (!lattice_config_get_boolean(config, "search.enabled") ||
	                       (matrix_room_is_encrypted(room) &&
	                        !lattice_config_get_boolean(config, "search.index_encrypted"))))
	{
		self->state = LATTICE_SEARCH_REACH_OFF;
		return self;
	}
	self->timeline = g_object_ref(matrix_room_get_timeline(room));
	self->changed_id = g_signal_connect(self->timeline, "items-changed", G_CALLBACK(on_timeline_changed), self);
	probe_start(self);
	return self;
}

/**
 * lattice_search_reach_get_room_id:
 * @self: a #LatticeSearchReach
 *
 * Returns: the room
 */
const gchar *
lattice_search_reach_get_room_id(
	LatticeSearchReach *self
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), NULL);
	return self->room_id;
}

/**
 * lattice_search_reach_get_state:
 * @self: a #LatticeSearchReach
 *
 * Returns: how much of the chat a search covers
 */
LatticeSearchReachState
lattice_search_reach_get_state(
	LatticeSearchReach *self
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), LATTICE_SEARCH_REACH_UNKNOWN);
	return self->state;
}

/**
 * lattice_search_reach_get_oldest:
 * @self: a #LatticeSearchReach
 *
 * Every message from now back to this time was searched, except the ones
 * lattice_search_reach_get_unreadable() counts.
 *
 * Returns: milliseconds since the epoch, or 0 when unknown
 */
gint64
lattice_search_reach_get_oldest(
	LatticeSearchReach *self
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), 0);
	return self->state == LATTICE_SEARCH_REACH_UNKNOWN || self->state == LATTICE_SEARCH_REACH_OFF ? 0 : self->oldest;
}

/**
 * lattice_search_reach_get_unreadable:
 * @self: a #LatticeSearchReach
 *
 * Returns: how many messages in that time are known not to have been
 *   searched because this computer cannot decrypt them
 */
guint
lattice_search_reach_get_unreadable(
	LatticeSearchReach *self
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), 0);
	return self->unreadable;
}

/**
 * lattice_search_reach_get_fetching:
 * @self: a #LatticeSearchReach
 *
 * Returns: whether older messages are being fetched
 */
gboolean
lattice_search_reach_get_fetching(
	LatticeSearchReach *self
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), FALSE);
	return self->fetching;
}

/**
 * lattice_search_reach_get_fetched:
 * @self: a #LatticeSearchReach
 *
 * Returns: how many messages came from the homeserver since the last
 *   lattice_search_reach_fetch()
 */
guint
lattice_search_reach_get_fetched(
	LatticeSearchReach *self
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), 0);
	return self->fetched;
}

/**
 * lattice_search_reach_get_error:
 * @self: a #LatticeSearchReach
 *
 * Returns: (nullable): why the last fetch ended early, or %NULL
 */
const gchar *
lattice_search_reach_get_error(
	LatticeSearchReach *self
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), NULL);
	return self->error;
}

/**
 * lattice_search_reach_can_fetch:
 * @self: a #LatticeSearchReach
 *
 * Returns: whether lattice_search_reach_fetch() would fetch anything
 */
gboolean
lattice_search_reach_can_fetch(
	LatticeSearchReach *self
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), FALSE);
	if (self->id != NULL)
		return self->remote_can_fetch;
	return self->state == LATTICE_SEARCH_REACH_PARTIAL && !self->fetching && self->timeline != NULL &&
	       matrix_timeline_can_paginate_backwards(self->timeline) && !is_holed(self);
}

/**
 * lattice_search_reach_fetch:
 * @self: a #LatticeSearchReach
 *
 * Fetches older messages from the homeserver, a page at a time with a
 * pause between them, until the start of the chat, until
 * lattice_search_reach_stop(), or until
 * %LATTICE_SEARCH_REACH_MAX_MESSAGES more are loaded (calling it again
 * goes on from there).  #LatticeSearchReach::fetched after each page says
 * that the search finds more now.  Only ever called because the user
 * asked for it.
 */
void
lattice_search_reach_fetch(
	LatticeSearchReach *self
){
	g_return_if_fail(LATTICE_IS_SEARCH_REACH(self));
	if (!lattice_search_reach_can_fetch(self))
		return;
	if (self->id != NULL)
	{
		/* shown at once; the daemon's answer says the rest */
		self->fetching = TRUE;
		self->remote_can_fetch = FALSE;
		self->paused = FALSE;
		self->fetched = 0;
		self->loaded = 0;
		g_clear_pointer(&self->error, g_free);
		remote_tell(self, "reach.fetch");
		emit_changed(self);
		return;
	}
	self->fetching = TRUE;
	self->paused = FALSE;
	self->fetched = 0;
	self->loaded = 0;
	self->busy = 0;
	g_clear_pointer(&self->error, g_free);
	g_clear_object(&self->cancel);
	self->cancel = g_cancellable_new();
	self->store_pages = ((Segment *)g_ptr_array_index(self->segments, 0))->count / LATTICE_REACH_PAGE + 2;
	schedule_page(self, 0);
	emit_changed(self);
}

/**
 * lattice_search_reach_stop:
 * @self: a #LatticeSearchReach
 *
 * Ends a fetch at once.  What arrived stays and stays searchable.
 */
void
lattice_search_reach_stop(
	LatticeSearchReach *self
){
	g_return_if_fail(LATTICE_IS_SEARCH_REACH(self));
	if (!self->fetching)
		return;
	if (self->id != NULL)
	{
		self->fetching = FALSE;
		self->remote_can_fetch = self->state == LATTICE_SEARCH_REACH_PARTIAL && !self->remote_holed;
		remote_tell(self, "reach.stop");
		emit_changed(self);
		return;
	}
	if (self->cancel != NULL)
		g_cancellable_cancel(self->cancel);
	fetch_ended(self, NULL);
	emit_changed(self);
}

/* ── what the user reads ─────────────────────────────────────────────── */

/* "today, 14:32", "yesterday, 09:10", "3 December", "3 December 2025". */
static gchar *
reach_day(
	gint64 ts_ms
){
	g_autoptr(GDateTime) utc = g_date_time_new_from_unix_utc(ts_ms / 1000);
	g_autoptr(GDateTime) when = utc != NULL ? g_date_time_to_local(utc) : NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) yesterday = g_date_time_add_days(now, -1);
	gchar *day;

	if (when == NULL)
		return g_strdup("an unknown date");
	if (g_date_time_get_year(when) == g_date_time_get_year(now) &&
	    g_date_time_get_day_of_year(when) == g_date_time_get_day_of_year(now))
		return g_date_time_format(when, "today, %H:%M");
	if (g_date_time_get_year(when) == g_date_time_get_year(yesterday) &&
	    g_date_time_get_day_of_year(when) == g_date_time_get_day_of_year(yesterday))
		return g_date_time_format(when, "yesterday, %H:%M");
	day = g_date_time_format(when, g_date_time_get_year(when) == g_date_time_get_year(now) ? "%-d %B"
	                                                                                      : "%-d %B %Y");
	return day != NULL ? day : g_strdup("an unknown date");
}

/* @text on one line without control characters, at most 200 characters
 * (an error's text may quote the homeserver). */
static gchar *
one_line(
	const gchar *text
){
	g_autofree gchar *valid = g_utf8_make_valid(text, -1);
	GString *out = g_string_new(NULL);
	const gchar *p;
	guint n = 0;

	for (p = valid; *p != '\0' && n < 200; p = g_utf8_next_char(p), n++)
	{
		gunichar c = g_utf8_get_char(p);

		g_string_append_unichar(out, g_unichar_isprint(c) ? c : ' ');
	}
	return g_strstrip(g_string_free(out, FALSE));
}

/**
 * lattice_search_reach_dup_status:
 * @self: a #LatticeSearchReach
 *
 * What the user must know next to a search's results: the day it reached,
 * whether older messages exist, what could not be read, how a fetch is
 * going.  Plain text, one to four sentences:
 *
 * |[
 * Searched back to 3 December. Older messages are on the homeserver and were not searched.
 * ]|
 *
 * Returns: (transfer full) (nullable): the text, or %NULL while it is
 *   not known yet
 */
gchar *
lattice_search_reach_dup_status(
	LatticeSearchReach *self
){
	GString *out;
	g_autofree gchar *day = NULL;

	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), NULL);
	if (self->state == LATTICE_SEARCH_REACH_UNKNOWN && !self->fetching)
		return NULL;
	if (self->state == LATTICE_SEARCH_REACH_OFF)
	{
		LatticeConfig *config = lattice_app_get_config(self->app);

		if (config != NULL && !lattice_config_get_boolean(config, "search.enabled"))
			return g_strdup("Nothing was searched: search is turned off (search.enabled).");
		return g_strdup("The encrypted messages of this chat were not searched: keeping them for search is turned "
		                "off (search.index_encrypted).");
	}
	out = g_string_new(NULL);
	day = self->oldest > 0 ? reach_day(self->oldest) : g_strdup("an unknown date");
	if (self->state == LATTICE_SEARCH_REACH_START)
		g_string_append_printf(out, "Searched the whole chat, back to its start on %s.", day);
	else if (self->state == LATTICE_SEARCH_REACH_END)
		g_string_append_printf(out, "Searched back to %s. Your homeserver has nothing older to give.", day);
	else if (self->state == LATTICE_SEARCH_REACH_PARTIAL)
		g_string_append_printf(out, "Searched back to %s.", day);
	if (self->fetching)
	{
		g_string_append(out, out->len > 0 ? " " : "");
		if (self->fetched > 0)
			g_string_append_printf(out, "Fetching older messages: %u so far\xe2\x80\xa6", self->fetched);
		else
			g_string_append(out, "Fetching older messages\xe2\x80\xa6");
	}
	else if (self->state == LATTICE_SEARCH_REACH_PARTIAL && self->error != NULL)
	{
		g_autofree gchar *why = one_line(self->error);

		g_string_append_printf(out, " Older messages could not be fetched: %s%s", why,
		                       g_str_has_suffix(why, ".") ? "" : ".");
	}
	else if (self->state == LATTICE_SEARCH_REACH_PARTIAL && is_holed(self))
		g_string_append(out, " Messages were skipped while older ones came in: close lattice and open it again to "
		                     "search further back.");
	else if (self->state == LATTICE_SEARCH_REACH_PARTIAL && self->paused)
		g_string_append_printf(out, " Paused after %u messages; older ones were not searched.", self->loaded);
	else if (self->state == LATTICE_SEARCH_REACH_PARTIAL)
		g_string_append(out, " Older messages are on the homeserver and were not searched.");
	if (self->state == LATTICE_SEARCH_REACH_START || self->state == LATTICE_SEARCH_REACH_END)
	{
		LatticeRoom *room = lattice_app_get_room(self->app, self->room_id);

		/* an upgraded room goes on in a new one: the search stops here */
		if (room != NULL && !lattice_app_get_demo(self->app) && lattice_room_get_predecessor_id(room) != NULL)
			g_string_append(out, " Older messages are in the room this one replaced.");
	}
	if (self->unreadable > 0)
		g_string_append_printf(out, " %s%u message%s could not be read on this computer, so %s not searched.",
		                       self->unreadable_exact ? "" : "At least ", self->unreadable,
		                       self->unreadable == 1 ? "" : "s", self->unreadable == 1 ? "it was" : "they were");
	if (self->account != NULL && (self->id != NULL ? self->remote_indexing : lattice_account_get_search_indexing_internal(self->account)))
		g_string_append(out, " Messages already here are still being added to the search, so some may be missing.");
	return g_string_free(out, FALSE);
}

/**
 * lattice_search_reach_dup_action:
 * @self: a #LatticeSearchReach
 * @detail: (out) (optional) (transfer full) (nullable): what it entails
 *
 * What to offer under a search's results: to fetch older messages and
 * keep searching, or to stop while that runs.  Choosing it calls
 * lattice_search_reach_fetch() or lattice_search_reach_stop().
 *
 * Returns: (transfer full) (nullable): the offer, or %NULL when there is
 *   nothing to offer
 */
gchar *
lattice_search_reach_dup_action(
	LatticeSearchReach  *self,
	gchar              **detail
){
	g_return_val_if_fail(LATTICE_IS_SEARCH_REACH(self), NULL);
	if (detail != NULL)
		*detail = NULL;
	if (self->fetching)
	{
		if (detail != NULL)
			*detail = g_strdup("keeps what was found");
		return g_strdup("Stop fetching older messages");
	}
	if (!lattice_search_reach_can_fetch(self))
		return NULL;
	if (detail != NULL)
		*detail = g_strdup("from your homeserver, a bit at a time; you can stop it");
	return g_strdup("Fetch older messages and keep searching");
}
