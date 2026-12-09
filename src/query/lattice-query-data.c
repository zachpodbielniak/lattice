/* lattice-query-data.c - what search queries read: rooms, members, messages
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeQueryContext gathers, once per query run, what the sources
 * read, from every signed-in account (a query searches all of them) or
 * from the offline demo:
 *
 *   rooms     the room lists (name, flags, counts, spaces)
 *   members   each room's member list, read when a row needs a name
 *   messages  the event index of each account's encrypted store
 *             (matrix_client_query_events()); the demo's timelines are
 *             matched with the same rules (matrix_event_query_matches())
 *
 * Results from several accounts are merged newest first and cut to the
 * query's limit, like one store would.
 */

#include "lattice.h"
#include "query/lattice-query-private.h"
#include "account/lattice-account-private.h"
#include "core/lattice-app-groups-private.h"

#include <string.h>

struct _LatticeQueryContext
{
	LatticeApp        *app;
	LatticeDemoSource *demo;        /* the demo, or NULL */
	GPtrArray         *accounts;    /* LatticeAccount*, signed in */
	GPtrArray         *rooms;       /* LatticeQueryRoom* */
	GHashTable        *by_id;       /* room id -> LatticeQueryRoom* (borrowed) */
	GHashTable        *room_account;/* room id -> LatticeAccount* (borrowed) */
	GHashTable        *names;       /* "room\nuser" -> display name (cache) */
	gchar             *own_user_id;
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

/* Adds every room of @list (a LatticeRoomListModel) for @account. */
static void
add_rooms(
	LatticeQueryContext  *self,
	LatticeRoomListModel *list,
	LatticeAccount       *account,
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
		if (account != NULL)
			g_hash_table_insert(self->room_account, room->room_id, account);
	}
}

/*
 * lattice_query_context_new_internal:
 *
 * Reads the room lists of the demo, or of every signed-in account (the
 * active one first, so its rooms win if two accounts share one).
 */
LatticeQueryContext *
lattice_query_context_new_internal(
	LatticeApp *app
){
	LatticeQueryContext *self;
	LatticeAccountManager *manager;
	LatticeAccount *active;

	self = g_new0(LatticeQueryContext, 1);
	self->app = g_object_ref(app);
	self->accounts = g_ptr_array_new_with_free_func(g_object_unref);
	self->rooms = g_ptr_array_new_with_free_func((GDestroyNotify)room_free);
	self->by_id = g_hash_table_new(g_str_hash, g_str_equal);
	self->room_account = g_hash_table_new(g_str_hash, g_str_equal);
	self->names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	self->demo = lattice_app_get_demo_source_internal(app);
	if (self->demo != NULL)
	{
		g_object_ref(self->demo);
		self->own_user_id = g_strdup(lattice_demo_source_get_own_user_id(self->demo));
		add_rooms(self, lattice_demo_source_get_rooms(self->demo), NULL, self->own_user_id);
		return self;
	}

	manager = lattice_app_get_accounts(app);
	active = manager != NULL ? lattice_account_manager_get_active(manager) : NULL;
	if (active != NULL && lattice_account_get_bridge_internal(active) != NULL)
		g_ptr_array_add(self->accounts, g_object_ref(active));
	if (manager != NULL)
	{
		GListModel *all = lattice_account_manager_get_accounts(manager);
		guint i;

		for (i = 0; i < g_list_model_get_n_items(all); i++)
		{
			g_autoptr(LatticeAccount) account = g_list_model_get_item(all, i);

			/* signed in, or opened read-only (lattice --query) */
			if (account != active && lattice_account_get_bridge_internal(account) != NULL)
				g_ptr_array_add(self->accounts, g_object_ref(account));
		}
	}
	if (active != NULL)
		self->own_user_id = g_strdup(lattice_account_get_user_id(active));
	else if (self->accounts->len > 0)
		self->own_user_id = g_strdup(lattice_account_get_user_id(g_ptr_array_index(self->accounts, 0)));
	{
		guint i;

		for (i = 0; i < self->accounts->len; i++)
		{
			LatticeAccount *account = g_ptr_array_index(self->accounts, i);

			add_rooms(self, lattice_account_get_rooms(account), account, lattice_account_get_user_id(account));
		}
	}
	return self;
}

void
lattice_query_context_free_internal(
	LatticeQueryContext *self
){
	if (self == NULL)
		return;
	g_clear_object(&self->app);
	g_clear_object(&self->demo);
	g_ptr_array_unref(self->accounts);
	g_hash_table_unref(self->by_id);
	g_hash_table_unref(self->room_account);
	g_hash_table_unref(self->names);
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

/* The member list of a room (LatticeMember), from its account. */
GListModel *
lattice_query_context_get_members_internal(
	LatticeQueryContext *self,
	const gchar         *room_id
){
	LatticeAccount *account;

	if (room_id == NULL)
		return NULL;
	if (self->demo != NULL)
		return lattice_demo_source_get_members(self->demo, room_id);
	account = g_hash_table_lookup(self->room_account, room_id);
	return account != NULL ? lattice_account_get_members(account, room_id) : NULL;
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
	GListModel *members;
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
	for (i = 0; members != NULL && i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(members, i);

		if (g_strcmp0(lattice_member_get_user_id(member), user_id) == 0)
		{
			name = g_strdup(lattice_member_get_display_name(member));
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

const gchar *
lattice_query_context_get_own_user_id_internal(
	LatticeQueryContext *self
){
	return self->own_user_id;
}

/* ── Messages ────────────────────────────────────────────────────────── */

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
	const gchar *mxc;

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
	mxc = lattice_timeline_item_get_media_mxc(item);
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
hit_free(
	LatticeQueryHit *hit
){
	matrix_indexed_event_unref(hit->event);
	g_free(hit);
}

static void
add_hit(
	LatticeQueryContext *self,
	GPtrArray           *hits,
	MatrixIndexedEvent  *event
){
	LatticeQueryHit *hit;
	LatticeQueryRoom *room;

	hit = g_new0(LatticeQueryHit, 1);
	hit->event = event;
	room = lattice_query_context_lookup_room_internal(self, matrix_indexed_event_get_room_id(event));
	hit->account = room != NULL ? room->account : self->own_user_id;
	g_ptr_array_add(hits, hit);
}

/* The demo's messages matching @query, as the event index would answer. */
static void
demo_events(
	LatticeQueryContext *self,
	MatrixEventQuery    *query,
	GPtrArray           *hits
){
	guint r;

	for (r = 0; r < self->rooms->len; r++)
	{
		LatticeQueryRoom *room = g_ptr_array_index(self->rooms, r);
		LatticeTimelineModel *timeline;
		guint n;
		guint i;

		timeline = lattice_demo_source_get_timeline(self->demo, room->room_id);
		if (timeline == NULL)
			continue;
		n = g_list_model_get_n_items(G_LIST_MODEL(timeline));
		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);
			MatrixIndexedEvent *row;

			row = demo_row(room->room_id, item);
			if (row == NULL)
				continue;
			if (matrix_event_query_matches(query, row))
				add_hit(self, hits, row);
			else
				matrix_indexed_event_unref(row);
		}
	}
}

/*
 * lattice_query_context_find_events_internal:
 * @truncated: (out): set when a store had more matching rows than the
 *   query's limit (the answer is the newest, or oldest, limit rows)
 *
 * Asks every account's event index (or the demo) and merges.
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
	if (self->demo != NULL)
		demo_events(self, query, hits);
	for (i = 0; i < self->accounts->len; i++)
	{
		LatticeAccount *account = g_ptr_array_index(self->accounts, i);
		MatrixClient *client = lattice_account_get_client_internal(account);
		g_autoptr(GPtrArray) rows = NULL;
		guint j;

		if (client == NULL || !matrix_client_get_index_events(client))
			continue;
		rows = matrix_client_query_events(client, query, error);
		if (rows == NULL)
			return NULL;
		if (rows->len >= limit)
			*truncated = TRUE;
		for (j = 0; j < rows->len; j++)
			add_hit(self, hits, matrix_indexed_event_ref(g_ptr_array_index(rows, j)));
	}
	g_ptr_array_sort(hits, matrix_event_query_get_newest_first(query) ? compare_hits_newest : compare_hits_oldest);
	if (hits->len > limit)
	{
		g_ptr_array_set_size(hits, limit);
		*truncated = TRUE;
	}
	return g_steal_pointer(&hits);
}

/* ── Names to ids ────────────────────────────────────────────────────── */

/*
 * lattice_query_resolve_room_internal:
 *
 * A room id for what a person types: an id or alias as it is, else the
 * room whose name equals @name ignoring case, else the first whose name
 * contains it.  NULL when none does.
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
 * display name contains it.  NULL when none does.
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
		GListModel *members = lattice_query_context_get_members_internal(self, room->room_id);
		guint i;

		for (i = 0; members != NULL && i < g_list_model_get_n_items(members); i++)
		{
			g_autoptr(LatticeMember) member = g_list_model_get_item(members, i);
			const gchar *id = lattice_member_get_user_id(member);
			const gchar *display = lattice_member_get_display_name(member);
			g_autofree gchar *display_fold = display != NULL ? g_utf8_casefold(display, -1) : NULL;
			g_autofree gchar *local = NULL;
			const gchar *colon;

			if (id == NULL)
				continue;
			colon = strchr(id, ':');
			local = colon != NULL && id[0] == '@' ? g_utf8_casefold(id + 1, colon - id - 1) : NULL;
			if ((local != NULL && strcmp(local, want) == 0) ||
			    (display_fold != NULL && strcmp(display_fold, want) == 0))
				return g_strdup(id);
			if (partial == NULL && display_fold != NULL && strstr(display_fold, want) != NULL)
				partial = g_strdup(id);
		}
	}
	return g_steal_pointer(&partial);
}
