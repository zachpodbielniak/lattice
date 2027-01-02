/* lattice-daemon-methods.c - what a client may ask the daemon
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One function per method, found by name in a table.  Each reads its
 * parameters with the tolerant readers of lattice-ipc-codec.c, calls the
 * same library functions a frontend without a daemon calls, and answers.
 * No decision is made here: what may be sent, what a room allows and what
 * needs asking first stay where they are, in the account, the chat
 * controller and the bridge.
 *
 * What a user writes goes through the daemon's own LatticeChatController
 * of the room, by the signals the client's controller emitted.  So the
 * check on unverified sessions runs here as well, against what the daemon
 * knows now: a client that is behind cannot send past it.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "game/lattice-game-private.h"
#include "ipc/lattice-daemon-private.h"
#include "query/lattice-query-private.h"

#include <string.h>

/* media one client may have half read */
#define MAX_MEDIA (64)

typedef void (*Method)(LatticePeer *peer, LatticeWatch *watch, LatticeIpcCall *call, JsonObject *params);

/* ── answering ───────────────────────────────────────────────────────── */

static void
refuse(
	LatticeIpcCall *call,
	LatticeError    code,
	const gchar    *text
){
	lattice_ipc_call_fail(call, g_error_new_literal(LATTICE_ERROR, code, text));
}

static void
answer(
	LatticeIpcCall *call,
	gboolean        ok,
	GError         *error
){
	if (ok)
		lattice_ipc_call_return(call, NULL);
	else if (error != NULL)
		lattice_ipc_call_fail(call, error);
	else
		refuse(call, LATTICE_ERROR_FAILED, "it did not work");
}

typedef gboolean (*BoolFinish)(gpointer source, GAsyncResult *result, GError **error);

/* An asynchronous call under way for a client. */
typedef struct
{
	LatticeIpcCall *call;
	BoolFinish      finish;
} Pending;

static Pending *
pending_new(
	LatticeIpcCall *call,
	BoolFinish      finish
){
	Pending *pending = g_new0(Pending, 1);

	pending->call = call;
	pending->finish = finish;
	return pending;
}

static void
on_bool_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *pending = user_data;
	GError *error = NULL;
	gboolean ok = pending->finish(source, result, &error);

	answer(pending->call, ok, error);
}

/* ── the connection ──────────────────────────────────────────────────── */

static void
m_hello(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)watch;
	if (lattice_ipc_get_int(params, "protocol", 0) != LATTICE_IPC_VERSION)
	{
		lattice_ipc_call_fail(call, g_error_new(LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
			"the lattice daemon that is running (%s) speaks another protocol; restart it (lattice daemon restart)",
			lattice_get_version()));
		return;
	}
	if (peer->greeted)
	{
		refuse(call, LATTICE_ERROR_INVALID, "greeted already");
		return;
	}
	peer->name = g_strndup(lattice_ipc_get_string(params, "name") != NULL ? lattice_ipc_get_string(params, "name")
	                                                                       : "client", 64);
	peer->window = lattice_ipc_get_bool(params, "window");
	peer->library = lattice_ipc_get_bool(params, "library");
	peer->active = TRUE;
	lattice_ipc_call_return(call, lattice_daemon_greet_internal(peer->daemon, peer));
	/* from the answer on, not a turn of the loop later: what happens in
	 * between (the accounts are loaded) would never reach it */
	peer->greeted = TRUE;
}

static void
m_status(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)watch;
	(void)params;
	lattice_ipc_call_return(call, lattice_daemon_describe_internal(peer->daemon));
}

static void
m_stop(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	gboolean restart = lattice_ipc_get_bool(params, "restart");

	(void)watch;
	/* the answer first: this ends the program */
	lattice_ipc_call_return(call, NULL);
	lattice_daemon_request_stop_internal(peer->daemon, restart);
}

static void
m_present(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)watch;
	lattice_daemon_present(peer->daemon, lattice_ipc_get_string(params, "account"),
	                       lattice_ipc_get_string(params, "room"), lattice_ipc_get_string(params, "token"));
	lattice_ipc_call_return(call, NULL);
}

/* What is on the client's screen, whether the user is there, its lock. */
static void
m_client_state(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)watch;
	if (json_object_has_member(params, "locked"))
		peer->locked = lattice_ipc_get_bool(params, "locked");
	if (json_object_has_member(params, "active"))
		peer->active = lattice_ipc_get_bool(params, "active");
	if (json_object_has_member(params, "focus_room"))
	{
		const gchar *account = lattice_ipc_get_string(params, "focus_account");
		const gchar *room = lattice_ipc_get_string(params, "focus_room");

		g_free(peer->focus);
		peer->focus = account != NULL && room != NULL ? g_strdup_printf("%s\n%s", account, room) : NULL;
	}
	peer->told = TRUE;
	lattice_daemon_peer_changed_internal(peer->daemon, peer);
	lattice_ipc_call_return(call, NULL);
}

/* ── signing in and out ──────────────────────────────────────────────── */

static void
on_open_uri(
	LatticeAccount *account,
	const gchar    *uri,
	gpointer        user_data
){
	LatticeIpcLink *link = user_data;
	JsonObject *params = json_object_new();

	(void)account;
	/* the client that signs in opens it: the browser belongs on its screen */
	lattice_ipc_set_string(params, "uri", uri);
	lattice_ipc_link_notify(link, "login.open_uri", params);
}

static void
on_logged_in(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *pending = user_data;
	LatticeAccount *account = LATTICE_ACCOUNT(source);
	GError *error = NULL;
	JsonObject *object;

	if (!lattice_account_login_finish(account, result, &error))
	{
		answer(pending->call, FALSE, error);
		return;
	}
	object = json_object_new();
	lattice_ipc_set_string(object, "user_id", lattice_account_get_user_id(account));
	json_object_set_object_member(object, "state", lattice_account_describe_state_internal(account));
	lattice_ipc_call_return(pending->call, object);
}

/* A sign-in that waits for the secret store. */
typedef struct
{
	LatticeAccount *account;   /* ref */
	LatticeIpcCall *call;
} SignIn;

/* The store is open: now the way to sign in that was asked for. */
static void
on_login_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree SignIn *sign_in = user_data;
	g_autoptr(LatticeAccount) account = sign_in->account;
	LatticeIpcCall *call = sign_in->call;
	JsonObject *params = lattice_ipc_call_get_params(call);
	const gchar *how = lattice_ipc_get_string(params, "how");
	GCancellable *cancellable = lattice_ipc_call_get_cancellable(call);
	GError *error = NULL;

	if (!lattice_account_manager_unlock_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error))
	{
		answer(call, FALSE, error);
		return;
	}
	if (g_strcmp0(how, "password") == 0)
		lattice_account_login_password_async(account, lattice_ipc_get_string(params, "user"),
		                                     lattice_ipc_get_string(params, "password"), cancellable, on_logged_in,
		                                     pending_new(call, NULL));
	else if (g_strcmp0(how, "sso") == 0)
		lattice_account_login_sso_async(account, lattice_ipc_get_string(params, "idp"), cancellable, on_logged_in,
		                                pending_new(call, NULL));
	else if (g_strcmp0(how, "oidc") == 0)
		lattice_account_login_oidc_async(account, cancellable, on_logged_in, pending_new(call, NULL));
	else
		refuse(call, LATTICE_ERROR_INVALID, "no such way to sign in");
}

static void
m_login(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeAccountManager *manager = lattice_app_get_accounts(lattice_daemon_get_app_internal(peer->daemon));
	LatticeAccount *account;
	SignIn *sign_in;
	GError *error = NULL;

	(void)watch;
	account = lattice_account_manager_new_account(manager, lattice_ipc_get_string(params, "homeserver"), &error);
	if (account == NULL)
	{
		answer(call, FALSE, error);
		return;
	}
	g_signal_connect_object(account, "open-uri", G_CALLBACK(on_open_uri), peer->link, 0);
	sign_in = g_new0(SignIn, 1);
	sign_in->account = account;
	sign_in->call = call;
	/* a passphrase store asks for it, in this client among the others */
	lattice_account_manager_unlock_async(manager, lattice_ipc_call_get_cancellable(call), on_login_unlocked, sign_in);
}

static void
m_logout(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	lattice_account_logout_async(lattice_watch_get_account(watch), lattice_ipc_get_bool(params, "delete_local"),
	                             lattice_ipc_call_get_cancellable(call), on_bool_done,
	                             pending_new(call, (BoolFinish)lattice_account_logout_finish));
}

/* ── opening rooms ───────────────────────────────────────────────────── */

static void
m_timeline_open(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	GError *error = NULL;
	const gchar *room = lattice_ipc_get_string(params, "room");
	const gchar *thread = lattice_ipc_get_string(params, "thread");
	LatticeChatController *controller = lattice_watch_get_controller(watch, room, thread, &error);

	if (controller == NULL)
	{
		answer(call, FALSE, error);
		return;
	}
	if (!lattice_watch_open_timeline(watch, peer, room, thread, &error))
	{
		answer(call, FALSE, error);
		return;
	}
	/* sessions nobody verified: the client asks before it sends */
	g_signal_emit_by_name(controller, "check-trust");
	{
		JsonObject *object = json_object_new();

		json_object_set_boolean_member(object, "encrypted", lattice_chat_controller_get_encrypted(controller));
		lattice_ipc_set_string(object, "unverified", lattice_chat_controller_get_unverified(controller));
		{
			g_autofree gchar *sessions = lattice_daemon_unverified_key_internal(controller);

			lattice_ipc_set_string(object, "unverified_key", sessions);
		}
		if (thread == NULL)
		{
			g_autofree gchar *typing = lattice_account_get_typing_label(lattice_watch_get_account(watch), room);

			lattice_ipc_set_string(object, "typing", typing);
		}
		lattice_ipc_call_return(call, object);
	}
}

static void
m_members_open(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	GError *error = NULL;
	gboolean ok = lattice_watch_open_members(watch, peer, lattice_ipc_get_string(params, "room"), &error);

	answer(call, ok, error);
}

static void
m_threads_open(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	GError *error = NULL;
	gboolean ok = lattice_watch_open_threads(watch, peer, lattice_ipc_get_string(params, "room"), &error);

	answer(call, ok, error);
}

static void
m_room_open(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	GError *error = NULL;
	JsonObject *details = lattice_watch_open_room(watch, peer, lattice_ipc_get_string(params, "room"), &error);

	if (details == NULL)
		answer(call, FALSE, error);
	else
		lattice_ipc_call_return(call, details);
}

/* ── reading ─────────────────────────────────────────────────────────── */

static void
m_load_older(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *room = lattice_ipc_get_string(params, "room");
	const gchar *thread = lattice_ipc_get_string(params, "thread");
	LatticeAccount *account = lattice_watch_get_account(watch);

	(void)peer;
	if (room == NULL)
	{
		refuse(call, LATTICE_ERROR_INVALID, "no room named");
		return;
	}
	if (thread != NULL)
	{
		/* answered when the page is there: the client asks for one at a time */
		lattice_account_load_older_thread_async_internal(account, room, thread, lattice_ipc_call_get_cancellable(call),
			on_bool_done, pending_new(call, (BoolFinish)lattice_account_load_older_thread_finish_internal));
		return;
	}
	lattice_account_load_older_async(account, room, (guint)CLAMP(lattice_ipc_get_int(params, "limit", 0), 0, 1000),
	                                 lattice_ipc_call_get_cancellable(call), on_bool_done,
	                                 pending_new(call, (BoolFinish)lattice_account_load_older_finish));
}

static void
on_event_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *pending = user_data;
	g_autoptr(LatticeEventData) data = NULL;
	GError *error = NULL;
	JsonObject *object;

	data = lattice_account_fetch_event_finish(LATTICE_ACCOUNT(source), result, &error);
	if (data == NULL)
	{
		answer(pending->call, FALSE, error);
		return;
	}
	object = json_object_new();
	json_object_set_object_member(object, "event", lattice_ipc_event_to_json(data));
	lattice_ipc_call_return(pending->call, object);
}

static void
m_fetch_event(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	lattice_account_fetch_event_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "room"),
	                                  lattice_ipc_get_string(params, "event_id"),
	                                  lattice_ipc_call_get_cancellable(call), on_event_fetched,
	                                  pending_new(call, NULL));
}

/* A piece of @bytes from @offset, as base64. */
static void
add_piece(
	JsonObject *object,
	GBytes     *bytes,
	gsize       offset
){
	gsize size;
	const guchar *data = g_bytes_get_data(bytes, &size);
	g_autofree gchar *text = NULL;

	offset = MIN(offset, size);
	text = g_base64_encode(data != NULL ? data + offset : (const guchar *)"", MIN(size - offset, LATTICE_IPC_MEDIA_CHUNK));
	json_object_set_string_member(object, "data", text);
}

typedef struct
{
	LatticeIpcCall *call;
	LatticeDaemon  *daemon;   /* ref */
	LatticeIpcLink *link;     /* ref */
	GHashTable     *media;    /* ref: the client's, also after it went */
	guint          *next;     /* the client's; only while its link is open */
} MediaCall;

static void
on_media(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	MediaCall *media = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *mimetype = NULL;
	GError *error = NULL;
	JsonObject *object;

	bytes = lattice_account_download_media_finish(LATTICE_ACCOUNT(source), result, &mimetype, &error);
	if (bytes == NULL)
		answer(media->call, FALSE, error);
	else
	{
		gsize size = g_bytes_get_size(bytes);

		object = json_object_new();
		json_object_set_int_member(object, "size", (gint64)size);
		lattice_ipc_set_string(object, "mimetype", mimetype);
		add_piece(object, bytes, 0);
		/* the rest is fetched piece by piece (media.read) */
		if (size > LATTICE_IPC_MEDIA_CHUNK && lattice_ipc_link_get_open(media->link))
		{
			guint handle = ++*media->next;

			g_hash_table_replace(media->media, GUINT_TO_POINTER(handle), g_bytes_ref(bytes));
			json_object_set_int_member(object, "handle", handle);
		}
		lattice_ipc_call_return(media->call, object);
	}
	g_hash_table_unref(media->media);
	g_object_unref(media->link);
	g_object_unref(media->daemon);
	g_free(media);
}

static void
m_media_get(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	MediaCall *media;

	if (g_hash_table_size(peer->media) >= MAX_MEDIA)
	{
		refuse(call, LATTICE_ERROR_DENIED, "too many downloads at once");
		return;
	}
	media = g_new0(MediaCall, 1);
	media->call = call;
	media->daemon = g_object_ref(peer->daemon);
	media->link = g_object_ref(peer->link);
	media->media = g_hash_table_ref(peer->media);
	media->next = &peer->next_media;
	lattice_account_download_media_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "mxc"),
	                                     (guint)CLAMP(lattice_ipc_get_int(params, "width", 0), 0, 8192),
	                                     (guint)CLAMP(lattice_ipc_get_int(params, "height", 0), 0, 8192),
	                                     lattice_ipc_call_get_cancellable(call), on_media, media);
}

static void
m_media_read(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	gpointer handle = GUINT_TO_POINTER((guint)CLAMP(lattice_ipc_get_int(params, "handle", 0), 0, G_MAXINT));
	gint64 offset = MAX(lattice_ipc_get_int(params, "offset", 0), 0);
	GBytes *bytes = g_hash_table_lookup(peer->media, handle);
	JsonObject *object;

	(void)watch;
	if (bytes == NULL)
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no such download");
		return;
	}
	object = json_object_new();
	add_piece(object, bytes, (gsize)offset);
	/* read to the end (or given up with "close"): done with it */
	if (lattice_ipc_get_bool(params, "close") || (gsize)offset + LATTICE_IPC_MEDIA_CHUNK >= g_bytes_get_size(bytes))
		g_hash_table_remove(peer->media, handle);
	lattice_ipc_call_return(call, object);
}

/* ── writing ─────────────────────────────────────────────────────────── */

static LatticeChatController *
controller_of(
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	GError *error = NULL;
	LatticeChatController *controller = lattice_watch_get_controller(watch, lattice_ipc_get_string(params, "room"),
	                                                                 lattice_ipc_get_string(params, "thread"), &error);

	if (controller == NULL)
		lattice_ipc_call_fail(call, error);
	return controller;
}

/* The unverified-session gate, against what is known now. */
static gboolean
trusted(
	LatticeChatController *controller,
	LatticeIpcCall        *call
){
	const gchar *why;

	g_signal_emit_by_name(controller, "check-trust");
	why = lattice_chat_controller_get_unverified(controller);
	if (why == NULL)
		return TRUE;
	refuse(call, LATTICE_ERROR_NEEDS_CONFIRMATION, why);
	return FALSE;
}

/* What a client's controller sent (LatticeChatController::outgoing). */
static void
m_chat_send(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	g_autoptr(LatticeEventData) data = NULL;

	(void)peer;
	if (controller == NULL)
		return;
	data = lattice_ipc_event_from_json(lattice_ipc_get_object(params, "event"));
	if (data == NULL)
	{
		refuse(call, LATTICE_ERROR_INVALID, "nothing to send");
		return;
	}
	/* a message and an edit are content; a reaction or a removal goes
	 * without asking, as it does in the client's controller */
	if ((data->relation == LATTICE_EVENT_RELATION_NONE || data->relation == LATTICE_EVENT_RELATION_REPLACE) &&
	    !trusted(controller, call))
		return;
	if (data->relation == LATTICE_EVENT_RELATION_NONE)
	{
		/* the echo, for every client that shows the room */
		if (data->txn_id == NULL ||
		    (lattice_timeline_model_lookup_txn(lattice_chat_controller_get_timeline(controller), data->txn_id) == NULL &&
		     !lattice_timeline_model_add_local_echo(lattice_chat_controller_get_timeline(controller), data)))
		{
			refuse(call, LATTICE_ERROR_INVALID, "the message has no transaction id");
			return;
		}
	}
	g_signal_emit_by_name(controller, "outgoing", data, lattice_ipc_get_string(params, "path"));
	lattice_ipc_call_return(call, NULL);
}

/* A failed message, again as it was. */
static void
m_chat_retry(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	const gchar *txn_id = lattice_ipc_get_string(params, "txn_id");
	GError *error = NULL;

	(void)peer;
	if (controller == NULL)
		return;
	if (txn_id == NULL)
	{
		refuse(call, LATTICE_ERROR_INVALID, "no message named");
		return;
	}
	/* in this order: the error is read after the call that sets it */
	if (lattice_chat_controller_retry(controller, txn_id, &error))
		answer(call, TRUE, NULL);
	else
		answer(call, FALSE, error);
}

static void
m_chat_discard(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	const gchar *txn_id = lattice_ipc_get_string(params, "txn_id");

	(void)peer;
	if (controller == NULL)
		return;
	if (txn_id == NULL)
	{
		refuse(call, LATTICE_ERROR_INVALID, "no message named");
		return;
	}
	lattice_timeline_model_remove_local_echo(lattice_chat_controller_get_timeline(controller), txn_id);
	g_signal_emit_by_name(controller, "discard", txn_id);
	lattice_ipc_call_return(call, NULL);
}

static void
m_chat_command(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	const gchar *command = lattice_ipc_get_string(params, "command");
	const gchar *argument = lattice_ipc_get_string(params, "argument");
	gboolean taken = FALSE;

	(void)peer;
	if (controller == NULL)
		return;
	if (command != NULL)
		g_signal_emit_by_name(controller, "room-command", command, argument != NULL ? argument : "", &taken);
	if (taken)
		lattice_ipc_call_return(call, NULL);
	else
		refuse(call, LATTICE_ERROR_NOT_SUPPORTED, "the lattice daemon does not know this command");
}

static void
m_chat_schedule(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	g_autoptr(LatticeEventData) data = NULL;
	gint64 send_at = lattice_ipc_get_int(params, "send_at", 0);
	gboolean taken = FALSE;

	(void)peer;
	if (controller == NULL)
		return;
	data = lattice_ipc_event_from_json(lattice_ipc_get_object(params, "event"));
	if (data == NULL || send_at <= 0)
	{
		refuse(call, LATTICE_ERROR_INVALID, "nothing to send later");
		return;
	}
	if (!trusted(controller, call))
		return;
	g_signal_emit_by_name(controller, "schedule", data, send_at, &taken);
	if (taken)
		lattice_ipc_call_return(call, NULL);
	else
		refuse(call, LATTICE_ERROR_FAILED, "the message could not be scheduled");
}

static void
m_chat_game(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	g_auto(GStrv) players = lattice_ipc_get_strv(params, "players");
	gboolean taken = FALSE;

	(void)peer;
	if (controller == NULL)
		return;
	g_signal_emit_by_name(controller, "game", lattice_ipc_get_enum(params, "kind", LATTICE_TYPE_GAME_KIND,
	                                                                LATTICE_GAME_KIND_CHESS), players, &taken);
	if (taken)
		lattice_ipc_call_return(call, NULL);
	else
		refuse(call, LATTICE_ERROR_FAILED, "the game could not be started");
}

/* What a client's player does in a game, sent as the daemon's. */
static void
m_game_send(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *room = lattice_ipc_get_string(params, "room");
	LatticeTimelineModel *timeline = room != NULL
	                                 ? lattice_account_get_timeline(lattice_watch_get_account(watch), room) : NULL;
	LatticeGame *game = timeline != NULL
	                    ? lattice_timeline_model_lookup_game(timeline, lattice_ipc_get_string(params, "event_id")) : NULL;
	const gchar *content = lattice_ipc_get_string(params, "content");
	GError *error = NULL;

	if (peer->locked)
		refuse(call, LATTICE_ERROR_DENIED, "lattice is locked");
	else if (game == NULL || content == NULL)
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no such game");
	else
	{
		gboolean ok = lattice_game_send_for_internal(game, content, lattice_ipc_get_object(params, "secrets"), &error);

		answer(call, ok, error);
	}
}

static void
m_chat_poll(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	LatticePollAction action;
	g_autoptr(LatticePoll) draft = NULL;
	g_auto(GStrv) chosen = NULL;
	LatticePoll *poll;
	gboolean taken = FALSE;

	(void)peer;
	if (controller == NULL)
		return;
	action = (LatticePollAction)lattice_ipc_get_enum(params, "action", LATTICE_TYPE_POLL_ACTION,
	                                                 LATTICE_POLL_ACTION_VOTE);
	chosen = lattice_ipc_get_strv(params, "answers");
	if (action == LATTICE_POLL_ACTION_START)
	{
		if (!trusted(controller, call))
			return;
		draft = lattice_ipc_poll_from_json(lattice_ipc_get_object(params, "poll"), NULL);
		poll = draft;
	}
	else
		/* the daemon's own poll: a client's copy may be behind */
		poll = lattice_timeline_model_lookup_poll(lattice_chat_controller_get_timeline(controller),
		                                          lattice_ipc_get_string(params, "event_id"));
	if (poll == NULL)
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no such poll");
		return;
	}
	g_signal_emit_by_name(controller, "poll", action, poll, chosen, &taken);
	if (taken)
		lattice_ipc_call_return(call, NULL);
	else
		refuse(call, LATTICE_ERROR_FAILED, "the poll could not be changed");
}

static void
m_chat_location(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	const gchar *geo = lattice_ipc_get_string(params, "geo_uri");
	g_autoptr(LatticeLocation) location = NULL;
	LatticeLocationAction action;
	GError *error = NULL;
	gboolean taken = FALSE;

	(void)peer;
	if (controller == NULL)
		return;
	action = (LatticeLocationAction)lattice_ipc_get_enum(params, "action", LATTICE_TYPE_LOCATION_ACTION, 0);
	if (geo != NULL)
	{
		location = lattice_location_new_from_geo_uri(geo, lattice_ipc_get_string(params, "label"), &error);
		if (location == NULL)
		{
			answer(call, FALSE, error);
			return;
		}
	}
	if (action != LATTICE_LOCATION_ACTION_STOP_LIVE && !trusted(controller, call))
		return;
	g_signal_emit_by_name(controller, "location", action, location, lattice_ipc_get_string(params, "description"),
	                      lattice_ipc_get_int(params, "duration_ms", 0), &taken);
	if (taken)
		lattice_ipc_call_return(call, NULL);
	else
		refuse(call, LATTICE_ERROR_FAILED, "the location could not be shared");
}

/* "Send anyway": only for the sessions the user was told of.  Two sets can
 * read the same (one of somebody's sessions went, another came): a client
 * that sends the key it was given is held to it, one that knows only the
 * description to that. */
static void
m_chat_accept_unverified(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	const gchar *key = lattice_ipc_get_string(params, "unverified_key");
	g_autofree gchar *key_now = NULL;
	const gchar *now;

	(void)peer;
	if (controller == NULL)
		return;
	g_signal_emit_by_name(controller, "check-trust");
	now = lattice_chat_controller_get_unverified(controller);
	key_now = lattice_daemon_unverified_key_internal(controller);
	if (now != NULL && (key != NULL ? g_strcmp0(key_now, key) != 0
	                                : g_strcmp0(now, lattice_ipc_get_string(params, "unverified")) != 0))
	{
		refuse(call, LATTICE_ERROR_NEEDS_CONFIRMATION, now);
		return;
	}
	lattice_chat_controller_accept_unverified(controller);
	lattice_ipc_call_return(call, NULL);
}

/*
 * For clients that have no LatticeChatController (another program): the
 * text as it was typed.  Formatting, mentions, emoji, slash commands and
 * the echo are the library's, as in every frontend.
 */
static void
m_chat_text(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	const gchar *text = lattice_ipc_get_string(params, "text");
	const gchar *edits = lattice_ipc_get_string(params, "edits");
	g_autofree gchar *feedback = NULL;
	GError *error = NULL;
	gboolean ok;

	(void)peer;
	if (controller == NULL)
		return;
	if (text == NULL)
	{
		refuse(call, LATTICE_ERROR_INVALID, "nothing to send");
		return;
	}
	if (edits != NULL)
		ok = lattice_chat_controller_edit(controller, edits, text, &error);
	else
	{
		lattice_chat_controller_set_reply_to(controller, lattice_ipc_get_string(params, "reply_to"));
		ok = lattice_chat_controller_send_text(controller, text, &feedback, &error);
		/* the next message, of this client or another, is no reply */
		lattice_chat_controller_set_reply_to(controller, NULL);
	}
	if (ok)
	{
		JsonObject *object = json_object_new();

		lattice_ipc_set_string(object, "feedback", feedback);
		lattice_ipc_call_return(call, object);
	}
	else
		answer(call, FALSE, error);
}

static void
m_chat_attach(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	const gchar *path = lattice_ipc_get_string(params, "path");

	(void)peer;
	if (controller == NULL)
		return;
	if (path == NULL || !g_path_is_absolute(path))
	{
		refuse(call, LATTICE_ERROR_INVALID, "name the file by its absolute path");
		return;
	}
	lattice_chat_controller_send_attachment_async(controller, path, lattice_ipc_get_string(params, "caption"),
	                                              lattice_ipc_call_get_cancellable(call), on_bool_done,
	                                              pending_new(call, (BoolFinish)lattice_chat_controller_send_file_finish));
}

static void
m_chat_react(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	GError *error = NULL;
	gboolean ok;

	(void)peer;
	if (controller == NULL)
		return;
	/* before answer(), whose arguments are read in no given order */
	ok = lattice_chat_controller_toggle_reaction(controller, lattice_ipc_get_string(params, "event_id"),
	                                             lattice_ipc_get_string(params, "key"), &error);
	answer(call, ok, error);
}

static void
m_chat_redact(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeChatController *controller = controller_of(watch, call, params);
	GError *error = NULL;
	gboolean ok;

	(void)peer;
	if (controller == NULL)
		return;
	ok = lattice_chat_controller_redact(controller, lattice_ipc_get_string(params, "event_id"),
	                                    lattice_ipc_get_string(params, "reason"), &error);
	answer(call, ok, error);
}

/* ── small things of an account ──────────────────────────────────────── */

static void
m_mark_read(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeAccount *account = lattice_watch_get_account(watch);
	const gchar *room = lattice_ipc_get_string(params, "room");
	const gchar *thread = lattice_ipc_get_string(params, "thread");

	/* behind a closed lock nobody reads */
	if (!peer->locked && room != NULL)
	{
		if (thread != NULL)
			lattice_account_mark_thread_read(account, room, thread);
		else
			lattice_account_mark_read(account, room);
	}
	lattice_ipc_call_return(call, NULL);
}

static void
m_room_shown(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *room = lattice_ipc_get_string(params, "room");

	if (!peer->locked && room != NULL)
		lattice_account_open_room(lattice_watch_get_account(watch), room);
	lattice_ipc_call_return(call, NULL);
}

static void
m_typing(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *room = lattice_ipc_get_string(params, "room");

	(void)peer;
	if (room != NULL)
		lattice_account_set_typing(lattice_watch_get_account(watch), room, lattice_ipc_get_bool(params, "typing"));
	lattice_ipc_call_return(call, NULL);
}

static void
m_room_tag(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *room = lattice_ipc_get_string(params, "room");
	const gchar *tag = lattice_ipc_get_string(params, "tag");

	(void)peer;
	if (room == NULL || tag == NULL)
	{
		refuse(call, LATTICE_ERROR_INVALID, "name a room and a tag");
		return;
	}
	lattice_account_set_room_tag(lattice_watch_get_account(watch), room, tag, lattice_ipc_get_bool(params, "add"));
	lattice_ipc_call_return(call, NULL);
}

static void
m_groups(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	g_auto(GStrv) order = lattice_ipc_get_strv(params, "order");
	g_auto(GStrv) collapsed = lattice_ipc_get_strv(params, "collapsed");

	(void)peer;
	if (order != NULL)
		lattice_account_set_room_group_order(lattice_watch_get_account(watch), (const gchar * const *)order);
	if (collapsed != NULL)
		lattice_account_set_room_groups_collapsed(lattice_watch_get_account(watch), (const gchar * const *)collapsed);
	lattice_ipc_call_return(call, NULL);
}

static void
m_set_status(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	GError *error = NULL;
	gboolean ok = lattice_account_set_status_message(lattice_watch_get_account(watch),
	                                                 lattice_ipc_get_string(params, "status"), &error);

	(void)peer;
	answer(call, ok, error);
}

static void
m_retry_decryption(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *room = lattice_ipc_get_string(params, "room");
	const gchar *event_id = lattice_ipc_get_string(params, "event_id");

	(void)peer;
	if (room == NULL || event_id == NULL ||
	    !lattice_account_retry_decryption(lattice_watch_get_account(watch), room, event_id))
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no key to try");
		return;
	}
	lattice_ipc_call_return(call, NULL);
}

static void
m_threads_refresh(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	lattice_account_refresh_threads(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "room"));
	lattice_ipc_call_return(call, NULL);
}

static void
m_sync(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	if (lattice_ipc_get_bool(params, "on"))
		lattice_account_start_sync(lattice_watch_get_account(watch));
	else
		lattice_account_stop_sync(lattice_watch_get_account(watch));
	lattice_ipc_call_return(call, NULL);
}

/* ── making and finding rooms, the profile ───────────────────────────── */

static void
on_room_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *pending = user_data;
	g_autofree gchar *room_id = NULL;
	GError *error = NULL;
	JsonObject *object;

	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
	{
		answer(pending->call, FALSE, error);
		return;
	}
	object = json_object_new();
	lattice_ipc_set_string(object, "room", room_id);
	lattice_ipc_call_return(pending->call, object);
}

static void
m_room_create(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	g_auto(GStrv) invite = lattice_ipc_get_strv(params, "invite");

	(void)peer;
	lattice_account_create_room_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "name"),
	                                  lattice_ipc_get_string(params, "topic"), lattice_ipc_get_bool(params, "public"),
	                                  lattice_ipc_get_bool(params, "encrypted"), (const gchar * const *)invite,
	                                  lattice_ipc_call_get_cancellable(call), on_room_made, pending_new(call, NULL));
}

static void
m_room_create_dm(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	lattice_account_create_dm_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "user_id"),
	                                lattice_ipc_get_bool(params, "encrypted"), lattice_ipc_call_get_cancellable(call),
	                                on_room_made, pending_new(call, NULL));
}

static void
m_room_join(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	g_auto(GStrv) via = lattice_ipc_get_strv(params, "via");

	(void)peer;
	if (via != NULL)
		lattice_account_join_room_via_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "room"),
		                                    (const gchar * const *)via, lattice_ipc_call_get_cancellable(call),
		                                    on_room_made, pending_new(call, NULL));
	else
		lattice_account_join_room_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "room"),
	                                lattice_ipc_call_get_cancellable(call), on_room_made, pending_new(call, NULL));
}

static void
on_directory(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *pending = user_data;
	g_autoptr(GListModel) rooms = NULL;
	g_autofree gchar *next = NULL;
	GError *error = NULL;
	JsonObject *object;
	JsonArray *list;
	guint i;

	rooms = lattice_account_query_directory_finish(LATTICE_ACCOUNT(source), result, &next, &error);
	if (rooms == NULL)
	{
		answer(pending->call, FALSE, error);
		return;
	}
	object = json_object_new();
	list = json_array_new();
	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticePublicRoom) room = g_list_model_get_item(rooms, i);
		JsonObject *o = json_object_new();

		/* the directory's own names, as the client's parser takes them */
		lattice_ipc_set_string(o, "room_id", lattice_public_room_get_room_id(room));
		lattice_ipc_set_string(o, "name", lattice_public_room_get_name(room));
		lattice_ipc_set_string(o, "topic", lattice_public_room_get_topic(room));
		lattice_ipc_set_string(o, "canonical_alias", lattice_public_room_get_canonical_alias(room));
		lattice_ipc_set_string(o, "avatar_url", lattice_public_room_get_avatar_mxc(room));
		json_object_set_int_member(o, "num_joined_members", lattice_public_room_get_member_count(room));
		json_object_set_boolean_member(o, "world_readable", lattice_public_room_get_world_readable(room));
		json_array_add_object_element(list, o);
	}
	json_object_set_array_member(object, "rooms", list);
	lattice_ipc_set_string(object, "next", next);
	lattice_ipc_call_return(pending->call, object);
}

static void
on_people(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *pending = user_data;
	g_autoptr(GListModel) people = NULL;
	GError *error = NULL;
	JsonObject *object;
	JsonArray *list;
	guint i;

	people = lattice_account_list_people_finish(LATTICE_ACCOUNT(source), result, &error);
	if (people == NULL)
	{
		answer(pending->call, FALSE, error);
		return;
	}
	object = json_object_new();
	list = json_array_new();
	for (i = 0; i < g_list_model_get_n_items(people); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(people, i);

		json_array_add_object_element(list, lattice_ipc_member_to_json(member));
	}
	json_object_set_array_member(object, "people", list);
	lattice_ipc_call_return(pending->call, object);
}

/* whom the account shares rooms with, for a field that names somebody */
static void
m_people(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	(void)params;
	lattice_account_list_people_async(lattice_watch_get_account(watch), lattice_ipc_call_get_cancellable(call), on_people,
	                                  pending_new(call, NULL));
}

static void
m_directory(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	lattice_account_query_directory_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "server"),
	                                      lattice_ipc_get_string(params, "filter"),
	                                      (guint)CLAMP(lattice_ipc_get_int(params, "limit", 0), 0, 500),
	                                      lattice_ipc_get_string(params, "since"),
	                                      lattice_ipc_call_get_cancellable(call), on_directory, pending_new(call, NULL));
}

static void
m_profile_name(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	lattice_account_set_display_name_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "name"),
	                                       lattice_ipc_call_get_cancellable(call), on_bool_done,
	                                       pending_new(call, (BoolFinish)lattice_account_profile_finish));
}

static void
m_profile_avatar(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	lattice_account_set_avatar_async(lattice_watch_get_account(watch), lattice_ipc_get_string(params, "path"),
	                                 lattice_ipc_call_get_cancellable(call), on_bool_done,
	                                 pending_new(call, (BoolFinish)lattice_account_profile_finish));
}

/* ── searching ───────────────────────────────────────────────────────── */

static void
on_queried(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Pending *pending = user_data;
	g_autoptr(LatticeQueryResult) found = NULL;
	GError *error = NULL;

	found = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	if (found == NULL)
		answer(pending->call, FALSE, error);
	else
		lattice_ipc_call_return(pending->call, lattice_query_result_to_ipc_internal(found));
}

/* An LQL query over the accounts and the search index.  What it may read
 * is the engine's to say (docs/search/privacy-security.org). */
/* What an editor of queries needs; it reads no message. */
static void
m_query_describe(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	g_autofree gchar *text =
		lattice_query_engine_describe(lattice_app_get_query_engine(lattice_daemon_get_app_internal(peer->daemon)));
	JsonObject *object = json_object_new();

	(void)watch;
	(void)params;
	lattice_ipc_set_string(object, "description", text);
	lattice_ipc_call_return(call, object);
}

static void
m_query_complete(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeQueryEngine *engine = lattice_app_get_query_engine(lattice_daemon_get_app_internal(peer->daemon));
	const gchar *query = lattice_ipc_get_string(params, "query");
	g_autoptr(GPtrArray) found = NULL;
	JsonObject *object;
	JsonArray *list;
	guint i;

	(void)watch;
	if (query == NULL)
	{
		refuse(call, LATTICE_ERROR_INVALID, "no query");
		return;
	}
	/* bytes, as the offsets of the answer */
	found = lattice_query_engine_complete(engine, query,
	                                      (guint)CLAMP(lattice_ipc_get_int(params, "cursor", 0), 0,
	                                                   (gint64)strlen(query)));
	object = json_object_new();
	list = json_array_new();
	for (i = 0; found != NULL && i < found->len && i < 200; i++)
	{
		LatticeQueryCompletion *one = found->pdata[i];
		JsonObject *o = json_object_new();

		lattice_ipc_set_string(o, "label", lattice_query_completion_get_label(one));
		lattice_ipc_set_string(o, "detail", lattice_query_completion_get_detail(one));
		lattice_ipc_set_string(o, "text", lattice_query_completion_get_insert_text(one));
		json_object_set_int_member(o, "offset", lattice_query_completion_get_offset(one));
		json_object_set_int_member(o, "length", lattice_query_completion_get_length(one));
		json_array_add_object_element(list, o);
	}
	json_object_set_array_member(object, "completions", list);
	lattice_ipc_call_return(call, object);
}

static void
m_query_run(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeQueryEngine *engine = lattice_app_get_query_engine(lattice_daemon_get_app_internal(peer->daemon));
	const gchar *query = lattice_ipc_get_string(params, "query");
	GCancellable *cancellable = lattice_ipc_call_get_cancellable(call);

	(void)watch;
	if (query == NULL)
		refuse(call, LATTICE_ERROR_INVALID, "no query");
	else if (peer->locked)
		refuse(call, LATTICE_ERROR_DENIED, "lattice is locked");
	else if (lattice_ipc_get_bool(params, "server"))
		lattice_query_engine_run_async(engine, query, cancellable, on_queried, pending_new(call, NULL));
	else
		lattice_query_engine_run_in_room_async(engine, query, lattice_ipc_get_string(params, "room"), cancellable,
		                                       on_queried, pending_new(call, NULL));
}

/* ── changing a room ─────────────────────────────────────────────────── */

static void
m_room_action(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *id = lattice_ipc_get_string(params, "room");
	const gchar *action = lattice_ipc_get_string(params, "action");
	const gchar *text = lattice_ipc_get_string(params, "text");
	const gchar *user = lattice_ipc_get_string(params, "user_id");
	gboolean on = lattice_ipc_get_bool(params, "on");
	GCancellable *c = lattice_ipc_call_get_cancellable(call);
	LatticeRoom *room = id != NULL ? lattice_account_get_room(lattice_watch_get_account(watch), id) : NULL;
	Pending *p;

	(void)peer;
	if (room == NULL)
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "the account is not in this room");
		return;
	}
	if (action != NULL && lattice_daemon_account_run_room(room, action, call, params))
		return;
	p = pending_new(call, (BoolFinish)lattice_room_action_finish);
	if (g_strcmp0(action, "set_name") == 0)
		lattice_room_set_name_async(room, text, c, on_bool_done, p);
	else if (g_strcmp0(action, "set_topic") == 0)
		lattice_room_set_topic_async(room, text, c, on_bool_done, p);
	else if (g_strcmp0(action, "set_avatar") == 0)
		lattice_room_set_avatar_async(room, text, c, on_bool_done, p);
	else if (g_strcmp0(action, "enable_encryption") == 0)
		lattice_room_enable_encryption_async(room, c, on_bool_done, p);
	else if (g_strcmp0(action, "set_join_rule") == 0)
		lattice_room_set_join_rule_async(room, (LatticeJoinRule)lattice_ipc_get_enum(params, "text",
		                                 LATTICE_TYPE_JOIN_RULE, LATTICE_JOIN_RULE_UNKNOWN), c, on_bool_done, p);
	else if (g_strcmp0(action, "set_history_visibility") == 0)
		lattice_room_set_history_visibility_async(room, (LatticeHistoryVisibility)lattice_ipc_get_enum(params, "text",
		                                          LATTICE_TYPE_HISTORY_VISIBILITY, LATTICE_HISTORY_VISIBILITY_JOINED),
		                                          c, on_bool_done, p);
	else if (g_strcmp0(action, "set_guest_access") == 0)
		lattice_room_set_guest_access_async(room, on, c, on_bool_done, p);
	else if (g_strcmp0(action, "set_power_level") == 0)
		lattice_room_set_power_level_async(room, user, lattice_ipc_get_int(params, "level", 0), c, on_bool_done, p);
	else if (g_strcmp0(action, "invite") == 0)
		lattice_room_invite_async(room, user, c, on_bool_done, p);
	else if (g_strcmp0(action, "kick") == 0)
		lattice_room_kick_async(room, user, text, c, on_bool_done, p);
	else if (g_strcmp0(action, "ban") == 0)
		lattice_room_ban_async(room, user, text, c, on_bool_done, p);
	else if (g_strcmp0(action, "unban") == 0)
		lattice_room_unban_async(room, user, c, on_bool_done, p);
	else if (g_strcmp0(action, "leave") == 0)
		lattice_room_leave_async(room, c, on_bool_done, p);
	else if (g_strcmp0(action, "forget") == 0)
		lattice_room_forget_async(room, c, on_bool_done, p);
	else if (g_strcmp0(action, "accept_invite") == 0)
		lattice_room_accept_invite_async(room, c, on_bool_done, p);
	else if (g_strcmp0(action, "decline_invite") == 0)
		lattice_room_decline_invite_async(room, c, on_bool_done, p);
	else if (g_strcmp0(action, "pin") == 0)
		lattice_room_set_pinned_async(room, text, on, c, on_bool_done, p);
	else
	{
		g_free(p);
		refuse(call, LATTICE_ERROR_NOT_SUPPORTED, "the lattice daemon does not know this room action");
	}
}

/* ── encryption settings ─────────────────────────────────────────────── */

/* Every security.* method (lattice-daemon-security.c). */
static void
m_security(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *method = lattice_ipc_call_get_method(call) + strlen("security.");

	if (peer->locked)
		refuse(call, LATTICE_ERROR_DENIED, "lattice is locked");
	else if (!lattice_security_watch_run(lattice_watch_get_security(watch), method, call, params))
		refuse(call, LATTICE_ERROR_INVALID, "no such security method, or something is missing");
}

/* Everything lattice-daemon-account.c does. */
static void
m_account(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	if (peer->locked)
		refuse(call, LATTICE_ERROR_DENIED, "lattice is locked");
	else if (!lattice_daemon_account_run(watch, call, params))
		refuse(call, LATTICE_ERROR_INVALID, "no such method, or something is missing");
}

/* Every call.* method (lattice-daemon-calls.c). */
static void
m_call(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	if (peer->locked && strcmp(lattice_ipc_call_get_method(call), "call.leave") != 0 &&
	    strcmp(lattice_ipc_call_get_method(call), "call.open") != 0)
		refuse(call, LATTICE_ERROR_DENIED, "lattice is locked");
	else if (!lattice_calls_watch_run(lattice_watch_get_calls(watch), peer, call, params))
		refuse(call, LATTICE_ERROR_INVALID, "no such call method");
}

static void
on_qr_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	JsonObject *object = json_object_new();

	json_object_set_boolean_member(object, "supported",
	                               lattice_account_check_qr_login_finish(LATTICE_ACCOUNT(source), result, NULL));
	lattice_ipc_call_return(user_data, object);
}

static void
m_check_qr(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	(void)peer;
	(void)params;
	lattice_account_check_qr_login_async(lattice_watch_get_account(watch), lattice_ipc_call_get_cancellable(call),
	                                     on_qr_checked, call);
}

/* The account the user switched to: kept for the next start, and what the
 * daemon's own watches (smart folders) follow. */
static void
m_activate(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	GError *error = NULL;
	gboolean ok = lattice_account_manager_set_active(
		lattice_app_get_accounts(lattice_daemon_get_app_internal(peer->daemon)),
		lattice_account_get_user_id(lattice_watch_get_account(watch)), &error);

	(void)params;
	answer(call, ok, error);
}

/* ── secrets a client uses itself ────────────────────────────────────── */

static void
on_secret_found(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	g_autoptr(GBytes) value = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	JsonObject *object;

	if (error != NULL)
	{
		lattice_ipc_call_fail(user_data, error);
		return;
	}
	object = json_object_new();
	if (value != NULL)
	{
		gsize length;
		const guchar *data = g_bytes_get_data(value, &length);
		gchar *text = g_base64_encode(data != NULL ? data : (const guchar *)"", length);

		lattice_ipc_set_string(object, "value", text);
		matrix_secure_free_string(text);
	}
	lattice_ipc_call_return(user_data, object);
}

/* Plugins' settings and AI providers' keys, for a client that cannot open
 * the store (lattice-remote-secrets.c).  Never anything of an account. */
static void
m_secrets(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	static const gchar *const owners[] = { "lattice-plugins", "lattice-ai", NULL };
	const gchar *method = lattice_ipc_call_get_method(call);
	const gchar *owner = lattice_ipc_get_string(params, "owner");
	const gchar *name = lattice_ipc_get_string(params, "name");
	const gchar *value = lattice_ipc_get_string(params, "value");
	GCancellable *c = lattice_ipc_call_get_cancellable(call);
	MatrixSecretStore *store;

	(void)watch;
	if (peer->locked)
	{
		refuse(call, LATTICE_ERROR_DENIED, "lattice is locked");
		return;
	}
	if (owner == NULL || name == NULL || !g_strv_contains(owners, owner))
	{
		refuse(call, LATTICE_ERROR_DENIED, "not a secret a client may use");
		return;
	}
	store = MATRIX_SECRET_STORE(lattice_account_manager_open_secret_store_internal(
		lattice_app_get_accounts(lattice_daemon_get_app_internal(peer->daemon))));
	if (store == NULL)
		refuse(call, LATTICE_ERROR_DENIED, "the secret store is locked");
	else if (strcmp(method, "secrets.lookup") == 0)
		matrix_secret_store_lookup_async(store, owner, name, c, on_secret_found, call);
	else if (strcmp(method, "secrets.clear") == 0)
		matrix_secret_store_clear_async(store, owner, name, c, on_bool_done,
		                                pending_new(call, (BoolFinish)matrix_secret_store_clear_finish));
	else if (strcmp(method, "secrets.store") == 0 && value != NULL)
	{
		gsize length = 0;
		guchar *data = g_base64_decode(value, &length);
		g_autoptr(GBytes) bytes = matrix_secure_bytes_new(data, length);

		matrix_secure_wipe(data, length);
		g_free(data);
		matrix_secret_store_store_async(store, owner, name, bytes, c, on_bool_done,
		                                pending_new(call, (BoolFinish)matrix_secret_store_store_finish));
	}
	else
		refuse(call, LATTICE_ERROR_INVALID, "no such method, or something is missing");
}

/* ── the table ───────────────────────────────────────────────────────── */

static const struct
{
	const gchar *name;
	Method       run;
	gboolean     account;   /* it names an account ("account": user id) */
} methods[] = {
	{ "hello", m_hello, FALSE },
	{ "daemon.status", m_status, FALSE },
	{ "daemon.stop", m_stop, FALSE },
	{ "window.present", m_present, FALSE },
	{ "client.state", m_client_state, FALSE },
	{ "account.login", m_login, FALSE },
	{ "account.logout", m_logout, TRUE },
	{ "account.sync", m_sync, TRUE },
	{ "account.set_status", m_set_status, TRUE },
	{ "account.set_display_name", m_profile_name, TRUE },
	{ "account.set_avatar", m_profile_avatar, TRUE },
	{ "account.directory", m_directory, TRUE },
	{ "account.people", m_people, TRUE },
	{ "rooms.groups", m_groups, TRUE },
	{ "room.create", m_room_create, TRUE },
	{ "room.create_dm", m_room_create_dm, TRUE },
	{ "room.join", m_room_join, TRUE },
	{ "room.open", m_room_open, TRUE },
	{ "room.shown", m_room_shown, TRUE },
	{ "room.mark_read", m_mark_read, TRUE },
	{ "room.typing", m_typing, TRUE },
	{ "room.tag", m_room_tag, TRUE },
	{ "room.action", m_room_action, TRUE },
	{ "timeline.open", m_timeline_open, TRUE },
	{ "timeline.load_older", m_load_older, TRUE },
	{ "timeline.fetch_event", m_fetch_event, TRUE },
	{ "timeline.retry_decryption", m_retry_decryption, TRUE },
	{ "members.open", m_members_open, TRUE },
	{ "threads.open", m_threads_open, TRUE },
	{ "threads.refresh", m_threads_refresh, TRUE },
	{ "chat.text", m_chat_text, TRUE },
	{ "chat.attach", m_chat_attach, TRUE },
	{ "chat.react", m_chat_react, TRUE },
	{ "chat.redact", m_chat_redact, TRUE },
	{ "chat.send", m_chat_send, TRUE },
	{ "chat.discard", m_chat_discard, TRUE },
	{ "chat.retry", m_chat_retry, TRUE },
	{ "chat.command", m_chat_command, TRUE },
	{ "chat.schedule", m_chat_schedule, TRUE },
	{ "chat.poll", m_chat_poll, TRUE },
	{ "chat.game", m_chat_game, TRUE },
	{ "game.send", m_game_send, TRUE },
	{ "chat.location", m_chat_location, TRUE },
	{ "chat.accept_unverified", m_chat_accept_unverified, TRUE },
	{ "security.*", m_security, TRUE },
	{ "admin.*", m_account, TRUE },
	{ "call.*", m_call, TRUE },
	{ "qr.*", lattice_daemon_qr_run, FALSE },
	{ "secrets.*", m_secrets, FALSE },
	{ "account.check_qr", m_check_qr, TRUE },
	{ "account.activate", m_activate, TRUE },
	{ "reach.*", lattice_daemon_search_run, TRUE },
	{ "search.index_room", lattice_daemon_search_run, TRUE },
	{ "scheduled.send_now", lattice_daemon_search_run, TRUE },
	{ "scheduled.cancel", lattice_daemon_search_run, TRUE },
	{ "held.send", lattice_daemon_search_run, TRUE },
	{ "held.discard", lattice_daemon_search_run, TRUE },
	{ "live.open", lattice_daemon_search_run, TRUE },
	{ "account.data_set", lattice_daemon_search_run, TRUE },
	{ "account.store_get", lattice_daemon_search_run, TRUE },
	{ "account.store_set", lattice_daemon_search_run, TRUE },
	{ "pushers.*", m_account, TRUE },
	{ "notifications.*", m_account, TRUE },
	{ "emotes.*", m_account, TRUE },
	{ "space.*", m_account, TRUE },
	{ "room.preview", m_account, TRUE },
	{ "room.knock", m_account, TRUE },
	{ "room.export", m_account, TRUE },
	{ "account.report_user", m_account, TRUE },
	{ "account.ignore_user", m_account, TRUE },
	{ "query.run", m_query_run, FALSE },
	{ "query.describe", m_query_describe, FALSE },
	{ "query.complete", m_query_complete, FALSE },
	{ "play.*", lattice_daemon_host_run, TRUE },
	{ "board.*", lattice_daemon_host_run, FALSE },
	{ "folders.*", lattice_daemon_host_run, FALSE },
	{ "plugins.*", lattice_daemon_host_run, FALSE },
	{ "picker.*", lattice_daemon_host_run, FALSE },
	{ "config.*", lattice_daemon_host_run, FALSE },
	{ "text.*", lattice_daemon_host_run, FALSE },
	{ "account.probe", lattice_daemon_host_run, FALSE },
	{ "media.get", m_media_get, TRUE },
	{ "media.read", m_media_read, FALSE },
};

/* Whether the table's @entry is @name; "x.*" is every method of x. */
static gboolean
names(
	const gchar *entry,
	const gchar *name
){
	gsize length = strlen(entry);

	if (entry[length - 1] == '*')
		return strncmp(entry, name, length - 1) == 0;
	return strcmp(entry, name) == 0;
}

/* before hello: what `lattice daemon status|stop|restart` need */
static gboolean
before_hello(
	const gchar *name
){
	return strcmp(name, "hello") == 0 || g_str_has_prefix(name, "daemon.");
}

gboolean
lattice_daemon_methods_run(
	LatticePeer    *peer,
	LatticeIpcCall *call
){
	const gchar *name = lattice_ipc_call_get_method(call);
	JsonObject *params = lattice_ipc_call_get_params(call);
	LatticeWatch *watch = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(methods) && !names(methods[i].name, name); i++)
		;
	if (i == G_N_ELEMENTS(methods))
		return FALSE;
	if (!peer->greeted && !before_hello(name))
	{
		refuse(call, LATTICE_ERROR_DENIED, "say hello first");
		return TRUE;
	}
	if (methods[i].account)
	{
		GError *error = NULL;

		watch = lattice_daemon_find_watch_internal(peer->daemon, params, &error);
		if (watch == NULL)
		{
			lattice_ipc_call_fail(call, error);
			return TRUE;
		}
	}
	if (watch != NULL)
	{
		/* what the account does for this client is told to it (a room it
		 * joined); the watch may be gone when the method returns */
		g_autoptr(LatticeAccount) account = g_object_ref(lattice_watch_get_account(watch));

		lattice_account_set_asker_internal(account, G_OBJECT(peer->link));
		methods[i].run(peer, watch, call, params);
		lattice_account_set_asker_internal(account, NULL);
	}
	else
		methods[i].run(peer, watch, call, params);
	return TRUE;
}
