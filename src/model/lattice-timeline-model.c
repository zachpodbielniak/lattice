/* lattice-timeline-model.c - a room timeline as a GListModel
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The model both frontends bind a room's transcript to.  Its input is
 * plain LatticeEventData in timeline order (live events appended,
 * back-pagination prepended); its output is a GListModel of
 * LatticeTimelineItem with everything a row needs already decided:
 *
 *   - run grouping (run-start) by sender, gap and local day;
 *   - a DAY_DIVIDER row before the first event of each local day;
 *   - one UNREAD_MARKER row after the fully-read event and what the user
 *     sent right after it, when somebody else's event follows;
 *   - edits (m.replace, only from the original sender, newest wins),
 *     redactions, reactions aggregated per key and sender;
 *   - local echoes replaced in place by their remote event (txn id);
 *   - reply previews, filled in when the replied-to event arrives;
 *   - read receipts per row.
 *
 * Relations whose target is not loaded yet are kept (bounded) and
 * applied when it arrives, so back-pagination order does not matter.
 *
 * After every change the visible array is rebuilt from that state and
 * the difference is emitted as one exact items-changed (see
 * lattice-list-diff-private.h): an append reports (n, 0, 1) or, with a
 * new day, (n, 0, 2); an edit reports (i, 1, 1).
 */

#include "lattice.h"
#include "model/lattice-timeline-item-private.h"
#include "model/lattice-list-diff-private.h"
#include "model/lattice-timeline-model-private.h"
#include "game/lattice-game-private.h"
#include "model/lattice-timeline-journal-private.h"

#include <string.h>

typedef struct
{
	gchar *target;
	gchar *key;
	gchar *sender;
} ReactionRef;

struct _LatticeTimelineModel
{
	GObject               parent_instance;

	gchar                *own_user_id;
	gchar                *mono;
	gint64                gap_ms;

	GPtrArray            *events;    /* LatticeTimelineItem, timeline order */
	GPtrArray            *items;     /* what the GListModel shows */
	GHashTable           *by_id;     /* event id -> item */
	GHashTable           *by_txn;    /* txn id -> local echo */
	GHashTable           *reactions; /* reaction event id -> ReactionRef */
	GHashTable           *pending;   /* target id -> GPtrArray of LatticeEventData */
	guint                 n_pending;
	GHashTable           *replies;   /* replied-to id -> GPtrArray of items */
	GHashTable           *receipts;  /* user id -> event id */
	GHashTable           *dividers;  /* "YYYYMMDD" -> divider item */
	LatticeTimelineItem  *marker;
	gchar                *fully_read;
	LatticeTimelineItem  *seen;      /* the newest event that arrived in view, or NULL */
	gboolean              marking;   /* the rows being reported bring the unread marker in */
	gboolean              in_view;   /* and a listener said they were read as they came */
	GHashTable           *dirty;     /* items changed in place since the last rebuild */
	GHashTable           *threads;   /* root event id -> LatticeThread (summaries) */
	GHashTable           *polls;     /* poll start event id -> LatticePoll */
	GHashTable           *games;     /* game start event id -> LatticeGame */
	guint                 frozen;    /* freezes not thawed yet: the rows wait */
	gboolean              stale;     /* a rebuild was asked for meanwhile */
	LatticeTimelineJournal *journal; /* what it was fed (in the daemon), or NULL */
};

static void lattice_timeline_model_list_init(GListModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeTimelineModel, lattice_timeline_model, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, lattice_timeline_model_list_init))

enum
{
	PROP_0,
	PROP_OWN_USER_ID,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

/* The daemon's record of what this model is fed (see lattice-timeline-journal.c). */
static void
journal(
	LatticeTimelineModel   *self,
	LatticeTimelineOp       op,
	const LatticeEventData *data,
	const gchar            *id,
	const gchar            *text,
	gint                    state,
	gpointer                object
){
	LatticeTimelineChange change;

	if (self->journal == NULL)
		return;
	change.op = op;
	change.data = data;
	change.id = id;
	change.text = text;
	change.state = state;
	change.object = object;
	lattice_timeline_journal_record(self->journal, &change);
}

LatticeTimelineJournal *
lattice_timeline_model_get_journal_internal(
	LatticeTimelineModel *self
){
	return self->journal;
}

/* ── GListModel ──────────────────────────────────────────────────────── */

static GType
list_get_item_type(
	GListModel *list
){
	return LATTICE_TYPE_TIMELINE_ITEM;
}

static guint
list_get_n_items(
	GListModel *list
){
	return LATTICE_TIMELINE_MODEL(list)->items->len;
}

static gpointer
list_get_item(
	GListModel *list,
	guint       position
){
	LatticeTimelineModel *self;

	self = LATTICE_TIMELINE_MODEL(list);
	if (position >= self->items->len)
		return NULL;
	return g_object_ref(self->items->pdata[position]);
}

static void
lattice_timeline_model_list_init(
	GListModelInterface *iface
){
	iface->get_item_type = list_get_item_type;
	iface->get_n_items = list_get_n_items;
	iface->get_item = list_get_item;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
reaction_ref_free(
	gpointer data
){
	ReactionRef *ref;

	ref = data;
	g_free(ref->target);
	g_free(ref->key);
	g_free(ref->sender);
	g_free(ref);
}

static void on_render_style_changed(LatticeTimelineModel *self);

static void
lattice_timeline_model_finalize(
	GObject *object
){
	LatticeTimelineModel *self;

	self = LATTICE_TIMELINE_MODEL(object);
	g_free(self->own_user_id);
	g_free(self->mono);
	g_clear_object(&self->seen);
	g_free(self->fully_read);
	g_ptr_array_unref(self->events);
	g_ptr_array_unref(self->items);
	g_hash_table_unref(self->by_id);
	g_hash_table_unref(self->by_txn);
	g_hash_table_unref(self->reactions);
	g_hash_table_unref(self->pending);
	g_hash_table_unref(self->replies);
	g_hash_table_unref(self->receipts);
	g_hash_table_unref(self->dividers);
	g_hash_table_unref(self->dirty);
	g_hash_table_unref(self->threads);
	g_hash_table_unref(self->polls);
	if (self->journal != NULL)
	{
		GHashTableIter games;
		gpointer game;

		g_hash_table_iter_init(&games, self->games);
		while (g_hash_table_iter_next(&games, NULL, &game))
			lattice_game_set_observer_internal(game, NULL, NULL);
	}
	g_hash_table_unref(self->games);
	g_clear_object(&self->marker);
	g_clear_pointer(&self->journal, lattice_timeline_journal_free);
	G_OBJECT_CLASS(lattice_timeline_model_parent_class)->finalize(object);
}

static void
lattice_timeline_model_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	switch (prop_id)
	{
	case PROP_OWN_USER_ID:
		g_value_set_string(value, LATTICE_TIMELINE_MODEL(object)->own_user_id);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_timeline_model_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	switch (prop_id)
	{
	case PROP_OWN_USER_ID:
		g_free(LATTICE_TIMELINE_MODEL(object)->own_user_id);
		LATTICE_TIMELINE_MODEL(object)->own_user_id = g_value_dup_string(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_timeline_model_class_init(
	LatticeTimelineModelClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_timeline_model_finalize;
	object_class->get_property = lattice_timeline_model_get_property;
	object_class->set_property = lattice_timeline_model_set_property;

	/**
	 * LatticeTimelineModel:own-user-id:
	 *
	 * The signed-in user, for is-own, own reactions and receipts.
	 */
	props[PROP_OWN_USER_ID] = g_param_spec_string("own-user-id", NULL, NULL, NULL,
	                                              G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
	                                              G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_timeline_model_init(
	LatticeTimelineModel *self
){
	self->gap_ms = LATTICE_CHAT_RUN_GAP_MS;
	if (lattice_timeline_journal_get_enabled())
		self->journal = lattice_timeline_journal_new();
	self->events = g_ptr_array_new_with_free_func(g_object_unref);
	self->items = g_ptr_array_new_with_free_func(g_object_unref);
	self->by_id = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->by_txn = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->reactions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, reaction_ref_free);
	self->pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->replies = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->receipts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->dividers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->dirty = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->threads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->polls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->games = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->marker = lattice_timeline_item_new_virtual(LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER, 0, "New messages");
	/* a new theme or code font: every message is rendered again */
	g_signal_connect_object(lattice_render_style_get_default(), "changed", G_CALLBACK(on_render_style_changed), self,
	                        G_CONNECT_SWAPPED);
}

/* ── rebuilding ──────────────────────────────────────────────────────── */

static void rebuild(LatticeTimelineModel *self);
static void mark_dirty(LatticeTimelineModel *self, LatticeTimelineItem *item);
static const gchar *code_font(LatticeTimelineModel *self);

/*
 * on_render_style_changed:
 *
 * The code font or the code colours changed (LatticeRenderStyle): each
 * message is rendered again and reported changed in place.
 */
static void
on_render_style_changed(
	LatticeTimelineModel *self
){
	guint i;

	for (i = 0; i < self->events->len; i++)
	{
		LatticeTimelineItem *item = g_ptr_array_index(self->events, i);

		lattice_timeline_item_rerender(item, code_font(self));
		mark_dirty(self, item);
	}
	rebuild(self);
}

/* The calendar day of @ms in @zone as one number (20251203), 0 for a time
 * no calendar has.  @zone is looked up once per rebuild: GLib reads the
 * system's zone again for every local time it is asked for. */
static gint
day_number(
	GTimeZone *zone,
	gint64     ms
){
	g_autoptr(GDateTime) utc = g_date_time_new_from_unix_utc_usec(ms * 1000);
	g_autoptr(GDateTime) dt = utc != NULL ? g_date_time_to_timezone(utc, zone) : NULL;

	if (dt == NULL)
		return 0;
	return g_date_time_get_year(dt) * 10000 + g_date_time_get_month(dt) * 100 + g_date_time_get_day_of_month(dt);
}

/* The code font: the render style's (the app's ui.monospace_font), else
 * the one this model was given. */
static const gchar *
code_font(
	LatticeTimelineModel *self
){
	const gchar *style = lattice_render_style_get_monospace(lattice_render_style_get_default());

	return style != NULL ? style : self->mono;
}

static void
mark_dirty(
	LatticeTimelineModel *self,
	LatticeTimelineItem  *item
){
	g_hash_table_add(self->dirty, item);
}

static gboolean
breaks_runs(
	LatticeTimelineItem *item
){
	LatticeTimelineItemKind kind;

	kind = lattice_timeline_item_get_kind(item);
	return kind == LATTICE_TIMELINE_ITEM_KIND_STATE || kind == LATTICE_TIMELINE_ITEM_KIND_CALL ||
	       kind == LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING;
}

/* Whether @item is the newest event that came in view: by its id as well,
 * as a timeline read anew has another item for the same event. */
static gboolean
is_seen(
	LatticeTimelineModel *self,
	LatticeTimelineItem  *item
){
	const gchar *event_id;

	if (self->seen == NULL)
		return FALSE;
	if (item == self->seen)
		return TRUE;
	event_id = lattice_timeline_item_get_event_id(item);
	return event_id != NULL && g_strcmp0(event_id, lattice_timeline_item_get_event_id(self->seen)) == 0;
}

/*
 * read_position:
 *
 * Where the reader is: the fully-read event or the newest one that came
 * while the room was in view, whichever is later.
 *
 * Returns: its index in the events, or %G_MAXUINT when neither is loaded
 */
static guint
read_position(
	LatticeTimelineModel *self
){
	guint i;

	if (self->fully_read == NULL && self->seen == NULL)
		return G_MAXUINT;
	for (i = self->events->len; i > 0; i--)
	{
		LatticeTimelineItem *item = self->events->pdata[i - 1];

		if (is_seen(self, item) ||
		    (self->fully_read != NULL &&
		     g_strcmp0(lattice_timeline_item_get_event_id(item), self->fully_read) == 0))
			return i - 1;
	}
	return G_MAXUINT;
}

/*
 * drop_event:
 *
 * Takes @item out of the events.  When it is the newest one that came in
 * view, the one before it is that now: what the reader has seen does not
 * become new because a message went.
 */
static void
drop_event(
	LatticeTimelineModel *self,
	LatticeTimelineItem  *item
){
	guint at;

	if (is_seen(self, item) && g_ptr_array_find(self->events, item, &at))
	{
		LatticeTimelineItem *before = at > 0 ? self->events->pdata[at - 1] : NULL;

		g_set_object(&self->seen, before);
	}
	g_ptr_array_remove(self->events, item);
}

/*
 * rebuild:
 *
 * The visible rows from the events: dividers where the local day
 * changes, run flags, the unread marker; then one items-changed.  While
 * the model is frozen it waits for the thaw.
 */
static void
rebuild(
	LatticeTimelineModel *self
){
	GPtrArray *next;
	gboolean had_marker;
	gboolean has_marker = FALSE;
	guint read_at;
	g_autoptr(GHashTable) used = NULL;
	GHashTableIter it;
	gpointer key;
	LatticeTimelineItem *prev;
	g_autoptr(GTimeZone) zone = NULL;
	gint prev_day = 0;
	gboolean unread = FALSE;
	guint i;

	if (self->frozen > 0)
	{
		self->stale = TRUE;
		return;
	}
	self->stale = FALSE;
	had_marker = self->items->len == 0 || g_ptr_array_find(self->items, self->marker, NULL);
	read_at = read_position(self);
	next = g_ptr_array_new_with_free_func(g_object_unref);
	used = g_hash_table_new(g_str_hash, g_str_equal);
	zone = g_time_zone_new_local();
	prev = NULL;
	for (i = 0; i < self->events->len; i++)
	{
		LatticeTimelineItem *item;
		gboolean new_day;
		gboolean run;
		gint64 ts;
		gint day;

		item = self->events->pdata[i];
		/* what the user sent is not new to them */
		if (unread && !lattice_timeline_item_get_is_own(item))
		{
			g_ptr_array_add(next, g_object_ref(self->marker));
			has_marker = TRUE;
			unread = FALSE;
		}
		ts = lattice_timeline_item_get_timestamp(item);
		day = day_number(zone, ts);
		/* without a sender before it, a message starts a day as well */
		new_day = prev == NULL || lattice_timeline_item_get_sender_id(prev) == NULL || day == 0 || day != prev_day;
		prev_day = day;
		run = lattice_chat_run_is_start_internal((prev != NULL) ? lattice_timeline_item_get_sender_id(prev) : NULL,
		                                         (prev != NULL) ? lattice_timeline_item_get_timestamp(prev) : 0,
		                                         lattice_timeline_item_get_sender_id(item), ts, self->gap_ms, new_day);
		if (prev != NULL && (breaks_runs(item) || breaks_runs(prev)))
			run = TRUE;
		if (new_day)
		{
			g_autofree gchar *k = g_strdup_printf("%d", day);
			g_autofree gchar *label = lattice_text_day_label(ts, 0);
			LatticeTimelineItem *div;
			gchar *stored;

			if (!g_hash_table_lookup_extended(self->dividers, k, (gpointer *)&stored, (gpointer *)&div))
			{
				div = lattice_timeline_item_new_virtual(LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER, ts, label);
				stored = g_strdup(k);
				g_hash_table_insert(self->dividers, stored, div);
			}
			else if (lattice_timeline_item_set_label(div, label))
				mark_dirty(self, div);
			g_hash_table_add(used, stored);
			g_ptr_array_add(next, g_object_ref(div));
		}
		if (lattice_timeline_item_set_run_start(item, run))
			mark_dirty(self, item);
		g_ptr_array_add(next, g_object_ref(item));
		if (i == read_at)
			unread = TRUE;
		prev = item;
	}

	/* dividers of days no longer shown are forgotten */
	g_hash_table_iter_init(&it, self->dividers);
	while (g_hash_table_iter_next(&it, &key, NULL))
	{
		if (!g_hash_table_contains(used, key))
			g_hash_table_iter_remove(&it);
	}

	self->marking = has_marker && !had_marker;
	self->in_view = FALSE;
	lattice_list_diff_apply(G_LIST_MODEL(self), &self->items, next, self->dirty, NULL, NULL);
	g_hash_table_remove_all(self->dirty);
	self->marking = FALSE;

	/* read as it came: the marker goes again before anything is drawn,
	 * not when the server has answered */
	if (self->in_view && self->events->len > 0)
	{
		self->in_view = FALSE;
		g_set_object(&self->seen, self->events->pdata[self->events->len - 1]);
		rebuild(self);
	}
}

/*
 * lattice_timeline_model_seen_internal:
 *
 * The room is marked read.  Called from a listener of the change that
 * brings the unread marker in, the new messages arrived in front of the
 * reader: they are not "new", and the marker is taken out once every
 * listener has heard of the rows (never from inside the signal).  At any
 * other time nothing happens: a marker that was there when the reader
 * came goes when the fully-read event moves.  Only what is shown: the
 * fully-read event stays the server's.
 */
void
lattice_timeline_model_seen_internal(
	LatticeTimelineModel *self
){
	if (self->marking)
		self->in_view = TRUE;
}

/*
 * lattice_timeline_model_freeze_internal:
 *
 * Events are taken in from now on, but the rows stay as they are until
 * lattice_timeline_model_thaw_internal(), which is called as often as
 * this.  Not across a return to the main loop: the list shows old rows.
 */
void
lattice_timeline_model_freeze_internal(
	LatticeTimelineModel *self
){
	self->frozen++;
}

/*
 * lattice_timeline_model_thaw_internal:
 *
 * The end of lattice_timeline_model_freeze_internal(): the rows of
 * everything taken in meanwhile, reported as one change.
 */
void
lattice_timeline_model_thaw_internal(
	LatticeTimelineModel *self
){
	g_return_if_fail(self->frozen > 0);
	if (--self->frozen == 0 && self->stale)
		rebuild(self);
}

/* ── replies and receipts ────────────────────────────────────────────── */

/* Refreshes the preview of every loaded reply to @target_id. */
static void
refresh_replies(
	LatticeTimelineModel *self,
	const gchar          *target_id
){
	GPtrArray *waiters;
	LatticeTimelineItem *target;
	g_autofree gchar *preview = NULL;
	guint i;

	if (target_id == NULL)
		return;
	waiters = g_hash_table_lookup(self->replies, target_id);
	if (waiters == NULL)
		return;
	target = g_hash_table_lookup(self->by_id, target_id);
	preview = (target != NULL) ? lattice_timeline_item_dup_preview(target) : NULL;
	for (i = 0; i < waiters->len; i++)
	{
		if (lattice_timeline_item_set_reply_preview(waiters->pdata[i], preview))
			mark_dirty(self, waiters->pdata[i]);
	}
}

static void
register_reply(
	LatticeTimelineModel *self,
	LatticeTimelineItem  *item
){
	const gchar *target;
	GPtrArray *waiters;

	target = lattice_timeline_item_get_reply_to(item);
	if (target == NULL)
		return;
	waiters = g_hash_table_lookup(self->replies, target);
	if (waiters == NULL)
	{
		waiters = g_ptr_array_new();
		g_hash_table_insert(self->replies, g_strdup(target), waiters);
	}
	if (!g_ptr_array_find(waiters, item, NULL))
		g_ptr_array_add(waiters, item);
	refresh_replies(self, target);
}

static void
unregister_reply(
	LatticeTimelineModel *self,
	LatticeTimelineItem  *item
){
	GHashTableIter it;
	gpointer value;

	g_hash_table_iter_init(&it, self->replies);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		g_ptr_array_remove(value, item);
		if (((GPtrArray *)value)->len == 0)
			g_hash_table_iter_remove(&it);
	}
}

/* Sets read-by on the row of @event_id from the receipt table. */
static void
refresh_receipts(
	LatticeTimelineModel *self,
	const gchar          *event_id
){
	LatticeTimelineItem *item;
	g_autoptr(GPtrArray) users = NULL;
	GHashTableIter it;
	gpointer user;
	gpointer target;

	if (event_id == NULL)
		return;
	item = g_hash_table_lookup(self->by_id, event_id);
	if (item == NULL)
		return;
	users = g_ptr_array_new();
	g_hash_table_iter_init(&it, self->receipts);
	while (g_hash_table_iter_next(&it, &user, &target))
	{
		if (strcmp(target, event_id) == 0 && g_strcmp0(user, self->own_user_id) != 0)
			g_ptr_array_add(users, user);
	}
	g_ptr_array_sort_values(users, (GCompareFunc)strcmp);
	if (lattice_timeline_item_set_read_by(item, users))
		mark_dirty(self, item);
}

/* ── relations ───────────────────────────────────────────────────────── */

static void
add_pending(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
){
	GPtrArray *list;

	/* bounded: a stranger cannot grow this without limit */
	if (self->n_pending >= LATTICE_TIMELINE_MAX_PENDING)
		return;
	list = g_hash_table_lookup(self->pending, data->relates_to);
	if (list == NULL)
	{
		list = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_event_data_free);
		g_hash_table_insert(self->pending, g_strdup(data->relates_to), list);
	}
	g_ptr_array_add(list, lattice_event_data_copy(data));
	self->n_pending++;
}

static void apply_pending(LatticeTimelineModel *self, const gchar *event_id);

/*
 * apply_relation:
 *
 * An edit, a reaction or a redaction.  Targets not loaded yet are kept
 * for later.
 */
static void
apply_relation(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
){
	LatticeTimelineItem *item;

	if (data->relates_to == NULL)
		return;
	switch (data->relation)
	{
	case LATTICE_EVENT_RELATION_REPLACE:
		item = g_hash_table_lookup(self->by_id, data->relates_to);
		if (item == NULL)
		{
			add_pending(self, data);
			return;
		}
		/* only the original sender may edit a message */
		if (g_strcmp0(data->sender, lattice_timeline_item_get_sender_id(item)) != 0)
			return;
		if (lattice_timeline_item_apply_edit(item, data, code_font(self)))
		{
			mark_dirty(self, item);
			refresh_replies(self, data->relates_to);
		}
		return;

	case LATTICE_EVENT_RELATION_ANNOTATION:
		if (data->event_id != NULL && g_hash_table_contains(self->reactions, data->event_id))
			return;
		item = g_hash_table_lookup(self->by_id, data->relates_to);
		if (item == NULL)
		{
			add_pending(self, data);
			return;
		}
		if (lattice_timeline_item_add_reaction(item, data->reaction_key, data->sender, data->reaction_shortcode,
		                                       g_strcmp0(data->sender, self->own_user_id) == 0))
		{
			mark_dirty(self, item);
			if (data->event_id != NULL)
			{
				ReactionRef *ref;

				ref = g_new0(ReactionRef, 1);
				ref->target = g_strdup(data->relates_to);
				ref->key = g_strdup(data->reaction_key);
				ref->sender = g_strdup(data->sender);
				g_hash_table_insert(self->reactions, g_strdup(data->event_id), ref);
				/* a redaction of this reaction may have come first */
				apply_pending(self, data->event_id);
			}
		}
		return;

	case LATTICE_EVENT_RELATION_REDACTION:
	{
		ReactionRef *ref;

		ref = g_hash_table_lookup(self->reactions, data->relates_to);
		if (ref != NULL)
		{
			item = g_hash_table_lookup(self->by_id, ref->target);
			if (item != NULL &&
			    lattice_timeline_item_remove_reaction(item, ref->key, ref->sender,
			                                          g_strcmp0(ref->sender, self->own_user_id) == 0))
				mark_dirty(self, item);
			g_hash_table_remove(self->reactions, data->relates_to);
			return;
		}
		item = g_hash_table_lookup(self->by_id, data->relates_to);
		if (item == NULL)
		{
			add_pending(self, data);
			return;
		}
		if (lattice_timeline_item_redact(item))
		{
			mark_dirty(self, item);
			refresh_replies(self, data->relates_to);
		}
		return;
	}

	case LATTICE_EVENT_RELATION_NONE:
	default:
		return;
	}
}

/* Applies the relations that were waiting for @event_id. */
static void
apply_pending(
	LatticeTimelineModel *self,
	const gchar          *event_id
){
	GPtrArray *list;
	gchar *stored;
	guint i;

	if (event_id == NULL)
		return;
	if (!g_hash_table_steal_extended(self->pending, event_id, (gpointer *)&stored, (gpointer *)&list))
		return;
	g_free(stored);
	self->n_pending -= MIN(self->n_pending, list->len);
	for (i = 0; i < list->len; i++)
		apply_relation(self, list->pdata[i]);
	g_ptr_array_unref(list);
}

/* ── public API ──────────────────────────────────────────────────────── */

/**
 * lattice_timeline_model_new:
 * @own_user_id: (nullable): the signed-in user's id
 *
 * Returns: (transfer full): an empty timeline
 */
LatticeTimelineModel *
lattice_timeline_model_new(
	const gchar *own_user_id
){
	return g_object_new(LATTICE_TYPE_TIMELINE_MODEL, "own-user-id", own_user_id, NULL);
}

/**
 * lattice_timeline_model_get_own_user_id:
 * @self: a #LatticeTimelineModel
 *
 * Returns: (transfer none) (nullable): the signed-in user's id
 */
const gchar *
lattice_timeline_model_get_own_user_id(
	LatticeTimelineModel *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), NULL);
	return self->own_user_id;
}

/**
 * lattice_timeline_model_set_monospace_family:
 * @self: a #LatticeTimelineModel
 * @family: (nullable): font family for code in Pango markup
 *   (`ui.monospace_font`); %NULL or empty for "monospace"
 *
 * Applies to items added or changed from now on.
 */
void
lattice_timeline_model_set_monospace_family(
	LatticeTimelineModel *self,
	const gchar          *family
){
	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	g_free(self->mono);
	self->mono = (family != NULL && *family != '\0') ? g_strdup(family) : NULL;
}

/**
 * lattice_timeline_model_set_run_gap:
 * @self: a #LatticeTimelineModel
 * @gap_ms: pause that breaks a run; 0 or less for %LATTICE_CHAT_RUN_GAP_MS
 *
 * Changes the run gap and re-groups the timeline.
 */
void
lattice_timeline_model_set_run_gap(
	LatticeTimelineModel *self,
	gint64                gap_ms
){
	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	self->gap_ms = (gap_ms > 0) ? gap_ms : LATTICE_CHAT_RUN_GAP_MS;
	rebuild(self);
}

/* Gives @item its thread summary, if it is the root of a known thread. */
static void
attach_thread(
	LatticeTimelineModel *self,
	LatticeTimelineItem  *item
){
	const gchar *event_id;

	event_id = lattice_timeline_item_get_event_id(item);
	if (event_id == NULL)
		return;
	if (lattice_timeline_item_set_thread(item, g_hash_table_lookup(self->threads, event_id)))
		mark_dirty(self, item);
}

/* Gives a POLL row its live poll, if its source registered one. */
static void
attach_poll(
	LatticeTimelineModel *self,
	LatticeTimelineItem  *item
){
	const gchar *event_id;

	event_id = lattice_timeline_item_get_event_id(item);
	if (event_id == NULL || lattice_timeline_item_get_kind(item) != LATTICE_TIMELINE_ITEM_KIND_POLL)
		return;
	if (lattice_timeline_item_set_poll(item, g_hash_table_lookup(self->polls, event_id)))
		mark_dirty(self, item);
}

/* Gives a GAME row its live game, if its source registered one. */
static void
attach_game(
	LatticeTimelineModel *self,
	LatticeTimelineItem  *item
){
	const gchar *event_id;

	event_id = lattice_timeline_item_get_event_id(item);
	if (event_id == NULL || lattice_timeline_item_get_kind(item) != LATTICE_TIMELINE_ITEM_KIND_GAME)
		return;
	if (lattice_timeline_item_set_game(item, g_hash_table_lookup(self->games, event_id)))
		mark_dirty(self, item);
}

/*
 * add_event:
 *
 * The common path of append and prepend.
 */
static void
add_event(
	LatticeTimelineModel   *self,
	const LatticeEventData *data,
	gboolean                at_start
){
	LatticeTimelineItem *item;

	/* relations change other rows; they are never rows themselves */
	if (data->relation != LATTICE_EVENT_RELATION_NONE)
	{
		apply_relation(self, data);
		rebuild(self);
		return;
	}

	/* the remote echo of an own message takes over its local echo */
	if (!at_start && data->txn_id != NULL)
	{
		item = g_hash_table_lookup(self->by_txn, data->txn_id);
		if (item != NULL && lattice_timeline_item_get_event_id(item) == NULL && data->event_id != NULL &&
		    g_hash_table_lookup(self->by_id, data->event_id) != NULL)
		{
			/*
			 * The server's copy is here already, as its own row: it
			 * came before the send's answer and without the
			 * transaction id (servers give it only to the session
			 * that sent it, and a refreshed access token can count as
			 * another).  The echo goes; the row that is there stays
			 * (reloaded), so the message shows once.
			 */
			unregister_reply(self, item);
			g_hash_table_remove(self->dirty, item);
			g_hash_table_remove(self->by_txn, data->txn_id);
			drop_event(self, item);
			lattice_timeline_model_replace_event(self, data);
			rebuild(self);
			return;
		}
		if (item != NULL && lattice_timeline_item_get_event_id(item) == NULL)
		{
			lattice_timeline_item_load(item, data, self->own_user_id, code_font(self));
			lattice_timeline_item_set_send_state(item, LATTICE_SEND_STATE_SENT);
			if (data->event_id != NULL)
				g_hash_table_insert(self->by_id, g_strdup(data->event_id), item);
			attach_thread(self, item);
			attach_poll(self, item);
			attach_game(self, item);
			mark_dirty(self, item);
			register_reply(self, item);
			apply_pending(self, data->event_id);
			refresh_replies(self, data->event_id);
			refresh_receipts(self, data->event_id);
			rebuild(self);
			return;
		}
	}

	/* an event seen twice (sync and pagination overlap) is reloaded */
	if (data->event_id != NULL && g_hash_table_contains(self->by_id, data->event_id))
	{
		lattice_timeline_model_replace_event(self, data);
		return;
	}

	item = lattice_timeline_item_new_from_event(data, self->own_user_id, code_font(self));
	attach_thread(self, item);
	attach_poll(self, item);
	attach_game(self, item);
	if (at_start)
		g_ptr_array_insert(self->events, 0, item);
	else
		g_ptr_array_add(self->events, item);
	if (data->event_id != NULL)
		g_hash_table_insert(self->by_id, g_strdup(data->event_id), item);
	register_reply(self, item);
	apply_pending(self, data->event_id);
	refresh_replies(self, data->event_id);
	refresh_receipts(self, data->event_id);
	rebuild(self);
}

/**
 * lattice_timeline_model_append_event:
 * @self: a #LatticeTimelineModel
 * @data: an event from sync (the live end)
 *
 * Adds an event at the end.  A relation (edit, reaction, redaction)
 * changes its target instead of adding a row; an event with the
 * transaction id of a local echo replaces that echo in place; an event
 * already present is reloaded.
 */
void
lattice_timeline_model_append_event(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
){
	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	g_return_if_fail(data != NULL);
	journal(self, LATTICE_TIMELINE_OP_APPEND, data, NULL, NULL, 0, NULL);
	add_event(self, data, FALSE);
}

/**
 * lattice_timeline_model_prepend_event:
 * @self: a #LatticeTimelineModel
 * @data: an event from back-pagination (older than everything loaded)
 *
 * Adds an event at the start; relations behave as for
 * lattice_timeline_model_append_event().
 */
void
lattice_timeline_model_prepend_event(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
){
	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	g_return_if_fail(data != NULL);
	journal(self, LATTICE_TIMELINE_OP_PREPEND, data, NULL, NULL, 0, NULL);
	add_event(self, data, TRUE);
}

/**
 * lattice_timeline_model_add_local_echo:
 * @self: a #LatticeTimelineModel
 * @data: the message being sent, with a transaction id and no event id
 *
 * Shows a message the user is sending, in state
 * %LATTICE_SEND_STATE_SENDING, until the remote event with the same
 * transaction id arrives.
 *
 * Returns: %FALSE if @data has no transaction id or one already in use
 */
gboolean
lattice_timeline_model_add_local_echo(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
){
	g_autoptr(LatticeEventData) copy = NULL;
	LatticeTimelineItem *item;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), FALSE);
	g_return_val_if_fail(data != NULL, FALSE);
	if (data->txn_id == NULL || g_hash_table_contains(self->by_txn, data->txn_id))
		return FALSE;
	copy = lattice_event_data_copy(data);
	g_clear_pointer(&copy->event_id, g_free);
	if (copy->sender == NULL)
		copy->sender = g_strdup(self->own_user_id);
	journal(self, LATTICE_TIMELINE_OP_ECHO, copy, NULL, NULL, 0, NULL);
	item = lattice_timeline_item_new_from_event(copy, self->own_user_id, code_font(self));
	lattice_timeline_item_set_send_state(item, LATTICE_SEND_STATE_SENDING);
	g_ptr_array_add(self->events, item);
	g_hash_table_insert(self->by_txn, g_strdup(data->txn_id), item);
	register_reply(self, item);
	rebuild(self);
	return TRUE;
}

/**
 * lattice_timeline_model_set_send_state:
 * @self: a #LatticeTimelineModel
 * @txn_id: the transaction id of a local echo
 * @state: its new state (%LATTICE_SEND_STATE_FAILED when sending failed)
 *
 * Returns: %FALSE if no echo has @txn_id
 */
gboolean
lattice_timeline_model_set_send_state(
	LatticeTimelineModel *self,
	const gchar          *txn_id,
	LatticeSendState      state
){
	LatticeTimelineItem *item;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), FALSE);
	if (txn_id == NULL)
		return FALSE;
	item = g_hash_table_lookup(self->by_txn, txn_id);
	if (item == NULL)
		return FALSE;
	if (lattice_timeline_item_set_send_state(item, state))
	{
		journal(self, LATTICE_TIMELINE_OP_SEND_STATE, NULL, txn_id, NULL, (gint)state, NULL);
		mark_dirty(self, item);
		rebuild(self);
	}
	return TRUE;
}

/**
 * lattice_timeline_model_set_send_failed:
 * @self: a #LatticeTimelineModel
 * @txn_id: a local echo's transaction id
 * @reason: (nullable): why it was not sent (plain text, shown to the user)
 *
 * Marks a local echo %LATTICE_SEND_STATE_FAILED with a reason
 * (#LatticeTimelineItem:send-error).
 *
 * Returns: %FALSE if no echo has @txn_id
 */
gboolean
lattice_timeline_model_set_send_failed(
	LatticeTimelineModel *self,
	const gchar          *txn_id,
	const gchar          *reason
){
	LatticeTimelineItem *item;
	gboolean changed;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), FALSE);
	if (txn_id == NULL)
		return FALSE;
	item = g_hash_table_lookup(self->by_txn, txn_id);
	if (item == NULL)
		return FALSE;
	changed = lattice_timeline_item_set_send_state(item, LATTICE_SEND_STATE_FAILED);
	changed = lattice_timeline_item_set_send_error(item, reason) || changed;
	if (changed)
	{
		journal(self, LATTICE_TIMELINE_OP_SEND_FAILED, NULL, txn_id, reason, 0, NULL);
		mark_dirty(self, item);
		rebuild(self);
	}
	return TRUE;
}

/**
 * lattice_timeline_model_set_held:
 * @self: a #LatticeTimelineModel
 * @txn_id: the transaction id of a local echo in state
 *   %LATTICE_SEND_STATE_FAILED
 * @held: whether it waits for the user since an earlier run
 *
 * Sets #LatticeTimelineItem:held.  Any other send state clears it.
 *
 * Returns: %FALSE if no failed echo has @txn_id
 */
gboolean
lattice_timeline_model_set_held(
	LatticeTimelineModel *self,
	const gchar          *txn_id,
	LatticeHeldState      held
){
	LatticeTimelineItem *item;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), FALSE);
	if (txn_id == NULL)
		return FALSE;
	item = g_hash_table_lookup(self->by_txn, txn_id);
	if (item == NULL || lattice_timeline_item_get_send_state(item) != LATTICE_SEND_STATE_FAILED)
		return FALSE;
	if (lattice_timeline_item_set_held(item, held))
	{
		journal(self, LATTICE_TIMELINE_OP_HELD, NULL, txn_id, NULL, (gint)held, NULL);
		mark_dirty(self, item);
		rebuild(self);
	}
	return TRUE;
}

/**
 * lattice_timeline_model_remove_local_echo:
 * @self: a #LatticeTimelineModel
 * @txn_id: a local echo's transaction id
 *
 * Removes a message that was never sent (a cancelled send).  An echo the
 * server already confirmed (it has an event id) stays.
 *
 * Returns: %TRUE if a row was removed
 */
gboolean
lattice_timeline_model_remove_local_echo(
	LatticeTimelineModel *self,
	const gchar          *txn_id
){
	g_autoptr(LatticeTimelineItem) item = NULL;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), FALSE);
	if (txn_id == NULL)
		return FALSE;
	/* held to the end: @txn_id may be the row's own */
	g_set_object(&item, g_hash_table_lookup(self->by_txn, txn_id));
	if (item == NULL || lattice_timeline_item_get_event_id(item) != NULL)
		return FALSE;
	journal(self, LATTICE_TIMELINE_OP_REMOVE_ECHO, NULL, txn_id, NULL, 0, NULL);
	unregister_reply(self, item);
	g_hash_table_remove(self->dirty, item);
	drop_event(self, item);
	g_hash_table_remove(self->by_txn, txn_id);
	rebuild(self);
	return TRUE;
}

/**
 * lattice_timeline_model_replace_event:
 * @self: a #LatticeTimelineModel
 * @data: a new version of a loaded event (for example, decrypted at last)
 *
 * Reloads the row of @data's event id in place; reactions, receipts and
 * position are kept.
 *
 * Returns: %FALSE if the event is not loaded
 */
gboolean
lattice_timeline_model_replace_event(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
){
	LatticeTimelineItem *item;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), FALSE);
	g_return_val_if_fail(data != NULL, FALSE);
	if (data->event_id == NULL)
		return FALSE;
	item = g_hash_table_lookup(self->by_id, data->event_id);
	if (item == NULL)
		return FALSE;
	journal(self, LATTICE_TIMELINE_OP_REPLACE, data, NULL, NULL, 0, NULL);
	unregister_reply(self, item);
	lattice_timeline_item_load(item, data, self->own_user_id, code_font(self));
	mark_dirty(self, item);
	register_reply(self, item);
	refresh_replies(self, data->event_id);
	rebuild(self);
	return TRUE;
}

/**
 * lattice_timeline_model_remove_event:
 * @self: a #LatticeTimelineModel
 * @event_id: a loaded event
 *
 * Removes a row (not a redaction: the row disappears).
 *
 * Returns: %FALSE if the event is not loaded
 */
gboolean
lattice_timeline_model_remove_event(
	LatticeTimelineModel *self,
	const gchar          *event_id
){
	LatticeTimelineItem *item;
	const gchar *txn;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), FALSE);
	if (event_id == NULL)
		return FALSE;
	item = g_hash_table_lookup(self->by_id, event_id);
	if (item == NULL)
		return FALSE;
	journal(self, LATTICE_TIMELINE_OP_REMOVE, NULL, event_id, NULL, 0, NULL);
	txn = lattice_timeline_item_get_txn_id(item);
	if (txn != NULL && g_hash_table_lookup(self->by_txn, txn) == item)
		g_hash_table_remove(self->by_txn, txn);
	unregister_reply(self, item);
	g_hash_table_remove(self->by_id, event_id);
	g_hash_table_remove(self->dirty, item);
	refresh_replies(self, event_id);
	drop_event(self, item);
	rebuild(self);
	return TRUE;
}

/**
 * lattice_timeline_model_set_fully_read:
 * @self: a #LatticeTimelineModel
 * @event_id: (nullable): the fully-read event (`m.fully_read`), or %NULL
 *
 * Places the unread marker after @event_id when it is loaded and is not
 * the last event; %NULL removes it.  Messages that arrived while the
 * room was in view count as read whatever @event_id is.
 */
void
lattice_timeline_model_set_fully_read(
	LatticeTimelineModel *self,
	const gchar          *event_id
){
	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	if (g_strcmp0(self->fully_read, event_id) == 0)
		return;
	journal(self, LATTICE_TIMELINE_OP_FULLY_READ, NULL, event_id, NULL, 0, NULL);
	g_free(self->fully_read);
	self->fully_read = g_strdup(event_id);
	rebuild(self);
}

/**
 * lattice_timeline_model_get_fully_read:
 * @self: a #LatticeTimelineModel
 *
 * Returns: (transfer none) (nullable): the fully-read event id
 */
const gchar *
lattice_timeline_model_get_fully_read(
	LatticeTimelineModel *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), NULL);
	return self->fully_read;
}

/**
 * lattice_timeline_model_set_receipt:
 * @self: a #LatticeTimelineModel
 * @user_id: who read
 * @event_id: (nullable): the event their receipt is on, or %NULL to drop it
 *
 * Moves @user_id's read receipt.  The user's own receipt is tracked but
 * never listed in #LatticeTimelineItem:read-by.
 */
void
lattice_timeline_model_set_receipt(
	LatticeTimelineModel *self,
	const gchar          *user_id,
	const gchar          *event_id
){
	g_autofree gchar *old = NULL;

	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	g_return_if_fail(user_id != NULL);
	old = g_strdup(g_hash_table_lookup(self->receipts, user_id));
	if (g_strcmp0(old, event_id) == 0)
		return;
	journal(self, LATTICE_TIMELINE_OP_RECEIPT, NULL, event_id, user_id, 0, NULL);
	if (event_id != NULL)
		g_hash_table_insert(self->receipts, g_strdup(user_id), g_strdup(event_id));
	else
		g_hash_table_remove(self->receipts, user_id);
	refresh_receipts(self, old);
	refresh_receipts(self, event_id);
	rebuild(self);
}

/**
 * lattice_timeline_model_lookup:
 * @self: a #LatticeTimelineModel
 * @event_id: an event id
 * @position: (out) (optional): its row
 *
 * Returns: (transfer none) (nullable): the row of @event_id
 */
LatticeTimelineItem *
lattice_timeline_model_lookup(
	LatticeTimelineModel *self,
	const gchar          *event_id,
	guint                *position
){
	LatticeTimelineItem *item;
	guint index;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), NULL);
	if (event_id == NULL)
		return NULL;
	item = g_hash_table_lookup(self->by_id, event_id);
	if (item != NULL && position != NULL && g_ptr_array_find(self->items, item, &index))
		*position = index;
	return item;
}

/**
 * lattice_timeline_model_get_n_events:
 * @self: a #LatticeTimelineModel
 *
 * Returns: rows that are events (not dividers or the marker)
 */
guint
lattice_timeline_model_get_n_events(
	LatticeTimelineModel *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), 0);
	return self->events->len;
}

/**
 * lattice_timeline_model_clear:
 * @self: a #LatticeTimelineModel
 *
 * Forgets every event, pending relation and receipt (for a timeline
 * reset or a gap that cannot be filled).  Where the reader is stays
 * known, for when the events come again.
 */
void
lattice_timeline_model_clear(
	LatticeTimelineModel *self
){
	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	journal(self, LATTICE_TIMELINE_OP_CLEAR, NULL, NULL, NULL, 0, NULL);
	g_hash_table_remove_all(self->by_id);
	g_hash_table_remove_all(self->by_txn);
	g_hash_table_remove_all(self->reactions);
	g_hash_table_remove_all(self->pending);
	self->n_pending = 0;
	g_hash_table_remove_all(self->replies);
	g_hash_table_remove_all(self->receipts);
	g_hash_table_remove_all(self->dirty);
	/* the newest one seen is known by its id when the events come again; an
	 * echo has none yet, so the one before it stands for it */
	while (self->seen != NULL && lattice_timeline_item_get_event_id(self->seen) == NULL)
	{
		g_autoptr(LatticeTimelineItem) echo = g_object_ref(self->seen);

		drop_event(self, echo);
		if (self->seen == echo)
			g_clear_object(&self->seen);
	}
	g_ptr_array_set_size(self->events, 0);
	rebuild(self);
}

/**
 * lattice_timeline_model_lookup_txn:
 * @self: a #LatticeTimelineModel
 * @txn_id: the transaction id of a local echo
 *
 * Finds an own message by the transaction id it was sent with, whether it
 * is still a local echo or the server has already taken it over.
 *
 * Returns: (transfer none) (nullable): the row sent with @txn_id
 */
LatticeTimelineItem *
lattice_timeline_model_lookup_txn(
	LatticeTimelineModel *self,
	const gchar          *txn_id
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), NULL);
	if (txn_id == NULL)
		return NULL;
	return g_hash_table_lookup(self->by_txn, txn_id);
}

/**
 * lattice_timeline_model_find_reaction:
 * @self: a #LatticeTimelineModel
 * @event_id: the event that was reacted to
 * @key: the reaction key
 * @sender: (nullable): who reacted; %NULL for the own user
 *
 * The event id of a reaction, so it can be taken back (redacted).  Only
 * reactions that arrived with an event id are known; a local reaction the
 * server has not confirmed yet has none.
 *
 * Returns: (transfer none) (nullable): the reaction's event id
 */
const gchar *
lattice_timeline_model_find_reaction(
	LatticeTimelineModel *self,
	const gchar          *event_id,
	const gchar          *key,
	const gchar          *sender
){
	GHashTableIter it;
	gpointer reaction_id;
	gpointer value;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), NULL);
	if (event_id == NULL || key == NULL)
		return NULL;
	if (sender == NULL)
		sender = self->own_user_id;
	if (sender == NULL)
		return NULL;

	/* linear: reactions of one room are few compared with a redraw */
	g_hash_table_iter_init(&it, self->reactions);
	while (g_hash_table_iter_next(&it, &reaction_id, &value))
	{
		ReactionRef *ref = value;

		if (strcmp(ref->target, event_id) == 0 && g_strcmp0(ref->key, key) == 0 &&
		    g_strcmp0(ref->sender, sender) == 0)
			return reaction_id;
	}
	return NULL;
}

/* A thread changed: its root row redraws (one items-changed). */
static void
on_thread_changed(
	LatticeThread *thread,
	gpointer       user_data
){
	LatticeTimelineModel *self;
	LatticeTimelineItem *item;

	self = LATTICE_TIMELINE_MODEL(user_data);
	journal(self, LATTICE_TIMELINE_OP_THREAD, NULL, NULL, NULL, 0, thread);
	item = g_hash_table_lookup(self->by_id, lattice_thread_get_root_id(thread));
	if (item == NULL || lattice_timeline_item_get_thread(item) != thread)
		return;
	mark_dirty(self, item);
	rebuild(self);
}

/**
 * lattice_timeline_model_set_thread:
 * @self: a #LatticeTimelineModel
 * @thread: a thread of this room
 *
 * Registers @thread so the row of its root (now or once it is loaded)
 * carries it (lattice_timeline_item_get_thread()) and redraws whenever
 * the thread changes.  Registering the same root again replaces the
 * thread.
 */
void
lattice_timeline_model_set_thread(
	LatticeTimelineModel *self,
	LatticeThread        *thread
){
	LatticeTimelineItem *item;
	const gchar *root_id;

	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	g_return_if_fail(LATTICE_IS_THREAD(thread));
	root_id = lattice_thread_get_root_id(thread);
	if (g_hash_table_lookup(self->threads, root_id) == thread)
		return;
	journal(self, LATTICE_TIMELINE_OP_THREAD, NULL, NULL, NULL, 0, thread);
	g_hash_table_replace(self->threads, g_strdup(root_id), g_object_ref(thread));
	g_signal_connect_object(thread, "changed", G_CALLBACK(on_thread_changed), self, 0);
	item = g_hash_table_lookup(self->by_id, root_id);
	if (item != NULL)
	{
		attach_thread(self, item);
		rebuild(self);
	}
}

/* A poll changed (a vote, the end): its row redraws (one items-changed). */
static void
on_poll_changed(
	LatticePoll *poll,
	gpointer     user_data
){
	LatticeTimelineModel *self;
	LatticeTimelineItem *item;
	const gchar *event_id;

	self = LATTICE_TIMELINE_MODEL(user_data);
	event_id = lattice_poll_get_event_id(poll);
	if (event_id != NULL)
		journal(self, LATTICE_TIMELINE_OP_POLL, NULL, NULL, NULL, 0, poll);
	item = (event_id != NULL) ? g_hash_table_lookup(self->by_id, event_id) : NULL;
	if (item == NULL || lattice_timeline_item_get_poll(item) != poll)
		return;
	/* the item notifies (rows that follow it redraw), the model says the
	 * row changed (views that rebind on items-changed) */
	lattice_timeline_item_poll_changed(item);
	mark_dirty(self, item);
	rebuild(self);
}

/**
 * lattice_timeline_model_set_poll:
 * @self: a #LatticeTimelineModel
 * @poll: a poll of this room (with its start event id)
 *
 * Registers @poll so the row of its start event (now or once it is
 * loaded) carries it (lattice_timeline_item_get_poll()) and redraws
 * whenever the poll changes.  Registering the same event again replaces
 * the poll.
 */
void
lattice_timeline_model_set_poll(
	LatticeTimelineModel *self,
	LatticePoll          *poll
){
	LatticeTimelineItem *item;
	const gchar *event_id;

	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	g_return_if_fail(LATTICE_IS_POLL(poll));
	event_id = lattice_poll_get_event_id(poll);
	g_return_if_fail(event_id != NULL);
	if (g_hash_table_lookup(self->polls, event_id) == poll)
		return;
	journal(self, LATTICE_TIMELINE_OP_POLL, NULL, NULL, NULL, 0, poll);
	g_hash_table_replace(self->polls, g_strdup(event_id), g_object_ref(poll));
	g_signal_connect_object(poll, "changed", G_CALLBACK(on_poll_changed), self, 0);
	item = g_hash_table_lookup(self->by_id, event_id);
	if (item != NULL)
	{
		attach_poll(self, item);
		rebuild(self);
	}
}

/* The daemon's clients get what a game is fed. */
static void
on_game_fed(
	LatticeGame *game,
	guint        from,
	gboolean     secrets,
	gpointer     user_data
){
	journal(user_data, LATTICE_TIMELINE_OP_GAME, NULL, NULL, secrets ? "" : NULL, (gint)from, game);
}

static void
on_game_changed(
	LatticeGame *game,
	gpointer     user_data
){
	LatticeTimelineModel *self;
	LatticeTimelineItem *item;
	const gchar *event_id;

	self = LATTICE_TIMELINE_MODEL(user_data);
	event_id = lattice_game_get_event_id(game);
	item = (event_id != NULL) ? g_hash_table_lookup(self->by_id, event_id) : NULL;
	if (item == NULL || lattice_timeline_item_get_game(item) != game)
		return;
	lattice_timeline_item_game_changed(item);
	mark_dirty(self, item);
	rebuild(self);
}

/**
 * lattice_timeline_model_set_game:
 * @self: a #LatticeTimelineModel
 * @game: a game of this room
 *
 * Registers @game so the row of its start event (now or once it is
 * loaded) carries it (lattice_timeline_item_get_game()) and redraws
 * whenever the game changes.
 */
void
lattice_timeline_model_set_game(
	LatticeTimelineModel *self,
	LatticeGame          *game
){
	LatticeTimelineItem *item;
	const gchar *event_id;

	g_return_if_fail(LATTICE_IS_TIMELINE_MODEL(self));
	g_return_if_fail(LATTICE_IS_GAME(game));
	event_id = lattice_game_get_event_id(game);
	if (g_hash_table_lookup(self->games, event_id) == game)
		return;
	g_hash_table_replace(self->games, g_strdup(event_id), g_object_ref(game));
	g_signal_connect_object(game, "changed", G_CALLBACK(on_game_changed), self, 0);
	if (self->journal != NULL)
	{
		journal(self, LATTICE_TIMELINE_OP_GAME, NULL, NULL, "", 0, game);
		lattice_game_set_observer_internal(game, on_game_fed, self);
	}
	item = g_hash_table_lookup(self->by_id, event_id);
	if (item != NULL)
	{
		attach_game(self, item);
		rebuild(self);
	}
}

/**
 * lattice_timeline_model_lookup_game:
 * @self: a #LatticeTimelineModel
 * @event_id: a game start event id
 *
 * Returns: (transfer none) (nullable): the registered game
 */
LatticeGame *
lattice_timeline_model_lookup_game(
	LatticeTimelineModel *self,
	const gchar          *event_id
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), NULL);
	return (event_id != NULL) ? g_hash_table_lookup(self->games, event_id) : NULL;
}

/**
 * lattice_timeline_model_set_url_preview:
 * @self: a #LatticeTimelineModel
 * @event_id: the message the preview belongs to
 * @preview: (nullable): its first link's preview
 *
 * Hangs @preview on the row of @event_id
 * (lattice_timeline_item_get_url_preview()) and redraws that row.
 *
 * Returns: %TRUE when the row exists
 */
gboolean
lattice_timeline_model_set_url_preview(
	LatticeTimelineModel *self,
	const gchar          *event_id,
	LatticeUrlPreview    *preview
){
	LatticeTimelineItem *item;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), FALSE);
	item = (event_id != NULL) ? g_hash_table_lookup(self->by_id, event_id) : NULL;
	if (item == NULL)
		return FALSE;
	if (lattice_timeline_item_set_url_preview(item, preview))
	{
		journal(self, LATTICE_TIMELINE_OP_PREVIEW, NULL, event_id, NULL, 0, preview);
		mark_dirty(self, item);
		rebuild(self);
	}
	return TRUE;
}

/**
 * lattice_timeline_model_lookup_poll:
 * @self: a #LatticeTimelineModel
 * @event_id: a poll start event id
 *
 * Returns: (transfer none) (nullable): the registered poll
 */
LatticePoll *
lattice_timeline_model_lookup_poll(
	LatticeTimelineModel *self,
	const gchar          *event_id
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(self), NULL);
	return (event_id != NULL) ? g_hash_table_lookup(self->polls, event_id) : NULL;
}
