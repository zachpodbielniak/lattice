/* lattice-daemon-calls.c - the account's calls, for the clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The daemon is in the call; the clients show it (lattice-call-remote.c).
 * A client that looks at a room opens its call and hears of every change
 * (call.state); a client with a window gets the pictures too (call.frame).
 *
 * A call is only ever on while a client shows it: when the last one goes,
 * the daemon hangs up.  Nobody should be heard by a program they cannot
 * see.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "call/lattice-call-private.h"
#include "ipc/lattice-daemon-private.h"

#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

/* One participant's camera or screen on its way to one client. */
typedef struct
{
	struct _OpenCall       *open;         /* borrowed */
	LatticePeer            *peer;         /* borrowed: the stream goes with it */
	LatticeCallParticipant *participant;  /* ref */
	gboolean                screen;
	gchar                  *path;         /* the file its pictures go through, or NULL */
	gint                    fd;
	gboolean                in_flight;    /* the client has not answered yet */
	gboolean                newer;        /* there is another picture since */
	gint                    refs;
} Stream;

/* A room's call that at least one client shows. */
typedef struct _OpenCall
{
	LatticeCallsWatch *watch;    /* borrowed */
	LatticeCall       *call;     /* ref */
	GPtrArray         *peers;    /* LatticePeer (borrowed) */
	GPtrArray         *followed; /* LatticeCallParticipant */
	GPtrArray         *streams;  /* Stream */
	LatticeIpcLink    *recorder; /* ref: who records the call, or NULL */
	guint              idle;
} OpenCall;

struct _LatticeCallsWatch
{
	LatticeDaemon  *daemon;      /* borrowed */
	LatticeAccount *account;     /* borrowed: the watch that has us holds it */
	GHashTable     *open;        /* room id -> OpenCall */
};

static JsonObject *
call_params(
	LatticeCallsWatch *self,
	LatticeCall       *call
){
	JsonObject *params = json_object_new();

	lattice_ipc_set_string(params, "account", lattice_account_get_user_id(self->account));
	lattice_ipc_set_string(params, "room", lattice_call_get_room_id(call));
	return params;
}

/* ── pictures ────────────────────────────────────────────────────────── */

static void pump(Stream *stream);

static void
stream_unref(
	Stream *stream
){
	if (--stream->refs > 0)
		return;
	if (stream->fd >= 0)
		close(stream->fd);
	if (stream->path != NULL)
		g_unlink(stream->path);
	g_free(stream->path);
	g_object_unref(stream->participant);
	g_free(stream);
}

/* The call or the client goes; an answer still to come finds it gone. */
static void
stream_drop(
	gpointer data
){
	Stream *stream = data;

	g_signal_handlers_disconnect_by_data(stream->participant, stream);
	stream->open = NULL;
	stream->peer = NULL;
	stream_unref(stream);
}

static void
on_frame_taken(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Stream *stream = user_data;
	g_autoptr(JsonObject) reply = lattice_ipc_link_request_finish(LATTICE_IPC_LINK(source), result, NULL);

	stream->in_flight = FALSE;
	if (reply != NULL && stream->open != NULL && stream->newer)
		pump(stream);
	stream_unref(stream);
}

/* The whole of @bytes at the start of the stream's file. */
static gboolean
write_frame(
	Stream *stream,
	GBytes *bytes
){
	gsize length;
	const gchar *data = g_bytes_get_data(bytes, &length);
	gsize at = 0;

	if (stream->path == NULL)
	{
		stream->path = g_strdup_printf("%s.frame-XXXXXX",
		                               lattice_daemon_get_socket_path(stream->open->watch->daemon));
		stream->fd = g_mkstemp_full(stream->path, O_RDWR | O_CLOEXEC, 0600);
		if (stream->fd < 0)
		{
			g_clear_pointer(&stream->path, g_free);
			return FALSE;
		}
	}
	while (at < length)
	{
		gssize n = pwrite(stream->fd, data + at, length - at, (off_t)at);

		if (n <= 0)
			return FALSE;
		at += (gsize)n;
	}
	return TRUE;
}

/* The newest picture to the client, unless it still has one to look at. */
static void
pump(
	Stream *stream
){
	JsonObject *params;
	g_autoptr(GBytes) bytes = NULL;
	guint width = 0;
	guint height = 0;
	guint stride = 0;

	if (stream->in_flight)
	{
		stream->newer = TRUE;
		return;
	}
	stream->newer = FALSE;
	bytes = stream->screen ? lattice_call_participant_get_screen_frame(stream->participant, &width, &height, &stride)
	                       : lattice_call_participant_get_frame(stream->participant, &width, &height, &stride);
	params = call_params(stream->open->watch, stream->open->call);
	lattice_ipc_set_string(params, "key", lattice_call_participant_get_key_internal(stream->participant));
	json_object_set_boolean_member(params, "screen", stream->screen);
	/* no size: there is no picture any more */
	if (bytes != NULL && write_frame(stream, bytes))
	{
		lattice_ipc_set_string(params, "path", stream->path);
		json_object_set_int_member(params, "width", width);
		json_object_set_int_member(params, "height", height);
		json_object_set_int_member(params, "stride", stride);
	}
	stream->in_flight = TRUE;
	stream->refs++;
	lattice_ipc_link_request_async(stream->peer->link, "call.frame", params, NULL, on_frame_taken, stream);
}

static void
on_frame(
	LatticeCallParticipant *participant,
	gpointer                user_data
){
	(void)participant;
	pump(user_data);
}

static void
add_stream(
	OpenCall               *open,
	LatticePeer            *peer,
	LatticeCallParticipant *participant,
	gboolean                screen
){
	Stream *stream = g_new0(Stream, 1);

	stream->open = open;
	stream->peer = peer;
	stream->participant = g_object_ref(participant);
	stream->screen = screen;
	stream->fd = -1;
	stream->refs = 1;
	g_signal_connect(participant, screen ? "screen-frame" : "frame", G_CALLBACK(on_frame), stream);
	g_ptr_array_add(open->streams, stream);
	if (screen ? lattice_call_participant_get_has_screen_frame(participant)
	           : lattice_call_participant_get_has_frame(participant))
		pump(stream);
}

/* Every client with a window gets every participant's pictures. */
static void
match_streams(
	OpenCall *open
){
	guint i;
	guint j;
	guint k;

	for (i = open->streams->len; i > 0; i--)
	{
		Stream *stream = open->streams->pdata[i - 1];

		if (!g_ptr_array_find(open->followed, stream->participant, NULL) ||
		    !g_ptr_array_find(open->peers, stream->peer, NULL))
			g_ptr_array_remove_index_fast(open->streams, i - 1);
	}
	for (i = 0; i < open->peers->len; i++)
	{
		LatticePeer *peer = open->peers->pdata[i];

		if (!peer->window)
			continue;
		for (j = 0; j < open->followed->len; j++)
		{
			gboolean had = FALSE;

			for (k = 0; k < open->streams->len && !had; k++)
			{
				Stream *stream = open->streams->pdata[k];

				had = stream->peer == peer && stream->participant == open->followed->pdata[j];
			}
			if (had)
				continue;
			add_stream(open, peer, open->followed->pdata[j], FALSE);
			add_stream(open, peer, open->followed->pdata[j], TRUE);
		}
	}
}

/* ── the state ───────────────────────────────────────────────────────── */

static void
send_state(
	OpenCall *open
){
	guint i;

	g_clear_handle_id(&open->idle, g_source_remove);
	for (i = 0; i < open->peers->len; i++)
	{
		JsonObject *params = call_params(open->watch, open->call);

		json_object_set_object_member(params, "call", lattice_call_to_json_internal(open->call));
		lattice_ipc_link_notify(((LatticePeer *)open->peers->pdata[i])->link, "call.state", params);
	}
	/* after the tiles they belong to */
	match_streams(open);
}

static gboolean
on_idle(
	gpointer user_data
){
	OpenCall *open = user_data;

	open->idle = 0;
	send_state(open);
	return G_SOURCE_REMOVE;
}

static void
on_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	OpenCall *open = user_data;

	(void)object;
	(void)pspec;
	if (open->idle == 0)
		open->idle = g_idle_add_full(G_PRIORITY_HIGH_IDLE, on_idle, open, NULL);
}

static void
unfollow(
	OpenCall *open
){
	guint i;

	for (i = 0; i < open->followed->len; i++)
		g_signal_handlers_disconnect_by_data(open->followed->pdata[i], open);
	g_ptr_array_set_size(open->followed, 0);
}

static void
on_participants(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	OpenCall *open = user_data;
	guint i;

	(void)position;
	(void)removed;
	(void)added;
	unfollow(open);
	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		GObject *participant = g_list_model_get_item(model, i);

		g_signal_connect(participant, "notify", G_CALLBACK(on_changed), open);
		g_ptr_array_add(open->followed, participant);
	}
	on_changed(NULL, NULL, open);
}

/* The file goes to the client that recorded; without one it is wiped by
 * the call, as when nobody takes it. */
static void
on_recorded(
	LatticeCall *call,
	const gchar *path,
	const gchar *error,
	gpointer     user_data
){
	OpenCall *open = user_data;
	JsonObject *params;
	g_autofree gchar *dir = NULL;

	if (open->recorder == NULL || !lattice_ipc_link_get_open(open->recorder))
		return;
	params = call_params(open->watch, call);
	if (path != NULL)
		dir = lattice_call_take_recording_dir(call);
	lattice_ipc_set_string(params, "path", path);
	lattice_ipc_set_string(params, "dir", dir);
	lattice_ipc_set_string(params, "error", error);
	lattice_ipc_link_notify(open->recorder, "call.recorded", params);
	g_clear_object(&open->recorder);
}

static void
open_call_free(
	gpointer data
){
	OpenCall *open = data;

	g_clear_handle_id(&open->idle, g_source_remove);
	g_signal_handlers_disconnect_by_data(open->call, open);
	if (lattice_call_get_participants(open->call) != NULL)
		g_signal_handlers_disconnect_by_data(lattice_call_get_participants(open->call), open);
	g_ptr_array_unref(open->streams);
	unfollow(open);
	g_ptr_array_unref(open->followed);
	g_ptr_array_unref(open->peers);
	g_clear_object(&open->recorder);
	g_object_unref(open->call);
	g_free(open);
}

/* ── the watch ───────────────────────────────────────────────────────── */

static void
on_incoming(
	LatticeAccount *account,
	LatticeCall    *call,
	gpointer        user_data
){
	LatticeCallsWatch *self = user_data;
	JsonObject *params = call_params(self, call);

	(void)account;
	json_object_set_object_member(params, "call", lattice_call_to_json_internal(call));
	lattice_daemon_broadcast_internal(self->daemon, "call.incoming", params);
}

LatticeCallsWatch *
lattice_calls_watch_new(
	LatticeDaemon  *daemon,
	LatticeAccount *account
){
	LatticeCallsWatch *self = g_new0(LatticeCallsWatch, 1);

	self->daemon = daemon;
	self->account = account;
	self->open = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, open_call_free);
	/* for an answer that comes after the watch went (on_done()) */
	g_object_set_data(G_OBJECT(account), "lattice-calls-watch", self);
	g_signal_connect(account, "incoming-call", G_CALLBACK(on_incoming), self);
	return self;
}

void
lattice_calls_watch_free(
	LatticeCallsWatch *self
){
	g_signal_handlers_disconnect_by_data(self->account, self);
	g_object_set_data(G_OBJECT(self->account), "lattice-calls-watch", NULL);
	g_hash_table_unref(self->open);
	g_free(self);
}

/* The rooms are other objects now, and their calls with them. */
void
lattice_calls_watch_reset(
	LatticeCallsWatch *self
){
	g_hash_table_remove_all(self->open);
}

void
lattice_calls_watch_drop_peer(
	LatticeCallsWatch *self,
	LatticePeer       *peer
){
	GHashTableIter it;
	gpointer value;

	g_hash_table_iter_init(&it, self->open);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		OpenCall *open = value;

		if (!g_ptr_array_remove(open->peers, peer))
			continue;
		if (open->recorder == peer->link)
		{
			lattice_call_stop_recording(open->call);
			g_clear_object(&open->recorder);
		}
		match_streams(open);
		if (open->peers->len > 0)
			continue;
		/* also a join that is still under way: nobody would see the call */
		lattice_call_hang_up(open->call);
		g_hash_table_iter_remove(&it);
	}
}

static OpenCall *
open_call(
	LatticeCallsWatch *self,
	LatticePeer       *peer,
	LatticeCall       *call
){
	OpenCall *open = g_hash_table_lookup(self->open, lattice_call_get_room_id(call));

	if (open == NULL)
	{
		GListModel *participants = lattice_call_get_participants(call);

		open = g_new0(OpenCall, 1);
		open->watch = self;
		open->call = g_object_ref(call);
		open->peers = g_ptr_array_new();
		open->followed = g_ptr_array_new_with_free_func(g_object_unref);
		open->streams = g_ptr_array_new_with_free_func(stream_drop);
		g_signal_connect(call, "notify", G_CALLBACK(on_changed), open);
		g_signal_connect(call, "recording-finished", G_CALLBACK(on_recorded), open);
		g_signal_connect(participants, "items-changed", G_CALLBACK(on_participants), open);
		on_participants(participants, 0, 0, 0, open);
		g_hash_table_replace(self->open, g_strdup(lattice_call_get_room_id(call)), open);
	}
	if (!g_ptr_array_find(open->peers, peer, NULL))
		g_ptr_array_add(open->peers, peer);
	return open;
}

/* ── the methods ─────────────────────────────────────────────────────── */

typedef struct
{
	LatticeAccount    *account; /* ref */
	LatticeIpcCall    *asked;
	gboolean         (*finish)(LatticeCall *, GAsyncResult *, GError **);
	LatticeIpcLink    *recorder; /* ref, or NULL: who asked to record */
} Pending;

/*
 * The recording @link asked for runs: it gets the file.  Only now, as one
 * that was refused must not be the recorder of another client's.
 */
static void
take_recorder(
	OpenCall       *open,
	LatticeCall    *call,
	LatticeIpcLink *link
){
	/* gone while it started: nobody would take the file */
	if (open == NULL || !lattice_ipc_link_get_open(link))
	{
		lattice_call_stop_recording(call);
		return;
	}
	g_set_object(&open->recorder, link);
}

static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *p = user_data;
	g_autoptr(LatticeAccount) account = p->account;
	g_autoptr(LatticeIpcLink) recorder = p->recorder;
	GError *error = NULL;
	gboolean ok = p->finish(LATTICE_CALL(source), result, &error);
	LatticeCallsWatch *watch = g_object_get_data(G_OBJECT(account), "lattice-calls-watch");
	OpenCall *open = watch != NULL ? g_hash_table_lookup(watch->open, lattice_call_get_room_id(LATTICE_CALL(source)))
	                               : NULL;

	if (ok && recorder != NULL)
		take_recorder(open, LATTICE_CALL(source), recorder);
	/* what the answer is about goes first: a question about another call
	 * server names it */
	if (open != NULL)
		send_state(open);
	if (ok)
		lattice_ipc_call_return(p->asked, NULL);
	else
		lattice_ipc_call_fail(p->asked, error);
}

static JsonObject *
describe_devices(
	LatticeCall *call
){
	JsonObject *object = json_object_new();
	JsonArray *list = json_array_new();
	GListModel *models[2];
	guint m;
	guint i;

	models[0] = lattice_call_get_microphones(call);
	models[1] = lattice_call_get_cameras(call);
	for (m = 0; m < G_N_ELEMENTS(models); m++)
		for (i = 0; i < g_list_model_get_n_items(models[m]); i++)
		{
			g_autoptr(LatticeCallDevice) device = g_list_model_get_item(models[m], i);
			JsonObject *o = json_object_new();

			lattice_ipc_set_string(o, "name", lattice_call_device_get_name(device));
			lattice_ipc_set_enum(o, "kind", LATTICE_TYPE_CALL_DEVICE_KIND, (gint)lattice_call_device_get_kind(device));
			json_object_set_boolean_member(o, "selected", lattice_call_device_get_selected(device));
			json_array_add_object_element(list, o);
		}
	json_object_set_array_member(object, "devices", list);
	return object;
}

/* The probe has answered: so does the daemon. */
static void
on_devices_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)result;
	lattice_ipc_call_return(user_data, describe_devices(LATTICE_CALL(source)));
}

static gboolean
select_device(
	LatticeCall  *call,
	JsonObject   *params,
	GError      **error
){
	LatticeCallDeviceKind kind = (LatticeCallDeviceKind)lattice_ipc_get_enum(params, "kind", LATTICE_TYPE_CALL_DEVICE_KIND,
	                                                                         LATTICE_CALL_DEVICE_KIND_MICROPHONE);
	GListModel *model = kind == LATTICE_CALL_DEVICE_KIND_CAMERA ? lattice_call_get_cameras(call)
	                                                            : lattice_call_get_microphones(call);
	g_autoptr(LatticeCallDevice) device =
		g_list_model_get_item(model, (guint)CLAMP(lattice_ipc_get_int(params, "index", 0), 0, G_MAXINT));

	/* the place in the list, and the name: the list may be another now */
	if (device == NULL || g_strcmp0(lattice_call_device_get_name(device), lattice_ipc_get_string(params, "name")) != 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "No such device");
		return FALSE;
	}
	return lattice_call_select_device(call, device, error);
}

gboolean
lattice_calls_watch_run(
	LatticeCallsWatch *self,
	LatticePeer       *peer,
	LatticeIpcCall    *asked,
	JsonObject        *params
){
	const gchar *method = lattice_ipc_call_get_method(asked);
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	LatticeCall *call = room_id != NULL ? lattice_account_get_call(self->account, room_id) : NULL;
	GCancellable *c = lattice_ipc_call_get_cancellable(asked);
	GError *error = NULL;
	gboolean ok = TRUE;
	OpenCall *open;
	Pending *p;

	if (call == NULL)
	{
		lattice_ipc_call_fail(asked, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                                                 "the account is not in this room"));
		return TRUE;
	}
	/* whoever does something in a call shows it */
	open = open_call(self, peer, call);
	p = g_new0(Pending, 1);
	p->account = g_object_ref(self->account);
	p->asked = asked;
	if (strcmp(method, "call.join") == 0)
	{
		const gchar *server = lattice_ipc_get_string(params, "server");

		/* what the user agreed to, for exactly what they were shown; the
		 * call asks for the rest again */
		if (lattice_ipc_get_bool(params, "unencrypted"))
			lattice_call_confirm_unencrypted(call);
		if (!lattice_call_get_joined(call))
			call->direct_media_confirmed = lattice_ipc_get_bool(params, "direct_media");
		if (lattice_ipc_get_bool(params, "own_server"))
			lattice_call_use_own_call_server(call);
		else if (server != NULL && lattice_call_service_url_equal_internal(server, call->foreign_service))
			lattice_call_confirm_call_server(call);
		if (json_object_has_member(params, "media"))
			lattice_call_set_media_enabled(call, lattice_ipc_get_bool(params, "media"));
		p->finish = lattice_call_join_finish;
		lattice_call_start_internal(call, (LatticeCallIntent)lattice_ipc_get_enum(params, "intent", LATTICE_TYPE_CALL_INTENT,
		                                                                          LATTICE_CALL_INTENT_AUDIO),
		                            lattice_ipc_get_bool(params, "camera"), g_task_new(call, NULL, on_done, p));
		return TRUE;
	}
	if (strcmp(method, "call.leave") == 0)
	{
		p->finish = lattice_call_leave_finish;
		lattice_call_leave_async(call, NULL, on_done, p);
		return TRUE;
	}
	if (strcmp(method, "call.screen") == 0)
	{
		p->finish = lattice_call_set_screen_share_enabled_finish;
		lattice_call_set_screen_share_enabled_async(call, lattice_ipc_get_bool(params, "on"),
		                                            lattice_ipc_get_string(params, "parent_window"), c, on_done, p);
		return TRUE;
	}
	if (strcmp(method, "call.record") == 0)
	{
		p->recorder = g_object_ref(peer->link);
		p->finish = lattice_call_start_recording_finish;
		lattice_call_start_recording_async(call, c, on_done, p);
		return TRUE;
	}
	g_object_unref(p->account);
	g_free(p);
	if (strcmp(method, "call.devices") == 0)
	{
		lattice_call_wait_devices_internal(call, g_task_new(call, NULL, on_devices_listed, asked));
		return TRUE;
	}
	if (strcmp(method, "call.open") == 0)
		;
	else if (strcmp(method, "call.mute") == 0)
		lattice_call_set_microphone_muted(call, lattice_ipc_get_bool(params, "muted"));
	else if (strcmp(method, "call.camera") == 0)
		lattice_call_set_camera_enabled(call, lattice_ipc_get_bool(params, "on"));
	else if (strcmp(method, "call.record_stop") == 0)
		lattice_call_stop_recording(call);
	else if (strcmp(method, "call.decline") == 0)
		ok = lattice_call_decline(call, &error);
	else if (strcmp(method, "call.select_device") == 0)
		ok = select_device(call, params, &error);
	else
		return FALSE;
	send_state(open);
	if (ok)
		lattice_ipc_call_return(asked, NULL);
	else
		lattice_ipc_call_fail(asked, error);
	return TRUE;
}
