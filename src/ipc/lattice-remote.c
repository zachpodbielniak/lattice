/* lattice-remote.c - an account the daemon has, in a client
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The client's side of lattice-daemon-watch.c, and to a LatticeAccount
 * what the sync bridge is without a daemon: it feeds the same models
 * (LatticeRoomListModel, LatticeTimelineModel, members, threads) and takes
 * what the chat controllers send.  The frontends above cannot tell.
 *
 * A model is handed out at once and fills when the daemon answers: the
 * frontends follow models anyway.  What is open is asked for once and then
 * kept up to date by the daemon until the client goes.
 */

#include "lattice.h"
#include "account/lattice-account-data-private.h"
#include "account/lattice-account-private.h"
#include "call/lattice-call-private.h"
#include "game/lattice-game-private.h"
#include "ipc/lattice-remote-private.h"
#include "model/lattice-timeline-model-private.h"
#include "security/lattice-security-private.h"

#include <string.h>

/* The timeline of a room or of a thread, as the daemon has it. */
typedef struct
{
	LatticeRemoteAccount *remote;   /* borrowed */
	gchar                *room_id;
	gchar                *root_id;  /* or NULL */
	LatticeTimelineModel *model;
	gboolean              older;    /* there is older history to load */
	gboolean              loading;
	gboolean              opening;  /* its rows are on their way, in several parts */
	gchar                *unverified; /* what to ask before sending, or NULL */
	gchar                *unverified_key; /* the daemon's name for those sessions; NULL from an older one */
	gboolean              encrypted;
	GPtrArray            *games;    /* LatticeGame: whose moves are sent here */
} Timeline;

/* The objects of one room that several models share. */
typedef struct
{
	GHashTable *threads;   /* root id -> LatticeThread */
	GHashTable *polls;     /* event id -> LatticePoll */
	GListStore *list;      /* LatticeThread, or NULL until asked for */
	GListStore *members;   /* LatticeMember, or NULL until asked for */
	GListStore *live;      /* LatticeLiveLocation, or NULL until asked for */
	LatticeCall *call;     /* or NULL until asked for */
	LatticeRoom *room;     /* or NULL until asked for */
	gchar      *typing;
} Room;

struct _LatticeRemoteAccount
{
	LatticeDaemonClient  *client;       /* borrowed: it outlives its accounts */
	LatticeAccount       *account;      /* borrowed: it owns this */
	LatticeRoomListModel *rooms;
	GHashTable           *timelines;    /* "room\nthread" -> Timeline */
	GHashTable           *by_room;      /* room id -> Room */
	GPtrArray            *controllers;  /* weak */
	GPtrArray            *reaches;      /* LatticeSearchReach (borrowed) */
	GPtrArray            *unsent;       /* Unsent, as they were written */
	GCancellable         *cancellable;
};

/*
 * A message the daemon never took: it was away, or refused it.  Only this
 * client has it, so it is put back when the daemon's rows replace those on
 * screen, or a reconnect would lose what somebody wrote.
 */
typedef struct
{
	LatticeEventData     *data;         /* its transaction id is the key */
	gchar                *path;         /* the file it sends, or NULL */
	LatticeTimelineModel *timeline;     /* ref */
	gchar                *error;
} Unsent;

static void
unsent_free(
	gpointer data
){
	Unsent *unsent = data;

	lattice_event_data_free(unsent->data);
	g_free(unsent->path);
	g_object_unref(unsent->timeline);
	g_free(unsent->error);
	g_free(unsent);
}

static Unsent *
find_unsent(
	LatticeRemoteAccount *self,
	const gchar          *txn_id
){
	guint i;

	for (i = 0; txn_id != NULL && i < self->unsent->len; i++)
	{
		Unsent *unsent = self->unsent->pdata[i];

		if (g_strcmp0(unsent->data->txn_id, txn_id) == 0)
			return unsent;
	}
	return NULL;
}

/* ── small helpers ───────────────────────────────────────────────────── */

static JsonObject *
room_params(
	const gchar *room_id,
	const gchar *root_id
){
	JsonObject *params = json_object_new();

	lattice_ipc_set_string(params, "room", room_id);
	lattice_ipc_set_string(params, "thread", root_id);
	return params;
}

static void
room_free(
	gpointer data
){
	Room *room = data;

	g_hash_table_unref(room->threads);
	g_hash_table_unref(room->polls);
	g_clear_object(&room->list);
	g_clear_object(&room->members);
	g_clear_object(&room->live);
	g_clear_object(&room->call);
	g_clear_object(&room->room);
	g_free(room->typing);
	g_free(room);
}

static Room *
room_of(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	Room *room = g_hash_table_lookup(self->by_room, room_id);

	if (room != NULL)
		return room;
	room = g_new0(Room, 1);
	room->threads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	room->polls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	g_hash_table_replace(self->by_room, g_strdup(room_id), room);
	return room;
}

static void
timeline_free(
	gpointer data
){
	Timeline *t = data;
	guint i;

	/* a frontend may hold a game longer */
	for (i = 0; i < t->games->len; i++)
		g_signal_handlers_disconnect_by_data(t->games->pdata[i], t);
	g_ptr_array_unref(t->games);
	g_object_unref(t->model);
	g_free(t->room_id);
	g_free(t->root_id);
	g_free(t->unverified);
	g_free(t->unverified_key);
	g_free(t);
}

static Timeline *
find_timeline(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id
){
	g_autofree gchar *key = NULL;

	if (room_id == NULL)
		return NULL;
	key = g_strdup_printf("%s\n%s", room_id, root_id != NULL ? root_id : "");
	return g_hash_table_lookup(self->timelines, key);
}

/* ── asking ──────────────────────────────────────────────────────────── */

static void
on_ran(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(JsonObject) reply = NULL;
	GError *error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

void
lattice_remote_account_run(
	LatticeRemoteAccount *self,
	const gchar          *method,
	JsonObject           *params,
	GTask                *task
){
	lattice_daemon_client_request_internal(self->client, self->account, method, params, g_task_get_cancellable(task),
	                                       on_ran, task);
}

/* ── calls that only the daemon can make ─────────────────────────────── */

typedef struct
{
	GTask             *task;
	LatticeRemoteRead  read;
	GDestroyNotify     destroy;
} Asked;

static void
on_asked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Asked *asked = user_data;
	g_autoptr(GTask) task = asked->task;
	g_autoptr(JsonObject) reply = NULL;
	GError *error = NULL;
	gpointer made;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	if (asked->read == NULL)
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	made = asked->read(task, reply, &error);
	if (asked->destroy == NULL && error == NULL)
		g_task_return_boolean(task, TRUE);
	else if (made != NULL)
		g_task_return_pointer(task, made, asked->destroy);
	else if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the lattice daemon gave no answer");
}

gboolean
lattice_remote_ask_internal(
	LatticeAccount      *account,
	gpointer             source,
	gpointer             tag,
	LatticeRemoteRead    read,
	GDestroyNotify       destroy,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data,
	const gchar         *method,
	...
){
	LatticeRemoteAccount *remote = account != NULL ? lattice_account_get_remote_internal(account) : NULL;
	JsonObject *params;
	const gchar *name;
	Asked *asked;
	va_list args;

	if (remote == NULL)
		return FALSE;
	params = json_object_new();
	va_start(args, method);
	while ((name = va_arg(args, const gchar *)) != NULL)
	{
		switch (va_arg(args, gint))
		{
		case 's':
			lattice_ipc_set_string(params, name, va_arg(args, const gchar *));
			break;
		case 'b':
			json_object_set_boolean_member(params, name, va_arg(args, gboolean));
			break;
		case 'i':
			json_object_set_int_member(params, name, va_arg(args, gint64));
			break;
		case 'v':
			lattice_ipc_set_strv(params, name, va_arg(args, const gchar * const *));
			break;
		default:
			g_assert_not_reached();
		}
	}
	va_end(args);
	asked = g_new0(Asked, 1);
	asked->task = g_task_new(source, cancellable, callback, user_data);
	g_task_set_source_tag(asked->task, tag);
	asked->read = read;
	asked->destroy = destroy;
	lattice_daemon_client_request_internal(remote->client, account, method, params, cancellable, on_asked, asked);
	return TRUE;
}

gpointer
lattice_remote_read_room(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	(void)task;
	(void)error;
	return g_strdup(lattice_ipc_get_string(reply, "room"));
}

typedef struct
{
	GTask *task;
	gchar *member;
} Wanted;

static void
on_ran_string(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Wanted *wanted = user_data;
	g_autoptr(GTask) task = wanted->task;
	g_autofree gchar *member = wanted->member;
	g_autoptr(JsonObject) reply = NULL;
	GError *error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
		g_task_return_error(task, error);
	else if (lattice_ipc_get_string(reply, member) == NULL)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the lattice daemon gave no answer");
	else
		g_task_return_pointer(task, g_strdup(lattice_ipc_get_string(reply, member)), g_free);
}

void
lattice_remote_account_run_string(
	LatticeRemoteAccount *self,
	const gchar          *method,
	JsonObject           *params,
	const gchar          *member,
	GTask                *task
){
	Wanted *wanted = g_new0(Wanted, 1);

	wanted->task = task;
	wanted->member = g_strdup(member);
	lattice_daemon_client_request_internal(self->client, self->account, method, params, g_task_get_cancellable(task),
	                                       on_ran_string, wanted);
}

static void
on_ran_object(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	JsonObject *reply;
	GError *error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, reply, (GDestroyNotify)json_object_unref);
}

void
lattice_remote_account_run_object(
	LatticeRemoteAccount *self,
	const gchar          *method,
	JsonObject           *params,
	GTask                *task
){
	lattice_daemon_client_request_internal(self->client, self->account, method, params, g_task_get_cancellable(task),
	                                       on_ran_object, task);
}

static void
on_told(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeAccount) account = user_data;
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		lattice_account_report_internal(account, error->message);
}

void
lattice_remote_account_tell(
	LatticeRemoteAccount *self,
	const gchar          *method,
	JsonObject           *params
){
	lattice_daemon_client_request_internal(self->client, self->account, method, params, self->cancellable, on_told,
	                                       g_object_ref(self->account));
}

/* ── the account ─────────────────────────────────────────────────────── */

LatticeRemoteAccount *
lattice_remote_account_new(
	LatticeDaemonClient *client,
	LatticeAccount      *account
){
	LatticeRemoteAccount *self = g_new0(LatticeRemoteAccount, 1);

	self->client = client;
	self->account = account;
	self->rooms = lattice_room_list_model_new();
	self->timelines = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, timeline_free);
	self->unsent = g_ptr_array_new_with_free_func(unsent_free);
	self->by_room = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, room_free);
	self->controllers = g_ptr_array_new();
	self->reaches = g_ptr_array_new();
	self->cancellable = g_cancellable_new();
	return self;
}

void
lattice_remote_account_set_account(
	LatticeRemoteAccount *self,
	LatticeAccount       *account
){
	self->account = account;
}

static void
on_controller_gone(
	gpointer  data,
	GObject  *controller
){
	LatticeRemoteAccount *self = data;

	g_ptr_array_remove(self->controllers, controller);
}

void
lattice_remote_account_free(
	LatticeRemoteAccount *self
){
	guint i;

	if (self == NULL)
		return;
	g_cancellable_cancel(self->cancellable);
	for (i = 0; i < self->controllers->len; i++)
	{
		g_object_weak_unref(self->controllers->pdata[i], on_controller_gone, self);
		g_signal_handlers_disconnect_by_data(self->controllers->pdata[i], self);
	}
	g_ptr_array_unref(self->controllers);
	g_ptr_array_unref(self->reaches);
	g_hash_table_unref(self->timelines);
	g_ptr_array_unref(self->unsent);
	g_hash_table_unref(self->by_room);
	g_object_unref(self->rooms);
	g_object_unref(self->cancellable);
	g_free(self);
}

LatticeRoomListModel *
lattice_remote_account_get_rooms(
	LatticeRemoteAccount *self
){
	return self->rooms;
}

/* ── timelines ───────────────────────────────────────────────────────── */

/* The daemon names the sessions; an older one only describes them, and then
 * the description stands for them (another set mostly reads differently).
 * Either way it checks what is accepted. */
static void
set_unverified(
	LatticeChatController *controller,
	const Timeline        *t
){
	lattice_chat_controller_set_unverified(controller, t->unverified != NULL && t->unverified_key != NULL
	                                                   ? t->unverified_key : t->unverified, t->unverified);
}

/* The controllers of @t's room and thread learn what it says about them. */
static void
tell_controllers(
	LatticeRemoteAccount *self,
	Timeline             *t
){
	guint i;

	for (i = 0; i < self->controllers->len; i++)
	{
		LatticeChatController *c = self->controllers->pdata[i];

		if (g_strcmp0(lattice_chat_controller_get_room_id(c), t->room_id) != 0 ||
		    g_strcmp0(lattice_chat_controller_get_thread_root(c), t->root_id) != 0)
			continue;
		lattice_chat_controller_set_encrypted(c, t->encrypted);
		set_unverified(c, t);
	}
}

typedef struct
{
	LatticeAccount *account;   /* ref */
	gchar          *room_id;
	gchar          *root_id;
} Opening;

static void
opening_free(
	Opening *opening
){
	g_object_unref(opening->account);
	g_free(opening->room_id);
	g_free(opening->root_id);
	g_free(opening);
}

static Opening *
opening_new(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id
){
	Opening *opening = g_new0(Opening, 1);

	opening->account = g_object_ref(self->account);
	opening->room_id = g_strdup(room_id);
	opening->root_id = g_strdup(root_id);
	return opening;
}

static void
set_typing(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *label
){
	Room *room = room_of(self, room_id);

	if (g_strcmp0(room->typing, label) == 0)
		return;
	g_free(room->typing);
	room->typing = g_strdup(label);
	lattice_account_emit_typing_changed_internal(self->account, room_id);
}

/* Puts back what the daemon does not know of (see Unsent), below its rows
 * and in order; one that got there after all is forgotten here. */
static void
keep_unsent(
	LatticeRemoteAccount *self,
	Timeline             *t
){
	guint i = 0;

	while (i < self->unsent->len)
	{
		Unsent *unsent = self->unsent->pdata[i];
		const gchar *txn_id = unsent->data->txn_id;

		if (unsent->timeline != t->model)
			i++;
		else if (lattice_timeline_model_lookup_txn(t->model, txn_id) != NULL)
			g_ptr_array_remove_index(self->unsent, i);
		else
		{
			lattice_timeline_model_add_local_echo(t->model, unsent->data);
			lattice_timeline_model_set_send_failed(t->model, txn_id, unsent->error);
			i++;
		}
	}
}

static void
on_timeline_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Opening *opening = user_data;
	LatticeRemoteAccount *self = lattice_account_get_remote_internal(opening->account);
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(GError) error = NULL;
	Timeline *t;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	t = self != NULL ? find_timeline(self, opening->room_id, opening->root_id) : NULL;
	if (t != NULL)
	{
		/* the answer comes after all of the rows */
		t->opening = FALSE;
		if (reply != NULL)
			keep_unsent(self, t);
	}
	if (reply == NULL)
		g_debug("daemon: a timeline did not open: %s", error->message);
	else if (t != NULL)
	{
		t->encrypted = lattice_ipc_get_bool(reply, "encrypted");
		g_free(t->unverified);
		t->unverified = g_strdup(lattice_ipc_get_string(reply, "unverified"));
		g_free(t->unverified_key);
		t->unverified_key = g_strdup(lattice_ipc_get_string(reply, "unverified_key"));
		tell_controllers(self, t);
		if (t->root_id == NULL)
			set_typing(self, t->room_id, lattice_ipc_get_string(reply, "typing"));
	}
	opening_free(opening);
}

static void
open_timeline(
	LatticeRemoteAccount *self,
	Timeline             *t
){
	t->opening = TRUE;
	lattice_daemon_client_request_internal(self->client, self->account, "timeline.open",
	                                       room_params(t->room_id, t->root_id), self->cancellable,
	                                       on_timeline_opened, opening_new(self, t->room_id, t->root_id));
}

LatticeTimelineModel *
lattice_remote_account_peek_timeline(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	Timeline *t = find_timeline(self, room_id, NULL);

	return t != NULL ? t->model : NULL;
}

LatticeTimelineModel *
lattice_remote_account_get_timeline(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id
){
	Timeline *t = find_timeline(self, room_id, root_id);

	if (t != NULL)
		return t->model;
	/* only rooms the account is in have one, as in the bridge */
	if (room_id == NULL || lattice_room_list_model_lookup(self->rooms, room_id) == NULL)
		return NULL;
	t = g_new0(Timeline, 1);
	t->remote = self;
	t->games = g_ptr_array_new_with_free_func(g_object_unref);
	t->room_id = g_strdup(room_id);
	t->root_id = g_strdup(root_id);
	t->model = lattice_timeline_model_new(lattice_account_get_user_id(self->account));
	t->encrypted = (lattice_room_list_item_get_flags(lattice_room_list_model_lookup(self->rooms, room_id)) &
	                LATTICE_ROOM_FLAGS_ENCRYPTED) != 0;
	g_hash_table_replace(self->timelines, g_strdup_printf("%s\n%s", room_id, root_id != NULL ? root_id : ""), t);
	open_timeline(self, t);
	/* the details of a room that is looked at: its dialogs find them */
	if (root_id == NULL)
		(void)lattice_remote_account_get_room(self, room_id);
	return t->model;
}

/* A move, or anything else this client's player does: the daemon sends it
 * and keeps the secrets it comes with (a fleet), to answer for them. */
static void
on_game_send(
	LatticeGame *game,
	const gchar *json,
	gpointer     user_data
){
	Timeline *t = user_data;
	JsonObject *params = room_params(t->room_id, NULL);
	JsonObject *secrets = lattice_game_get_kind(game) == LATTICE_GAME_KIND_BATTLESHIP
	                      ? lattice_game_dup_secrets_internal(game) : NULL;

	lattice_ipc_set_string(params, "event_id", lattice_game_get_event_id(game));
	lattice_ipc_set_string(params, "content", json);
	if (secrets != NULL)
		json_object_set_object_member(params, "secrets", secrets);
	lattice_remote_account_tell(t->remote, "game.send", params);
}

/* A game of the room, or what happened in it since. */
static void
take_game(
	Timeline   *t,
	JsonObject *object
){
	const gchar *id = object != NULL ? lattice_ipc_get_string(object, "event_id") : NULL;
	LatticeGame *known = lattice_timeline_model_lookup_game(t->model, id);
	g_autoptr(LatticeGame) game = NULL;

	if (known != NULL)
	{
		lattice_game_apply_json_internal(known, object);
		return;
	}
	game = object != NULL ? lattice_game_new_from_json_internal(object, lattice_account_get_user_id(t->remote->account))
	                      : NULL;
	if (game == NULL)
		return;
	g_signal_connect(game, "send", G_CALLBACK(on_game_send), t);
	g_ptr_array_add(t->games, g_object_ref(game));
	lattice_timeline_model_set_game(t->model, game);
}

static void
take_changes(
	LatticeRemoteAccount *self,
	JsonObject           *params
){
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	Timeline *t = find_timeline(self, room_id, lattice_ipc_get_string(params, "thread"));
	JsonArray *changes = lattice_ipc_get_array(params, "changes");
	Room *room;
	gboolean cleared = FALSE;
	guint i;

	if (t == NULL || changes == NULL)
		return;
	room = room_of(self, room_id);
	t->older = lattice_ipc_get_bool(params, "older");
	/* one redraw for all of them */
	lattice_timeline_model_freeze_internal(t->model);
	for (i = 0; i < json_array_get_length(changes); i++)
	{
		JsonNode *node = json_array_get_element(changes, i);

		if (!JSON_NODE_HOLDS_OBJECT(node))
			continue;
		cleared = cleared || g_strcmp0(lattice_ipc_get_string(json_node_get_object(node), "op"), "clear") == 0;
		if (g_strcmp0(lattice_ipc_get_string(json_node_get_object(node), "op"), "game") == 0)
			take_game(t, lattice_ipc_get_object(json_node_get_object(node), "game"));
		else
			lattice_ipc_change_apply_json(json_node_get_object(node), t->model, room_id, room->threads, room->polls);
	}
	/* the daemon started that timeline afresh by itself */
	if (cleared && !t->opening)
		keep_unsent(self, t);
	lattice_timeline_model_thaw_internal(t->model);
}

gboolean
lattice_remote_account_can_load_older(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id
){
	Timeline *t = find_timeline(self, room_id, root_id);

	return t != NULL && t->older && !t->loading;
}

typedef struct
{
	Opening *what;
	GTask   *task;   /* or NULL */
} Loading;

static void
on_older(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Loading *loading = user_data;
	LatticeRemoteAccount *self = lattice_account_get_remote_internal(loading->what->account);
	g_autoptr(GTask) task = loading->task;
	g_autoptr(JsonObject) reply = NULL;
	GError *error = NULL;
	Timeline *t;

	(void)source;
	t = self != NULL ? find_timeline(self, loading->what->room_id, loading->what->root_id) : NULL;
	if (t != NULL)
		t->loading = FALSE;
	opening_free(loading->what);
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (task == NULL)
		g_clear_error(&error);
	else if (reply == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

void
lattice_remote_account_load_older(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id,
	guint                 limit,
	GTask                *task
){
	Timeline *t = find_timeline(self, room_id, root_id);
	JsonObject *params;
	Loading *loading;

	if (t == NULL || t->loading)
	{
		if (task != NULL)
		{
			g_task_return_boolean(task, TRUE);
			g_object_unref(task);
		}
		return;
	}
	t->loading = TRUE;
	params = room_params(room_id, root_id);
	json_object_set_int_member(params, "limit", limit);
	loading = g_new0(Loading, 1);
	loading->what = opening_new(self, room_id, root_id);
	loading->task = task;
	lattice_daemon_client_request_internal(self->client, self->account, "timeline.load_older", params,
	                                       task != NULL ? g_task_get_cancellable(task) : self->cancellable, on_older,
	                                       loading);
}

static void
on_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(JsonObject) reply = NULL;
	LatticeEventData *data;
	GError *error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	data = lattice_ipc_event_from_json(lattice_ipc_get_object(reply, "event"));
	if (data == NULL)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such message");
	else
		g_task_return_pointer(task, data, (GDestroyNotify)lattice_event_data_free);
}

void
lattice_remote_account_fetch_event(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *event_id,
	GTask                *task
){
	JsonObject *params = room_params(room_id, NULL);

	lattice_ipc_set_string(params, "event_id", event_id);
	lattice_daemon_client_request_internal(self->client, self->account, "timeline.fetch_event", params,
	                                       g_task_get_cancellable(task), on_fetched, task);
}

/* ── media ───────────────────────────────────────────────────────────── */

/* A download that comes in pieces. */
typedef struct
{
	LatticeDaemonClient *client;   /* ref */
	GTask               *task;
	GByteArray          *bytes;
	gsize                size;
	gint64               handle;
} Download;

static void on_piece(GObject *source, GAsyncResult *result, gpointer user_data);

static void
download_free(
	Download *d
){
	g_object_unref(d->client);
	g_object_unref(d->task);
	g_clear_pointer(&d->bytes, g_byte_array_unref);
	g_free(d);
}

static void
on_piece(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Download *d = user_data;
	g_autoptr(JsonObject) reply = NULL;
	g_autofree guchar *data = NULL;
	const gchar *text;
	GError *error = NULL;
	gsize n = 0;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
	{
		g_task_return_error(d->task, error);
		download_free(d);
		return;
	}
	if (d->bytes->len == 0)
	{
		d->size = (gsize)MAX(lattice_ipc_get_int(reply, "size", 0), 0);
		d->handle = lattice_ipc_get_int(reply, "handle", 0);
	}
	text = lattice_ipc_get_string(reply, "data");
	if (text != NULL)
		data = g_base64_decode(text, &n);
	if (n > 0)
		g_byte_array_append(d->bytes, data, (guint)n);
	if (d->bytes->len < d->size && n > 0 && d->handle != 0)
	{
		JsonObject *params = json_object_new();

		json_object_set_int_member(params, "handle", d->handle);
		json_object_set_int_member(params, "offset", d->bytes->len);
		lattice_daemon_client_request_internal(d->client, NULL, "media.read", params, g_task_get_cancellable(d->task),
		                                       on_piece, d);
		return;
	}
	if (d->bytes->len != d->size)
		g_task_return_new_error(d->task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the download came incomplete");
	else
		g_task_return_pointer(d->task, g_byte_array_free_to_bytes(g_steal_pointer(&d->bytes)),
		                      (GDestroyNotify)g_bytes_unref);
	download_free(d);
}

void
lattice_remote_account_download(
	LatticeRemoteAccount *self,
	const gchar          *mxc_uri,
	guint                 width,
	guint                 height,
	GTask                *task
){
	JsonObject *params = json_object_new();
	Download *d = g_new0(Download, 1);

	d->client = g_object_ref(self->client);
	d->task = task;
	d->bytes = g_byte_array_new();
	lattice_ipc_set_string(params, "mxc", mxc_uri);
	json_object_set_int_member(params, "width", width);
	json_object_set_int_member(params, "height", height);
	lattice_daemon_client_request_internal(self->client, self->account, "media.get", params,
	                                       g_task_get_cancellable(task), on_piece, d);
}

/* ── members, a room's details, threads ──────────────────────────────── */

/* Something was opened whose content comes as events. */
static void
on_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)user_data;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
		g_debug("daemon: not opened: %s", error->message);
}

static void
open_simple(
	LatticeRemoteAccount *self,
	const gchar          *method,
	const gchar          *room_id
){
	lattice_daemon_client_request_internal(self->client, self->account, method, room_params(room_id, NULL),
	                                       self->cancellable, on_opened, NULL);
}

GListModel *
lattice_remote_account_get_members(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	Room *room;

	if (room_id == NULL || lattice_room_list_model_lookup(self->rooms, room_id) == NULL)
		return NULL;
	room = room_of(self, room_id);
	if (room->members == NULL)
	{
		room->members = g_list_store_new(LATTICE_TYPE_MEMBER);
		open_simple(self, "members.open", room_id);
	}
	return G_LIST_MODEL(room->members);
}

static void
take_splice(
	LatticeRemoteAccount *self,
	JsonObject           *params
){
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	JsonObject *splice = lattice_ipc_get_object(params, "splice");
	JsonArray *added = lattice_ipc_get_array(splice, "added");
	Room *room = room_id != NULL ? g_hash_table_lookup(self->by_room, room_id) : NULL;
	g_autoptr(GPtrArray) members = NULL;
	gint64 position = lattice_ipc_get_int(splice, "position", 0);
	gint64 removed = lattice_ipc_get_int(splice, "removed", 0);
	guint n;
	guint i;

	if (room == NULL || room->members == NULL)
		return;
	if (lattice_ipc_get_bool(splice, "reset"))
		g_list_store_remove_all(room->members);
	n = g_list_model_get_n_items(G_LIST_MODEL(room->members));
	if (position < 0 || removed < 0 || position > n || removed > n - position)
	{
		g_warning("daemon: a member list does not fit; asking for it again");
		open_simple(self, "members.open", room_id);
		return;
	}
	members = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; added != NULL && i < json_array_get_length(added); i++)
	{
		JsonNode *node = json_array_get_element(added, i);
		LatticeMember *m = JSON_NODE_HOLDS_OBJECT(node) ? lattice_ipc_member_from_json(json_node_get_object(node))
		                                                : NULL;

		if (m != NULL)
			g_ptr_array_add(members, m);
	}
	g_list_store_splice(room->members, (guint)position, (guint)removed, members->pdata, members->len);
}

static void
on_room_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Opening *opening = user_data;
	LatticeRemoteAccount *self = lattice_account_get_remote_internal(opening->account);
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(GError) error = NULL;
	Room *room;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	room = self != NULL ? g_hash_table_lookup(self->by_room, opening->room_id) : NULL;
	if (reply != NULL && room != NULL && room->room != NULL)
		lattice_room_set_details_internal(room->room, reply);
	opening_free(opening);
}

static void
open_room(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	lattice_daemon_client_request_internal(self->client, self->account, "room.open", room_params(room_id, NULL),
	                                       self->cancellable, on_room_opened, opening_new(self, room_id, NULL));
}

LatticeRoom *
lattice_remote_account_get_room(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	LatticeRoomListItem *item = room_id != NULL ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;
	g_autoptr(JsonObject) details = NULL;
	LatticeRoomFlags flags;
	Room *room;

	if (item == NULL)
		return NULL;
	room = room_of(self, room_id);
	if (room->room != NULL)
		return room->room;
	room->room = lattice_room_new_remote_internal(self->account, room_id,
	                                              lattice_remote_account_get_members(self, room_id));
	/* what the room list knows, until the daemon says the rest; nothing is
	 * allowed until it says so */
	flags = lattice_room_list_item_get_flags(item);
	details = json_object_new();
	lattice_ipc_set_string(details, "display_name", lattice_room_list_item_get_name(item));
	lattice_ipc_set_string(details, "topic", lattice_room_list_item_get_topic(item));
	lattice_ipc_set_string(details, "avatar_mxc", lattice_room_list_item_get_avatar_mxc(item));
	lattice_ipc_set_string(details, "canonical_alias", lattice_room_list_item_get_canonical_alias(item));
	json_object_set_boolean_member(details, "encrypted", (flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0);
	json_object_set_boolean_member(details, "direct", (flags & LATTICE_ROOM_FLAGS_DM) != 0);
	json_object_set_boolean_member(details, "space", (flags & LATTICE_ROOM_FLAGS_SPACE) != 0);
	lattice_ipc_set_enum(details, "membership", LATTICE_TYPE_MEMBERSHIP,
	                     (flags & LATTICE_ROOM_FLAGS_INVITE) != 0 ? LATTICE_MEMBERSHIP_INVITE
	                                                             : LATTICE_MEMBERSHIP_JOIN);
	lattice_room_set_details_internal(room->room, details);
	open_room(self, room_id);
	return room->room;
}

GListModel *
lattice_remote_account_get_threads(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	Room *room;

	if (room_id == NULL || lattice_room_list_model_lookup(self->rooms, room_id) == NULL)
		return NULL;
	room = room_of(self, room_id);
	if (room->list == NULL)
	{
		room->list = g_list_store_new(LATTICE_TYPE_THREAD);
		open_simple(self, "threads.open", room_id);
	}
	return G_LIST_MODEL(room->list);
}

LatticeThread *
lattice_remote_account_get_thread(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id
){
	Room *room = room_id != NULL ? g_hash_table_lookup(self->by_room, room_id) : NULL;

	return room != NULL && root_id != NULL ? g_hash_table_lookup(room->threads, root_id) : NULL;
}

static void
take_threads(
	LatticeRemoteAccount *self,
	JsonObject           *params
){
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	JsonArray *list = lattice_ipc_get_array(params, "threads");
	g_autoptr(GPtrArray) threads = g_ptr_array_new_with_free_func(g_object_unref);
	Room *room = room_id != NULL ? g_hash_table_lookup(self->by_room, room_id) : NULL;
	gboolean same;
	guint i;

	if (room == NULL || room->list == NULL || list == NULL)
		return;
	for (i = 0; i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *object = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		const gchar *root_id = lattice_ipc_get_string(object, "root_id");
		LatticeThread *thread;

		if (root_id == NULL)
			continue;
		thread = lattice_ipc_thread_from_json(object, room_id, g_hash_table_lookup(room->threads, root_id));
		if (g_hash_table_lookup(room->threads, root_id) != thread)
			g_hash_table_replace(room->threads, g_strdup(root_id), g_object_ref(thread));
		g_ptr_array_add(threads, thread);
	}
	/* the threads say themselves what changed in them; the list only moves
	 * when its order did */
	same = threads->len == g_list_model_get_n_items(G_LIST_MODEL(room->list));
	for (i = 0; same && i < threads->len; i++)
	{
		g_autoptr(GObject) at = g_list_model_get_item(G_LIST_MODEL(room->list), i);

		same = at == threads->pdata[i];
	}
	if (!same)
		g_list_store_splice(room->list, 0, g_list_model_get_n_items(G_LIST_MODEL(room->list)), threads->pdata,
		                    threads->len);
}

gchar *
lattice_remote_account_get_typing_label(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	Room *room = room_id != NULL ? g_hash_table_lookup(self->by_room, room_id) : NULL;

	return room != NULL ? g_strdup(room->typing) : NULL;
}

/* ── live locations ──────────────────────────────────────────────────── */

GListModel *
lattice_remote_account_get_live(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	Room *room;

	if (room_id == NULL || lattice_room_list_model_lookup(self->rooms, room_id) == NULL)
		return NULL;
	room = room_of(self, room_id);
	if (room->live == NULL)
	{
		room->live = g_list_store_new(LATTICE_TYPE_LIVE_LOCATION);
		open_simple(self, "live.open", room_id);
	}
	return G_LIST_MODEL(room->live);
}

/* The share the list has already (a map may be showing it), or NULL. */
static LatticeLiveLocation *
known_share(
	GListStore *live,
	JsonObject *object
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(live)); i++)
	{
		LatticeLiveLocation *share = g_list_model_get_item(G_LIST_MODEL(live), i);

		if (g_strcmp0(lattice_live_location_get_share_id(share), lattice_ipc_get_string(object, "id")) == 0 &&
		    lattice_live_location_get_expires(share) == lattice_ipc_get_int(object, "expires", 0))
			return share;
		g_object_unref(share);
	}
	return NULL;
}

static void
take_live(
	LatticeRemoteAccount *self,
	JsonObject           *params
){
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	Room *room = room_id != NULL ? g_hash_table_lookup(self->by_room, room_id) : NULL;
	JsonArray *list = lattice_ipc_get_array(params, "shares");
	g_autoptr(GPtrArray) fresh = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	if (room == NULL || room->live == NULL || list == NULL)
		return;
	for (i = 0; i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		gint64 started = o != NULL ? lattice_ipc_get_int(o, "started", 0) : 0;
		g_autoptr(LatticeLocation) location = NULL;
		LatticeLiveLocation *share;

		if (o == NULL || lattice_ipc_get_string(o, "id") == NULL || lattice_ipc_get_string(o, "user_id") == NULL)
			continue;
		share = known_share(room->live, o);
		if (share == NULL)
			share = lattice_live_location_new(lattice_ipc_get_string(o, "id"), lattice_ipc_get_string(o, "user_id"),
		                                  lattice_ipc_get_string(o, "name"), lattice_ipc_get_string(o, "description"),
		                                  started, MAX(lattice_ipc_get_int(o, "expires", 0) - started, 0),
		                                  lattice_ipc_get_bool(o, "own"));
		if (lattice_ipc_get_string(o, "geo_uri") != NULL)
			location = lattice_location_new_from_geo_uri(lattice_ipc_get_string(o, "geo_uri"), NULL, NULL);
		if (location != NULL)
			lattice_live_location_set_position(share, location, lattice_ipc_get_int(o, "updated", 0));
		g_ptr_array_add(fresh, share);
	}
	/* only where they are changed: the list stays */
	if (fresh->len == g_list_model_get_n_items(G_LIST_MODEL(room->live)))
	{
		for (i = 0; i < fresh->len; i++)
		{
			g_autoptr(GObject) had = g_list_model_get_item(G_LIST_MODEL(room->live), i);

			if ((gpointer)had != fresh->pdata[i])
				break;
		}
		if (i == fresh->len)
			return;
	}
	g_list_store_splice(room->live, 0, g_list_model_get_n_items(G_LIST_MODEL(room->live)), fresh->pdata, fresh->len);
}

/* ── calls ───────────────────────────────────────────────────────────── */

LatticeCall *
lattice_remote_account_get_call(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	LatticeRoomListItem *item = room_id != NULL ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;
	LatticeAccountManager *manager = lattice_account_get_manager_internal(self->account);
	LatticeRoomFlags flags;
	Room *room;

	if (item == NULL)
		return NULL;
	room = room_of(self, room_id);
	if (room->call == NULL)
	{
		flags = lattice_room_list_item_get_flags(item);
		room->call = lattice_call_new_remote_internal(self->account, room_id,
		                                              manager != NULL ? lattice_account_manager_get_config(manager) : NULL,
		                                              (flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0,
		                                              (flags & LATTICE_ROOM_FLAGS_DM) != 0);
		open_simple(self, "call.open", room_id);
	}
	return room->call;
}

void
lattice_remote_account_take_frame(
	LatticeRemoteAccount *self,
	JsonObject           *params
){
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	Room *room = room_id != NULL ? g_hash_table_lookup(self->by_room, room_id) : NULL;

	if (room != NULL && room->call != NULL)
		lattice_call_remote_frame_internal(room->call, params);
}

void
lattice_remote_account_lost(
	LatticeRemoteAccount *self
){
	GHashTableIter it;
	gpointer value;

	g_hash_table_iter_init(&it, self->by_room);
	while (g_hash_table_iter_next(&it, NULL, &value))
		if (((Room *)value)->call != NULL)
			lattice_call_remote_lost_internal(((Room *)value)->call);
}

static void
take_call(
	LatticeRemoteAccount *self,
	const gchar          *event,
	JsonObject           *params
){
	LatticeCall *call = lattice_remote_account_get_call(self, lattice_ipc_get_string(params, "room"));

	if (call == NULL)
		return;
	if (strcmp(event, "recorded") == 0)
	{
		lattice_call_finish_recording_internal(call, g_strdup(lattice_ipc_get_string(params, "dir")),
		                                       lattice_ipc_get_string(params, "path"),
		                                       lattice_ipc_get_string(params, "error"));
		return;
	}
	lattice_call_apply_json_internal(call, lattice_ipc_get_object(params, "call"));
	if (strcmp(event, "incoming") == 0 && lattice_call_get_ringing(call))
		lattice_account_emit_incoming_call_internal(self->account, call);
}

/* ── how far back a search goes ──────────────────────────────────────── */

static void
ask_reach(
	LatticeRemoteAccount *self,
	LatticeSearchReach   *reach
){
	JsonObject *params = room_params(lattice_search_reach_get_room_id(reach), NULL);

	lattice_ipc_set_string(params, "id", lattice_search_reach_get_id_internal(reach));
	lattice_remote_account_tell(self, "reach.open", params);
}

void
lattice_remote_account_open_reach(
	LatticeRemoteAccount *self,
	LatticeSearchReach   *reach
){
	g_ptr_array_add(self->reaches, reach);
	ask_reach(self, reach);
}

void
lattice_remote_account_close_reach(
	LatticeRemoteAccount *self,
	LatticeSearchReach   *reach
){
	JsonObject *params = json_object_new();

	g_ptr_array_remove(self->reaches, reach);
	lattice_ipc_set_string(params, "id", lattice_search_reach_get_id_internal(reach));
	lattice_remote_account_tell(self, "reach.close", params);
}

static void
take_reach(
	LatticeRemoteAccount *self,
	const gchar          *event,
	JsonObject           *params
){
	guint i;

	for (i = 0; i < self->reaches->len; i++)
	{
		g_autoptr(LatticeSearchReach) reach = g_object_ref(self->reaches->pdata[i]);

		if (g_strcmp0(lattice_search_reach_get_id_internal(reach), lattice_ipc_get_string(params, "id")) != 0)
			continue;
		lattice_search_reach_remote_event_internal(reach, event, params);
		return;
	}
}

/* ── the room list ───────────────────────────────────────────────────── */

static void
take_rooms(
	LatticeRemoteAccount *self,
	JsonObject           *params
){
	JsonArray *rooms = lattice_ipc_get_array(params, "rooms");
	g_auto(GStrv) all = lattice_ipc_get_strv(params, "all");
	g_auto(GStrv) removed = lattice_ipc_get_strv(params, "removed");
	g_auto(GStrv) order = lattice_ipc_get_strv(params, "group_order");
	g_auto(GStrv) folded = lattice_ipc_get_strv(params, "groups_collapsed");
	guint i;

	/* every room there is: what the daemon no longer has goes, the others
	 * keep their rows (the open room stays selected) */
	if (all != NULL)
	{
		g_autoptr(GListModel) had = lattice_room_list_model_list_rooms(self->rooms);
		g_autoptr(GHashTable) has = g_hash_table_new(g_str_hash, g_str_equal);

		for (i = 0; all[i] != NULL; i++)
			g_hash_table_add(has, all[i]);
		for (i = 0; i < g_list_model_get_n_items(had); i++)
		{
			g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(had, i);

			if (!g_hash_table_contains(has, lattice_room_list_item_get_room_id(item)))
				lattice_room_list_model_remove_room(self->rooms, lattice_room_list_item_get_room_id(item));
		}
	}
	if (order != NULL)
		lattice_room_list_model_set_group_order(self->rooms, (const gchar * const *)order);
	if (folded != NULL)
		lattice_room_list_model_set_collapsed_groups(self->rooms, (const gchar * const *)folded);
	for (i = 0; rooms != NULL && i < json_array_get_length(rooms); i++)
	{
		JsonNode *node = json_array_get_element(rooms, i);
		JsonObject *object = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		g_autoptr(LatticeRoomData) data = lattice_ipc_room_from_json(object);

		if (data == NULL)
			continue;
		lattice_room_list_model_update_room(self->rooms, data);
		lattice_room_list_model_set_presence(self->rooms, data->room_id,
		                                     (LatticePresence)lattice_ipc_get_enum(object, "presence",
		                                                                           LATTICE_TYPE_PRESENCE,
		                                                                           LATTICE_PRESENCE_UNKNOWN),
		                                     lattice_ipc_get_string(object, "status"));
	}
	for (i = 0; removed != NULL && removed[i] != NULL; i++)
		lattice_room_list_model_remove_room(self->rooms, removed[i]);
}

gboolean
lattice_remote_account_has_older(
	LatticeRemoteAccount *self,
	const gchar          *room_id
){
	Timeline *t = find_timeline(self, room_id, NULL);

	return t != NULL && t->older;
}

/* ── what the user writes ────────────────────────────────────────────── */

typedef struct
{
	LatticeAccount       *account;   /* ref */
	LatticeTimelineModel *timeline;  /* ref */
	gchar                *txn_id;    /* the echo it made, or NULL */
	LatticeEventData     *data;      /* that echo, or NULL */
	gchar                *path;      /* the file it sends, or NULL */
} Sending;

static void
on_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Sending *sending = user_data;
	LatticeRemoteAccount *self = lattice_account_get_remote_internal(sending->account);
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	/* refused before it was queued: the echo says so, and can be retried */
	if (reply == NULL && sending->txn_id != NULL)
	{
		gboolean there = lattice_timeline_model_set_send_failed(sending->timeline, sending->txn_id, error->message);
		Unsent *unsent = self != NULL ? find_unsent(self, sending->txn_id) : NULL;

		if (unsent != NULL)
		{
			g_free(unsent->error);
			unsent->error = g_strdup(error->message);
		}
		/* discarded while it was on its way: gone is gone */
		else if (self != NULL && there)
		{
			unsent = g_new0(Unsent, 1);
			unsent->data = g_steal_pointer(&sending->data);
			unsent->path = g_steal_pointer(&sending->path);
			unsent->timeline = g_object_ref(sending->timeline);
			unsent->error = g_strdup(error->message);
			g_ptr_array_add(self->unsent, unsent);
		}
	}
	else if (reply == NULL)
		lattice_account_report_internal(sending->account, error->message);
	else if (self != NULL && sending->txn_id != NULL)
		g_ptr_array_remove(self->unsent, find_unsent(self, sending->txn_id));
	g_clear_pointer(&sending->data, lattice_event_data_free);
	g_free(sending->path);
	g_object_unref(sending->account);
	g_object_unref(sending->timeline);
	g_free(sending->txn_id);
	g_free(sending);
}

static JsonObject *
controller_params(
	LatticeChatController *controller
){
	return room_params(lattice_chat_controller_get_room_id(controller),
	                   lattice_chat_controller_get_thread_root(controller));
}

static void
on_outgoing(
	LatticeChatController *controller,
	LatticeEventData      *data,
	const gchar           *local_path,
	gpointer               user_data
){
	LatticeRemoteAccount *self = user_data;
	JsonObject *params = controller_params(controller);
	Sending *sending = g_new0(Sending, 1);
	Unsent *unsent = find_unsent(self, data->txn_id);

	/* tried again: as it was written.  The controller makes it from the row,
	 * which knows neither the file nor whom it mentions */
	if (unsent != NULL)
	{
		data = unsent->data;
		local_path = unsent->path;
	}
	sending->account = g_object_ref(self->account);
	sending->timeline = g_object_ref(lattice_chat_controller_get_timeline(controller));
	if (data->relation == LATTICE_EVENT_RELATION_NONE)
	{
		sending->txn_id = g_strdup(data->txn_id);
		sending->data = lattice_event_data_copy(data);
	}
	json_object_set_object_member(params, "event", lattice_ipc_event_to_json(data));
	/* the daemon runs on this machine as this user: it reads the file */
	if (local_path != NULL)
	{
		g_autofree gchar *full = g_canonicalize_filename(local_path, NULL);

		lattice_ipc_set_string(params, "path", full);
		sending->path = g_steal_pointer(&full);
	}
	/* not cancelled with the client: what was sent is sent */
	lattice_daemon_client_request_internal(self->client, self->account, "chat.send", params, NULL, on_sent, sending);
}

static void
on_discard(
	LatticeChatController *controller,
	const gchar           *txn_id,
	gpointer               user_data
){
	LatticeRemoteAccount *self = user_data;
	JsonObject *params = controller_params(controller);

	g_ptr_array_remove(self->unsent, find_unsent(self, txn_id));
	lattice_ipc_set_string(params, "txn_id", txn_id);
	lattice_remote_account_tell(self, "chat.discard", params);
}

/* The commands the daemon runs; the others are a frontend's. */
static gboolean
on_room_command(
	LatticeChatController *controller,
	const gchar           *command,
	const gchar           *argument,
	gpointer               user_data
){
	static const gchar *const known[] = {
		"notify", "join", "createroom", "delpack", "createspace", "dm", "nick", "status", "presence", "leave",
		"invite", "kick", "ban", "unban", "topic", "ignore", "unignore", "report", "knock", NULL
	};
	JsonObject *params;

	if (!g_strv_contains(known, command))
		return FALSE;
	params = controller_params(controller);
	lattice_ipc_set_string(params, "command", command);
	lattice_ipc_set_string(params, "argument", argument);
	lattice_remote_account_tell(user_data, "chat.command", params);
	return TRUE;
}

/* What the daemon last said; it checks again when the message arrives. */
static void
on_check_trust(
	LatticeChatController *controller,
	gpointer               user_data
){
	Timeline *t = find_timeline(user_data, lattice_chat_controller_get_room_id(controller),
	                            lattice_chat_controller_get_thread_root(controller));

	if (t != NULL)
		set_unverified(controller, t);
}

static void
on_unverified_accepted(
	LatticeChatController *controller,
	const gchar           *key,
	gpointer               user_data
){
	JsonObject *params = controller_params(controller);
	Timeline *t = find_timeline(user_data, lattice_chat_controller_get_room_id(controller),
	                            lattice_chat_controller_get_thread_root(controller));

	/* @key is the daemon's own name for them, or (set_unverified()) their
	 * description from one that gives none */
	lattice_ipc_set_string(params, "unverified", t != NULL ? t->unverified : key);
	if (t == NULL || t->unverified_key != NULL)
		lattice_ipc_set_string(params, "unverified_key", key);
	lattice_remote_account_tell(user_data, "chat.accept_unverified", params);
}

static gboolean
on_schedule(
	LatticeChatController *controller,
	LatticeEventData      *data,
	gint64                 send_at,
	gpointer               user_data
){
	JsonObject *params = controller_params(controller);

	json_object_set_object_member(params, "event", lattice_ipc_event_to_json(data));
	json_object_set_int_member(params, "send_at", send_at);
	lattice_remote_account_tell(user_data, "chat.schedule", params);
	return TRUE;
}

static gboolean
on_poll(
	LatticeChatController *controller,
	LatticePollAction      action,
	LatticePoll           *poll,
	gchar                **answers,
	gpointer               user_data
){
	JsonObject *params = controller_params(controller);

	lattice_ipc_set_enum(params, "action", LATTICE_TYPE_POLL_ACTION, (gint)action);
	if (action == LATTICE_POLL_ACTION_START)
		json_object_set_object_member(params, "poll", lattice_ipc_poll_to_json(poll));
	else
		lattice_ipc_set_string(params, "event_id", lattice_poll_get_event_id(poll));
	lattice_ipc_set_strv(params, "answers", (const gchar * const *)answers);
	lattice_remote_account_tell(user_data, "chat.poll", params);
	return TRUE;
}

static gboolean
on_game(
	LatticeChatController *controller,
	LatticeGameKind        kind,
	gchar                **invitees,
	gpointer               user_data
){
	JsonObject *params = controller_params(controller);

	lattice_ipc_set_enum(params, "kind", LATTICE_TYPE_GAME_KIND, (gint)kind);
	lattice_ipc_set_strv(params, "players", (const gchar * const *)invitees);
	lattice_remote_account_tell(user_data, "chat.game", params);
	return TRUE;
}

static gboolean
on_location(
	LatticeChatController *controller,
	LatticeLocationAction  action,
	LatticeLocation       *location,
	const gchar           *description,
	gint64                 duration_ms,
	gpointer               user_data
){
	JsonObject *params = controller_params(controller);

	lattice_ipc_set_enum(params, "action", LATTICE_TYPE_LOCATION_ACTION, (gint)action);
	if (location != NULL)
	{
		g_autofree gchar *geo = lattice_location_dup_geo_uri(location);

		lattice_ipc_set_string(params, "geo_uri", geo);
		lattice_ipc_set_string(params, "label", lattice_location_get_description(location));
	}
	lattice_ipc_set_string(params, "description", description);
	json_object_set_int_member(params, "duration_ms", duration_ms);
	lattice_remote_account_tell(user_data, "chat.location", params);
	return TRUE;
}

void
lattice_remote_account_attach_controller(
	LatticeRemoteAccount  *self,
	LatticeChatController *controller
){
	Timeline *t;

	if (g_ptr_array_find(self->controllers, controller, NULL))
		return;
	g_ptr_array_add(self->controllers, controller);
	g_object_weak_ref(G_OBJECT(controller), on_controller_gone, self);
	g_signal_connect(controller, "outgoing", G_CALLBACK(on_outgoing), self);
	g_signal_connect(controller, "discard", G_CALLBACK(on_discard), self);
	g_signal_connect(controller, "room-command", G_CALLBACK(on_room_command), self);
	g_signal_connect(controller, "check-trust", G_CALLBACK(on_check_trust), self);
	g_signal_connect(controller, "unverified-accepted", G_CALLBACK(on_unverified_accepted), self);
	g_signal_connect(controller, "schedule", G_CALLBACK(on_schedule), self);
	g_signal_connect(controller, "poll", G_CALLBACK(on_poll), self);
	g_signal_connect(controller, "location", G_CALLBACK(on_location), self);
	g_signal_connect(controller, "game", G_CALLBACK(on_game), self);
	lattice_chat_controller_set_own_name(controller, lattice_account_get_display_name(self->account));
	t = find_timeline(self, lattice_chat_controller_get_room_id(controller),
	                  lattice_chat_controller_get_thread_root(controller));
	if (t != NULL)
		tell_controllers(self, t);
}

/* ── events ──────────────────────────────────────────────────────────── */

void
lattice_remote_account_event(
	LatticeRemoteAccount *self,
	const gchar          *event,
	JsonObject           *params
){
	const gchar *room_id = lattice_ipc_get_string(params, "room");

	if (strcmp(event, "rooms.changed") == 0)
		take_rooms(self, params);
	else if (strcmp(event, "timeline.changes") == 0)
		take_changes(self, params);
	else if (strcmp(event, "members.splice") == 0)
		take_splice(self, params);
	else if (strcmp(event, "threads.list") == 0)
		take_threads(self, params);
	else if (strcmp(event, "room.details") == 0 && room_id != NULL)
	{
		Room *room = g_hash_table_lookup(self->by_room, room_id);

		if (room != NULL && room->room != NULL)
			lattice_room_set_details_internal(room->room, lattice_ipc_get_object(params, "details"));
	}
	else if (strcmp(event, "room.typing") == 0 && room_id != NULL)
		set_typing(self, room_id, lattice_ipc_get_string(params, "label"));
	else if (strcmp(event, "room.unverified") == 0 && room_id != NULL)
	{
		Timeline *t = find_timeline(self, room_id, lattice_ipc_get_string(params, "thread"));

		if (t != NULL)
		{
			g_free(t->unverified);
			t->unverified = g_strdup(lattice_ipc_get_string(params, "description"));
			g_free(t->unverified_key);
			t->unverified_key = g_strdup(lattice_ipc_get_string(params, "key"));
			tell_controllers(self, t);
		}
	}
	else if (g_str_has_prefix(event, "security."))
		lattice_security_center_remote_event_internal(lattice_account_get_security(self->account),
		                                              event + strlen("security."), params);
	else if (strcmp(event, "room.live") == 0)
		take_live(self, params);
	else if (g_str_has_prefix(event, "call."))
		take_call(self, event + strlen("call."), params);
	else if (g_str_has_prefix(event, "reach."))
		take_reach(self, event + strlen("reach."), params);
	else if (strcmp(event, "account.indexed") == 0 && lattice_account_get_data_internal(self->account) != NULL)
		lattice_account_data_emit_indexed(lattice_account_get_data_internal(self->account));
	else if (strcmp(event, "account.synced") == 0 && lattice_account_get_data_internal(self->account) != NULL)
		lattice_account_data_emit_synced(lattice_account_get_data_internal(self->account));
	else if (strcmp(event, "account.store_changed") == 0 && lattice_account_get_data_internal(self->account) != NULL)
		lattice_account_data_emit_store_changed(lattice_account_get_data_internal(self->account),
		                                        lattice_ipc_get_string(params, "key"));
	else if (strcmp(event, "emotes.changed") == 0)
		lattice_account_emotes_remote_changed_internal(self->account, params);
	else if (strcmp(event, "emotes.progress") == 0)
		lattice_account_emit_emoji_progress_internal(self->account, (guint)lattice_ipc_get_int(params, "done", 0),
		                                             (guint)lattice_ipc_get_int(params, "total", 0));
	else if (strcmp(event, "account.changed") == 0)
		lattice_account_apply_state_internal(self->account, lattice_ipc_get_object(params, "state"));
	else if (strcmp(event, "account.action_failed") == 0 && lattice_ipc_get_string(params, "message") != NULL)
		lattice_account_report_internal(self->account, lattice_ipc_get_string(params, "message"));
	else if (strcmp(event, "account.room_joined") == 0 && room_id != NULL)
		lattice_account_emit_room_joined_internal(self->account, room_id);
	else if (strcmp(event, "account.reset") == 0)
		lattice_remote_account_reopen(self);
}

void
lattice_remote_account_reopen(
	LatticeRemoteAccount *self
){
	GHashTableIter it;
	gpointer key;
	gpointer value;

	lattice_account_emotes_reopen_remote_internal(self->account);
	lattice_security_center_reopen_remote_internal(lattice_account_get_security(self->account));
	/* the rows stay on screen until the new ones come, which take their
	 * place in one redraw */
	g_hash_table_iter_init(&it, self->timelines);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		Timeline *t = value;

		t->loading = FALSE;
		open_timeline(self, t);
	}
	g_hash_table_iter_init(&it, self->by_room);
	while (g_hash_table_iter_next(&it, &key, &value))
	{
		Room *room = value;

		if (room->members != NULL)
			open_simple(self, "members.open", key);
		if (room->list != NULL)
			open_simple(self, "threads.open", key);
		if (room->live != NULL)
			open_simple(self, "live.open", key);
		if (room->call != NULL)
			open_simple(self, "call.open", key);
		if (room->room != NULL)
			open_room(self, key);
	}
	{
		guint i;

		for (i = 0; i < self->reaches->len; i++)
			ask_reach(self, self->reaches->pdata[i]);
	}
}
