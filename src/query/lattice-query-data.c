/* lattice-query-data.c - what search queries read: rooms, members, messages
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeQueryContext holds what one query run reads, from every
 * signed-in account (a query searches all of them) or from the offline
 * demo.  A run executes on a thread of its own (lattice-query-engine.c)
 * so the main loop never waits for a query; the app, the accounts, their
 * room and member models and matrix-glib's clients are main-loop
 * objects, so the context is made in two halves:
 *
 *   copied on the main loop when the run starts (cheap, a few hundred
 *   entries): the rooms, the own user id, the accounts' clients, and
 *   the demo's messages (the demo has no store);
 *
 *   asked through the main loop from the run's thread, which waits:
 *   member lists and names (cached for the run) and the event index.
 *   The main loop does only the cheap part (copy a list, start a query):
 *   the index answers on matrix-glib's index thread
 *   (matrix_client_query_events_async()), off both.
 *
 * Results from several accounts are merged newest first and cut to the
 * query's limit, like one store would.
 */

#include "lattice.h"
#include "query/lattice-query-private.h"
#include "account/lattice-account-private.h"
#include "core/lattice-app-groups-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

/* How long the run's thread waits between looks at its cancellable. */
#define WAIT_SLICE_US (50 * G_TIME_SPAN_MILLISECOND)

typedef struct
{
	gchar        *account;   /* the account's user id */
	GWeakRef      client;    /* MatrixClient: dereferenced on the main loop only */
} QueryAccount;

struct _LatticeQueryContext
{
	GMainContext *main;          /* where the app lives */
	GThread      *main_thread;   /* the thread that made the context */
	GWeakRef      app;           /* LatticeApp: dereferenced on the main loop only */
	GCancellable *cancel;        /* the run's, or NULL */
	gboolean      demo;
	GPtrArray    *demo_rows;     /* MatrixIndexedEvent*: the demo's messages */
	GPtrArray    *accounts;      /* QueryAccount* */
	GPtrArray    *rooms;         /* LatticeQueryRoom* */
	GHashTable   *by_id;         /* room id -> LatticeQueryRoom* (borrowed) */
	GHashTable   *members;       /* room id -> GPtrArray of LatticeQueryMember* (run's thread) */
	GHashTable   *names;         /* "room\nuser" -> display name (run's thread) */
	gchar        *own_user_id;   /* the active account's */
	GHashTable   *own_ids;       /* the user id of every open account */
	gboolean      server_search; /* search.server is not "never" (read on the main loop) */
};

static void
room_free(
	LatticeQueryRoom *room
){
	g_free(room->room_id);
	g_free(room->name);
	g_free(room->account);
	g_strfreev(room->spaces);
	g_free(room);
}

static void
member_free(
	LatticeQueryMember *member
){
	g_free(member->user_id);
	g_free(member->name);
	g_free(member);
}

static void
query_account_free(
	QueryAccount *account
){
	/* a weak reference: the run's thread never drops the last ref of a
	 * main-loop object */
	g_free(account->account);
	g_weak_ref_clear(&account->client);
	g_free(account);
}

/* ── Asking the main loop ────────────────────────────────────────────── */

/*
 * MainCall:
 * One call handed to the main loop by the run's thread.  The main-loop
 * function answers with main_call_leave() (at once, or later from an
 * async callback); the thread waits, looking at its cancellable.  A
 * cancelled thread marks the call abandoned and goes on (the context
 * may be freed soon after): the main-loop side holds @lock while it
 * reads the context and touches nothing once the call is abandoned.
 * Reference counted: the thread and the main loop each hold one.
 */
typedef struct _MainCall MainCall;
typedef void (*MainCallFunc)(MainCall *call);

struct _MainCall
{
	gatomicrefcount      refs;
	GMutex               lock;
	GCond                cond;
	gboolean             done;
	gboolean             abandoned;  /* the thread left; the context may be gone */
	LatticeQueryContext *context;
	MainCallFunc         func;
	gchar               *room_id;    /* the arguments */
	gchar               *name;
	MatrixEventQuery    *query;
	guint                pending;    /* index queries still out */
	gpointer             result;
	GDestroyNotify       result_free;
	GError              *error;
	gboolean             truncated;
};

static void
main_call_unref(
	MainCall *call
){
	if (!g_atomic_ref_count_dec(&call->refs))
		return;
	if (call->result != NULL && call->result_free != NULL)
		call->result_free(call->result);
	g_clear_error(&call->error);
	g_free(call->room_id);
	g_free(call->name);
	if (call->query != NULL)
		matrix_event_query_unref(call->query);
	g_mutex_clear(&call->lock);
	g_cond_clear(&call->cond);
	g_free(call);
}

/*
 * The main-loop side: main_call_enter() takes the lock and says whether
 * the thread still waits (FALSE: abandoned, the lock is released);
 * main_call_leave() releases it, waking the thread when @done.
 */
static gboolean
main_call_enter(
	MainCall *call
){
	g_mutex_lock(&call->lock);
	if (!call->abandoned)
		return TRUE;
	g_mutex_unlock(&call->lock);
	return FALSE;
}

static void
main_call_leave(
	MainCall *call,
	gboolean  done
){
	if (done)
	{
		call->done = TRUE;
		g_cond_signal(&call->cond);
	}
	g_mutex_unlock(&call->lock);
}

static gboolean
main_call_run(
	gpointer data
){
	MainCall *call = data;

	if (main_call_enter(call))
		call->func(call);   /* leaves the call */
	return G_SOURCE_REMOVE;
}

/*
 * on_main:
 *
 * Runs @func on the main loop and waits for its answer.  On the main
 * loop itself (a context made there and used there), runs it directly.
 * Returns FALSE when the run was cancelled before the answer came.
 */
static gboolean
on_main(
	LatticeQueryContext *self,
	MainCall            *call
){
	gboolean done;

	call->context = self;
	/* by thread, not by who holds the context: between two iterations of
	 * a waiting loop nobody holds it, and the run's thread must never
	 * take it and run main-loop code itself */
	if (g_thread_self() == self->main_thread)
	{
		g_mutex_lock(&call->lock);
		call->func(call);
		/* an async answer (an index query) still needs the loop */
		while (!g_atomic_int_get(&call->done))
			g_main_context_iteration(self->main, TRUE);
		return TRUE;
	}
	g_atomic_ref_count_inc(&call->refs);
	g_main_context_invoke_full(self->main, G_PRIORITY_DEFAULT, main_call_run, call,
	                           (GDestroyNotify)main_call_unref);
	g_mutex_lock(&call->lock);
	while (!call->done)
	{
		if (self->cancel != NULL && g_cancellable_is_cancelled(self->cancel))
			break;
		g_cond_wait_until(&call->cond, &call->lock, g_get_monotonic_time() + WAIT_SLICE_US);
	}
	done = call->done;
	if (!done)
		call->abandoned = TRUE;
	g_mutex_unlock(&call->lock);
	return done;
}

static MainCall *
main_call_new(
	MainCallFunc func
){
	MainCall *call;

	call = g_new0(MainCall, 1);
	g_atomic_ref_count_init(&call->refs);
	g_mutex_init(&call->lock);
	g_cond_init(&call->cond);
	call->func = func;
	return call;
}

/* ── Made on the main loop ───────────────────────────────────────────── */

/* Copies every room of @list (a LatticeRoomListModel) for @account. */
static void
add_rooms(
	LatticeQueryContext  *self,
	LatticeRoomListModel *list,
	const gchar          *account_id
){
	g_autoptr(GListModel) rooms = NULL;
	guint n;
	guint i;

	if (list == NULL)
		return;
	rooms = lattice_room_list_model_list_rooms(list);
	n = g_list_model_get_n_items(rooms);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(rooms, i);
		LatticeQueryRoom *room;
		const gchar *id;

		id = lattice_room_list_item_get_room_id(item);
		if (id == NULL || g_hash_table_contains(self->by_id, id))
			continue;
		room = g_new0(LatticeQueryRoom, 1);
		room->room_id = g_strdup(id);
		room->name = g_strdup(lattice_room_list_item_get_name(item));
		room->account = g_strdup(account_id);
		room->flags = lattice_room_list_item_get_flags(item);
		room->unread = lattice_room_list_item_get_unread_count(item);
		room->highlights = lattice_room_list_item_get_highlight_count(item);
		room->last_activity = lattice_room_list_item_get_last_activity(item);
		room->spaces = g_strdupv((gchar **)lattice_room_list_item_get_spaces(item));
		g_ptr_array_add(self->rooms, room);
		g_hash_table_insert(self->by_id, room->room_id, room);
	}
}

/* The msgtype of a demo item's kind; NULL for non-messages. */
static const gchar *
kind_msgtype(
	LatticeTimelineItemKind kind,
	const gchar           **event_type
){
	*event_type = "m.room.message";
	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_TEXT:   return "m.text";
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE: return "m.notice";
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:  return "m.emote";
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:  return "m.image";
	case LATTICE_TIMELINE_ITEM_KIND_FILE:   return "m.file";
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:  return "m.audio";
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:  return "m.video";
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
		*event_type = "m.sticker";
		return "";
	default:
		return NULL;
	}
}

/* A demo timeline item as an index row (what the event index would hold). */
static MatrixIndexedEvent *
demo_row(
	const gchar         *room_id,
	LatticeTimelineItem *item
){
	MatrixIndexedEvent *row;
	const gchar *event_type;
	const gchar *msgtype;
	const gchar *mimetype;
	g_autofree gchar *mxc = NULL;

	msgtype = kind_msgtype(lattice_timeline_item_get_kind(item), &event_type);
	if (msgtype == NULL || lattice_timeline_item_get_event_id(item) == NULL ||
	    lattice_timeline_item_get_sender_id(item) == NULL ||
	    lattice_timeline_item_get_send_state(item) != LATTICE_SEND_STATE_SENT)
		return NULL;
	row = matrix_indexed_event_new(room_id, lattice_timeline_item_get_event_id(item),
	                               lattice_timeline_item_get_sender_id(item), lattice_timeline_item_get_timestamp(item),
	                               event_type);
	matrix_indexed_event_set_msgtype(row, *msgtype != '\0' ? msgtype : NULL);
	matrix_indexed_event_set_body(row, lattice_timeline_item_get_body(item));
	mimetype = lattice_timeline_item_get_media_mimetype(item);
	mxc = lattice_convert_media_uri(lattice_timeline_item_get_media_mxc(item));
	if (mimetype != NULL || mxc != NULL)
		matrix_indexed_event_set_media(row, mxc, mimetype, lattice_timeline_item_get_media_filename(item),
		                               (gint64)lattice_timeline_item_get_media_size(item) > 0
		                               ? (gint64)lattice_timeline_item_get_media_size(item) : -1);
	matrix_indexed_event_set_relations(row, lattice_timeline_item_get_thread_root(item),
	                                   lattice_timeline_item_get_reply_to(item));
	matrix_indexed_event_set_edited(row, lattice_timeline_item_get_edited(item));
	matrix_indexed_event_set_encrypted(row, lattice_timeline_item_get_encrypted(item));
	return row;
}

/*
 * copy_demo_thread_rows:
 *
 * The replies of @room_id's threads.  They live in each thread's own view
 * (the root first, then the replies), not in the main timeline, so a
 * thread would otherwise be invisible to a search in the demo; the root
 * is already a main-timeline row and is skipped.
 */
static void
copy_demo_thread_rows(
	LatticeQueryContext *self,
	LatticeDemoSource   *demo,
	const gchar         *room_id
){
	GListModel *threads = lattice_demo_source_get_threads(demo, room_id);
	guint t;

	if (threads == NULL)
		return;
	for (t = 0; t < g_list_model_get_n_items(threads); t++)
	{
		g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, t);
		LatticeTimelineModel *view;
		guint n;
		guint i;

		view = lattice_demo_source_get_thread_timeline(demo, room_id, lattice_thread_get_root_id(thread));
		if (view == NULL)
			continue;
		n = g_list_model_get_n_items(G_LIST_MODEL(view));
		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(view), i);
			MatrixIndexedEvent *row;

			if (g_strcmp0(lattice_timeline_item_get_event_id(item), lattice_thread_get_root_id(thread)) == 0)
				continue;
			row = demo_row(room_id, item);
			if (row != NULL)
				g_ptr_array_add(self->demo_rows, row);
		}
	}
}

/* The demo's messages, copied: the demo has no store to ask. */
static void
copy_demo_rows(
	LatticeQueryContext *self,
	LatticeDemoSource   *demo
){
	guint r;

	for (r = 0; r < self->rooms->len; r++)
	{
		LatticeQueryRoom *room = g_ptr_array_index(self->rooms, r);
		LatticeTimelineModel *timeline = lattice_demo_source_get_timeline(demo, room->room_id);
		guint n;
		guint i;

		if (timeline == NULL)
			continue;
		n = g_list_model_get_n_items(G_LIST_MODEL(timeline));
		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);
			MatrixIndexedEvent *row = demo_row(room->room_id, item);

			if (row != NULL)
				g_ptr_array_add(self->demo_rows, row);
		}
		copy_demo_thread_rows(self, demo, room->room_id);
	}
}

/*
 * lattice_query_context_new_internal:
 *
 * On the main loop: copies the room lists of the demo, or of every
 * account with an open store (signed in, or opened read-only by
 * `lattice --query`; the active one first, so its rooms win if two
 * accounts share one), and notes their clients.
 */
LatticeQueryContext *
lattice_query_context_new_internal(
	LatticeApp   *app,
	gboolean      allow_server,
	GCancellable *cancellable
){
	LatticeQueryContext *self;
	LatticeAccountManager *manager;
	LatticeAccount *active;
	LatticeDemoSource *demo;
	g_autoptr(GPtrArray) open = NULL;
	guint i;

	self = g_new0(LatticeQueryContext, 1);
	self->main = g_main_context_ref_thread_default();
	self->main_thread = g_thread_self();
	g_weak_ref_init(&self->app, app);
	self->cancel = cancellable != NULL ? g_object_ref(cancellable) : NULL;
	{
		g_autofree gchar *server = lattice_app_get_config(app) != NULL
		                           ? lattice_config_get_string(lattice_app_get_config(app), "search.server") : NULL;

		/* only a query the user runs (typed, or chosen from quick
		 * search) may ask the server; stored ones (smart folders,
		 * dashboards, watches) run on their own and never do */
		self->server_search = allow_server && g_strcmp0(server, "never") != 0;
	}
	self->demo_rows = g_ptr_array_new_with_free_func((GDestroyNotify)matrix_indexed_event_unref);
	self->accounts = g_ptr_array_new_with_free_func((GDestroyNotify)query_account_free);
	self->rooms = g_ptr_array_new_with_free_func((GDestroyNotify)room_free);
	self->by_id = g_hash_table_new(g_str_hash, g_str_equal);
	self->members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->own_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	demo = lattice_app_get_demo_source_internal(app);
	if (demo != NULL)
	{
		self->demo = TRUE;
		self->own_user_id = g_strdup(lattice_demo_source_get_own_user_id(demo));
		g_hash_table_add(self->own_ids, g_strdup(self->own_user_id));
		add_rooms(self, lattice_demo_source_get_rooms(demo), self->own_user_id);
		copy_demo_rows(self, demo);
		return self;
	}

	manager = lattice_app_get_accounts(app);
	active = manager != NULL ? lattice_account_manager_get_active(manager) : NULL;
	open = g_ptr_array_new();
	if (active != NULL && lattice_account_get_bridge_internal(active) != NULL)
		g_ptr_array_add(open, active);
	if (manager != NULL)
	{
		GListModel *all = lattice_account_manager_get_accounts(manager);

		for (i = 0; i < g_list_model_get_n_items(all); i++)
		{
			g_autoptr(LatticeAccount) account = g_list_model_get_item(all, i);

			/* signed in, or opened read-only (lattice --query) */
			if (account != active && lattice_account_get_bridge_internal(account) != NULL)
				g_ptr_array_add(open, account);
		}
	}
	for (i = 0; i < open->len; i++)
	{
		LatticeAccount *account = g_ptr_array_index(open, i);
		MatrixClient *client = lattice_account_get_client_internal(account);
		QueryAccount *entry;

		if (lattice_account_get_user_id(account) != NULL)
			g_hash_table_add(self->own_ids, g_strdup(lattice_account_get_user_id(account)));
		add_rooms(self, lattice_account_get_rooms(account), lattice_account_get_user_id(account));
		if (client == NULL || !matrix_client_get_index_events(client))
			continue;
		entry = g_new0(QueryAccount, 1);
		entry->account = g_strdup(lattice_account_get_user_id(account));
		g_weak_ref_init(&entry->client, client);
		g_ptr_array_add(self->accounts, entry);
	}
	if (active != NULL)
		self->own_user_id = g_strdup(lattice_account_get_user_id(active));
	else if (open->len > 0)
		self->own_user_id = g_strdup(lattice_account_get_user_id(g_ptr_array_index(open, 0)));
	return self;
}

void
lattice_query_context_free_internal(
	LatticeQueryContext *self
){
	if (self == NULL)
		return;
	g_main_context_unref(self->main);
	g_weak_ref_clear(&self->app);
	g_clear_object(&self->cancel);
	g_ptr_array_unref(self->demo_rows);
	g_ptr_array_unref(self->accounts);
	g_hash_table_unref(self->by_id);
	g_hash_table_unref(self->members);
	g_hash_table_unref(self->names);
	g_hash_table_unref(self->own_ids);
	g_ptr_array_unref(self->rooms);
	g_free(self->own_user_id);
	g_free(self);
}

/* Every room (LatticeQueryRoom*), the active account's first. */
GPtrArray *
lattice_query_context_get_rooms_internal(
	LatticeQueryContext *self
){
	return self->rooms;
}

LatticeQueryRoom *
lattice_query_context_lookup_room_internal(
	LatticeQueryContext *self,
	const gchar         *room_id
){
	return room_id != NULL ? g_hash_table_lookup(self->by_id, room_id) : NULL;
}

const gchar *
lattice_query_context_get_own_user_id_internal(
	LatticeQueryContext *self
){
	return self->own_user_id;
}

/* Whether @user_id is the user: any account that is open, not only the
 * active one or the one a row is of. */
gboolean
lattice_query_context_is_own_internal(
	LatticeQueryContext *self,
	const gchar         *user_id
){
	return user_id != NULL && g_hash_table_contains(self->own_ids, user_id);
}

/* ── Members (asked through the main loop) ───────────────────────────── */

/* Main loop: the room's member model, copied. */
static void
copy_members_on_main(
	MainCall *call
){
	LatticeQueryContext *self = call->context;
	g_autoptr(LatticeApp) app = g_weak_ref_get(&self->app);
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)member_free);
	GListModel *members = NULL;
	guint i;

	if (app == NULL)
		;   /* quitting: no members */
	else if (self->demo)
	{
		LatticeDemoSource *demo = lattice_app_get_demo_source_internal(app);

		members = demo != NULL ? lattice_demo_source_get_members(demo, call->room_id) : NULL;
	}
	else
	{
		LatticeAccountManager *manager = lattice_app_get_accounts(app);
		LatticeAccount *account = manager != NULL ? lattice_account_manager_find_room_account(manager, call->room_id)
		                                          : NULL;

		members = account != NULL ? lattice_account_get_members(account, call->room_id) : NULL;
	}
	for (i = 0; members != NULL && i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(members, i);
		LatticeQueryMember *copy = g_new0(LatticeQueryMember, 1);

		copy->user_id = g_strdup(lattice_member_get_user_id(member));
		copy->name = g_strdup(lattice_member_get_display_name(member));
		copy->power = lattice_member_get_power_level(member);
		copy->membership = lattice_member_get_membership(member);
		g_ptr_array_add(out, copy);
	}
	call->result = out;
	call->result_free = (GDestroyNotify)g_ptr_array_unref;
	main_call_leave(call, TRUE);
}

/*
 * lattice_query_context_get_members_internal:
 *
 * A room's members (LatticeQueryMember*), copied from the main loop once
 * per run; NULL when the room has none known or the run was cancelled.
 */
GPtrArray *
lattice_query_context_get_members_internal(
	LatticeQueryContext *self,
	const gchar         *room_id
){
	GPtrArray *members;
	MainCall *call;

	if (room_id == NULL)
		return NULL;
	members = g_hash_table_lookup(self->members, room_id);
	if (members != NULL)
		return members;
	call = main_call_new(copy_members_on_main);
	call->room_id = g_strdup(room_id);
	if (on_main(self, call) && call->result != NULL)
	{
		members = g_steal_pointer(&call->result);
		g_hash_table_insert(self->members, g_strdup(room_id), members);
	}
	main_call_unref(call);
	return members;
}

/*
 * lattice_query_context_member_name_internal:
 *
 * A sender's display name in a room, else their user id; cached for the
 * run (a query of thousands of rows asks for the same few people).
 */
const gchar *
lattice_query_context_member_name_internal(
	LatticeQueryContext *self,
	const gchar         *room_id,
	const gchar         *user_id
){
	g_autofree gchar *key = NULL;
	const gchar *cached;
	GPtrArray *members;
	gchar *name;
	guint i;

	if (user_id == NULL)
		return NULL;
	key = g_strconcat(room_id != NULL ? room_id : "", "\n", user_id, NULL);
	cached = g_hash_table_lookup(self->names, key);
	if (cached != NULL)
		return cached;
	name = NULL;
	members = lattice_query_context_get_members_internal(self, room_id);
	for (i = 0; members != NULL && i < members->len; i++)
	{
		LatticeQueryMember *member = g_ptr_array_index(members, i);

		if (g_strcmp0(member->user_id, user_id) == 0)
		{
			name = g_strdup(member->name);
			break;
		}
	}
	if (name == NULL || *name == '\0')
	{
		g_free(name);
		name = g_strdup(user_id);
	}
	g_hash_table_insert(self->names, g_steal_pointer(&key), name);
	return name;
}

/* ── Messages ────────────────────────────────────────────────────────── */

static void
hit_free(
	LatticeQueryHit *hit
){
	matrix_indexed_event_unref(hit->event);
	g_free(hit);
}

static gint
compare_hits_newest(
	gconstpointer a,
	gconstpointer b
){
	const LatticeQueryHit *x = *(LatticeQueryHit * const *)a;
	const LatticeQueryHit *y = *(LatticeQueryHit * const *)b;

	return matrix_indexed_event_compare(y->event, x->event);
}

static gint
compare_hits_oldest(
	gconstpointer a,
	gconstpointer b
){
	const LatticeQueryHit *x = *(LatticeQueryHit * const *)a;
	const LatticeQueryHit *y = *(LatticeQueryHit * const *)b;

	return matrix_indexed_event_compare(x->event, y->event);
}

static void
add_hit(
	LatticeQueryContext *self,
	GPtrArray           *hits,
	MatrixIndexedEvent  *event,
	const gchar         *account
){
	LatticeQueryHit *hit;
	LatticeQueryRoom *room;

	hit = g_new0(LatticeQueryHit, 1);
	hit->event = event;
	room = lattice_query_context_lookup_room_internal(self, matrix_indexed_event_get_room_id(event));
	/* the room table outlives the hits; else the account's own id */
	hit->account = room != NULL ? room->account : account;
	hit->own_store = g_strcmp0(hit->account, account) == 0;
	g_ptr_array_add(hits, hit);
}

static guint
hit_hash(
	gconstpointer key
){
	const LatticeQueryHit *hit = key;

	return g_str_hash(matrix_indexed_event_get_event_id(hit->event)) * 31 +
	       g_str_hash(matrix_indexed_event_get_room_id(hit->event));
}

static gboolean
hit_equal(
	gconstpointer a,
	gconstpointer b
){
	const LatticeQueryHit *x = a;
	const LatticeQueryHit *y = b;

	return strcmp(matrix_indexed_event_get_event_id(x->event), matrix_indexed_event_get_event_id(y->event)) == 0 &&
	       strcmp(matrix_indexed_event_get_room_id(x->event), matrix_indexed_event_get_room_id(y->event)) == 0;
}

/*
 * merge_accounts:
 *
 * Two signed-in accounts in one room both hold its messages: each is one
 * row, the one from the index of the account the row is said to be of,
 * whichever answered first.  Before the sort and the limit, so counts are
 * right and a limit is reached with that many messages.
 */
static void
merge_accounts(
	GPtrArray *hits
){
	g_autoptr(GHashTable) seen = g_hash_table_new(hit_hash, hit_equal);
	guint kept = 0;
	guint i;

	for (i = 0; i < hits->len; i++)
	{
		LatticeQueryHit *hit = g_ptr_array_index(hits, i);
		LatticeQueryHit *first = g_hash_table_lookup(seen, hit);

		if (first == NULL)
		{
			g_hash_table_add(seen, hit);
			hits->pdata[i] = hits->pdata[kept];
			hits->pdata[kept++] = hit;
		}
		else if (hit->own_store && !first->own_store)
		{
			/* the same message (the same key): only what is in it changes */
			MatrixIndexedEvent *event = first->event;

			first->event = hit->event;
			hit->event = event;
			first->own_store = TRUE;
		}
	}
	/* the duplicates were moved behind the kept ones; they are freed */
	g_ptr_array_set_size(hits, (gint)kept);
}

/* The answers of every account's index, gathered on the main loop. */
typedef struct
{
	MainCall  *call;
	gchar     *account;   /* the account the answer is for (owned by the context) */
} IndexAnswer;

static void
on_index_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	IndexAnswer *answer = user_data;
	MainCall *call = answer->call;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *account;
	guint i;

	rows = matrix_client_query_events_finish(MATRIX_CLIENT(source), result, &error);
	account = answer->account;   /* the context's, read only while the call is not abandoned */
	g_free(answer);
	if (!main_call_enter(call))
	{
		main_call_unref(call);
		return;
	}
	if (rows == NULL && call->error == NULL)
		call->error = g_steal_pointer(&error);
	else if (rows != NULL)
	{
		if (rows->len >= matrix_event_query_get_limit(call->query))
			call->truncated = TRUE;
		for (i = 0; i < rows->len; i++)
			add_hit(call->context, call->result, matrix_indexed_event_ref(g_ptr_array_index(rows, i)), account);
	}
	main_call_leave(call, --call->pending == 0);
	main_call_unref(call);
}

/* Main loop: asks every account's index (on matrix-glib's index thread). */
static void
query_indexes_on_main(
	MainCall *call
){
	LatticeQueryContext *self = call->context;
	guint i;

	call->pending = 1;   /* held until every query is out */
	for (i = 0; i < self->accounts->len; i++)
	{
		QueryAccount *account = g_ptr_array_index(self->accounts, i);
		g_autoptr(MatrixClient) client = g_weak_ref_get(&account->client);
		IndexAnswer *answer;

		if (client == NULL)
			continue;   /* signed out since the run started */
		answer = g_new0(IndexAnswer, 1);
		answer->call = call;
		answer->account = account->account;
		g_atomic_ref_count_inc(&call->refs);
		call->pending++;
		matrix_client_query_events_async(client, call->query, self->cancel, on_index_answered, answer);
	}
	main_call_leave(call, --call->pending == 0);
}

/*
 * lattice_query_context_find_events_internal:
 * @truncated: (out): set when a store had more matching rows than the
 *   query's limit (the answer is the newest, or oldest, limit rows)
 *
 * On the run's thread: the demo's copied messages are matched here; the
 * accounts' indexes are asked through the main loop and answer on
 * matrix-glib's index thread.  The rows are merged here.
 *
 * Returns: (element-type LatticeQueryHit): the hits, in @query's order
 */
GPtrArray *
lattice_query_context_find_events_internal(
	LatticeQueryContext *self,
	MatrixEventQuery    *query,
	gboolean            *truncated,
	GError             **error
){
	g_autoptr(GPtrArray) hits = NULL;
	guint limit;
	guint i;

	*truncated = FALSE;
	limit = matrix_event_query_get_limit(query);
	hits = g_ptr_array_new_with_free_func((GDestroyNotify)hit_free);
	if (self->demo)
	{
		for (i = 0; i < self->demo_rows->len; i++)
		{
			MatrixIndexedEvent *row = g_ptr_array_index(self->demo_rows, i);

			if (matrix_event_query_matches(query, row))
				add_hit(self, hits, matrix_indexed_event_ref(row), self->own_user_id);
		}
	}
	else if (self->accounts->len > 0)
	{
		MainCall *call = main_call_new(query_indexes_on_main);

		call->query = matrix_event_query_ref(query);
		/* the main loop fills our array; we read it once it is done */
		call->result = g_ptr_array_ref(hits);
		call->result_free = (GDestroyNotify)g_ptr_array_unref;
		if (!on_main(self, call))
		{
			main_call_unref(call);
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "The search was cancelled");
			return NULL;
		}
		*truncated = call->truncated;
		if (call->error != NULL)
		{
			g_propagate_error(error, g_steal_pointer(&call->error));
			main_call_unref(call);
			return NULL;
		}
		main_call_unref(call);
	}
	merge_accounts(hits);
	g_ptr_array_sort(hits, matrix_event_query_get_newest_first(query) ? compare_hits_newest : compare_hits_oldest);
	if (hits->len > limit)
	{
		g_ptr_array_set_size(hits, limit);
		*truncated = TRUE;
	}
	return g_steal_pointer(&hits);
}

/* ── The homeserver's search ─────────────────────────────────────────── */

typedef struct
{
	MainCall *call;
	gchar    *account;   /* the context's, as IndexAnswer */
} ServerAnswer;

/* @object's member @name if it is an object, else NULL (untrusted JSON) */
static JsonObject *
member_object(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

/* @object's member @name if it is an array, else NULL */
static JsonArray *
member_array(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

/* @object's member @name if it is a string, else NULL */
static const gchar *
member_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING
	       ? json_node_get_string(node) : NULL;
}

/* One account's /search answer: its results, as rows, into the hits. */
static void
on_server_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ServerAnswer *answer = user_data;
	MainCall *call = answer->call;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *account;
	JsonObject *events;
	JsonArray *results;
	guint n;
	guint i;

	root = matrix_client_search_messages_finish(MATRIX_CLIENT(source), result, &error);
	account = answer->account;
	g_free(answer);
	if (!main_call_enter(call))
	{
		main_call_unref(call);
		return;
	}
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
	{
		if (call->error == NULL)
			call->error = error != NULL ? g_steal_pointer(&error)
			                            : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED,
			                                                  "The server's search answer is malformed");
		main_call_leave(call, --call->pending == 0);
		main_call_unref(call);
		return;
	}
	/* search_categories.room_events.results[].result: untrusted, bounded */
	events = member_object(member_object(json_node_get_object(root), "search_categories"), "room_events");
	results = member_array(events, "results");
	n = results != NULL ? MIN(json_array_get_length(results), 100) : 0;
	if (member_string(events, "next_batch") != NULL)
		call->truncated = TRUE;
	for (i = 0; i < n; i++)
	{
		JsonNode *item = json_array_get_element(results, i);
		JsonObject *hit;
		JsonObject *event_json;
		const gchar *room_id;
		g_autoptr(JsonNode) node = NULL;
		g_autoptr(MatrixEvent) event = NULL;
		MatrixIndexedEvent *row;

		if (!JSON_NODE_HOLDS_OBJECT(item))
			continue;
		hit = json_node_get_object(item);
		event_json = member_object(hit, "result");
		room_id = member_string(event_json, "room_id");
		if (room_id == NULL || !matrix_id_is_valid_room_id(room_id))
			continue;
		node = json_node_new(JSON_NODE_OBJECT);
		json_node_set_object(node, event_json);
		event = matrix_event_new_from_json(node, room_id, NULL);
		/* the server cannot read encrypted rooms; never trust it to say so */
		if (event == NULL || MATRIX_IS_ENCRYPTED_EVENT(event))
			continue;
		row = matrix_indexed_event_new_from_event(event);
		if (row == NULL)
			continue;
		if (matrix_event_query_matches(call->query, row))
			add_hit(call->context, call->result, row, account);
		else
			matrix_indexed_event_unref(row);
	}
	main_call_leave(call, --call->pending == 0);
	main_call_unref(call);
}

/* Main loop: asks every account's homeserver. */
static void
query_servers_on_main(
	MainCall *call
){
	LatticeQueryContext *self = call->context;
	const gchar * const *rooms;
	guint limit;
	guint i;

	rooms = matrix_event_query_get_rooms(call->query);
	if (rooms != NULL && (rooms[0] == NULL || g_strv_length((gchar **)rooms) > MATRIX_CLIENT_SEARCH_MAX_ROOMS))
		rooms = NULL;
	limit = MIN(matrix_event_query_get_limit(call->query), 100);
	call->pending = 1;
	for (i = 0; i < self->accounts->len; i++)
	{
		QueryAccount *account = g_ptr_array_index(self->accounts, i);
		g_autoptr(MatrixClient) client = g_weak_ref_get(&account->client);
		ServerAnswer *answer;

		if (client == NULL)
			continue;
		answer = g_new0(ServerAnswer, 1);
		answer->call = call;
		answer->account = account->account;
		g_atomic_ref_count_inc(&call->refs);
		call->pending++;
		matrix_client_search_messages_async(client, matrix_event_query_get_text(call->query), rooms, limit, NULL,
		                                    self->cancel, on_server_answered, answer);
	}
	main_call_leave(call, --call->pending == 0);
}

/*
 * lattice_query_context_search_server_internal:
 * @truncated: (out): set when a server had more results than one page
 *
 * On the run's thread: asks every account's homeserver (POST /search)
 * for @query's text, in @query's rooms, through the main loop; the other
 * conditions of @query are applied to what comes back.  The search
 * words leave this computer; encrypted rooms never match (the server
 * cannot read them, and encrypted events are dropped if it sends any).
 * Refused when search.server is never, for a saved query (a smart
 * folder, a dashboard widget: only a run the user starts may ask the
 * server), without a text to search for, and in the demo (no server).
 *
 * Returns: (element-type LatticeQueryHit): the hits, newest first
 */
GPtrArray *
lattice_query_context_search_server_internal(
	LatticeQueryContext *self,
	MatrixEventQuery    *query,
	gboolean            *truncated,
	GError             **error
){
	g_autoptr(GPtrArray) hits = NULL;
	MainCall *call;

	*truncated = FALSE;
	if (!self->server_search)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "Searching the server is turned off (search.server is never), or this is a "
		                    "saved query: smart folders and dashboards never ask the server");
		return NULL;
	}
	if (matrix_event_query_get_text(query) == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "server_messages needs words to search for: filter contains(body, \"words\")");
		return NULL;
	}
	hits = g_ptr_array_new_with_free_func((GDestroyNotify)hit_free);
	if (self->demo || self->accounts->len == 0)
		return g_steal_pointer(&hits);
	call = main_call_new(query_servers_on_main);
	call->query = matrix_event_query_ref(query);
	call->result = g_ptr_array_ref(hits);
	call->result_free = (GDestroyNotify)g_ptr_array_unref;
	if (!on_main(self, call))
	{
		main_call_unref(call);
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "The search was cancelled");
		return NULL;
	}
	*truncated = call->truncated;
	if (call->error != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&call->error));
		main_call_unref(call);
		return NULL;
	}
	main_call_unref(call);
	merge_accounts(hits);
	g_ptr_array_sort(hits, compare_hits_newest);
	return g_steal_pointer(&hits);
}

/* ── Names to ids ────────────────────────────────────────────────────── */

/*
 * lattice_query_resolve_room_internal:
 *
 * A room id for what a person types: an id of a known room as it is,
 * else the room whose name equals @name ignoring case (a leading # is
 * ignored), else the first whose name contains it.  NULL when none does.
 * Reads the copied rooms only.
 */
gchar *
lattice_query_resolve_room_internal(
	LatticeQueryContext *self,
	const gchar         *name
){
	g_autofree gchar *want = NULL;
	guint i;

	if (name == NULL || *name == '\0')
		return NULL;
	if (name[0] == '!' && lattice_query_context_lookup_room_internal(self, name) != NULL)
		return g_strdup(name);
	want = g_utf8_casefold(name[0] == '#' ? name + 1 : name, -1);
	for (i = 0; i < self->rooms->len; i++)
	{
		LatticeQueryRoom *room = g_ptr_array_index(self->rooms, i);
		g_autofree gchar *have = room->name != NULL ? g_utf8_casefold(room->name, -1) : NULL;

		if (have != NULL && strcmp(have, want) == 0)
			return g_strdup(room->room_id);
	}
	for (i = 0; i < self->rooms->len; i++)
	{
		LatticeQueryRoom *room = g_ptr_array_index(self->rooms, i);
		g_autofree gchar *have = room->name != NULL ? g_utf8_casefold(room->name, -1) : NULL;

		if (have != NULL && strstr(have, want) != NULL)
			return g_strdup(room->room_id);
	}
	return NULL;
}

/*
 * lattice_query_resolve_user_internal:
 *
 * A user id for what a person types: a user id as it is, else the member
 * (of any room) whose display name or user name ("alice" of
 * @alice:example.org) equals @name ignoring case, else the first whose
 * display name contains it.  NULL when none does.  Members come through
 * the main loop, a room at a time, cached for the run.
 */
gchar *
lattice_query_resolve_user_internal(
	LatticeQueryContext *self,
	const gchar         *name
){
	g_autofree gchar *want = NULL;
	g_autofree gchar *partial = NULL;
	guint r;

	if (name == NULL || *name == '\0')
		return NULL;
	if (name[0] == '@' && strchr(name, ':') != NULL)
		return g_strdup(name);
	want = g_utf8_casefold(name[0] == '@' ? name + 1 : name, -1);
	for (r = 0; r < self->rooms->len; r++)
	{
		LatticeQueryRoom *room = g_ptr_array_index(self->rooms, r);
		GPtrArray *members = lattice_query_context_get_members_internal(self, room->room_id);
		guint i;

		if (self->cancel != NULL && g_cancellable_is_cancelled(self->cancel))
			return NULL;
		for (i = 0; members != NULL && i < members->len; i++)
		{
			LatticeQueryMember *member = g_ptr_array_index(members, i);
			g_autofree gchar *display_fold = member->name != NULL ? g_utf8_casefold(member->name, -1) : NULL;
			g_autofree gchar *local = NULL;
			const gchar *colon;

			if (member->user_id == NULL)
				continue;
			colon = strchr(member->user_id, ':');
			local = colon != NULL && member->user_id[0] == '@'
			        ? g_utf8_casefold(member->user_id + 1, colon - member->user_id - 1) : NULL;
			if ((local != NULL && strcmp(local, want) == 0) ||
			    (display_fold != NULL && strcmp(display_fold, want) == 0))
				return g_strdup(member->user_id);
			if (partial == NULL && display_fold != NULL && strstr(display_fold, want) != NULL)
				partial = g_strdup(member->user_id);
		}
	}
	return g_steal_pointer(&partial);
}
