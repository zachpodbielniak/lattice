/* lattice-daemon-watch.c - one account, mirrored to the clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The daemon has the account's real models (fed by the sync bridge).  A
 * watch follows them and tells the clients what changed:
 *
 *   everybody        the account's state, the room list
 *   who opened it    a room's timeline, members, details, threads
 *
 * Changes are gathered and leave once per turn of the main loop, so a
 * sync that touches a hundred rooms is a handful of messages.  A client
 * that opens something gets all of it first and the changes after, on the
 * same connection, so it never misses one or sees one twice.
 */

#include "lattice.h"
#include "account/lattice-account-data-private.h"
#include "account/lattice-account-private.h"
#include "account/lattice-notification-settings-private.h"
#include "ipc/lattice-daemon-private.h"
#include "model/lattice-room-list-item-private.h"
#include "model/lattice-scheduled-private.h"
#include "model/lattice-held-private.h"

/* how much goes into one message */
#define ROOMS_PER_MESSAGE   (200)
#define CHANGES_PER_MESSAGE (200)
#define MEMBERS_PER_MESSAGE (500)

typedef enum
{
	OPEN_TIMELINE,
	OPEN_MEMBERS,
	OPEN_ROOM,
	OPEN_THREADS,
	OPEN_LIVE
} OpenKind;

/* Something of a room at least one client has open. */
typedef struct
{
	LatticeWatch *watch;     /* borrowed */
	OpenKind      kind;
	gchar        *room_id;
	gchar        *root_id;   /* the thread, for a thread's timeline */
	GObject      *model;     /* LatticeTimelineModel, GListModel, LatticeRoom */
	GPtrArray    *peers;     /* LatticePeer (borrowed) */
	JsonArray    *pending;   /* changes not sent yet, or NULL */
	gboolean      dirty;     /* the room's details, the thread list */
	gboolean      older;     /* what the peers were told about older history */
	GPtrArray    *shares;    /* LatticeLiveLocation followed, or NULL */
} Open;

struct _LatticeWatch
{
	LatticeDaemon        *daemon;       /* borrowed */
	LatticeAccount       *account;
	LatticeRoomListModel *rooms;
	GHashTable           *changed;      /* room ids to send again */
	GHashTable           *removed;      /* room ids that went */
	gboolean              groups;       /* the groups changed */
	gboolean              state;        /* the account changed */
	GHashTable           *open;         /* "kind\nroom\nthread" -> Open */
	GHashTable           *controllers;  /* "room\nthread" -> LatticeChatController */
	LatticeSecurityWatch *security;
	LatticeCallsWatch    *calls;
	LatticeNotificationSettings *settings;  /* or NULL while signed out */
	gboolean              rules;        /* the notification settings, data or scheduled messages changed */
	MatrixClient         *client;       /* whose account data is followed, or NULL */
	LatticeAccountData   *data;         /* lattice's own, or NULL */
	GListModel           *scheduled;    /* the messages that wait, or NULL */
	GHashTable           *emotes;       /* room id ("": own) -> GListModel: packs asked about */
	guint                 flush_id;
};

/* ── sending ─────────────────────────────────────────────────────────── */

static gboolean
on_flush(
	gpointer user_data
){
	LatticeWatch *self = user_data;

	self->flush_id = 0;
	lattice_watch_flush(self);
	return G_SOURCE_REMOVE;
}

static void
queue_flush(
	LatticeWatch *self
){
	/* below GTK's and GIO's own work, above idle: after the sync chunk
	 * that is being applied, before anything lazy */
	if (self->flush_id == 0)
		self->flush_id = g_idle_add_full(G_PRIORITY_HIGH_IDLE, on_flush, self, NULL);
}

static JsonObject *
params_new(
	LatticeWatch *self
){
	JsonObject *params = json_object_new();

	lattice_ipc_set_string(params, "account", lattice_account_get_user_id(self->account));
	return params;
}

static JsonObject *
open_params(
	Open *open
){
	JsonObject *params = params_new(open->watch);

	lattice_ipc_set_string(params, "room", open->room_id);
	lattice_ipc_set_string(params, "thread", open->root_id);
	return params;
}

/* @params (taken) to every client that has it open, or to @only. */
static void
open_send(
	Open        *open,
	LatticePeer *only,
	const gchar *event,
	JsonObject  *params
){
	guint i;

	if (only != NULL)
		lattice_ipc_link_notify(only->link, event, json_object_ref(params));
	for (i = 0; only == NULL && i < open->peers->len; i++)
	{
		LatticePeer *peer = open->peers->pdata[i];

		lattice_ipc_link_notify(peer->link, event, json_object_ref(params));
	}
	json_object_unref(params);
}

/* ── timelines ───────────────────────────────────────────────────────── */

/* Not "a page may be asked for now": while one is on its way there is
 * still more, and each client knows about its own request. */
static gboolean
timeline_has_more(
	Open *open
){
	return lattice_account_has_older_internal(open->watch->account, open->room_id, open->root_id);
}

/* The changes (taken) as timeline.changes messages of a bounded size. */
static void
send_changes(
	Open        *open,
	LatticePeer *only,
	JsonArray   *changes
){
	guint n = json_array_get_length(changes);
	guint at = 0;
	gboolean older = timeline_has_more(open);

	/* what one of several was told says nothing about the others */
	if (only == NULL || open->peers->len < 2)
		open->older = older;
	do
	{
		JsonObject *params = open_params(open);
		JsonArray *part = json_array_new();
		guint i;

		for (i = 0; i < CHANGES_PER_MESSAGE && at < n; i++, at++)
			json_array_add_object_element(part, json_object_ref(json_array_get_object_element(changes, at)));
		json_object_set_array_member(params, "changes", part);
		json_object_set_boolean_member(params, "older", older);
		open_send(open, only, "timeline.changes", params);
	}
	while (at < n);
	json_array_unref(changes);
}

static void
on_timeline_change(
	const LatticeTimelineChange *change,
	gpointer                     user_data
){
	Open *open = user_data;

	if (open->pending == NULL)
		open->pending = json_array_new();
	json_array_add_object_element(open->pending, lattice_ipc_change_to_json(change));
	queue_flush(open->watch);
}

static void
collect_change(
	const LatticeTimelineChange *change,
	gpointer                     user_data
){
	json_array_add_object_element(user_data, lattice_ipc_change_to_json(change));
}

/* ── members ─────────────────────────────────────────────────────────── */

static void on_member_notify(GObject *member, GParamSpec *pspec, gpointer user_data);

static void
follow_member(
	Open    *open,
	gpointer member
){
	/* a room of thousands is not followed one by one: its members are
	 * sent again when the list changes */
	if (g_list_model_get_n_items(G_LIST_MODEL(open->model)) <= MEMBERS_PER_MESSAGE)
	{
		g_signal_handlers_disconnect_by_data(member, open);
		g_signal_connect(member, "notify", G_CALLBACK(on_member_notify), open);
	}
}

static void
queue_splice(
	Open  *open,
	guint  position,
	guint  removed,
	guint  added
){
	GListModel *members = G_LIST_MODEL(open->model);

	if (open->pending == NULL)
		open->pending = json_array_new();
	/* in pieces: the first takes the old ones out */
	do
	{
		JsonObject *splice = json_object_new();
		JsonArray *list = json_array_new();
		guint n = MIN(added, MEMBERS_PER_MESSAGE);
		guint i;

		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticeMember) member = g_list_model_get_item(members, position + i);

			follow_member(open, member);
			json_array_add_object_element(list, lattice_ipc_member_to_json(member));
		}
		json_object_set_int_member(splice, "position", position);
		json_object_set_int_member(splice, "removed", removed);
		json_object_set_array_member(splice, "added", list);
		json_array_add_object_element(open->pending, splice);
		position += n;
		added -= n;
		removed = 0;
	}
	while (added > 0);
}

static void
on_members_changed(
	GListModel *members,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	Open *open = user_data;

	(void)members;
	queue_splice(open, position, removed, added);
	queue_flush(open->watch);
}

/* One member's trust, presence or power level: the row again. */
static void
on_member_notify(
	GObject    *member,
	GParamSpec *pspec,
	gpointer    user_data
){
	Open *open = user_data;
	GListModel *members = G_LIST_MODEL(open->model);
	guint n = g_list_model_get_n_items(members);
	guint i;

	(void)pspec;
	for (i = 0; i < n; i++)
	{
		g_autoptr(GObject) item = g_list_model_get_item(members, i);

		if (item == member)
		{
			queue_splice(open, i, 1, 1);
			queue_flush(open->watch);
			return;
		}
	}
	/* no longer in the list */
	g_signal_handlers_disconnect_by_data(member, open);
}

static void
send_splices(
	Open        *open,
	LatticePeer *only,
	JsonArray   *splices
){
	guint i;

	for (i = 0; i < json_array_get_length(splices); i++)
	{
		JsonObject *params = open_params(open);

		json_object_set_object_member(params, "splice", json_object_ref(json_array_get_object_element(splices, i)));
		open_send(open, only, "members.splice", params);
	}
	json_array_unref(splices);
}

/* ── a room's details, its threads ───────────────────────────────────── */

/* The room's own widgets, as the events they are (the dashboard reads
 * them, lattice-widget-matrix.c). */
static JsonArray *
room_widgets(
	LatticeRoom *room
){
	static const gchar *const types[] = { "m.widget", "im.vector.modular.widgets", NULL };
	MatrixRoom *matrix = lattice_room_get_matrix_room_internal(room);
	JsonArray *list = json_array_new();
	guint t;
	guint i;

	for (t = 0; matrix != NULL && types[t] != NULL; t++)
	{
		g_autoptr(GListModel) events = matrix_room_get_state_events(matrix, types[t]);

		for (i = 0; events != NULL && i < MIN(g_list_model_get_n_items(events), 100); i++)
		{
			g_autoptr(MatrixEvent) event = g_list_model_get_item(events, i);
			g_autofree gchar *text = matrix_event_to_json_string(event);

			if (text != NULL)
				json_array_add_string_element(list, text);
		}
	}
	return list;
}

static JsonObject *
room_details(
	LatticeRoom *room
){
	JsonObject *object = json_object_new();
	JsonArray *can = json_array_new();
	g_auto(GStrv) pinned = lattice_room_get_pinned_events(room);
	GEnumClass *permissions = g_type_class_ref(LATTICE_TYPE_ROOM_PERMISSION);
	guint i;

	lattice_ipc_set_string(object, "room_id", lattice_room_get_room_id(room));
	lattice_ipc_set_string(object, "display_name", lattice_room_get_display_name(room));
	lattice_ipc_set_string(object, "name", lattice_room_get_name(room));
	lattice_ipc_set_string(object, "topic", lattice_room_get_topic(room));
	lattice_ipc_set_string(object, "avatar_mxc", lattice_room_get_avatar_mxc(room));
	lattice_ipc_set_string(object, "canonical_alias", lattice_room_get_canonical_alias(room));
	{
		g_auto(GStrv) others = lattice_room_get_other_addresses(room);

		lattice_ipc_set_strv(object, "other_addresses", (const gchar * const *)others);
	}
	json_object_set_boolean_member(object, "encrypted", lattice_room_get_encrypted(room));
	lattice_ipc_set_enum(object, "join_rule", LATTICE_TYPE_JOIN_RULE, (gint)lattice_room_get_join_rule(room));
	lattice_ipc_set_enum(object, "history_visibility", LATTICE_TYPE_HISTORY_VISIBILITY,
	                     (gint)lattice_room_get_history_visibility(room));
	json_object_set_boolean_member(object, "guest_access", lattice_room_get_guest_access(room));
	lattice_ipc_set_enum(object, "membership", LATTICE_TYPE_MEMBERSHIP, (gint)lattice_room_get_membership(room));
	json_object_set_boolean_member(object, "direct", lattice_room_get_is_direct(room));
	json_object_set_boolean_member(object, "space", lattice_room_get_is_space(room));
	json_object_set_int_member(object, "joined_members", lattice_room_get_joined_member_count(room));
	json_object_set_int_member(object, "own_power_level", lattice_room_get_own_power_level(room));
	/* what the account may do there, decided here: a client only asks */
	for (i = 0; i < permissions->n_values; i++)
	{
		if (lattice_room_can(room, (LatticeRoomPermission)permissions->values[i].value))
			json_array_add_string_element(can, permissions->values[i].value_nick);
	}
	g_type_class_unref(permissions);
	json_object_set_array_member(object, "can", can);
	lattice_ipc_set_strv(object, "pinned", (const gchar * const *)pinned);
	json_object_set_array_member(object, "widgets", room_widgets(room));
	json_object_set_boolean_member(object, "tombstoned", lattice_room_get_tombstoned(room));
	lattice_ipc_set_string(object, "tombstone", lattice_room_get_tombstone_message(room));
	lattice_ipc_set_string(object, "successor", lattice_room_get_successor_id(room));
	lattice_ipc_set_string(object, "predecessor", lattice_room_get_predecessor_id(room));
	lattice_ipc_set_string(object, "version", lattice_room_get_room_version(room));
	{
		g_auto(GStrv) children = lattice_room_get_space_children(room);
		g_auto(GStrv) allowed = lattice_room_get_allowed_rooms(room);
		g_auto(GStrv) allow = NULL;
		g_auto(GStrv) deny = NULL;
		gboolean ip = FALSE;

		lattice_ipc_set_strv(object, "children", (const gchar * const *)children);
		lattice_ipc_set_strv(object, "allowed_rooms", (const gchar * const *)allowed);
		if (lattice_room_get_server_acl(room, &allow, &deny, &ip))
		{
			JsonObject *acl = json_object_new();

			lattice_ipc_set_strv(acl, "allow", (const gchar * const *)allow);
			lattice_ipc_set_strv(acl, "deny", (const gchar * const *)deny);
			json_object_set_boolean_member(acl, "ip_literals", ip);
			json_object_set_object_member(object, "server_acl", acl);
		}
	}
	return object;
}

static void
on_room_details_changed(
	LatticeRoom *room,
	gpointer     user_data
){
	Open *open = user_data;

	(void)room;
	open->dirty = TRUE;
	queue_flush(open->watch);
}

static void
on_threads_changed(
	GListModel *threads,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	Open *open = user_data;

	(void)threads;
	(void)position;
	(void)removed;
	(void)added;
	open->dirty = TRUE;
	queue_flush(open->watch);
}

static JsonArray *
thread_list(
	Open *open
){
	GListModel *threads = G_LIST_MODEL(open->model);
	JsonArray *list = json_array_new();
	guint i;

	for (i = 0; i < g_list_model_get_n_items(threads); i++)
	{
		g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, i);

		json_array_add_object_element(list, lattice_ipc_thread_to_json(thread));
	}
	return list;
}

static void
on_live_notify(
	GObject    *share,
	GParamSpec *pspec,
	gpointer    user_data
){
	Open *open = user_data;

	(void)share;
	(void)pspec;
	open->dirty = TRUE;
	queue_flush(open->watch);
}

static void
drop_shares(
	Open *open
){
	guint i;

	for (i = 0; open->shares != NULL && i < open->shares->len; i++)
		g_signal_handlers_disconnect_by_data(open->shares->pdata[i], open);
	g_clear_pointer(&open->shares, g_ptr_array_unref);
}

static JsonArray *
live_list(
	Open *open
){
	GListModel *shares = G_LIST_MODEL(open->model);
	JsonArray *list = json_array_new();
	guint i;

	drop_shares(open);
	open->shares = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < g_list_model_get_n_items(shares); i++)
	{
		g_autoptr(LatticeLiveLocation) share = g_list_model_get_item(shares, i);
		LatticeLocation *location = lattice_live_location_get_location(share);
		JsonObject *o = json_object_new();

		/* where it moves to */
		g_signal_connect(share, "notify", G_CALLBACK(on_live_notify), open);
		g_ptr_array_add(open->shares, g_object_ref(share));
		lattice_ipc_set_string(o, "id", lattice_live_location_get_share_id(share));
		lattice_ipc_set_string(o, "user_id", lattice_live_location_get_user_id(share));
		lattice_ipc_set_string(o, "name", lattice_live_location_get_display_name(share));
		lattice_ipc_set_string(o, "description", lattice_live_location_get_description(share));
		json_object_set_int_member(o, "started", lattice_live_location_get_started(share));
		json_object_set_int_member(o, "expires", lattice_live_location_get_expires(share));
		json_object_set_boolean_member(o, "own", lattice_live_location_get_own(share));
		json_object_set_int_member(o, "updated", lattice_live_location_get_updated(share));
		if (location != NULL)
		{
			g_autofree gchar *geo = lattice_location_dup_geo_uri(location);

			lattice_ipc_set_string(o, "geo_uri", geo);
		}
		json_array_add_object_element(list, o);
	}
	return list;
}

static void
send_dirty(
	Open        *open,
	LatticePeer *only
){
	JsonObject *params = open_params(open);

	if (open->kind == OPEN_ROOM)
	{
		json_object_set_object_member(params, "details", room_details(LATTICE_ROOM(open->model)));
		open_send(open, only, "room.details", params);
	}
	else if (open->kind == OPEN_LIVE)
	{
		json_object_set_array_member(params, "shares", live_list(open));
		open_send(open, only, "room.live", params);
	}
	else
	{
		json_object_set_array_member(params, "threads", thread_list(open));
		open_send(open, only, "threads.list", params);
	}
}

/* ── opening ─────────────────────────────────────────────────────────── */

static void
open_free(
	gpointer data
){
	Open *open = data;

	if (open->kind == OPEN_TIMELINE)
	{
		LatticeTimelineJournal *journal =
			lattice_timeline_model_get_journal_internal(LATTICE_TIMELINE_MODEL(open->model));

		if (journal != NULL)
			lattice_timeline_journal_set_observer(journal, NULL, NULL);
	}
	else if (open->kind == OPEN_MEMBERS)
	{
		guint i;

		for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(open->model)); i++)
		{
			g_autoptr(GObject) member = g_list_model_get_item(G_LIST_MODEL(open->model), i);

			g_signal_handlers_disconnect_by_data(member, open);
		}
	}
	drop_shares(open);
	g_signal_handlers_disconnect_by_data(open->model, open);
	g_object_unref(open->model);
	g_ptr_array_unref(open->peers);
	g_clear_pointer(&open->pending, json_array_unref);
	g_free(open->room_id);
	g_free(open->root_id);
	g_free(open);
}

static void
open_flush(
	Open *open
){
	JsonArray *pending = g_steal_pointer(&open->pending);

	if (pending != NULL && open->kind == OPEN_TIMELINE)
		send_changes(open, NULL, pending);
	/* a page that brought no rows, and was the last (or was not) */
	else if (open->kind == OPEN_TIMELINE && open->peers->len > 0 && timeline_has_more(open) != open->older)
		send_changes(open, NULL, json_array_new());
	else if (pending != NULL)
		send_splices(open, NULL, pending);
	if (open->dirty)
	{
		open->dirty = FALSE;
		send_dirty(open, NULL);
	}
}

/*
 * open_for:
 *
 * The Open of @kind for a room, made and followed when it is new.  What
 * waits for its other clients goes out first, so a snapshot taken now and
 * the changes after it fit together.  @fresh: @peer did not have it open.
 */
static Open *
open_for(
	LatticeWatch  *self,
	LatticePeer   *peer,
	OpenKind       kind,
	const gchar   *room_id,
	const gchar   *root_id,
	gboolean      *fresh,
	GError       **error
){
	g_autofree gchar *key = NULL;
	gpointer model = NULL;
	Open *open;

	if (room_id == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no room named");
		return NULL;
	}
	if (kind == OPEN_TIMELINE)
		model = root_id != NULL ? lattice_account_get_thread_timeline(self->account, room_id, root_id)
		                        : lattice_account_get_timeline(self->account, room_id);
	else if (kind == OPEN_MEMBERS)
		model = lattice_account_get_members(self->account, room_id);
	else if (kind == OPEN_ROOM)
		model = lattice_account_get_room(self->account, room_id);
	else if (kind == OPEN_LIVE)
		model = lattice_account_get_live_locations(self->account, room_id);
	else
		model = lattice_account_get_threads(self->account, room_id);
	if (model == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the account is not in this room");
		return NULL;
	}
	key = g_strdup_printf("%d\n%s\n%s", (gint)kind, room_id, root_id != NULL ? root_id : "");
	open = g_hash_table_lookup(self->open, key);
	if (open != NULL && open->model != model)
	{
		/* left and joined again: another object now */
		g_hash_table_remove(self->open, key);
		open = NULL;
	}
	if (open == NULL)
	{
		open = g_new0(Open, 1);
		open->watch = self;
		open->kind = kind;
		open->room_id = g_strdup(room_id);
		open->root_id = g_strdup(root_id);
		open->model = g_object_ref(model);
		open->peers = g_ptr_array_new();
		if (kind == OPEN_TIMELINE)
		{
			LatticeTimelineJournal *journal = lattice_timeline_model_get_journal_internal(model);

			g_assert(journal != NULL);
			lattice_timeline_journal_set_observer(journal, on_timeline_change, open);
		}
		else if (kind == OPEN_ROOM)
			g_signal_connect(model, "changed", G_CALLBACK(on_room_details_changed), open);
		else
			g_signal_connect(model, "items-changed",
			                 kind == OPEN_MEMBERS ? G_CALLBACK(on_members_changed) : G_CALLBACK(on_threads_changed),
			                 open);
		g_hash_table_replace(self->open, g_steal_pointer(&key), open);
	}
	open_flush(open);
	*fresh = !g_ptr_array_find(open->peers, peer, NULL);
	if (*fresh)
		g_ptr_array_add(open->peers, peer);
	return open;
}

gboolean
lattice_watch_open_timeline(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	const gchar   *root_id,
	GError       **error
){
	LatticeTimelineChange clear = { 0 };
	JsonArray *changes;
	gboolean fresh;
	Open *open = open_for(self, peer, OPEN_TIMELINE, room_id, root_id, &fresh, error);

	if (open == NULL)
		return FALSE;
	/* what the client still shows (from before it lost the connection, or
	 * asked for this once already) goes in the same redraw */
	changes = json_array_new();
	clear.op = LATTICE_TIMELINE_OP_CLEAR;
	collect_change(&clear, changes);
	lattice_timeline_journal_replay(lattice_timeline_model_get_journal_internal(LATTICE_TIMELINE_MODEL(open->model)),
	                                collect_change, changes);
	send_changes(open, peer, changes);
	return TRUE;
}

gboolean
lattice_watch_open_members(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	GError       **error
){
	JsonArray *kept;
	gboolean fresh;
	Open *open = open_for(self, peer, OPEN_MEMBERS, room_id, NULL, &fresh, error);

	if (open == NULL)
		return FALSE;
	/* the whole list as one splice into an empty one, for this client */
	kept = g_steal_pointer(&open->pending);
	queue_splice(open, 0, 0, g_list_model_get_n_items(G_LIST_MODEL(open->model)));
	json_object_set_boolean_member(json_array_get_object_element(open->pending, 0), "reset", TRUE);
	send_splices(open, peer, g_steal_pointer(&open->pending));
	open->pending = kept;
	return TRUE;
}

JsonObject *
lattice_watch_open_room(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	GError       **error
){
	gboolean fresh;
	Open *open = open_for(self, peer, OPEN_ROOM, room_id, NULL, &fresh, error);

	return open != NULL ? room_details(LATTICE_ROOM(open->model)) : NULL;
}

gboolean
lattice_watch_open_threads(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	GError       **error
){
	gboolean fresh;
	Open *open = open_for(self, peer, OPEN_THREADS, room_id, NULL, &fresh, error);

	if (open == NULL)
		return FALSE;
	send_dirty(open, peer);
	return TRUE;
}

gboolean
lattice_watch_open_live(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	GError       **error
){
	gboolean fresh;
	Open *open = open_for(self, peer, OPEN_LIVE, room_id, NULL, &fresh, error);

	if (open == NULL)
		return FALSE;
	send_dirty(open, peer);
	return TRUE;
}

void
lattice_watch_drop_peer(
	LatticeWatch *self,
	LatticePeer  *peer
){
	GHashTableIter it;
	gpointer value;

	lattice_calls_watch_drop_peer(self->calls, peer);
	g_hash_table_iter_init(&it, self->open);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		Open *open = value;

		if (g_ptr_array_remove(open->peers, peer) && open->peers->len == 0)
			g_hash_table_iter_remove(&it);
	}
}

/* ── the room list and the account's state ───────────────────────────── */

static void
on_room_list(
	LatticeRoomListOp  op,
	const gchar       *room_id,
	gpointer           user_data
){
	LatticeWatch *self = user_data;

	if (op == LATTICE_ROOM_LIST_OP_GROUPS)
		self->groups = TRUE;
	else if (op == LATTICE_ROOM_LIST_OP_REMOVE)
	{
		g_hash_table_remove(self->changed, room_id);
		g_hash_table_add(self->removed, g_strdup(room_id));
	}
	else
	{
		g_hash_table_remove(self->removed, room_id);
		g_hash_table_add(self->changed, g_strdup(room_id));
	}
	queue_flush(self);
}

static void
add_groups(
	LatticeWatch *self,
	JsonObject   *params
){
	lattice_ipc_set_strv(params, "group_order", lattice_room_list_model_get_group_order(self->rooms));
	lattice_ipc_set_strv(params, "groups_collapsed", lattice_room_list_model_get_collapsed_groups(self->rooms));
}

void
lattice_watch_send_rooms(
	LatticeWatch *self,
	LatticePeer  *peer
){
	g_autoptr(GListModel) rooms = lattice_room_list_model_list_rooms(self->rooms);
	guint n = g_list_model_get_n_items(rooms);
	guint at = 0;
	gboolean whole = lattice_account_get_rooms_known_internal(self->account);

	/* the store waits for its passphrase or is still being read: what is
	 * there already, and nothing about the rooms that are not.  A client
	 * that was connected before keeps showing them; all of it goes out
	 * when the list is whole (on_rooms_known()) */
	if (!whole && n == 0)
		return;

	do
	{
		JsonObject *params = params_new(self);
		JsonArray *part = json_array_new();
		guint i;

		/* the first message names every room: any other goes */
		if (at == 0 && whole)
		{
			JsonArray *ids = json_array_new();

			for (i = 0; i < n; i++)
			{
				g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(rooms, i);

				json_array_add_string_element(ids, lattice_room_list_item_get_room_id(item));
			}
			json_object_set_array_member(params, "all", ids);
			add_groups(self, params);
		}
		for (i = 0; i < ROOMS_PER_MESSAGE && at < n; i++, at++)
		{
			g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(rooms, at);

			json_array_add_object_element(part, lattice_ipc_room_to_json(item));
		}
		json_object_set_array_member(params, "rooms", part);
		lattice_ipc_link_notify(peer->link, "rooms.changed", params);
	}
	while (at < n);
}

static void
flush_rooms(
	LatticeWatch *self
){
	JsonObject *params;
	JsonArray *rooms;
	JsonArray *gone;
	GHashTableIter it;
	gpointer key;

	if (!self->groups && g_hash_table_size(self->changed) == 0 && g_hash_table_size(self->removed) == 0)
		return;
	params = params_new(self);
	rooms = json_array_new();
	gone = json_array_new();
	g_hash_table_iter_init(&it, self->changed);
	while (g_hash_table_iter_next(&it, &key, NULL))
	{
		LatticeRoomListItem *item = lattice_room_list_model_lookup(self->rooms, key);

		if (item != NULL)
			json_array_add_object_element(rooms, lattice_ipc_room_to_json(item));
		/* the rest in a message of its own */
		if (json_array_get_length(rooms) == ROOMS_PER_MESSAGE)
		{
			json_object_set_array_member(params, "rooms", rooms);
			lattice_daemon_broadcast_internal(self->daemon, "rooms.changed", params);
			params = params_new(self);
			rooms = json_array_new();
		}
	}
	g_hash_table_iter_init(&it, self->removed);
	while (g_hash_table_iter_next(&it, &key, NULL))
		json_array_add_string_element(gone, key);
	json_object_set_array_member(params, "rooms", rooms);
	json_object_set_array_member(params, "removed", gone);
	if (self->groups)
		add_groups(self, params);
	self->groups = FALSE;
	g_hash_table_remove_all(self->changed);
	g_hash_table_remove_all(self->removed);
	lattice_daemon_broadcast_internal(self->daemon, "rooms.changed", params);
}

static JsonArray *
describe_scheduled(
	GListModel *scheduled
){
	JsonArray *list = json_array_new();
	guint i;

	for (i = 0; i < g_list_model_get_n_items(scheduled); i++)
	{
		g_autoptr(LatticeScheduledMessage) message = g_list_model_get_item(scheduled, i);
		JsonObject *o = lattice_scheduled_message_to_json_internal(message);

		lattice_ipc_set_enum(o, "now", LATTICE_TYPE_SCHEDULED_STATE, (gint)lattice_scheduled_message_get_state(message));
		lattice_ipc_set_string(o, "why", lattice_scheduled_message_get_error(message));
		json_array_add_object_element(list, o);
	}
	return list;
}

JsonObject *
lattice_watch_describe(
	LatticeWatch *self
){
	JsonObject *state = lattice_account_describe_state_internal(self->account);

	if (self->settings != NULL)
		json_object_set_object_member(state, "notifications",
		                              lattice_notification_settings_to_json_internal(self->settings, self->rooms));
	if (self->data != NULL)
		json_object_set_object_member(state, "data", lattice_account_data_to_json(self->data));
	if (self->scheduled != NULL)
		json_object_set_array_member(state, "scheduled", describe_scheduled(self->scheduled));
	json_object_set_array_member(state, "held",
	                             lattice_held_rooms_to_json_internal(lattice_account_get_held_rooms(self->account)));
	json_object_set_array_member(state, "verifications", lattice_security_watch_describe_sessions(self->security));
	return state;
}

/* The account as clients mirror it: no token, no key, no session. */
JsonObject *
lattice_account_describe_state_internal(
	LatticeAccount *a
){
	JsonObject *object = json_object_new();

	lattice_ipc_set_string(object, "user_id", lattice_account_get_user_id(a));
	lattice_ipc_set_string(object, "homeserver", lattice_account_get_homeserver(a));
	lattice_ipc_set_string(object, "display_name", lattice_account_get_display_name(a));
	lattice_ipc_set_string(object, "avatar_mxc", lattice_account_get_avatar_mxc(a));
	lattice_ipc_set_enum(object, "sync_state", LATTICE_TYPE_SYNC_STATE, (gint)lattice_account_get_sync_state(a));
	json_object_set_boolean_member(object, "sync_loading", lattice_account_get_sync_loading(a));
	json_object_set_int_member(object, "sync_rooms_loaded", lattice_account_get_sync_rooms_loaded(a));
	json_object_set_int_member(object, "sync_rooms_total", lattice_account_get_sync_rooms_total(a));
	lattice_ipc_set_string(object, "sync_status", lattice_account_get_sync_status(a));
	lattice_ipc_set_string(object, "sync_api", lattice_account_get_sync_api(a));
	lattice_ipc_set_string(object, "error", lattice_account_get_error(a));
	json_object_set_boolean_member(object, "signed_in", lattice_account_get_signed_in(a));
	lattice_ipc_set_string(object, "status_message", lattice_account_get_status_message(a));
	json_object_set_object_member(object, "security",
	                              lattice_security_describe_internal(lattice_account_get_security(a)));
	{
		g_auto(GStrv) ignored = lattice_account_get_ignored_users(a);

		lattice_ipc_set_strv(object, "ignored_users", (const gchar * const *)ignored);
	}
	json_object_set_boolean_member(object, "email_pending", lattice_account_get_email_pending(a));
	json_object_set_int_member(object, "upload_limit", (gint64)MIN(lattice_account_get_upload_limit(a), G_MAXINT64));
	return object;
}

static void
flush_state(
	LatticeWatch *self
){
	JsonObject *params;

	if (!self->state)
		return;
	self->state = FALSE;
	params = params_new(self);
	{
		JsonObject *state = lattice_watch_describe(self);

		/* rarely new, and long: only when they are */
		if (!self->rules)
		{
			static const gchar *const rare[] = { "notifications", "data", "scheduled", "held" };
			guint i;

			for (i = 0; i < G_N_ELEMENTS(rare); i++)
				if (json_object_has_member(state, rare[i]))
					json_object_remove_member(state, rare[i]);
		}
		self->rules = FALSE;
		json_object_set_object_member(params, "state", state);
	}
	lattice_daemon_broadcast_internal(self->daemon, "account.changed", params);
}

void
lattice_watch_flush(
	LatticeWatch *self
){
	GHashTableIter it;
	gpointer value;

	g_clear_handle_id(&self->flush_id, g_source_remove);
	flush_state(self);
	flush_rooms(self);
	g_hash_table_iter_init(&it, self->open);
	while (g_hash_table_iter_next(&it, NULL, &value))
		open_flush(value);
}

static void
on_account_notify(
	GObject    *account,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeWatch *self = user_data;

	(void)account;
	(void)pspec;
	self->state = TRUE;
	queue_flush(self);
}

static void
on_typing(
	LatticeAccount *account,
	const gchar    *room_id,
	gpointer        user_data
){
	LatticeWatch *self = user_data;
	g_autofree gchar *label = lattice_account_get_typing_label(account, room_id);
	JsonObject *params = params_new(self);

	lattice_ipc_set_string(params, "room", room_id);
	lattice_ipc_set_string(params, "label", label);
	lattice_daemon_broadcast_internal(self->daemon, "room.typing", params);
}

static void
on_action_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	LatticeWatch *self = user_data;
	JsonObject *params = params_new(self);

	(void)account;
	lattice_ipc_set_string(params, "message", message);
	lattice_daemon_broadcast_internal(self->daemon, "account.action_failed", params);
}

static void
on_emoji_progress(
	LatticeAccount *account,
	guint           done,
	guint           total,
	gpointer        user_data
){
	LatticeWatch *self = user_data;
	JsonObject *params = params_new(self);

	(void)account;
	json_object_set_int_member(params, "done", done);
	json_object_set_int_member(params, "total", total);
	lattice_daemon_broadcast_internal(self->daemon, "emotes.progress", params);
}

static void
on_room_joined(
	LatticeAccount *account,
	const gchar    *room_id,
	gpointer        user_data
){
	LatticeWatch *self = user_data;
	JsonObject *params = params_new(self);
	GObject *asker = lattice_account_get_asker_internal(account);

	/* a client opens it: only the one whose user made or joined it.  The
	 * others see it in their room list */
	lattice_ipc_set_string(params, "room", room_id);
	if (asker != NULL && LATTICE_IS_IPC_LINK(asker) && lattice_ipc_link_get_open(LATTICE_IPC_LINK(asker)))
		lattice_ipc_link_notify(LATTICE_IPC_LINK(asker), "account.room_joined", params);
	else
		json_object_unref(params);
}

static void
on_settings_changed(
	LatticeNotificationSettings *settings,
	gpointer                     user_data
){
	LatticeWatch *self = user_data;

	(void)settings;
	self->rules = TRUE;
	self->state = TRUE;
	queue_flush(self);
}

static void
on_account_data(
	MatrixClient *client,
	const gchar  *type,
	gpointer      user_data
){
	LatticeWatch *self = user_data;

	(void)client;
	/* who is ignored; the rest has its own signals */
	if (g_strcmp0(type, "m.ignored_user_list") != 0)
		return;
	self->state = TRUE;
	queue_flush(self);
}

static void
on_data_changed(
	LatticeAccountData *data,
	const gchar        *type,
	gpointer            user_data
){
	(void)data;
	(void)type;
	on_settings_changed(NULL, user_data);
}

static void
on_indexed(
	LatticeAccountData *data,
	gpointer            user_data
){
	LatticeWatch *self = user_data;

	(void)data;
	/* after what the same sync changed: a client looks for it at once */
	lattice_watch_flush(self);
	lattice_daemon_broadcast_internal(self->daemon, "account.indexed", params_new(self));
}

/* With a search index or without: what an earlier run could not send waits
 * for a sync that brings no newer version of it (LatticeAccountSaver). */
static void
on_synced(
	LatticeAccountData *data,
	gpointer            user_data
){
	LatticeWatch *self = user_data;

	(void)data;
	lattice_watch_flush(self);
	lattice_daemon_broadcast_internal(self->daemon, "account.synced", params_new(self));
}

static void
on_store_changed(
	LatticeAccountData *data,
	const gchar        *key,
	gpointer            user_data
){
	LatticeWatch *self = user_data;
	JsonObject *params = params_new(self);

	(void)data;
	lattice_ipc_set_string(params, "key", key);
	lattice_daemon_broadcast_internal(self->daemon, "account.store_changed", params);
}

static void
on_scheduled(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	on_settings_changed(NULL, user_data);
}

/* The client and the notification settings are new after a sign-in. */
static void
follow_client(
	LatticeWatch *self
){
	LatticeNotificationSettings *settings = lattice_account_get_notification_settings(self->account);
	MatrixClient *client = lattice_account_get_client_internal(self->account);

	if (settings != self->settings)
	{
		if (self->settings != NULL)
			g_signal_handlers_disconnect_by_data(self->settings, self);
		g_set_object(&self->settings, settings);
		if (settings != NULL)
			g_signal_connect(settings, "changed", G_CALLBACK(on_settings_changed), self);
		self->rules = TRUE;
	}
	if (client != self->client)
	{
		if (self->client != NULL)
			g_signal_handlers_disconnect_by_data(self->client, self);
		g_set_object(&self->client, client);
		if (client != NULL)
			g_signal_connect(client, "account-data-changed", G_CALLBACK(on_account_data), self);
	}
	if (lattice_account_get_data_internal(self->account) != self->data)
	{
		if (self->data != NULL)
			g_signal_handlers_disconnect_by_data(self->data, self);
		g_set_object(&self->data, lattice_account_get_data_internal(self->account));
		if (self->data != NULL)
		{
			g_signal_connect(self->data, "changed", G_CALLBACK(on_data_changed), self);
			g_signal_connect(self->data, "indexed", G_CALLBACK(on_indexed), self);
			g_signal_connect(self->data, "synced", G_CALLBACK(on_synced), self);
			g_signal_connect(self->data, "store-changed", G_CALLBACK(on_store_changed), self);
		}
	}
	if (lattice_account_get_scheduled_messages(self->account) != self->scheduled)
	{
		if (self->scheduled != NULL)
			g_signal_handlers_disconnect_by_data(self->scheduled, self);
		g_set_object(&self->scheduled, lattice_account_get_scheduled_messages(self->account));
		if (self->scheduled != NULL)
			g_signal_connect(self->scheduled, "items-changed", G_CALLBACK(on_scheduled), self);
	}
}

/* ── emoji and sticker packs ─────────────────────────────────────────── */

static void
on_packs_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeWatch *self = user_data;
	GHashTableIter it;
	gpointer key;
	gpointer value;

	(void)position;
	(void)removed;
	(void)added;
	g_hash_table_iter_init(&it, self->emotes);
	while (g_hash_table_iter_next(&it, &key, &value))
		if (value == (gpointer)model)
		{
			JsonObject *params = lattice_account_emotes_describe_internal(self->account, key);

			lattice_ipc_set_string(params, "account", lattice_account_get_user_id(self->account));
			lattice_daemon_broadcast_internal(self->daemon, "emotes.changed", params);
			return;
		}
}

JsonObject *
lattice_watch_open_emotes(
	LatticeWatch *self,
	const gchar  *room_id
){
	const gchar *key = room_id != NULL ? room_id : "";

	if (!g_hash_table_contains(self->emotes, key))
	{
		GListModel *packs = lattice_account_get_emote_packs(self->account, *key != '\0' ? key : NULL);

		g_hash_table_replace(self->emotes, g_strdup(key), g_object_ref(packs));
		g_signal_connect(packs, "items-changed", G_CALLBACK(on_packs_changed), self);
	}
	return lattice_account_emotes_describe_internal(self->account, key);
}

/* Something of the account changed that no signal tells of. */
void
lattice_watch_touch(
	LatticeWatch *self
){
	self->state = TRUE;
	queue_flush(self);
}

/* Takes up the list the account has now. */
static void
follow_rooms(
	LatticeWatch *self
){
	LatticeRoomListModel *rooms = lattice_account_get_rooms(self->account);

	if (rooms == self->rooms)
		return;
	if (self->rooms != NULL)
		lattice_room_list_model_set_observer_internal(self->rooms, NULL, NULL);
	g_set_object(&self->rooms, rooms);
	lattice_room_list_model_set_observer_internal(rooms, on_room_list, self);
}

/* Signed in or out: every model is another object, and what the clients
 * had open is gone.  They hear so and open again. */
static void
on_rooms_replaced(
	LatticeAccount *account,
	gpointer        user_data
){
	LatticeWatch *self = user_data;

	(void)account;
	lattice_calls_watch_reset(self->calls);
	g_hash_table_remove_all(self->open);
	g_hash_table_remove_all(self->controllers);
	g_hash_table_remove_all(self->changed);
	g_hash_table_remove_all(self->removed);
	self->groups = FALSE;
	follow_rooms(self);
	follow_client(self);
	self->rules = TRUE;
	self->state = TRUE;
	flush_state(self);
	/* signed out: no rooms.  Signed in: they come from the store, and
	 * on_rooms_known() follows */
	if (lattice_account_get_rooms_known_internal(self->account))
		lattice_daemon_send_rooms_internal(self->daemon, self);
	lattice_daemon_broadcast_internal(self->daemon, "account.reset", params_new(self));
}

/* The store was read (or there is no session in it): the clients get the
 * whole list, and open again what they could not while it was not there. */
static void
on_rooms_known(
	LatticeAccount *account,
	gpointer        user_data
){
	LatticeWatch *self = user_data;

	(void)account;
	lattice_watch_flush(self);
	lattice_daemon_send_rooms_internal(self->daemon, self);
	lattice_daemon_broadcast_internal(self->daemon, "account.reset", params_new(self));
}

/* ── controllers ─────────────────────────────────────────────────────── */

/* What names the room's unverified sessions to a client: a hash, as the
 * list itself is long in a large room.  NULL: nothing asks. */
gchar *
lattice_daemon_unverified_key_internal(
	LatticeChatController *controller
){
	const gchar *key = lattice_chat_controller_get_unverified_key(controller);

	return key != NULL ? g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1) : NULL;
}

/* The room's unverified sessions changed: who writes there must know. */
static void
on_unverified(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeWatch *self = user_data;
	LatticeChatController *controller = LATTICE_CHAT_CONTROLLER(object);
	JsonObject *params = params_new(self);
	g_autofree gchar *key = lattice_daemon_unverified_key_internal(controller);

	(void)pspec;
	lattice_ipc_set_string(params, "room", lattice_chat_controller_get_room_id(controller));
	lattice_ipc_set_string(params, "thread", lattice_chat_controller_get_thread_root(controller));
	lattice_ipc_set_string(params, "description", lattice_chat_controller_get_unverified(controller));
	lattice_ipc_set_string(params, "key", key);
	lattice_daemon_broadcast_internal(self->daemon, "room.unverified", params);
}

LatticeChatController *
lattice_watch_get_controller(
	LatticeWatch  *self,
	const gchar   *room_id,
	const gchar   *root_id,
	GError       **error
){
	LatticeChatController *controller;
	LatticeTimelineModel *timeline = NULL;
	g_autofree gchar *key = NULL;

	if (room_id != NULL)
		timeline = root_id != NULL ? lattice_account_get_thread_timeline(self->account, room_id, root_id)
		                           : lattice_account_get_timeline(self->account, room_id);
	if (timeline == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the account is not in this room");
		return NULL;
	}
	key = g_strdup_printf("%s\n%s", room_id, root_id != NULL ? root_id : "");
	controller = g_hash_table_lookup(self->controllers, key);
	if (controller != NULL && lattice_chat_controller_get_timeline(controller) == timeline)
		return controller;
	/* the text commands of plugins are the client's; none run here */
	controller = lattice_chat_controller_new(room_id, timeline,
	                                         lattice_app_get_config(lattice_daemon_get_app_internal(self->daemon)), NULL);
	if (root_id != NULL)
		lattice_chat_controller_set_thread_root(controller, root_id);
	lattice_chat_controller_set_members(controller, lattice_account_get_members(self->account, room_id));
	lattice_account_attach_controller(self->account, controller);
	g_signal_connect(controller, "notify::unverified", G_CALLBACK(on_unverified), self);
	g_hash_table_replace(self->controllers, g_steal_pointer(&key), controller);
	return controller;
}

/* ── the watch ───────────────────────────────────────────────────────── */

static void
controller_free(
	gpointer data
){
	/* the bridge may hold it a little longer: it no longer talks to us */
	g_signal_handlers_disconnect_matched(data, G_SIGNAL_MATCH_FUNC, 0, 0, NULL, on_unverified, NULL);
	g_object_unref(data);
}

LatticeWatch *
lattice_watch_new(
	LatticeDaemon  *daemon,
	LatticeAccount *account
){
	LatticeWatch *self = g_new0(LatticeWatch, 1);

	self->daemon = daemon;
	self->account = g_object_ref(account);
	self->changed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->removed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->open = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, open_free);
	self->controllers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, controller_free);
	self->emotes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	follow_rooms(self);
	follow_client(self);
	self->calls = lattice_calls_watch_new(daemon, account);
	self->security = lattice_security_watch_new(daemon, account, G_CALLBACK(on_account_notify), self);
	g_signal_connect(account, "notify", G_CALLBACK(on_account_notify), self);
	g_signal_connect(account, "rooms-changed", G_CALLBACK(on_rooms_replaced), self);
	g_signal_connect(account, "typing-changed", G_CALLBACK(on_typing), self);
	g_signal_connect(account, "action-failed", G_CALLBACK(on_action_failed), self);
	g_signal_connect(account, "emoji-progress", G_CALLBACK(on_emoji_progress), self);
	g_signal_connect(account, "room-joined", G_CALLBACK(on_room_joined), self);
	lattice_account_set_rooms_known_func_internal(account, on_rooms_known, self);
	g_signal_connect(lattice_account_get_held_rooms(account), "items-changed", G_CALLBACK(on_scheduled), self);
	return self;
}

void
lattice_watch_free(
	LatticeWatch *self
){
	GHashTableIter it;
	gpointer value;

	g_clear_handle_id(&self->flush_id, g_source_remove);
	g_signal_handlers_disconnect_by_data(self->account, self);
	g_signal_handlers_disconnect_by_data(lattice_account_get_held_rooms(self->account), self);
	lattice_account_set_rooms_known_func_internal(self->account, NULL, NULL);
	lattice_security_watch_free(self->security, self);
	lattice_calls_watch_free(self->calls);
	if (self->rooms != NULL)
		lattice_room_list_model_set_observer_internal(self->rooms, NULL, NULL);
	if (self->settings != NULL)
		g_signal_handlers_disconnect_by_data(self->settings, self);
	g_clear_object(&self->settings);
	if (self->client != NULL)
		g_signal_handlers_disconnect_by_data(self->client, self);
	g_clear_object(&self->client);
	if (self->data != NULL)
		g_signal_handlers_disconnect_by_data(self->data, self);
	g_clear_object(&self->data);
	if (self->scheduled != NULL)
		g_signal_handlers_disconnect_by_data(self->scheduled, self);
	g_clear_object(&self->scheduled);
	g_hash_table_iter_init(&it, self->emotes);
	while (g_hash_table_iter_next(&it, NULL, &value))
		g_signal_handlers_disconnect_by_data(value, self);
	g_hash_table_unref(self->emotes);
	g_hash_table_unref(self->open);
	g_hash_table_unref(self->controllers);
	g_hash_table_unref(self->changed);
	g_hash_table_unref(self->removed);
	g_clear_object(&self->rooms);
	g_object_unref(self->account);
	g_free(self);
}

LatticeAccount *
lattice_watch_get_account(
	LatticeWatch *self
){
	return self->account;
}

LatticeSecurityWatch *
lattice_watch_get_security(
	LatticeWatch *self
){
	return self->security;
}

LatticeCallsWatch *
lattice_watch_get_calls(
	LatticeWatch *self
){
	return self->calls;
}
