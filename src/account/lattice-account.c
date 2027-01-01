/* lattice-account.c - one Matrix account: sign-in, sync and its rooms
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeAccount wraps one MatrixClient.  It signs in (password, SSO
 * with a loopback redirect, OAuth 2.0 / OIDC with PKCE and a loopback
 * redirect), restores a stored session, signs out, runs the sync loop and
 * owns the LatticeMatrixBridge that turns the client's rooms into the
 * models frontends draw.
 *
 * Secrets.  The access and refresh tokens live only in the
 * MatrixSecretStore (as matrix-glib's serialised session), and so does
 * the 32-byte SQLCipher key of the account's store (generated with
 * matrix_secure_random() at the first sign-in).  The store itself is
 * `$XDG_DATA_HOME/lattice/accounts/<sha256(user id)>/store.db`, in a 0700
 * directory.  Nothing secret is written to the account list, the config,
 * a log line or an error message.  Passwords and login tokens are wiped
 * as soon as matrix-glib has them.
 *
 * Configuration (re-applied when it changes):
 *
 *   matrix.sync_mode             matrix_client_set_sync_mode(): auto
 *                                (sliding sync when /versions advertises
 *                                it, else v2), sliding, v2
 *   matrix.sync_timeout          the provider's long-poll timeout
 *                                (MatrixSyncV2 or MatrixSlidingSync)
 *   matrix.max_retries           MatrixHttp and MatrixSendQueue retries
 *   matrix.allow_insecure_loopback  plain http:// for 127.0.0.1/::1 only
 *   matrix.proxy                 every request through the proxy
 *                                (matrix_client_set_proxy()); an invalid
 *                                one refuses to connect, and matrix-glib
 *                                never falls back to a direct connection
 *   matrix.request_timeout       per request attempt
 *                                (matrix_client_set_request_timeout();
 *                                an upload attempt slower than this
 *                                fails and is retried)
 *   security.url_previews        MatrixMediaManager:allow-url-previews
 *   media.cache_max_mb           the encrypted media cache size
 *   security.share_keys_with     MatrixCryptoPolicy (who gets room keys)
 *   security.accept_forwarded_keys  MatrixCryptoPolicy (forwarded keys)
 *
 * End-to-end encryption.  Every signed-in account runs a
 * MatrixCryptoMachine (matrix-glib) on its client: it is made and started
 * when the client is adopted (sign-in or restore), before the first sync,
 * so room keys and the timeline decryption hook are in place from the
 * first batch.  Its pickle key and secrets live in the same secret store
 * as the session.  A machine that cannot start (a corrupted local crypto
 * store) leaves the account usable without encryption and says why in
 * the account's LatticeSecurityCenter.
 */

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include "lattice.h"
#include "account/lattice-account-private.h"
#include "account/lattice-route-private.h"
#include "bridge/lattice-matrix-bridge-private.h"
#include "bridge/lattice-event-convert-private.h"
#include "media/lattice-media-private.h"
#include "sticker/lattice-sticker-private.h"
#include "security/lattice-security-private.h"
#include "account/lattice-notification-settings-private.h"
#include "account/lattice-account-data-private.h"
#include "ipc/lattice-remote-private.h"
#include "model/lattice-scheduled-private.h"
#include "model/lattice-held-private.h"

#include <glib/gstdio.h>
#include <string.h>

#define LATTICE_CLIENT_NAME "lattice"
#define LATTICE_CLIENT_URI  "https://gitlab.com/zachpodbielniak/lattice"

/* Pages of 100 events one room may backfill for search (search.backfill_days). */
#define LATTICE_SEARCH_BACKFILL_MAX_PAGES (50)

/**
 * LatticeAccount:
 *
 * One Matrix account.
 */
struct _LatticeAccount
{
	GObject                parent_instance;

	LatticeAccountManager *manager;      /* weak: the manager owns accounts */
	gchar                 *homeserver;
	gchar                 *user_id;
	gchar                 *display_name;
	gchar                 *avatar_mxc;
	gchar                 *error;
	gchar                 *pending_uri;
	LatticeSyncState       sync_state;
	MatrixSyncState        matrix_sync_state; /* the provider's, before the load is considered */
	gboolean               sync_loading;      /* the first sync of the session is loading rooms */
	guint                  sync_rooms_loaded;
	guint                  sync_rooms_total;
	gchar                 *sync_status;       /* one line for the status bar, or NULL */
	gboolean               signed_in;
	gchar                 *soft_device;   /* the session expired (a soft logout): the device to go on with */
	gboolean               busy;          /* a sign-in or restore runs */
	gboolean               proxy_broken;  /* matrix.proxy unusable: not connecting */
	gboolean               sync_stopped;  /* the sync loop was stopped on purpose */
	guint                  resync_id;     /* a restart of a sync loop that ended by itself */
	guint                  resync_failures;
	gulong                 network_id;    /* GNetworkMonitor::network-changed */
	guint                  reconnect_id;  /* after a change of the network */
	guint                  answer_id;     /* a second for the server's answer */
	gboolean               catching_up;   /* it did not come yet */
	guint                  route_id;      /* asks for the route while the user is there */
	gchar                 *route;         /* the last answer; NULL: no network */
	gboolean               route_known;   /* there was one since it began */
	gint64                 away_at;       /* monotonic: the user left; 0 while there */
	gboolean               stays;         /* connected while the user is away, too */
	gint64                 away_suspended;  /* lattice_suspended_us_internal() then */

	MatrixHttp            *http;
	MatrixStore           *store;
	MatrixClient          *client;
	MatrixCryptoMachine   *machine;
	GCancellable          *machine_start; /* its start, while that runs */
	LatticeSecurityCenter *security;
	LatticeMatrixBridge   *bridge;
	LatticeAccountData    *data;          /* dashboards, smart folders; NULL while signed out */
	LatticeNotificationSettings *notification_settings; /* NULL until signed in */
	LatticeRoomListModel  *empty_rooms;
	gulong                 sync_state_id;
	gulong                 invalidated_id;
	gulong                 provider_id;
	gulong                 progress_id;
	GCancellable          *search_cancel; /* the history walk and backfill; NULL until the first sync */
	LatticeRemoteAccount  *remote;        /* the daemon has the account; NULL without one */
	gchar                 *remote_sync_api;
	gchar                 *remote_status;
	guint64                remote_upload_limit;
	gchar                **remote_ignored;
	GListStore            *remote_scheduled;   /* LatticeScheduledMessage */
	GListStore            *held;               /* LatticeHeldRoom */
	gboolean               remote_email_pending;
	guint                  search_walks;  /* history walks running: stored messages still being indexed */
	gboolean               rooms_known;   /* the list of rooms is what there is: restored, or signed out */
	LatticeAccountRoomsKnown rooms_known_func; /* told when that turns TRUE (the daemon), or NULL */
	gpointer               rooms_known_data;
	GObject               *asker;         /* borrowed: whose request is being carried out, or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeAccount, lattice_account, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_USER_ID,
	PROP_HOMESERVER,
	PROP_DISPLAY_NAME,
	PROP_AVATAR_MXC,
	PROP_SYNC_STATE,
	PROP_ERROR,
	PROP_SIGNED_IN,
	PROP_PENDING_URI,
	PROP_SYNC_API,
	PROP_SYNC_LOADING,
	PROP_SYNC_ROOMS_LOADED,
	PROP_SYNC_ROOMS_TOTAL,
	PROP_SYNC_STATUS,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_OPEN_URI,
	SIGNAL_ACTION_FAILED,
	SIGNAL_TYPING_CHANGED,
	SIGNAL_ROOMS_CHANGED,
	SIGNAL_ROOM_JOINED,
	SIGNAL_INCOMING_CALL,
	SIGNAL_EMOJI_PROGRESS,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ── small state setters ─────────────────────────────────────────────── */

/* An answer came, or none is awaited any more (await_answer()). */
static void
stop_awaiting(
	LatticeAccount *self
){
	g_clear_handle_id(&self->answer_id, g_source_remove);
	self->catching_up = FALSE;
}

static void
unwatch_route(
	LatticeAccount *self
);

static void
set_string_prop(
	LatticeAccount  *self,
	gchar          **field,
	const gchar     *value,
	guint            prop
){
	if (g_strcmp0(*field, value) == 0)
		return;
	g_free(*field);
	*field = g_strdup(value);
	g_object_notify_by_pspec(G_OBJECT(self), props[prop]);
}

static void
set_error(
	LatticeAccount *self,
	const gchar    *message
){
	set_string_prop(self, &self->error, message, PROP_ERROR);
}

static void
set_sync_state(
	LatticeAccount   *self,
	LatticeSyncState  state
){
	if (self->sync_state == state)
		return;
	self->sync_state = state;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_STATE]);
}

static void
set_pending_uri(
	LatticeAccount *self,
	const gchar    *uri
){
	set_string_prop(self, &self->pending_uri, uri, PROP_PENDING_URI);
}

static LatticeConfig *
account_config(
	LatticeAccount *self
){
	return (self->manager != NULL) ? lattice_account_manager_get_config(self->manager) : NULL;
}

static gboolean
cfg_bool(
	LatticeAccount *self,
	const gchar    *key
){
	LatticeConfig *config = account_config(self);

	return config != NULL && lattice_config_get_boolean(config, key);
}

static gint64
cfg_int(
	LatticeAccount *self,
	const gchar    *key
){
	LatticeConfig *config = account_config(self);

	return (config != NULL) ? lattice_config_get_int(config, key) : 0;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

/*
 * drop_machine:
 *
 * The account lets its crypto machine go: stopped first
 * (matrix_crypto_machine_stop()), so a request still in flight, which
 * holds the machine, is cancelled instead of being sent to a server the
 * account no longer talks to.
 */
static void
drop_machine(
	LatticeAccount *self
){
	/* a start still under way goes on by itself otherwise: it would finish
	 * after the stop, and the machine would talk to the server for an
	 * account that is gone */
	if (self->machine_start != NULL)
		g_cancellable_cancel(self->machine_start);
	g_clear_object(&self->machine_start);
	if (self->machine == NULL)
		return;
	matrix_crypto_machine_stop(self->machine);
	g_clear_object(&self->machine);
}

static void
release_client(
	LatticeAccount *self
){
	/* signed out: having no rooms is the truth, not a list on its way */
	self->rooms_known = TRUE;
	/* the loop stops below on purpose: nothing may restart it later */
	self->sync_stopped = TRUE;
	g_clear_handle_id(&self->resync_id, g_source_remove);
	g_clear_handle_id(&self->reconnect_id, g_source_remove);
	unwatch_route(self);
	if (self->network_id != 0)
		g_clear_signal_handler(&self->network_id, g_network_monitor_get_default());
	lattice_account_emotes_release_internal(self);
	g_clear_object(&self->data);
	if (self->bridge != NULL)
	{
		lattice_matrix_bridge_shutdown(self->bridge);
		g_clear_object(&self->bridge);
		if (self->held != NULL)
			g_list_store_remove_all(self->held);
		g_signal_emit(self, signals[SIGNAL_ROOMS_CHANGED], 0);
	}
	if (self->security != NULL)
		lattice_security_center_unbind_internal(self->security);
	if (self->notification_settings != NULL)
	{
		lattice_notification_settings_unbind_internal(self->notification_settings);
		g_clear_object(&self->notification_settings);
	}
	if (self->search_cancel != NULL)
	{
		g_cancellable_cancel(self->search_cancel);
		g_clear_object(&self->search_cancel);
	}
	stop_awaiting(self);
	if (self->client != NULL)
	{
		matrix_client_stop_sync(self->client);
		g_clear_signal_handler(&self->sync_state_id, self->client);
		g_clear_signal_handler(&self->invalidated_id, self->client);
		g_clear_signal_handler(&self->provider_id, self->client);
		g_clear_signal_handler(&self->progress_id, matrix_client_get_sync_progress(self->client));
		g_clear_handle_id(&self->resync_id, g_source_remove);
		drop_machine(self);
		g_clear_object(&self->client);
	}
	self->matrix_sync_state = MATRIX_SYNC_STATE_STOPPED;
	/* no client, no load: the progress reads empty */
	if (self->sync_loading || self->sync_status != NULL)
	{
		g_object_freeze_notify(G_OBJECT(self));
		self->sync_loading = FALSE;
		g_clear_pointer(&self->sync_status, g_free);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_LOADING]);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_STATUS]);
		g_object_thaw_notify(G_OBJECT(self));
	}
	drop_machine(self);
	g_clear_object(&self->store);
}

static void
lattice_account_dispose(
	GObject *object
){
	LatticeAccount *self;

	self = LATTICE_ACCOUNT(object);
	g_clear_pointer(&self->remote, lattice_remote_account_free);
	release_client(self);
	g_clear_object(&self->security);
	g_clear_object(&self->http);
	if (self->manager != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->manager), (gpointer *)&self->manager);
	self->manager = NULL;
	G_OBJECT_CLASS(lattice_account_parent_class)->dispose(object);
}

static void
lattice_account_finalize(
	GObject *object
){
	LatticeAccount *self;

	self = LATTICE_ACCOUNT(object);
	g_free(self->homeserver);
	g_free(self->soft_device);
	g_free(self->user_id);
	g_free(self->display_name);
	g_free(self->avatar_mxc);
	g_free(self->error);
	g_free(self->pending_uri);
	g_free(self->sync_status);
	g_free(self->remote_sync_api);
	g_free(self->remote_status);
	g_strfreev(self->remote_ignored);
	g_clear_object(&self->remote_scheduled);
	g_clear_object(&self->held);
	g_clear_object(&self->data);
	g_clear_object(&self->empty_rooms);
	G_OBJECT_CLASS(lattice_account_parent_class)->finalize(object);
}

static void
lattice_account_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeAccount *self;

	self = LATTICE_ACCOUNT(object);
	switch (prop_id)
	{
	case PROP_USER_ID:
		g_value_set_string(value, self->user_id);
		break;
	case PROP_HOMESERVER:
		g_value_set_string(value, self->homeserver);
		break;
	case PROP_DISPLAY_NAME:
		g_value_set_string(value, lattice_account_get_display_name(self));
		break;
	case PROP_AVATAR_MXC:
		g_value_set_string(value, self->avatar_mxc);
		break;
	case PROP_SYNC_STATE:
		g_value_set_enum(value, self->sync_state);
		break;
	case PROP_SYNC_LOADING:
		g_value_set_boolean(value, self->sync_loading);
		break;
	case PROP_SYNC_ROOMS_LOADED:
		g_value_set_uint(value, self->sync_rooms_loaded);
		break;
	case PROP_SYNC_ROOMS_TOTAL:
		g_value_set_uint(value, self->sync_rooms_total);
		break;
	case PROP_SYNC_STATUS:
		g_value_set_string(value, self->sync_status);
		break;
	case PROP_ERROR:
		g_value_set_string(value, self->error);
		break;
	case PROP_SIGNED_IN:
		g_value_set_boolean(value, self->signed_in);
		break;
	case PROP_PENDING_URI:
		g_value_set_string(value, self->pending_uri);
		break;
	case PROP_SYNC_API:
		g_value_set_string(value, lattice_account_get_sync_api(self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_account_class_init(
	LatticeAccountClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_account_dispose;
	object_class->finalize = lattice_account_finalize;
	object_class->get_property = lattice_account_get_property;

	/**
	 * LatticeAccount:user-id:
	 *
	 * The Matrix user id, once known (after sign-in or for a stored
	 * account).
	 */
	props[PROP_USER_ID] = g_param_spec_string("user-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeAccount:homeserver:
	 *
	 * The homeserver's base URL.
	 */
	props[PROP_HOMESERVER] = g_param_spec_string("homeserver", NULL, NULL, NULL, ro);
	/**
	 * LatticeAccount:display-name:
	 *
	 * The user's display name, or the user id.
	 */
	props[PROP_DISPLAY_NAME] = g_param_spec_string("display-name", NULL, NULL, NULL, ro);
	/**
	 * LatticeAccount:avatar-mxc:
	 *
	 * The user's avatar, or %NULL.
	 */
	props[PROP_AVATAR_MXC] = g_param_spec_string("avatar-mxc", NULL, NULL, NULL, ro);
	/**
	 * LatticeAccount:sync-state:
	 *
	 * The connection state.
	 */
	props[PROP_SYNC_STATE] = g_param_spec_enum("sync-state", NULL, NULL, LATTICE_TYPE_SYNC_STATE,
	                                           LATTICE_SYNC_STATE_SIGNED_OUT, ro);
	/**
	 * LatticeAccount:sync-loading:
	 *
	 * Whether the first sync of the session is still loading rooms
	 * (#LatticeAccount:sync-state is %LATTICE_SYNC_STATE_SYNCING until it
	 * is done).
	 */
	props[PROP_SYNC_LOADING] = g_param_spec_boolean("sync-loading", NULL, NULL, FALSE, ro);
	/**
	 * LatticeAccount:sync-rooms-loaded:
	 *
	 * Rooms loaded so far by the first sync (kept once it is done).
	 */
	props[PROP_SYNC_ROOMS_LOADED] = g_param_spec_uint("sync-rooms-loaded", NULL, NULL, 0, G_MAXUINT, 0, ro);
	/**
	 * LatticeAccount:sync-rooms-total:
	 *
	 * Rooms the first sync loads, as far as the server has said (0 while
	 * unknown).
	 */
	props[PROP_SYNC_ROOMS_TOTAL] = g_param_spec_uint("sync-rooms-total", NULL, NULL, 0, G_MAXUINT, 0, ro);
	/**
	 * LatticeAccount:sync-status:
	 *
	 * One line for a status bar while the first sync loads ("Syncing 120
	 * of 400 rooms"), or %NULL.  Decided here, so every frontend says the
	 * same.
	 */
	props[PROP_SYNC_STATUS] = g_param_spec_string("sync-status", NULL, NULL, NULL, ro);
	/**
	 * LatticeAccount:error:
	 *
	 * The last problem, one line of plain text without secrets, or %NULL.
	 */
	props[PROP_ERROR] = g_param_spec_string("error", NULL, NULL, NULL, ro);
	/**
	 * LatticeAccount:signed-in:
	 *
	 * Whether the account holds a valid session.
	 */
	props[PROP_SIGNED_IN] = g_param_spec_boolean("signed-in", NULL, NULL, FALSE, ro);
	/**
	 * LatticeAccount:pending-uri:
	 *
	 * While an SSO or OIDC sign-in waits for the browser, the address the
	 * user must open; %NULL otherwise.
	 */
	props[PROP_PENDING_URI] = g_param_spec_string("pending-uri", NULL, NULL, NULL, ro);
	/**
	 * LatticeAccount:sync-api:
	 *
	 * Which sync API runs: "sliding" (simplified sliding sync, MSC4186),
	 * "v2" (/sync), or %NULL while signed out (see matrix.sync_mode).
	 */
	props[PROP_SYNC_API] = g_param_spec_string("sync-api", NULL, NULL, NULL, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeAccount::open-uri:
	 * @self: the account
	 * @uri: an https address of the homeserver or its identity provider
	 *
	 * An SSO or OIDC sign-in needs the browser: open @uri (GTK) or show it
	 * (terminal).  The sign-in completes when the browser returns to
	 * lattice's loopback listener.
	 */
	signals[SIGNAL_OPEN_URI] = g_signal_new("open-uri", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                        NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeAccount::action-failed:
	 * @self: the account
	 * @message: one line of plain text
	 *
	 * Something the user asked for (an edit, a reaction, a deletion)
	 * failed; frontends show a toast.
	 */
	signals[SIGNAL_ACTION_FAILED] = g_signal_new("action-failed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeAccount::typing-changed:
	 * @self: the account
	 * @room_id: the room
	 *
	 * Who is typing in @room_id changed (lattice_account_get_typing_label()).
	 */
	signals[SIGNAL_TYPING_CHANGED] = g_signal_new("typing-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                              0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeAccount::rooms-changed:
	 * @self: the account
	 *
	 * lattice_account_get_rooms() returns a different list now (signed in
	 * or out): read it again.
	 */
	signals[SIGNAL_ROOMS_CHANGED] = g_signal_new("rooms-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeAccount::room-joined:
	 * @self: the account
	 * @room_id: the room
	 *
	 * A room the user asked for by command (/join, /createroom, /dm) is
	 * ready; a frontend may open it once it appears in the room list.
	 */
	signals[SIGNAL_ROOM_JOINED] = g_signal_new("room-joined", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                           NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeAccount::incoming-call:
	 * @self: the account
	 * @call: the #LatticeCall that rings
	 *
	 * A call rings for this account (see #LatticeApp::incoming-call,
	 * which relays it for the active account).
	 */
	signals[SIGNAL_INCOMING_CALL] = g_signal_new("incoming-call", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 1, LATTICE_TYPE_CALL);
	/**
	 * LatticeAccount::emoji-progress:
	 * @self: the account
	 * @done: how many of the pictures are uploaded, or compared
	 * @total: how many there are
	 *
	 * lattice_account_add_emojis_async() is at work: told when the first
	 * picture is about to be uploaded (@done is 0) and after each.  With
	 * the last one the emoji are not there yet: the pack is still written.
	 *
	 * Since: 0.73.0
	 */
	signals[SIGNAL_EMOJI_PROGRESS] = g_signal_new("emoji-progress", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                              NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_UINT);
}

static void
lattice_account_init(
	LatticeAccount *self
){
	self->sync_state = LATTICE_SYNC_STATE_SIGNED_OUT;
	self->empty_rooms = lattice_room_list_model_new();
}

/*
 * lattice_account_new_internal:
 *
 * An account for @homeserver (a base URL), stored (@user_id known) or
 * about to sign in (@user_id NULL).
 */
LatticeAccount *
lattice_account_new_internal(
	LatticeAccountManager *manager,
	const gchar           *homeserver,
	const gchar           *user_id
){
	LatticeAccount *self;

	self = g_object_new(LATTICE_TYPE_ACCOUNT, NULL);
	self->manager = manager;
	g_object_add_weak_pointer(G_OBJECT(manager), (gpointer *)&self->manager);
	self->homeserver = g_strdup(homeserver);
	self->user_id = g_strdup(user_id);
	self->security = lattice_security_center_new_internal(self);
	self->remote_scheduled = g_list_store_new(LATTICE_TYPE_SCHEDULED_MESSAGE);
	self->held = g_list_store_new(LATTICE_TYPE_HELD_ROOM);
	return self;
}

MatrixClient *
lattice_account_get_client_internal(
	LatticeAccount *self
){
	return self->client;
}

/* The account's crypto machine once it started, else NULL. */
MatrixCryptoMachine *
lattice_account_get_crypto_internal(
	LatticeAccount *self
){
	if (self->machine == NULL || !matrix_crypto_machine_is_ready(self->machine))
		return NULL;
	return self->machine;
}

LatticeAccountManager *
lattice_account_get_manager_internal(
	LatticeAccount *self
){
	return self->manager;
}

void
lattice_account_emit_typing_changed_internal(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_signal_emit(self, signals[SIGNAL_TYPING_CHANGED], 0, room_id);
}

void
lattice_account_emit_incoming_call_internal(
	LatticeAccount *self,
	LatticeCall    *call
){
	g_signal_emit(self, signals[SIGNAL_INCOMING_CALL], 0, call);
}

void
lattice_account_emit_room_joined_internal(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_signal_emit(self, signals[SIGNAL_ROOM_JOINED], 0, room_id);
}

void
lattice_account_set_asker_internal(
	LatticeAccount *self,
	GObject        *asker
){
	self->asker = asker;
}

GObject *
lattice_account_get_asker_internal(
	LatticeAccount *self
){
	return self->asker;
}

gboolean
lattice_account_get_rooms_known_internal(
	LatticeAccount *self
){
	return self->rooms_known;
}

void
lattice_account_set_rooms_known_func_internal(
	LatticeAccount           *self,
	LatticeAccountRoomsKnown  func,
	gpointer                  user_data
){
	self->rooms_known_func = func;
	self->rooms_known_data = user_data;
}

/* From here on a room that is not listed is one the account is not in. */
static void
rooms_are_known(
	LatticeAccount *self
){
	if (self->rooms_known_func != NULL)
		self->rooms_known_func(self, self->rooms_known_data);
}

void
lattice_account_report_internal(
	LatticeAccount *self,
	const gchar    *message
){
	g_signal_emit(self, signals[SIGNAL_ACTION_FAILED], 0, message);
}

/* So many of the emoji being added are uploaded. */
void
lattice_account_emit_emoji_progress_internal(
	LatticeAccount *self,
	guint           done,
	guint           total
){
	g_signal_emit(self, signals[SIGNAL_EMOJI_PROGRESS], 0, done, total);
}

/* ── the transport and configuration ─────────────────────────────────── */

/*
 * ensure_http:
 *
 * The MatrixHttp for the homeserver, with matrix.proxy and
 * matrix.request_timeout applied.  A proxy that cannot be used fails
 * here: lattice never connects around the proxy the user asked for.
 */
static gboolean
ensure_http(
	LatticeAccount  *self,
	GError         **error
){
	if (self->http != NULL)
		return lattice_transport_configure_internal(self->http, account_config(self), error);
	self->http = matrix_http_new(self->homeserver, cfg_bool(self, "matrix.allow_insecure_loopback"), error);
	if (self->http == NULL)
		return FALSE;
	if (!lattice_transport_configure_internal(self->http, account_config(self), error))
	{
		g_clear_object(&self->http);
		return FALSE;
	}
	{
		g_autofree gchar *agent = g_strdup_printf("lattice/%s", lattice_get_version());

		matrix_http_set_user_agent(self->http, agent);
	}
	matrix_http_set_max_retries(self->http, (guint)CLAMP(cfg_int(self, "matrix.max_retries"), 0, 50));
	return TRUE;
}

/*
 * lattice_account_sync_mode_internal:
 * @mode: (nullable): the value of matrix.sync_mode
 *
 * Maps the option to matrix-glib's sync mode: "sliding" and "v2" pin the
 * provider, anything else (including a missing or invalid value, which
 * the schema already reports) is "auto".
 */
MatrixSyncMode
lattice_account_sync_mode_internal(
	const gchar *mode
){
	if (g_strcmp0(mode, "sliding") == 0)
		return MATRIX_SYNC_MODE_SLIDING;
	if (g_strcmp0(mode, "v2") == 0)
		return MATRIX_SYNC_MODE_V2;
	return MATRIX_SYNC_MODE_AUTO;
}

/*
 * apply_sync_timeout:
 *
 * matrix.sync_timeout on whichever provider runs; the provider is checked
 * by type, never cast blindly (sliding sync and v2 are both possible).
 */
static void
apply_sync_timeout(
	LatticeAccount     *self,
	MatrixSyncProvider *provider
){
	guint timeout;

	timeout = (guint)CLAMP(cfg_int(self, "matrix.sync_timeout"), 1000, 120000);
	if (MATRIX_IS_SYNC_V2(provider))
		matrix_sync_v2_set_timeout_ms(MATRIX_SYNC_V2(provider), timeout);
	else if (MATRIX_IS_SLIDING_SYNC(provider))
	{
		MatrixSlidingSyncList *all;

		g_object_set(provider, "timeout-ms", timeout, NULL);
		/* the room list loads in steps (first a screenful, then batches),
		 * so it paints at once instead of after the whole account */
		all = matrix_sliding_sync_get_list(MATRIX_SLIDING_SYNC(provider), MATRIX_SLIDING_SYNC_DEFAULT_LIST);
		if (all != NULL && !matrix_sliding_sync_list_get_growing(all))
			matrix_sliding_sync_list_set_growing(all, LATTICE_ACCOUNT_SYNC_FIRST_ROOMS, LATTICE_ACCOUNT_SYNC_BATCH_ROOMS);
	}
}

/*
 * on_sync_provider_changed:
 *
 * matrix-glib re-selected the provider (auto mode learned what the server
 * supports, or the mode changed): the timeout applies to the new one, and
 * the frontends may show which API runs.
 */
static void
on_sync_provider_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeAccount *self;

	(void)pspec;
	self = LATTICE_ACCOUNT(user_data);
	apply_sync_timeout(self, matrix_client_get_sync_provider(MATRIX_CLIENT(object)));
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_API]);
}

/*
 * on_versions:
 *
 * GET /_matrix/client/versions answered (through matrix-glib's transport,
 * parsed by matrix_server_info_new_from_versions(), which bounds and
 * validates it): the server info goes to the client, so auto mode picks
 * sliding sync when it is advertised.  A failure keeps /sync v2 (auto
 * mode's choice without server info).  Only the account's own base URL
 * is asked; discovery already happened at sign-in.
 */
static void
on_versions(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccount *self;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(MatrixServerInfo) info = NULL;
	g_autoptr(GError) error = NULL;
	guint status;

	self = LATTICE_ACCOUNT(user_data);
	status = 0;
	node = matrix_http_request_finish(MATRIX_HTTP(source), result, &status, &error);
	if (node != NULL && self->client != NULL && self->http == MATRIX_HTTP(source))
		info = matrix_server_info_new_from_versions(self->homeserver, node, &error);
	if (info != NULL)
		matrix_client_set_server_info(self->client, info);
	else if (error != NULL)
		g_debug("server versions: %s", error->message);
	g_object_unref(self);
}

/* ── search: the event index ───────────────────────────────────────── */

static void start_search(LatticeAccount *self);

/*
 * apply_search_config:
 *
 * search.enabled and search.index_encrypted decide what the client's
 * event index keeps.  matrix-glib does the work on its index thread:
 * turning a switch off purges what it covered and forgets which rooms
 * were walked, so turning it back on re-indexes them (restarted here at
 * once when signed in).  Nothing here touches the disk on the main loop.
 */
static void
apply_search_config(
	LatticeAccount *self
){
	gboolean enabled;
	gboolean encrypted;
	gboolean was_enabled;
	gboolean was_encrypted;

	enabled = cfg_bool(self, "search.enabled");
	encrypted = enabled && cfg_bool(self, "search.index_encrypted");
	was_enabled = matrix_client_get_index_events(self->client);
	was_encrypted = matrix_client_get_index_encrypted(self->client);
	/* A switch already off at start: an index left by an earlier run
	 * (with it on then) must go too, so "off" always means "nothing on
	 * disk".  Turning it on and off again queues that purge on the index
	 * thread (a no-op when the index is empty). */
	if (!enabled && !was_enabled)
		matrix_client_set_index_events(self->client, TRUE);
	if (enabled && !encrypted && !was_encrypted)
		matrix_client_set_index_encrypted(self->client, TRUE);
	matrix_client_set_index_events(self->client, enabled);
	matrix_client_set_index_encrypted(self->client, encrypted);
	if (!enabled)
	{
		if (self->search_cancel != NULL)
			g_cancellable_cancel(self->search_cancel);
		g_clear_object(&self->search_cancel);
		return;
	}
	/* on again in a running session: walk the history again */
	if (self->signed_in && ((!was_enabled && self->search_cancel == NULL) || (encrypted && !was_encrypted)))
	{
		if (self->search_cancel != NULL)
			g_cancellable_cancel(self->search_cancel);
		g_clear_object(&self->search_cancel);
		start_search(self);
	}
}

typedef struct
{
	LatticeAccount *account;
	GPtrArray      *room_ids;
	guint           next;
	gint64          since_ms;
} SearchBackfill;

static void
search_backfill_free(
	SearchBackfill *fill
){
	g_object_unref(fill->account);
	g_ptr_array_unref(fill->room_ids);
	g_free(fill);
}

static void search_backfill_next(SearchBackfill *fill);

static void
on_room_backfilled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SearchBackfill *fill = user_data;
	g_autoptr(GError) error = NULL;

	matrix_client_backfill_room_finish(MATRIX_CLIENT(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		search_backfill_free(fill);
		return;
	}
	if (error != NULL)
		g_debug("Search backfill of a room failed: %s", error->message);
	search_backfill_next(fill);
}

/* One room after the other, each rate-limited by matrix-glib. */
static void
search_backfill_next(
	SearchBackfill *fill
){
	LatticeAccount *self = fill->account;

	if (self->client == NULL || self->search_cancel == NULL || g_cancellable_is_cancelled(self->search_cancel) ||
	    fill->next >= fill->room_ids->len)
	{
		search_backfill_free(fill);
		return;
	}
	matrix_client_backfill_room_async(self->client, g_ptr_array_index(fill->room_ids, fill->next++), fill->since_ms,
	                                  LATTICE_SEARCH_BACKFILL_MAX_PAGES, self->search_cancel, on_room_backfilled, fill);
}

static void
on_history_indexed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeAccount) self = user_data;
	g_autoptr(GError) error = NULL;
	SearchBackfill *fill;
	GListModel *rooms;
	gint64 indexed;
	gint days;
	guint i;

	indexed = matrix_client_index_history_finish(MATRIX_CLIENT(source), result, &error);
	self->search_walks--;
	if (indexed < 0)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_debug("Indexing stored history failed: %s", error->message);
		return;
	}
	g_debug("Search: indexed %" G_GINT64_FORMAT " stored messages", indexed);
	days = cfg_int(self, "search.backfill_days");
	if (days <= 0 || self->client == NULL || self->search_cancel == NULL)
		return;
	fill = g_new0(SearchBackfill, 1);
	fill->account = g_object_ref(self);
	fill->room_ids = g_ptr_array_new_with_free_func(g_free);
	fill->since_ms = g_get_real_time() / 1000 - (gint64)days * 24 * 3600 * 1000;
	rooms = matrix_client_get_rooms(self->client);
	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);

		if (matrix_room_get_membership(room) == MATRIX_MEMBERSHIP_JOIN)
			g_ptr_array_add(fill->room_ids, g_strdup(matrix_room_get_room_id(room)));
	}
	search_backfill_next(fill);
}

/*
 * start_search:
 *
 * Once per sign-in, when the first sync is under way (rooms and the
 * crypto machine are loaded): index the stored history no timeline has
 * shown yet (matrix-glib skips rooms walked before, and forgets them
 * when a switch purges), then backfill search.backfill_days if asked.
 * The walk reads on the index thread; only decryption is on the main
 * loop, a chunk at a time.
 */
static void
start_search(
	LatticeAccount *self
){
	if (self->search_cancel != NULL || self->client == NULL || !cfg_bool(self, "search.enabled"))
		return;
	self->search_cancel = g_cancellable_new();
	self->search_walks++;
	matrix_client_index_history_async(self->client, NULL, self->search_cancel, on_history_indexed,
	                                  g_object_ref(self));
}

/*
 * lattice_account_get_search_indexing_internal:
 *
 * Whether the stored history is still being indexed: a search may miss
 * messages that are already on this computer.
 */
gboolean
lattice_account_get_search_indexing_internal(
	LatticeAccount *self
){
	return self->search_walks > 0;
}

/*
 * lattice_account_index_loaded_internal:
 *
 * Puts every message loaded in @room_id's timeline in the search index
 * again (queued, written on the index thread; a row already there is
 * replaced).  Messages fetched past a gap in the stored history are in
 * the index and in the loaded timeline only, not among the stored
 * events, so whatever empties the room's index loses them otherwise.
 *
 * Returns: how many messages were handed to the index
 */
guint
lattice_account_index_loaded_internal(
	LatticeAccount *self,
	const gchar    *room_id
){
	MatrixRoom *room;
	GListModel *events;
	guint count = 0;
	guint n;
	guint i;

	room = self->client != NULL ? matrix_client_get_room(self->client, room_id) : NULL;
	if (room == NULL)
		return 0;
	events = G_LIST_MODEL(matrix_room_get_timeline(room));
	n = g_list_model_get_n_items(events);
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixEvent) event = g_list_model_get_item(events, i);
		g_autoptr(MatrixIndexedEvent) row = NULL;

		if (matrix_event_is_local_echo(event) || matrix_event_is_redacted(event))
			continue;
		row = matrix_indexed_event_new_from_event(event);
		if (row == NULL)
			continue;
		matrix_client_index_event(self->client, event, NULL);
		count++;
	}
	return count;
}

/* ── search: one room ────────────────────────────────────────────────── */

typedef struct
{
	gchar  *room_id;
	gint64  since_ms;   /* 0: no backfill */
} IndexRoom;

static void
index_room_free(
	IndexRoom *job
){
	g_free(job->room_id);
	g_free(job);
}

/*
 * on_room_reindexed:
 *
 * The room's rows were removed and made again from what is stored.  What
 * was fetched past a gap is not stored (matrix-glib keeps it in the
 * timeline and the index only), so the loaded messages go in again: the
 * ones backfill-room just fetched would be lost here otherwise.
 */
static void
on_room_reindexed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	IndexRoom *job = g_task_get_task_data(task);
	GError *error = NULL;
	gint64 rows;
	guint loaded;

	rows = matrix_client_index_history_finish(MATRIX_CLIENT(source), result, &error);
	if (rows < 0)
	{
		g_task_return_error(task, error);
		return;
	}
	loaded = lattice_account_index_loaded_internal(g_task_get_source_object(task), job->room_id);
	/* loaded and stored overlap: the larger is what is surely there */
	g_task_return_int(task, (gssize)MAX(rows, (gint64)loaded));
}

/* Backfill done (or failed: what came in is indexed anyway): rebuild. */
static void
on_room_backfilled_for_index(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	IndexRoom *job = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;

	matrix_client_backfill_room_finish(MATRIX_CLIENT(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	matrix_client_index_history_async(MATRIX_CLIENT(source), job->room_id, g_task_get_cancellable(task),
	                                  on_room_reindexed, g_object_ref(task));
}

static gpointer
read_rows(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	(void)error;
	g_object_set_data(G_OBJECT(task), "lattice-rows", GSIZE_TO_POINTER((gsize)lattice_ipc_get_int(reply, "rows", 0)));
	return NULL;
}

/*
 * lattice_account_index_room_async_internal:
 *
 * Rebuilds one room's search index from what is stored, after fetching
 * @backfill_days of older history first when asked.
 */
void
lattice_account_index_room_async_internal(
	LatticeAccount      *self,
	const gchar         *room_id,
	guint                backfill_days,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	IndexRoom *job;

	if (lattice_remote_ask_internal(self, self, lattice_account_index_room_async_internal, read_rows, NULL, cancellable,
	                                callback, user_data, "search.index_room", "room", 's', room_id, "days", 'i',
	                                (gint64)backfill_days, NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	if (self->client == NULL || !cfg_bool(self, "search.enabled"))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "Search is off (search.enabled)");
		return;
	}
	job = g_new0(IndexRoom, 1);
	job->room_id = g_strdup(room_id);
	job->since_ms = backfill_days > 0 ? g_get_real_time() / 1000 - (gint64)backfill_days * 24 * 3600 * 1000 : 0;
	g_task_set_task_data(task, job, (GDestroyNotify)index_room_free);
	if (job->since_ms > 0)
		matrix_client_backfill_room_async(self->client, room_id, job->since_ms, LATTICE_SEARCH_BACKFILL_MAX_PAGES,
		                                  cancellable, on_room_backfilled_for_index, g_object_ref(task));
	else
		matrix_client_index_history_async(self->client, room_id, cancellable, on_room_reindexed,
		                                  g_object_ref(task));
}

gint64
lattice_account_index_room_finish_internal(
	LatticeAccount *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), -1);
	if (self->remote != NULL)
		return g_task_propagate_boolean(G_TASK(result), error)
		       ? (gint64)GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(result), "lattice-rows")) : -1;
	return (gint64)g_task_propagate_int(G_TASK(result), error);
}

/*
 * lattice_account_apply_config_internal:
 *
 * Pushes the matrix.*, security.* and media.* options into the client.
 */
void
lattice_account_apply_config_internal(
	LatticeAccount *self
){
	MatrixSyncProvider *provider;
	guint retries;

	retries = (guint)CLAMP(cfg_int(self, "matrix.max_retries"), 0, 50);
	if (self->http != NULL)
		matrix_http_set_max_retries(self->http, retries);
	if (self->client == NULL)
		return;
	{
		g_autofree gchar *proxy = NULL;
		g_autoptr(GError) error = NULL;

		/* the client's transport: an unusable proxy stops the account (fail closed) */
		proxy = (account_config(self) != NULL) ? lattice_config_get_string(account_config(self), "matrix.proxy")
		                                       : NULL;
		if (!matrix_client_set_proxy(self->client, (proxy != NULL && *proxy != '\0') ? proxy : NULL, &error))
		{
			matrix_client_stop_sync(self->client);
			if (self->signed_in)
				set_sync_state(self, LATTICE_SYNC_STATE_OFFLINE);
			set_error(self, "matrix.proxy is not a usable proxy address; not connecting without it");
			self->proxy_broken = TRUE;
		}
		else if (self->proxy_broken)
		{
			self->proxy_broken = FALSE;
			set_error(self, NULL);
			lattice_account_start_sync(self);
		}
		matrix_client_set_request_timeout(self->client,
		                                  (guint)CLAMP(cfg_int(self, "matrix.request_timeout"), 5, 600));
	}
	matrix_send_queue_set_max_retries(matrix_client_get_send_queue(self->client), retries);
	{
		g_autofree gchar *mode = (account_config(self) != NULL)
		                         ? lattice_config_get_string(account_config(self), "matrix.sync_mode")
		                         : NULL;

		/* the provider may change here (auto/sliding/v2): read it after */
		matrix_client_set_sync_mode(self->client, lattice_account_sync_mode_internal(mode));
	}
	provider = matrix_client_get_sync_provider(self->client);
	apply_sync_timeout(self, provider);
	matrix_media_manager_set_allow_url_previews(matrix_client_get_media_manager(self->client),
	                                            cfg_bool(self, "security.url_previews"));
	apply_search_config(self);
	if (self->machine != NULL)
	{
		g_autoptr(MatrixCryptoPolicy) wanted = lattice_security_policy_from_config(account_config(self));
		g_autoptr(MatrixCryptoPolicy) current = matrix_crypto_machine_get_policy(self->machine);

		/* a new policy rotates every outbound session: only on a change */
		if (current == NULL ||
		    matrix_crypto_policy_get_share_keys_with(current) != matrix_crypto_policy_get_share_keys_with(wanted) ||
		    matrix_crypto_policy_get_accept_forwarded(current) != matrix_crypto_policy_get_accept_forwarded(wanted))
			matrix_crypto_machine_set_policy(self->machine, wanted);
	}
}

/* ── sync state ──────────────────────────────────────────────────────── */

static LatticeSyncState
map_sync_state(
	MatrixSyncState state
){
	switch (state)
	{
	case MATRIX_SYNC_STATE_INITIAL:
		return LATTICE_SYNC_STATE_SYNCING;
	case MATRIX_SYNC_STATE_SYNCING:
		return LATTICE_SYNC_STATE_ONLINE;
	case MATRIX_SYNC_STATE_BACKOFF:
		return LATTICE_SYNC_STATE_CONNECTING;
	case MATRIX_SYNC_STATE_ERROR:
	case MATRIX_SYNC_STATE_STOPPED:
	default:
		return LATTICE_SYNC_STATE_OFFLINE;
	}
}

/*
 * effective_sync_state:
 *
 * The provider's state, except that an account still loading its first
 * sync is "syncing" (catching up), not "online", even after the first
 * small batch of a growing room list arrived; and so is one that asked
 * again (a start, or the user is back) and has no answer yet.
 */
static LatticeSyncState
effective_sync_state(
	LatticeAccount *self
){
	LatticeSyncState state;

	state = map_sync_state(self->matrix_sync_state);
	if (state == LATTICE_SYNC_STATE_ONLINE && (self->sync_loading || self->catching_up))
		return LATTICE_SYNC_STATE_SYNCING;
	return state;
}

/* How long the server's answer may take before the user is told. */
#define ANSWER_MS (1000)

/* A second without an answer: say so. */
static gboolean
on_still_no_answer(
	gpointer user_data
){
	LatticeAccount *self = LATTICE_ACCOUNT(user_data);

	self->answer_id = 0;
	self->catching_up = TRUE;
	if (self->signed_in)
		set_sync_state(self, effective_sync_state(self));
	return G_SOURCE_REMOVE;
}

/*
 * await_answer:
 *
 * The server is asked for what is new, with an answer at once: until that
 * is here, what is on the screen may be old, while the provider's state
 * stays "syncing" (matrix-glib, "An answer at once").  An answer within a
 * second changes nothing, so that the state does not flicker.
 */
static void
await_answer(
	LatticeAccount *self
){
	g_clear_handle_id(&self->answer_id, g_source_remove);
	self->answer_id = g_timeout_add(ANSWER_MS, on_still_no_answer, self);
}

/*
 * lattice_account_sync_status_label_internal:
 *
 * The status line for a first sync: what it waits for, or how many rooms
 * are in.  NULL when nothing loads.  Shared by every frontend through
 * LatticeAccount:sync-status and LatticeApp:sync-status.
 */
gchar *
lattice_account_sync_status_label_internal(
	gboolean        loading,
	MatrixSyncStage stage,
	guint           loaded,
	guint           total
){
	if (!loading)
		return NULL;
	if (total > 0)
		return g_strdup_printf("Syncing %u of %u rooms", MIN(loaded, total), total);
	if (loaded > 0)
		return g_strdup_printf("Syncing %u rooms", loaded);
	switch (stage)
	{
	case MATRIX_SYNC_STAGE_ENCRYPTION:
		return g_strdup("Setting up encryption");
	case MATRIX_SYNC_STAGE_ROOMS:
		return g_strdup("Loading rooms");
	case MATRIX_SYNC_STAGE_WAITING:
	case MATRIX_SYNC_STAGE_IDLE:
	default:
		return g_strdup("Waiting for the server");
	}
}

/*
 * on_sync_progress:
 *
 * matrix-glib's MatrixSyncProgress moved (a room applied, a stage, the
 * total): mirror it in the account's properties and status line.  Called
 * once per applied room during a first sync, so it only compares and
 * notifies.
 */
static void
on_sync_progress(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeAccount *self;
	MatrixSyncProgress *progress;
	g_autofree gchar *status = NULL;
	gboolean loading;
	guint loaded;
	guint total;

	(void)pspec;
	self = LATTICE_ACCOUNT(user_data);
	progress = MATRIX_SYNC_PROGRESS(object);
	loading = matrix_sync_progress_get_loading(progress);
	loaded = matrix_sync_progress_get_rooms_loaded(progress);
	total = matrix_sync_progress_get_rooms_total(progress);
	status = lattice_account_sync_status_label_internal(loading, matrix_sync_progress_get_stage(progress), loaded,
	                                                    total);
	g_object_freeze_notify(G_OBJECT(self));
	if (self->sync_loading != loading)
	{
		self->sync_loading = loading;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_LOADING]);
	}
	if (self->sync_rooms_loaded != loaded)
	{
		self->sync_rooms_loaded = loaded;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_ROOMS_LOADED]);
	}
	if (self->sync_rooms_total != total)
	{
		self->sync_rooms_total = total;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_ROOMS_TOTAL]);
	}
	if (g_strcmp0(self->sync_status, status) != 0)
	{
		g_free(self->sync_status);
		self->sync_status = g_steal_pointer(&status);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_STATUS]);
	}
	/* idle: an answer was taken in, or the request failed (then the
	 * provider's state says so, until there is an answer) */
	if (matrix_sync_progress_get_stage(progress) == MATRIX_SYNC_STAGE_IDLE)
		stop_awaiting(self);
	/* only "online" depends on the load; every other state is the provider's */
	if (self->signed_in && self->matrix_sync_state == MATRIX_SYNC_STATE_SYNCING)
		set_sync_state(self, effective_sync_state(self));
	g_object_thaw_notify(G_OBJECT(self));
}

/*
 * crypto_is_starting:
 *
 * Whether the encryption is still on its way up.  Nothing may start the
 * sync loop before it: that loads the stored messages, and those loaded
 * with no crypto machine there are never decrypted.  on_crypto_started()
 * starts sync, whether it came up or failed.
 */
static gboolean
crypto_is_starting(
	LatticeAccount *self
){
	return lattice_security_center_get_crypto_state(self->security) == LATTICE_CRYPTO_STATE_STARTING;
}

/* The most a stopped sync loop waits before it is started again. */
#define RESYNC_MAX_S (60)
#define NETWORK_SETTLE_MS (500)
#define ROUTE_EVERY_MS (2000)
/* the same while the user is away and the account stays connected: a battery
 * pays for it */
#define ROUTE_AWAY_MS (5000)
/* Suspended for this long, a machine's connections are not trusted. */
#define SLEPT_US (1 * G_USEC_PER_SEC)
/* Android and iOS stop an app that is not on the screen and take its network
 * away, and say neither. */
#define FROZEN_US (5 * G_USEC_PER_SEC)

static gboolean
on_resync(
	gpointer user_data
){
	LatticeAccount *self = LATTICE_ACCOUNT(user_data);
	MatrixSyncState state;

	self->resync_id = 0;
	if (self->client == NULL || !self->signed_in || self->sync_stopped || self->proxy_broken ||
	    crypto_is_starting(self))
		return G_SOURCE_REMOVE;
	state = matrix_client_get_sync_state(self->client);
	if (state != MATRIX_SYNC_STATE_STOPPED && state != MATRIX_SYNC_STATE_ERROR)
		return G_SOURCE_REMOVE;
	self->resync_failures++;
	g_debug("lattice: restarting a sync loop that stopped by itself (attempt %u)", self->resync_failures);
	self->catching_up = TRUE;   /* until its first answer */
	matrix_client_start_sync(self->client);
	return G_SOURCE_REMOVE;
}

/*
 * schedule_resync:
 *
 * A signed-in account's sync loop that stopped without anyone asking
 * (lattice_account_stop_sync(), a broken proxy, signing out) is started
 * again after 5 s, doubling to RESYNC_MAX_S: the user sees "Offline"
 * only while it is really out of reach, and messages keep arriving after
 * a dropped connection or an expired token the client refreshed.  An
 * invalid session is not retried: session-invalidated signs it out.
 */
static void
schedule_resync(
	LatticeAccount *self
){
	guint delay;

	if (self->client == NULL || !self->signed_in || self->sync_stopped || self->proxy_broken ||
	    self->resync_id != 0)
		return;
	delay = MIN((guint)RESYNC_MAX_S, 5u << MIN(self->resync_failures, 4u));
	self->resync_id = g_timeout_add_seconds(delay, on_resync, self);
}

/*
 * reconnect:
 *
 * The connections may lead nowhere (a phone froze lattice, the machine
 * slept, another network) and nothing tells the sync loop: it asks the
 * server at once, on a new connection, instead of waiting up to a minute
 * for an answer that never comes or for its next try.  Costs one request.
 */
static void
reconnect(
	LatticeAccount *self
){
	MatrixSyncState state;

	if (self->client == NULL || !self->signed_in || self->sync_stopped || self->proxy_broken ||
	    crypto_is_starting(self))
		return;
	g_clear_handle_id(&self->resync_id, g_source_remove);
	self->resync_failures = 0;
	g_debug("lattice: asking the server again on a new connection");
	await_answer(self);
	matrix_client_wake(self->client);
	state = matrix_client_get_sync_state(self->client);
	if (state == MATRIX_SYNC_STATE_STOPPED || state == MATRIX_SYNC_STATE_ERROR)
		matrix_client_start_sync(self->client);
}

static gboolean
on_reconnect(
	gpointer user_data
){
	LatticeAccount *self = LATTICE_ACCOUNT(user_data);

	self->reconnect_id = 0;
	reconnect(self);
	return G_SOURCE_REMOVE;
}

/*
 * on_network_changed:
 *
 * The network came back or is another one (resume from suspend, another
 * Wi-Fi), once it has settled: one change comes as several signals.
 */
static void
on_network_changed(
	GNetworkMonitor *monitor,
	gboolean         available,
	gpointer         user_data
){
	LatticeAccount *self = LATTICE_ACCOUNT(user_data);

	g_clear_handle_id(&self->reconnect_id, g_source_remove);
	if (available)
		self->reconnect_id = g_timeout_add(NETWORK_SETTLE_MS, on_reconnect, self);
}

static void
on_route(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccount *self = LATTICE_ACCOUNT(source);
	g_autofree gchar *route = lattice_route_lookup_finish_internal(result);
	gboolean changed;

	(void)user_data;
	if (self->route_id == 0)
		return;   /* gone meanwhile */
	changed = self->route_known && route != NULL && g_strcmp0(route, self->route) != 0;
	g_free(self->route);
	self->route = g_steal_pointer(&route);
	self->route_known = TRUE;
	if (changed)
		on_network_changed(NULL, TRUE, self);
}

static gboolean
on_route_due(
	gpointer user_data
){
	LatticeAccount *self = LATTICE_ACCOUNT(user_data);

	/* nobody looks (coming back asks the server anyway), or nothing to do */
	if ((self->away_at != 0 && !self->stays) || !self->signed_in || self->sync_stopped)
	{
		self->route_id = 0;
		return G_SOURCE_REMOVE;
	}
	lattice_route_lookup_async_internal(self, on_route, NULL);
	return G_SOURCE_CONTINUE;
}

/*
 * watch_route:
 *
 * On a system that does not tell when the network is back or is another
 * one (Android, see lattice-route.c): look for that while the user is
 * there or the account stays connected, and ask the server at once.  The
 * next try after a failure is up to a minute away, and a connection over
 * the network that was left takes half a minute to end.
 */
static void
watch_route(
	LatticeAccount *self
){
	if (self->route_id != 0 || (self->away_at != 0 && !self->stays) || !self->signed_in || self->sync_stopped ||
	    !lattice_route_needed_internal())
		return;
	self->route_known = FALSE;
	self->route_id = g_timeout_add(self->away_at != 0 ? ROUTE_AWAY_MS : ROUTE_EVERY_MS, on_route_due, self);
	lattice_route_lookup_async_internal(self, on_route, NULL);
}

static void
unwatch_route(
	LatticeAccount *self
){
	g_clear_handle_id(&self->route_id, g_source_remove);
	g_clear_pointer(&self->route, g_free);
}

/* The user came or left: how often to look follows, or whether at all. */
static void
retime_route(
	LatticeAccount *self
){
	unwatch_route(self);
	watch_route(self);
}

static void
on_sync_state_changed(
	MatrixClient    *client,
	MatrixSyncState  state,
	gpointer         user_data
){
	LatticeAccount *self;
	MatrixSyncProvider *provider;

	self = LATTICE_ACCOUNT(user_data);
	if (!self->signed_in)
		return;
	self->matrix_sync_state = state;
	set_sync_state(self, effective_sync_state(self));
	if (state != MATRIX_SYNC_STATE_STOPPED)
		watch_route(self);
	provider = matrix_client_get_sync_provider(client);
	/* why it is not online, from either sync API */
	if (state == MATRIX_SYNC_STATE_BACKOFF || state == MATRIX_SYNC_STATE_ERROR)
	{
		const GError *last = MATRIX_IS_SYNC_V2(provider) ? matrix_sync_v2_get_last_error(MATRIX_SYNC_V2(provider))
		                     : MATRIX_IS_SLIDING_SYNC(provider)
		                       ? matrix_sliding_sync_get_last_error(MATRIX_SLIDING_SYNC(provider)) : NULL;

		if (last != NULL)
		{
			g_autofree gchar *line = lattice_convert_clean_line(last->message, 160);

			set_error(self, line);
		}
	}
	else if (state == MATRIX_SYNC_STATE_SYNCING)
	{
		start_search(self);
		set_error(self, NULL);
		self->resync_failures = 0;
		g_clear_handle_id(&self->resync_id, g_source_remove);
	}
	/* a loop that ended by itself comes back (lattice_account_resync_internal) */
	if (state == MATRIX_SYNC_STATE_STOPPED || state == MATRIX_SYNC_STATE_ERROR)
		schedule_resync(self);
}

static void
on_session_invalidated(
	MatrixClient *client,
	gboolean      soft_logout,
	gpointer      user_data
){
	LatticeAccount *self;

	self = LATTICE_ACCOUNT(user_data);
	self->signed_in = FALSE;
	/* the server keeps the device: signing in again goes on with it */
	g_free(self->soft_device);
	self->soft_device = soft_logout ? g_strdup(matrix_client_get_device_id(client)) : NULL;
	g_clear_handle_id(&self->resync_id, g_source_remove);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SIGNED_IN]);
	set_sync_state(self, LATTICE_SYNC_STATE_SIGNED_OUT);
	set_error(self, soft_logout ? "Your session expired; sign in again"
	                            : "You were signed out on the server; sign in again");
}

static void
on_profile(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccount *self;
	g_autofree gchar *name = NULL;
	g_autofree gchar *avatar = NULL;
	g_autoptr(GError) error = NULL;

	self = LATTICE_ACCOUNT(user_data);
	if (matrix_client_get_profile_finish(MATRIX_CLIENT(source), result, &name, &avatar, &error))
	{
		g_autofree gchar *clean = (name != NULL) ? lattice_convert_clean_line(name, 64) : NULL;

		set_string_prop(self, &self->display_name, clean, PROP_DISPLAY_NAME);
		set_string_prop(self, &self->avatar_mxc, avatar, PROP_AVATAR_MXC);
	}
	g_object_unref(self);
}

static void
on_crypto_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccount *self;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	self = LATTICE_ACCOUNT(user_data);
	ok = matrix_crypto_machine_start_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);
	if ((gpointer)source != (gpointer)self->machine)
	{
		/* signed out (or in again) meanwhile */
		g_object_unref(self);
		return;
	}
	if (ok)
		lattice_security_center_set_crypto_state_internal(self->security, LATTICE_CRYPTO_STATE_READY, NULL);
	else
	{
		g_autofree gchar *line = lattice_convert_clean_line(error->message, 160);

		g_message("end-to-end encryption could not start for an account: %s", line);
		lattice_security_center_set_crypto_state_internal(self->security, LATTICE_CRYPTO_STATE_FAILED, line);
	}
	/* sync runs either way; without a machine encrypted rooms stay unreadable */
	lattice_account_start_sync(self);
	g_object_unref(self);
}

/*
 * start_crypto:
 *
 * Makes the account's MatrixCryptoMachine with the configured policy and
 * starts it; sync starts once it is up (or failed).
 */
static void
start_crypto(
	LatticeAccount *self
){
	g_autoptr(MatrixCryptoPolicy) policy = NULL;

	drop_machine(self);
	self->machine = matrix_crypto_machine_new(self->client, NULL);
	policy = lattice_security_policy_from_config(account_config(self));
	matrix_crypto_machine_set_policy(self->machine, policy);
	lattice_security_center_bind_internal(self->security, self->client, self->machine);
	g_clear_object(&self->machine_start);
	self->machine_start = g_cancellable_new();
	matrix_crypto_machine_start_async(self->machine, self->machine_start, on_crypto_started, g_object_ref(self));
}

/*
 * adopt_client:
 *
 * The client is signed in: wire its signals, apply the configuration,
 * enable the encrypted media cache, build the bridge and start syncing.
 */
static void
adopt_client(
	LatticeAccount *self
){
	LatticeConfig *config;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *cache_dir = NULL;
	guint64 cache_bytes;

	config = account_config(self);
	self->sync_state_id = g_signal_connect(self->client, "sync-state-changed",
	                                       G_CALLBACK(on_sync_state_changed), self);
	self->invalidated_id = g_signal_connect(self->client, "session-invalidated",
	                                        G_CALLBACK(on_session_invalidated), self);
	self->provider_id = g_signal_connect(self->client, "notify::sync-provider",
	                                     G_CALLBACK(on_sync_provider_changed), self);
	self->progress_id = g_signal_connect(matrix_client_get_sync_progress(self->client), "notify",
	                                     G_CALLBACK(on_sync_progress), self);
	lattice_account_apply_config_internal(self);
	/* what the server supports decides auto mode (sliding sync or v2) */
	matrix_http_request_async(self->http, "GET", "/_matrix/client/versions", NULL, NULL, MATRIX_HTTP_FLAG_NO_AUTH,
	                          NULL, on_versions, g_object_ref(self));

	hash = lattice_account_hash_user_id(self->user_id);
	cache_dir = g_build_filename(g_get_user_cache_dir(), "lattice", "media", hash, NULL);
	cache_bytes = (guint64)CLAMP(cfg_int(self, "media.cache_max_mb"), 16, 65536) * 1024 * 1024;
	if (config != NULL)
		matrix_client_enable_media_cache_async(self->client, cache_dir, cache_bytes, NULL, NULL, NULL);

	g_clear_object(&self->notification_settings);
	self->notification_settings = lattice_notification_settings_new_internal(self->client);
	g_clear_object(&self->data);
	self->data = lattice_account_data_new_local(self->client);
	self->bridge = lattice_matrix_bridge_new(self, self->client);
	lattice_account_emotes_adopt_internal(self);
	self->signed_in = TRUE;
	g_clear_pointer(&self->soft_device, g_free);
	/* the rooms come from the store once the sync loop starts */
	self->rooms_known = FALSE;
	set_error(self, NULL);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SIGNED_IN]);
	g_signal_emit(self, signals[SIGNAL_ROOMS_CHANGED], 0);
	set_sync_state(self, LATTICE_SYNC_STATE_CONNECTING);
	matrix_client_get_profile_async(self->client, self->user_id, NULL, on_profile, g_object_ref(self));
	start_crypto(self);
}

static void login_fail(GTask *task, GError *error);
static void login_with_store(GTask *task);
static gboolean same_homeserver(const gchar *a, const gchar *b);
static void on_offline_store_opened(GObject *source, GAsyncResult *result, gpointer user_data);
static void on_restore_store_opened(GObject *source, GAsyncResult *result, gpointer user_data);

/* what opening a store needs, copied for the worker */
typedef struct
{
	gchar  *dir;
	GBytes *key;
} StoreOpen;

static void
store_open_free(
	gpointer data
){
	StoreOpen *open = data;

	g_free(open->dir);
	g_bytes_unref(open->key);
	g_free(open);
}

/* a worker thread: the private directory, then SQLCipher (key check,
 * migrations) */
static void
open_store_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	StoreOpen *open = data;
	g_autofree gchar *path = NULL;
	GError *error = NULL;
	MatrixStoreSql *store;

	(void)source;
	(void)cancellable;
	if (g_mkdir_with_parents(open->dir, 0700) != 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "could not create the account directory");
		return;
	}
	g_chmod(open->dir, 0700);
	path = g_build_filename(open->dir, "store.db", NULL);
	store = matrix_store_sql_new(path, open->key, &error);
	if (store == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, store, g_object_unref);
}

/*
 * open_store_async:
 *
 * The account's SQLCipher store, keyed by @key, in a private directory:
 * opened (and migrated) on a worker thread, never the main loop.  Finish
 * with open_store_finish(), which makes it the account's store.
 */
static void
open_store_async(
	LatticeAccount      *self,
	GBytes              *key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	StoreOpen *open;

	task = g_task_new(self, cancellable, callback, user_data);
	open = g_new0(StoreOpen, 1);
	open->dir = lattice_account_manager_account_dir_internal(self->manager, self->user_id);
	open->key = g_bytes_ref(key);
	g_task_set_task_data(task, open, store_open_free);
	g_task_run_in_thread(task, open_store_thread);
}

static gboolean
open_store_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	MatrixStoreSql *store;

	store = g_task_propagate_pointer(G_TASK(result), error);
	if (store == NULL)
		return FALSE;
	g_clear_object(&self->store);
	self->store = MATRIX_STORE(store);
	return TRUE;
}

/* the store opened during a sign-in: the sign-in goes on */
static void
on_login_store_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	GError *error = NULL;

	if (!open_store_finish(LATTICE_ACCOUNT(source), result, &error))
	{
		login_fail(task, error);
		return;
	}
	login_with_store(task);
}

/* ── signing in ──────────────────────────────────────────────────────── */

/*
 * LoginData:
 *
 * The state of one sign-in: the flow being run, the session it produced,
 * and for browser sign-ins the loopback listener and the expected state.
 */
typedef struct
{
	MatrixAuthFlow  *flow;
	MatrixSession   *session;
	LatticeLoopback *loopback;
	MatrixLoginOidc *oidc;
	gchar           *state;
	gchar           *idp_id;
	gchar           *device_id;   /* of an expired session, to go on with; or NULL */
	gchar           *device_user; /* whose it is */
} LoginData;

static void
login_data_free(
	gpointer data
){
	LoginData *login;

	login = data;
	g_clear_object(&login->flow);
	g_clear_pointer(&login->session, matrix_session_free);
	g_clear_pointer(&login->loopback, lattice_loopback_free);
	g_clear_object(&login->oidc);
	if (login->state != NULL)
		matrix_secure_free_string(login->state);
	g_free(login->idp_id);
	g_free(login->device_id);
	g_free(login->device_user);
	g_free(login);
}

/* Whether the sign-in goes on with the device of a session that expired. */
static gboolean
same_device(
	LoginData *login
){
	return login->device_id != NULL && login->session != NULL &&
	       g_strcmp0(login->device_id, matrix_session_get_device_id(login->session)) == 0 &&
	       g_strcmp0(login->device_user, matrix_session_get_user_id(login->session)) == 0;
}

/*
 * find_expired_device:
 *
 * The device of the listed account that signs in again here after a soft
 * logout, so that its keys, its verification and the room keys sent to it
 * meanwhile stay good.  @user is what was typed (a user id or its first
 * part); NULL when only the server will say who it is (SSO), which is then
 * the one expired account of this homeserver, if there is one.
 */
static void
find_expired_device(
	LatticeAccount *self,
	LoginData      *login,
	const gchar    *user
){
	GListModel *accounts = self->manager != NULL ? lattice_account_manager_get_accounts(self->manager) : NULL;
	LatticeAccount *found = NULL;
	guint i;

	for (i = 0; accounts != NULL && i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) other = g_list_model_get_item(accounts, i);
		const gchar *colon;

		if (other->signed_in || other->soft_device == NULL || other->user_id == NULL ||
		    !same_homeserver(other->homeserver, self->homeserver))
			continue;
		colon = strchr(other->user_id, ':');
		if (user != NULL && g_strcmp0(user, other->user_id) != 0 &&
		    (colon == NULL || strlen(user) != (gsize)(colon - other->user_id - 1) ||
		     strncmp(user, other->user_id + 1, strlen(user)) != 0))
			continue;
		/* two of them: which one is not known yet */
		if (found != NULL)
			return;
		found = other;   /* the list keeps a reference */
	}
	if (found == NULL)
		return;
	login->device_id = g_strdup(found->soft_device);
	login->device_user = g_strdup(found->user_id);
}

static void
on_stray_logged_out(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	(void)matrix_auth_logout_finish(result, NULL);
	g_object_unref(user_data);
}

/*
 * login_fail:
 *
 * Ends a sign-in without an account.  When the server had accepted it
 * already (it was cancelled after that, the account is signed in here, the
 * secret store refused), the device it made is logged out again rather than
 * left behind in the user's list of sessions.
 */
static void
login_fail(
	GTask  *task,
	GError *error
){
	LatticeAccount *self;
	LoginData *login;
	MatrixHttp *http;

	self = g_task_get_source_object(task);
	login = g_task_get_task_data(task);
	/* not a device that was there before: signing it out would lose it */
	if (login != NULL && login->session != NULL && !same_device(login))
	{
		http = matrix_http_new(self->homeserver, cfg_bool(self, "matrix.allow_insecure_loopback"), NULL);
		if (http != NULL && !lattice_transport_configure_internal(http, account_config(self), NULL))
			g_clear_object(&http);
		if (http != NULL)
		{
			matrix_http_set_access_token(http, matrix_session_get_access_token(login->session));
			matrix_auth_logout_async(http, NULL, on_stray_logged_out, http);
		}
	}
	self->busy = FALSE;
	set_pending_uri(self, NULL);
	g_task_return_error(task, error);
	g_object_unref(task);
}

static void
on_homeserver_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_secret_store_store_finish(MATRIX_SECRET_STORE(source), result, &error))
		g_warning("the homeserver of an account's data was not recorded: %s", error->message);
}

/*
 * remember_homeserver:
 *
 * Records with the store's key which homeserver the store is from.  Data
 * kept after a sign-out is opened again only for that one (kept_checked()).
 */
static void
remember_homeserver(
	LatticeAccount    *self,
	MatrixSecretStore *secrets
){
	g_autoptr(GBytes) url = g_bytes_new(self->homeserver, strlen(self->homeserver));

	matrix_secret_store_store_async(secrets, self->user_id, LATTICE_SECRET_HOMESERVER, url, NULL,
	                                on_homeserver_stored, NULL);
}

/* A restored account: recorded if it is not yet (an older lattice made it)
 * or if the list says another one now. */
static void
on_homeserver_known(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeAccount) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) url = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);

	if (error != NULL || !self->signed_in || self->homeserver == NULL)
		return;
	if (url != NULL && g_bytes_get_size(url) == strlen(self->homeserver) &&
	    memcmp(g_bytes_get_data(url, NULL), self->homeserver, g_bytes_get_size(url)) == 0)
		return;
	remember_homeserver(self, MATRIX_SECRET_STORE(source));
}

static void
on_session_dropped(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_secret_store_clear_finish(MATRIX_SECRET_STORE(source), result, &error))
		g_warning("could not clear a stored secret: %s", error->message);
}

static void
on_session_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	if (!matrix_secret_store_store_finish(MATRIX_SECRET_STORE(source), result, &error))
	{
		release_client(self);
		login_fail(task, error);
		return;
	}
	/* cancelled at the last moment: past this the account is in */
	if (g_cancellable_set_error_if_cancelled(g_task_get_cancellable(task), &error))
	{
		matrix_secret_store_clear_async(MATRIX_SECRET_STORE(source), self->user_id, MATRIX_CLIENT_SESSION_SECRET,
		                                NULL, on_session_dropped, NULL);
		release_client(self);
		login_fail(task, error);
		return;
	}
	remember_homeserver(self, MATRIX_SECRET_STORE(source));
	self->busy = FALSE;
	set_pending_uri(self, NULL);
	if (self->manager != NULL)
		lattice_account_manager_account_signed_in_internal(self->manager, self);
	/* a fresh sign-in: import what a dehydrated device received meanwhile */
	if (!same_device(g_task_get_task_data(task)))
		lattice_security_center_set_new_login_internal(self->security);
	adopt_client(self);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

/* The store is open: make the client, adopt the session, persist it. */
static void
login_with_store(
	GTask *task
){
	LatticeAccount *self;
	LoginData *login;
	MatrixSecretStore *secrets;
	g_autoptr(GBytes) json = NULL;
	GError *error;

	self = g_task_get_source_object(task);
	login = g_task_get_task_data(task);
	secrets = lattice_account_manager_get_secret_store_internal(self->manager);
	error = NULL;
	self->client = matrix_client_new(self->http, secrets, self->store);
	if (!matrix_client_set_session(self->client, login->session, &error))
	{
		release_client(self);
		login_fail(task, error);
		return;
	}
	json = matrix_session_to_json(login->session);
	matrix_secret_store_store_async(secrets, self->user_id, MATRIX_CLIENT_SESSION_SECRET, json,
	                                g_task_get_cancellable(task), on_session_stored, task);
}

static void
on_store_key_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	g_autoptr(GBytes) key = NULL;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	key = g_object_steal_data(G_OBJECT(task), "lattice-store-key");
	if (!matrix_secret_store_store_finish(MATRIX_SECRET_STORE(source), result, &error))
	{
		login_fail(task, error);
		return;
	}
	open_store_async(self, key, g_task_get_cancellable(task), on_login_store_opened, task);
}

/* The user's store, for this sign-in alone: the listed account it takes
 * over from lets go of it, and of the same device's keys, first. */
static void
open_login_store(
	GTask  *task,
	GBytes *key
){
	LatticeAccount *self = g_task_get_source_object(task);
	LatticeAccount *previous = self->manager != NULL
		? lattice_account_manager_lookup(self->manager, self->user_id) : NULL;

	if (previous != NULL && !previous->signed_in && previous->client != NULL)
		release_client(previous);
	open_store_async(self, key, g_task_get_cancellable(task), on_login_store_opened, task);
}

/* Data of this user is here already: is it from this homeserver?  @theirs
 * is the homeserver it is from, or NULL when that is not known. */
static void
kept_checked(
	GTask       *task,
	const gchar *theirs
){
	LatticeAccount *self = g_task_get_source_object(task);
	g_autoptr(GBytes) key = g_object_steal_data(G_OBJECT(task), "lattice-store-key");
	g_autofree gchar *dir = NULL;

	if (theirs != NULL && same_homeserver(theirs, self->homeserver))
	{
		open_login_store(task, key);
		return;
	}
	/* the user id is what this server says; the messages and keys that are
	 * kept under it are another server's user's */
	dir = self->manager != NULL ? lattice_account_manager_account_dir_internal(self->manager, self->user_id) : NULL;
	login_fail(task, g_error_new(LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
	                             "%s has messages kept on this computer from another homeserver (%s), not %s; sign in "
	                             "there, or delete %s first", self->user_id, theirs != NULL ? theirs : "unknown",
	                             self->homeserver, dir != NULL ? dir : "them"));
}

static void
on_user_server_found(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(MatrixServerInfo) info = matrix_discovery_resolve_finish(result, &error);

	(void)source;
	if (info == NULL)
		g_message("the homeserver of kept messages could not be found: %s", error->message);
	kept_checked(G_TASK(user_data), info != NULL ? matrix_server_info_get_base_url(info) : NULL);
}

/*
 * on_kept_homeserver:
 *
 * What was recorded with the kept data.  Data of an older lattice has no
 * record: then the server the user id names decides, which is this one if
 * its host is that name or below it, or if that name's discovery leads
 * here.
 */
static void
on_kept_homeserver(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeAccount *self = g_task_get_source_object(task);
	g_autoptr(GBytes) url = NULL;
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *server = NULL;
	g_autofree gchar *below = NULL;
	g_autoptr(GUri) uri = NULL;
	const gchar *host;
	GError *error = NULL;

	url = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (error != NULL)
	{
		login_fail(task, error);
		return;
	}
	if (url != NULL)
	{
		theirs = g_strndup(g_bytes_get_data(url, NULL), g_bytes_get_size(url));
		kept_checked(task, theirs);
		return;
	}
	/* listed (signed out) with this homeserver: logged_in() compared them */
	if (self->manager != NULL && lattice_account_manager_lookup(self->manager, self->user_id) != NULL)
	{
		kept_checked(task, self->homeserver);
		return;
	}
	server = matrix_id_get_server_name(self->user_id);
	uri = g_uri_parse(self->homeserver, G_URI_FLAGS_NONE, NULL);
	host = uri != NULL ? g_uri_get_host(uri) : NULL;
	below = g_strconcat(".", server, NULL);
	if (server != NULL && host != NULL && g_strcmp0(g_uri_get_scheme(uri), "https") == 0 &&
	    (g_ascii_strcasecmp(host, server) == 0 ||
	     (strlen(host) > strlen(below) && g_ascii_strcasecmp(host + strlen(host) - strlen(below), below) == 0)))
	{
		kept_checked(task, self->homeserver);
		return;
	}
	if (server == NULL)
	{
		kept_checked(task, NULL);
		return;
	}
	matrix_discovery_resolve_with_http_async(self->user_id, cfg_bool(self, "matrix.allow_insecure_loopback"),
	                                         self->http, g_task_get_cancellable(task), on_user_server_found, task);
}

static void
on_store_key_looked_up(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	g_autoptr(GBytes) key = NULL;
	GError *error;
	guint8 *fresh;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	key = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (key == NULL && error != NULL)
	{
		login_fail(task, error);
		return;
	}
	if (key != NULL && g_bytes_get_size(key) == MATRIX_STORE_KEY_LEN)
	{
		g_object_set_data_full(G_OBJECT(task), "lattice-store-key", g_steal_pointer(&key),
		                       (GDestroyNotify)g_bytes_unref);
		matrix_secret_store_lookup_async(MATRIX_SECRET_STORE(source), self->user_id, LATTICE_SECRET_HOMESERVER,
		                                 g_task_get_cancellable(task), on_kept_homeserver, task);
		return;
	}

	/* first sign-in of this user here: a fresh 32-byte store key */
	fresh = g_malloc(MATRIX_STORE_KEY_LEN);
	if (!matrix_secure_random(fresh, MATRIX_STORE_KEY_LEN, &error))
	{
		matrix_secure_wipe(fresh, MATRIX_STORE_KEY_LEN);
		g_free(fresh);
		login_fail(task, error);
		return;
	}
	g_clear_pointer(&key, g_bytes_unref);
	key = matrix_secure_bytes_new_take(fresh, MATRIX_STORE_KEY_LEN);
	g_object_set_data_full(G_OBJECT(task), "lattice-store-key", g_bytes_ref(key), (GDestroyNotify)g_bytes_unref);
	matrix_secret_store_store_async(MATRIX_SECRET_STORE(source), self->user_id, LATTICE_SECRET_STORE_KEY, key,
	                                g_task_get_cancellable(task), on_store_key_stored, task);
}

static void logged_in(GTask *task);

/*
 * on_logged_in:
 *
 * The flow produced a session.  An account that is already signed in is
 * refused (and the new device logged out again); a listed account that is
 * signed out (its session expired) is replaced by this one, keeping its
 * store; otherwise the store key is fetched or made.
 */
static void
on_logged_in(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LoginData *login;
	GError *error;

	task = G_TASK(user_data);
	login = g_task_get_task_data(task);
	error = NULL;
	login->session = matrix_auth_flow_login_finish(MATRIX_AUTH_FLOW(source), result, &error);
	g_clear_object(&login->flow);
	if (login->session == NULL)
	{
		login_fail(task, error);
		return;
	}
	logged_in(task);
}

/*
 * same_homeserver:
 *
 * Whether two homeserver base URLs name the same server: scheme, host
 * (case-insensitive) and port, the default port spelled or not; the path
 * and a trailing slash do not matter.  Anything unparsable is different.
 */
static gboolean
same_homeserver(
	const gchar *a,
	const gchar *b
){
	g_autoptr(GUri) ua = NULL;
	g_autoptr(GUri) ub = NULL;
	gint pa;
	gint pb;

	if (a == NULL || b == NULL)
		return FALSE;
	ua = g_uri_parse(a, G_URI_FLAGS_NONE, NULL);
	ub = g_uri_parse(b, G_URI_FLAGS_NONE, NULL);
	if (ua == NULL || ub == NULL || g_uri_get_host(ua) == NULL || g_uri_get_host(ub) == NULL)
		return FALSE;
	if (g_ascii_strcasecmp(g_uri_get_scheme(ua), g_uri_get_scheme(ub)) != 0 ||
	    g_ascii_strcasecmp(g_uri_get_host(ua), g_uri_get_host(ub)) != 0)
		return FALSE;
	pa = g_uri_get_port(ua);
	pb = g_uri_get_port(ub);
	if (pa == -1)
		pa = g_ascii_strcasecmp(g_uri_get_scheme(ua), "http") == 0 ? 80 : 443;
	if (pb == -1)
		pb = g_ascii_strcasecmp(g_uri_get_scheme(ub), "http") == 0 ? 80 : 443;
	return pa == pb;
}

/*
 * logged_in:
 *
 * A sign-in produced login->session (a flow, or sign-in with QR).
 */
static void
logged_in(
	GTask *task
){
	LatticeAccount *self;
	LatticeAccount *existing;
	LoginData *login;
	MatrixSecretStore *secrets;

	self = g_task_get_source_object(task);
	login = g_task_get_task_data(task);
	if (self->manager == NULL)
	{
		login_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "the account manager is gone"));
		return;
	}
	existing = lattice_account_manager_lookup(self->manager, matrix_session_get_user_id(login->session));
	if (existing != NULL && existing != self && lattice_account_get_signed_in(existing))
	{
		login_fail(task, g_error_new(LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "%s is already signed in",
		                             matrix_session_get_user_id(login->session)));
		return;
	}
	/* a listed account (signed out) is taken over only from the
	 * homeserver it was listed with: the user id comes from the server's
	 * login answer, and a hostile server could otherwise name someone
	 * else's id and inherit their encrypted store and secrets */
	if (existing != NULL && existing != self &&
	    !same_homeserver(lattice_account_get_homeserver(existing), self->homeserver))
	{
		login_fail(task, g_error_new(LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
		                             "%s is listed with another homeserver (%s); remove it before signing in "
		                             "through %s",
		                             matrix_session_get_user_id(login->session),
		                             lattice_account_get_homeserver(existing) != NULL
		                             ? lattice_account_get_homeserver(existing) : "unknown",
		                             self->homeserver != NULL ? self->homeserver : "unknown"));
		return;
	}
	g_free(self->user_id);
	self->user_id = g_strdup(matrix_session_get_user_id(login->session));
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_USER_ID]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_DISPLAY_NAME]);

	secrets = lattice_account_manager_open_secret_store_internal(self->manager);
	if (secrets == NULL)
	{
		login_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED, "the secret store is locked"));
		return;
	}
	matrix_secret_store_lookup_async(secrets, self->user_id, LATTICE_SECRET_STORE_KEY, g_task_get_cancellable(task),
	                                 on_store_key_looked_up, task);
}

/* Starts @flow (owned by the task data) against the homeserver. */
static void
run_flow(
	GTask *task
){
	LatticeAccount *self;
	LoginData *login;

	self = g_task_get_source_object(task);
	login = g_task_get_task_data(task);
	matrix_auth_flow_login_async(login->flow, self->http, g_task_get_cancellable(task), on_logged_in, task);
}

/* A client of the daemon signs in there; FALSE without one. */
static gboolean
daemon_login(
	LatticeAccount      *self,
	const gchar         *how,
	const gchar         *user,
	const gchar         *password,
	const gchar         *idp,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeDaemonClient *client = self->manager != NULL
		? lattice_account_manager_get_daemon_client_internal(self->manager) : NULL;
	GTask *task;

	if (client == NULL)
		return FALSE;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_login_finish);
	lattice_daemon_client_login_internal(client, self, task, how, user, password, idp);
	return TRUE;
}

/* Common start of every sign-in; NULL when it cannot start. */
static GTask *
login_begin(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	GError *error;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_login_finish);
	g_task_set_task_data(task, g_new0(LoginData, 1), login_data_free);
	error = NULL;
	if (self->signed_in || self->busy)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "already signed in or signing in");
		g_object_unref(task);
		return NULL;
	}
	/* the keyring opens here; the passphrase store must have been unlocked */
	if (self->manager == NULL || lattice_account_manager_open_secret_store_internal(self->manager) == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "the secret store is locked; unlock it first");
		g_object_unref(task);
		return NULL;
	}
	if (!ensure_http(self, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return NULL;
	}
	self->busy = TRUE;
	return task;
}

/*
 * lattice_account_login_session_internal:
 *
 * Signs in with a session another flow already obtained (sign in with QR,
 * lattice-qr-login.c): the same path as a password sign-in from there on
 * (duplicate check, store, secret store, sync).  Completed with
 * lattice_account_login_finish().
 */
void
lattice_account_login_session_internal(
	LatticeAccount      *self,
	const MatrixSession *session,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LoginData *login;

	task = login_begin(self, cancellable, callback, user_data);
	if (task == NULL)
		return;
	login = g_task_get_task_data(task);
	login->session = matrix_session_copy(session);
	logged_in(task);
}

/**
 * lattice_account_login_password_async: (finish-func login_finish)
 * @self: an account made by lattice_account_manager_new_account()
 * @user: a user id (`@alice:example.org`) or a localpart (`alice`)
 * @password: the password; it is wiped once matrix-glib has copied it
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_login_finish()
 * @user_data: data for @callback
 *
 * Signs in with `m.login.password`.  On success the account joins the
 * manager's list, its store is opened (made on first sign-in) and sync
 * starts.  A wrong password fails with the server's `M_FORBIDDEN`; the
 * password never appears in an error.
 */
void
lattice_account_login_password_async(
	LatticeAccount      *self,
	const gchar         *user,
	const gchar         *password,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LoginData *login;
	MatrixLoginPassword *flow;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (daemon_login(self, "password", user, password, NULL, cancellable, callback, user_data))
		return;
	task = login_begin(self, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (user == NULL || *user == '\0' || password == NULL || *password == '\0')
	{
		login_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "enter a user and a password"));
		return;
	}
	login = g_task_get_task_data(task);
	flow = matrix_login_password_new(user, password);
	matrix_login_password_set_device_display_name(flow, LATTICE_CLIENT_NAME);
	find_expired_device(self, login, user);
	matrix_login_password_set_device_id(flow, login->device_id);
	login->flow = MATRIX_AUTH_FLOW(flow);
	run_flow(task);
}

/* ── SSO ─────────────────────────────────────────────────────────────── */

/* The query parameter @name of @url, decoded, or NULL. */
static gchar *
query_param(
	const gchar *url,
	const gchar *name
){
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GHashTable) params = NULL;
	const gchar *query;
	const gchar *value;

	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED_QUERY, NULL);
	if (uri == NULL)
		return NULL;
	query = g_uri_get_query(uri);
	if (query == NULL)
		return NULL;
	params = g_uri_parse_params(query, -1, "&", G_URI_PARAMS_NONE, NULL);
	if (params == NULL)
		return NULL;
	value = g_hash_table_lookup(params, name);
	return g_strdup(value);
}

/* Constant-time equality of two (possibly NULL) strings. */
static gboolean
secret_equal(
	const gchar *a,
	const gchar *b
){
	gsize la;
	gsize lb;

	if (a == NULL || b == NULL)
		return FALSE;
	la = strlen(a);
	lb = strlen(b);
	if (la != lb)
		return FALSE;
	return matrix_secure_equal(a, b, la);
}

/*
 * check_sso:
 *
 * Accepts a redirect only when its `state` is ours (constant time) and it
 * carries a login token.
 */
static gboolean
check_sso(
	const gchar *url,
	gpointer     user_data
){
	LoginData *login;
	g_autofree gchar *state = NULL;
	gchar *token;
	gboolean ok;

	login = user_data;
	state = query_param(url, "state");
	ok = secret_equal(state, login->state);
	token = query_param(url, "loginToken");
	ok = ok && token != NULL && *token != '\0';
	if (token != NULL)
		matrix_secure_free_string(token);
	return ok;
}

static void
on_sso_redirect(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	LoginData *login;
	gchar *url;
	gchar *token;
	MatrixLoginToken *flow;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	login = g_task_get_task_data(task);
	error = NULL;
	(void)source;
	url = lattice_loopback_wait_finish(login->loopback, result, &error);
	set_pending_uri(self, NULL);
	if (url == NULL)
	{
		login_fail(task, error);
		return;
	}
	token = matrix_sso_parse_login_token(url, &error);
	matrix_secure_free_string(url);
	if (token == NULL)
	{
		login_fail(task, error);
		return;
	}
	flow = matrix_login_token_new(token);
	matrix_secure_free_string(token);
	matrix_login_token_set_device_display_name(flow, LATTICE_CLIENT_NAME);
	find_expired_device(self, login, NULL);
	matrix_login_token_set_device_id(flow, login->device_id);
	login->flow = MATRIX_AUTH_FLOW(flow);
	run_flow(task);
}

/**
 * lattice_account_login_sso_async: (finish-func login_finish)
 * @self: an account made by lattice_account_manager_new_account()
 * @idp_id: (nullable): an identity provider id, or %NULL for the
 *   server's choice
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_login_finish()
 * @user_data: data for @callback
 *
 * Signs in through the homeserver's single sign-on: listens on
 * 127.0.0.1 (a random port and path), emits #LatticeAccount::open-uri
 * with the SSO address (also #LatticeAccount:pending-uri), and waits up
 * to %LATTICE_ACCOUNT_LOGIN_TIMEOUT_S for the browser to come back with a
 * login token and the random `state` lattice put in the redirect.
 * Redirects with a wrong or missing state are refused without ending the
 * wait; the token is exchanged with `m.login.token`.
 */
void
lattice_account_login_sso_async(
	LatticeAccount      *self,
	const gchar         *idp_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LoginData *login;
	guint8 random[16];
	g_autofree gchar *redirect = NULL;
	g_autofree gchar *url = NULL;
	GError *error;
	guint i;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (daemon_login(self, "sso", NULL, NULL, idp_id, cancellable, callback, user_data))
		return;
	task = login_begin(self, cancellable, callback, user_data);
	if (task == NULL)
		return;
	login = g_task_get_task_data(task);
	login->idp_id = g_strdup(idp_id);
	error = NULL;

	/* a fresh state, bound into the redirect URL */
	if (!matrix_secure_random(random, sizeof random, &error))
	{
		login_fail(task, error);
		return;
	}
	login->state = g_malloc(sizeof random * 2 + 1);
	for (i = 0; i < sizeof random; i++)
		g_snprintf(login->state + i * 2, 3, "%02x", random[i]);
	matrix_secure_wipe(random, sizeof random);

	login->loopback = lattice_loopback_new("/sso", &error);
	if (login->loopback == NULL)
	{
		login_fail(task, error);
		return;
	}
	redirect = g_strdup_printf("%s?state=%s", lattice_loopback_get_redirect_uri(login->loopback), login->state);
	url = matrix_sso_get_redirect_url(self->homeserver, redirect, idp_id, &error);
	if (url == NULL)
	{
		login_fail(task, error);
		return;
	}
	lattice_loopback_wait_async(login->loopback, LATTICE_ACCOUNT_LOGIN_TIMEOUT_S, check_sso, login, cancellable,
	                            on_sso_redirect, task);
	set_pending_uri(self, url);
	g_signal_emit(self, signals[SIGNAL_OPEN_URI], 0, url);
}

/* ── OIDC ────────────────────────────────────────────────────────────── */

/*
 * check_oidc:
 *
 * A first, constant-time check of the redirect's `state` against the one
 * in the authorization URL, so a forged request is turned away without
 * spending the real attempt; matrix-glib checks it again (and the
 * redirect URI) when it takes the code.
 */
static gboolean
check_oidc(
	const gchar *url,
	gpointer     user_data
){
	LoginData *login;
	g_autofree gchar *state = NULL;
	g_autofree gchar *code = NULL;
	g_autofree gchar *err = NULL;

	login = user_data;
	state = query_param(url, "state");
	if (!secret_equal(state, login->state))
		return FALSE;
	code = query_param(url, "code");
	err = query_param(url, "error");
	return (code != NULL && *code != '\0') || err != NULL;
}

static void
on_oidc_redirect(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	LoginData *login;
	gchar *url;
	GError *error;

	(void)source;
	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	login = g_task_get_task_data(task);
	error = NULL;
	url = lattice_loopback_wait_finish(login->loopback, result, &error);
	set_pending_uri(self, NULL);
	if (url == NULL)
	{
		login_fail(task, error);
		return;
	}
	if (!matrix_login_oidc_set_redirect_response(login->oidc, url, &error))
	{
		matrix_secure_free_string(url);
		login_fail(task, error);
		return;
	}
	matrix_secure_free_string(url);
	login->flow = MATRIX_AUTH_FLOW(g_object_ref(login->oidc));
	run_flow(task);
}

static void
on_oidc_registered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	LoginData *login;
	g_autofree gchar *url = NULL;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	login = g_task_get_task_data(task);
	error = NULL;
	if (!matrix_login_oidc_register_client_finish(MATRIX_LOGIN_OIDC(source), result, &error))
	{
		login_fail(task, error);
		return;
	}
	/* keep the registration (issuer and client id; nothing secret) for next time */
	if (self->manager != NULL)
	{
		g_autofree gchar *client_id = NULL;
		g_autofree gchar *issuer = NULL;

		if (matrix_login_oidc_get_client_registration(login->oidc, &client_id, &issuer))
			lattice_account_manager_remember_oidc_client_internal(self->manager, issuer, client_id);
	}
	find_expired_device(self, login, NULL);
	url = matrix_login_oidc_build_authorization_url(login->oidc, login->device_id, &error);
	if (url == NULL)
	{
		login_fail(task, error);
		return;
	}
	login->state = query_param(url, "state");
	if (login->state == NULL)
	{
		login_fail(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "no state in the request"));
		return;
	}
	lattice_loopback_wait_async(login->loopback, LATTICE_ACCOUNT_LOGIN_TIMEOUT_S, check_oidc, login,
	                            g_task_get_cancellable(task), on_oidc_redirect, task);
	set_pending_uri(self, url);
	g_signal_emit(self, signals[SIGNAL_OPEN_URI], 0, url);
}

/* the known registrations are in: reuse one, then register (or not) */
static void
on_oidc_clients_known(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeAccount *self = g_task_get_source_object(task);
	MatrixLoginOidc *oidc = g_object_get_data(G_OBJECT(task), "lattice-oidc");
	const gchar *issuer = matrix_login_oidc_get_issuer(oidc);
	const gchar *client_id;

	(void)g_task_propagate_boolean(G_TASK(result), NULL);
	(void)source;
	client_id = lattice_account_manager_get_oidc_client_internal(self->manager, issuer);
	if (client_id != NULL)
		(void)matrix_login_oidc_set_client_registration(oidc, client_id, issuer, NULL);
	matrix_login_oidc_register_client_async(oidc, self->http, g_task_get_cancellable(task), on_oidc_registered, task);
}

static void
on_oidc_discovered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	if (!matrix_login_oidc_discover_finish(MATRIX_LOGIN_OIDC(source), result, &error))
	{
		login_fail(task, error);
		return;
	}
	/* an earlier registration with this issuer is reused (no new client);
	 * the registrations file is read off the main loop first */
	if (self->manager != NULL)
	{
		g_object_set_data_full(G_OBJECT(task), "lattice-oidc", g_object_ref(source), g_object_unref);
		lattice_account_manager_load_oidc_clients_async_internal(self->manager, on_oidc_clients_known, task);
		return;
	}
	matrix_login_oidc_register_client_async(MATRIX_LOGIN_OIDC(source), self->http, g_task_get_cancellable(task),
	                                        on_oidc_registered, task);
}

/**
 * lattice_account_login_oidc_async: (finish-func login_finish)
 * @self: an account made by lattice_account_manager_new_account()
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_login_finish()
 * @user_data: data for @callback
 *
 * Signs in with OAuth 2.0 (OIDC-native, MSC2965 / MSC3861): discovers the
 * provider, registers lattice as a public native client with a loopback
 * redirect URI (127.0.0.1, random port and path), emits
 * #LatticeAccount::open-uri with the authorization address (PKCE S256,
 * random state and nonce), waits for the browser, checks the state in
 * constant time and exchanges the code.
 */
void
lattice_account_login_oidc_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LoginData *login;
	GError *error;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (daemon_login(self, "oidc", NULL, NULL, NULL, cancellable, callback, user_data))
		return;
	task = login_begin(self, cancellable, callback, user_data);
	if (task == NULL)
		return;
	login = g_task_get_task_data(task);
	error = NULL;
	login->loopback = lattice_loopback_new("/oidc", &error);
	if (login->loopback == NULL)
	{
		login_fail(task, error);
		return;
	}
	login->oidc = matrix_login_oidc_new(lattice_loopback_get_redirect_uri(login->loopback), LATTICE_CLIENT_NAME,
	                                    LATTICE_CLIENT_URI);
	matrix_login_oidc_discover_async(login->oidc, self->http, cancellable, on_oidc_discovered, task);
}

/**
 * lattice_account_login_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Completes any sign-in.
 *
 * Returns: %TRUE when signed in
 */
gboolean
lattice_account_login_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── opening read-only (lattice --query) ───────────────────────────────── */

static void
on_offline_session(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	LatticeAccount *self = g_task_get_source_object(task);
	GError *error = NULL;

	if (!matrix_client_restore_session_finish(MATRIX_CLIENT(source), result, &error) ||
	    !matrix_client_load_from_store(self->client, &error))
	{
		release_client(self);
		g_task_return_error(task, error);
		return;
	}
	/* read the index as it is: nothing is purged or added offline */
	matrix_client_set_index_events(self->client, TRUE);
	matrix_client_set_index_encrypted(self->client, cfg_bool(self, "search.index_encrypted"));
	self->bridge = lattice_matrix_bridge_new(self, self->client);
	g_task_return_boolean(task, TRUE);
}

static void
on_offline_key(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	LatticeAccount *self = g_task_get_source_object(task);
	g_autoptr(GBytes) key = NULL;
	GError *error = NULL;

	key = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (key == NULL)
	{
		g_task_return_error(task, error != NULL ? error
		                    : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no stored session"));
		return;
	}
	g_object_set_data_full(G_OBJECT(task), "lattice-secrets", g_object_ref(source), g_object_unref);
	open_store_async(self, key, g_task_get_cancellable(task), on_offline_store_opened, g_object_ref(task));
}

/* the store opened (off the main loop): the session comes back from it */
static void
on_offline_store_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	LatticeAccount *self = LATTICE_ACCOUNT(source);
	GError *error = NULL;

	if (!open_store_finish(self, result, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	self->client = matrix_client_new(self->http, g_object_get_data(G_OBJECT(task), "lattice-secrets"), self->store);
	matrix_client_restore_session_async(self->client, self->user_id, g_task_get_cancellable(task), on_offline_session,
	                                    g_object_ref(task));
}

/*
 * lattice_account_open_offline_async_internal:
 *
 * Opens the account's store read-only for `lattice --query`: the store
 * key from the secret store, the session and the rooms from the store,
 * and the room lists (the bridge).  Nothing goes over the network: no
 * sync, no profile, no crypto, no requests; the account stays signed out.
 */
void
lattice_account_open_offline_async_internal(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	MatrixSecretStore *secrets;
	GError *error = NULL;

	task = g_task_new(self, cancellable, callback, user_data);
	secrets = self->manager != NULL ? lattice_account_manager_get_secret_store_internal(self->manager) : NULL;
	if (secrets == NULL || self->client != NULL || self->user_id == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED, "the secret store is locked");
		return;
	}
	if (!ensure_http(self, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	matrix_secret_store_lookup_async(secrets, self->user_id, LATTICE_SECRET_STORE_KEY, cancellable, on_offline_key,
	                                 g_object_ref(task));
}

gboolean
lattice_account_open_offline_finish_internal(
	LatticeAccount *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── restoring ───────────────────────────────────────────────────────── */

/* @signed_out: there is no session, so there are no rooms either.  A key
 * or a store that could not be read says nothing about the rooms. */
static void
restore_fail(
	GTask    *task,
	gboolean  signed_out,
	GError   *error
){
	LatticeAccount *self;

	self = g_task_get_source_object(task);
	self->busy = FALSE;
	release_client(self);
	self->rooms_known = signed_out;
	set_sync_state(self, LATTICE_SYNC_STATE_SIGNED_OUT);
	set_error(self, "Signed out: sign in again");
	if (signed_out)
		rooms_are_known(self);
	g_task_return_error(task, error);
	g_object_unref(task);
}

static void
on_session_restored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	if (!matrix_client_restore_session_finish(MATRIX_CLIENT(source), result, &error))
	{
		restore_fail(task, TRUE, error);
		return;
	}
	self->busy = FALSE;
	adopt_client(self);
	matrix_secret_store_lookup_async(g_object_get_data(G_OBJECT(task), "lattice-secrets"), self->user_id,
	                                 LATTICE_SECRET_HOMESERVER, NULL, on_homeserver_known, g_object_ref(self));
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
on_restore_key(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	g_autoptr(GBytes) key = NULL;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	key = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (key == NULL)
	{
		restore_fail(task, error == NULL, error != NULL ? error
		             : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no stored session"));
		return;
	}
	g_object_set_data_full(G_OBJECT(task), "lattice-secrets", g_object_ref(source), g_object_unref);
	open_store_async(self, key, g_task_get_cancellable(task), on_restore_store_opened, task);
}

/* the store opened (off the main loop): the session comes back from it */
static void
on_restore_store_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeAccount *self = LATTICE_ACCOUNT(source);
	GError *error = NULL;

	if (!open_store_finish(self, result, &error))
	{
		restore_fail(task, FALSE, error);
		return;
	}
	self->client = matrix_client_new(self->http, g_object_get_data(G_OBJECT(task), "lattice-secrets"), self->store);
	matrix_client_restore_session_async(self->client, self->user_id, g_task_get_cancellable(task),
	                                    on_session_restored, task);
}

/**
 * lattice_account_restore_async:
 * @self: a stored account (from the account list)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_restore_finish()
 * @user_data: data for @callback
 *
 * Signs in from the secret store: the store key opens the account's
 * store, matrix-glib restores the session, rooms come back from the
 * store and sync resumes.  Without a stored session the account stays
 * listed, signed out, with #LatticeAccount:error set.
 */
void
lattice_account_restore_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixSecretStore *secrets;
	GError *error;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_restore_async);
	error = NULL;
	if (self->signed_in || self->busy || self->user_id == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "nothing to restore");
		g_object_unref(task);
		return;
	}
	secrets = (self->manager != NULL) ? lattice_account_manager_get_secret_store_internal(self->manager) : NULL;
	if (secrets == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED, "the secret store is locked");
		g_object_unref(task);
		return;
	}
	if (!ensure_http(self, &error))
	{
		set_error(self, error->message);
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	self->busy = TRUE;
	set_sync_state(self, LATTICE_SYNC_STATE_CONNECTING);
	matrix_secret_store_lookup_async(secrets, self->user_id, LATTICE_SECRET_STORE_KEY, cancellable,
	                                 on_restore_key, task);
}

/**
 * lattice_account_restore_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the session was restored
 */
gboolean
lattice_account_restore_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── signing out ─────────────────────────────────────────────────────── */

typedef struct
{
	gboolean  delete_local;
	guint     pending;
	GError   *server_error;
	gchar   **rooms;          /* the account's, while it still knew them */
} LogoutData;

static void
logout_data_free(
	gpointer data
){
	LogoutData *logout;

	logout = data;
	g_clear_error(&logout->server_error);
	g_strfreev(logout->rooms);
	g_free(logout);
}

/* The ids of the rooms the account is in, as far as it knows them. */
static gchar **
dup_room_ids(
	LatticeAccount *self
){
	g_autoptr(GListModel) rooms = lattice_room_list_model_list_rooms(lattice_account_get_rooms(self));
	g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
	guint i;

	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(rooms, i);

		g_strv_builder_add(ids, lattice_room_list_item_get_room_id(room));
	}
	return g_strv_builder_end(ids);
}

/* A client of the daemon: it signed the account out and deleted what was
 * here.  The daemon cleaned the drafts file; this is for what this client
 * has in memory and would write again. */
static void
on_remote_logout(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeAccount *self = g_task_get_source_object(G_TASK(object));
	gchar **rooms = user_data;

	(void)pspec;
	if (!g_task_had_error(G_TASK(object)) && self->manager != NULL)
		lattice_account_manager_forget_drafts_internal(self->manager, self, (const gchar * const *)rooms);
}

static void
free_room_ids(
	gpointer  data,
	GClosure *closure
){
	(void)closure;
	g_strfreev(data);
}

/* Recursively deletes @dir (our own account directory only). */
static void
delete_tree(
	const gchar *dir
){
	g_autoptr(GDir) handle = NULL;
	const gchar *name;

	handle = g_dir_open(dir, 0, NULL);
	if (handle == NULL)
		return;
	while ((name = g_dir_read_name(handle)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(dir, name, NULL);

		if (g_file_test(path, G_FILE_TEST_IS_DIR) && !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
			delete_tree(path);
		else
			g_unlink(path);
	}
	/* Windows removes no folder that is still being read */
	g_clear_pointer(&handle, g_dir_close);
	g_rmdir(dir);
}

static void
delete_local_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	gchar **dirs = data;
	guint i;

	(void)source;
	(void)cancellable;
	for (i = 0; dirs[i] != NULL; i++)
	{
		delete_tree(dirs[i]);
#ifdef G_OS_WIN32
		/* a file somebody has open stays there, and the store closes its
		 * own on a thread of its own: again until it has */
		{
			guint tries;

			for (tries = 0; tries < 100 && g_file_test(dirs[i], G_FILE_TEST_EXISTS); tries++)
			{
				g_usleep(50 * 1000);
				delete_tree(dirs[i]);
			}
			if (g_file_test(dirs[i], G_FILE_TEST_EXISTS))
				g_warning("some files of the account that signed out are in use and were not deleted");
		}
#endif
	}
	g_task_return_boolean(task, TRUE);
}

/* the account's files are gone: signed out */
static void
on_local_deleted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = G_TASK(user_data);
	LatticeAccount *self = LATTICE_ACCOUNT(source);

	(void)result;
	if (self->manager != NULL)
		lattice_account_manager_account_signed_out_internal(self->manager, self);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
logout_done(
	GTask *task
){
	LatticeAccount *self;
	LogoutData *logout;

	self = g_task_get_source_object(task);
	logout = g_task_get_task_data(task);
	if (--logout->pending > 0)
		return;

	/* local state goes after the secrets, deleted on lattice's I/O thread */
	if (logout->delete_local && self->manager != NULL && self->user_id != NULL)
	{
		g_autoptr(GTask) wipe = g_task_new(self, NULL, on_local_deleted, task);
		gchar **dirs = g_new0(gchar *, 3);
		g_autofree gchar *hash = lattice_account_hash_user_id(self->user_id);

		/* before the files: the same thread, in order */
		lattice_account_manager_forget_drafts_internal(self->manager, self,
		                                               (const gchar * const *)logout->rooms);
		dirs[0] = lattice_account_manager_account_dir_internal(self->manager, self->user_id);
		dirs[1] = g_build_filename(g_get_user_cache_dir(), "lattice", "media", hash, NULL);
		g_task_set_task_data(wipe, dirs, (GDestroyNotify)g_strfreev);
		lattice_io_run_in_thread(wipe, delete_local_thread);
		return;
	}
	if (self->manager != NULL)
		lattice_account_manager_account_signed_out_internal(self->manager, self);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
on_secret_cleared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!matrix_secret_store_clear_finish(MATRIX_SECRET_STORE(source), result, &error))
		g_warning("could not clear a stored secret: %s", error->message);
	logout_done(G_TASK(user_data));
}

/* Wipes the session (and with @delete_local the keys) from the store. */
static void
clear_secrets(
	GTask *task
){
	LatticeAccount *self;
	LogoutData *logout;
	MatrixSecretStore *secrets;
	static const gchar * const local_names[] = { LATTICE_SECRET_STORE_KEY, LATTICE_SECRET_HOMESERVER,
	                                             MATRIX_CLIENT_MEDIA_CACHE_SECRET };
	static const gchar * const e2ee_names[] = LATTICE_E2EE_SECRET_NAMES;
	guint i;

	self = g_task_get_source_object(task);
	logout = g_task_get_task_data(task);
	secrets = (self->manager != NULL) ? lattice_account_manager_get_secret_store_internal(self->manager) : NULL;
	logout->pending = 1;
	if (secrets != NULL && self->user_id != NULL)
	{
		logout->pending++;
		matrix_secret_store_clear_async(secrets, self->user_id, MATRIX_CLIENT_SESSION_SECRET, NULL,
		                                on_secret_cleared, task);
		for (i = 0; logout->delete_local && i < G_N_ELEMENTS(local_names); i++)
		{
			logout->pending++;
			matrix_secret_store_clear_async(secrets, self->user_id, local_names[i], NULL, on_secret_cleared, task);
		}
		/* the device's crypto identity goes with its store */
		for (i = 0; logout->delete_local && i < G_N_ELEMENTS(e2ee_names); i++)
		{
			logout->pending++;
			matrix_secret_store_clear_async(secrets, self->user_id, e2ee_names[i], NULL, on_secret_cleared, task);
		}
	}
	if (logout->delete_local)
		logout->rooms = dup_room_ids(self);
	release_client(self);
	self->signed_in = FALSE;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SIGNED_IN]);
	set_sync_state(self, LATTICE_SYNC_STATE_SIGNED_OUT);
	logout_done(task);
}

static void
on_server_logout(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LogoutData *logout;
	g_autoptr(GError) error = NULL;

	task = G_TASK(user_data);
	logout = g_task_get_task_data(task);
	if (!matrix_client_logout_finish(MATRIX_CLIENT(source), result, &error))
	{
		/* signed out here anyway; the server keeps the device until it
		 * is removed from another session */
		g_debug("server logout failed: %s", error->message);
	}
	(void)logout;
	clear_secrets(task);
}

/**
 * lattice_account_logout_async:
 * @self: a #LatticeAccount
 * @delete_local_data: also delete the account's store, media cache and
 *   their keys (otherwise a later sign-in reuses them), and the drafts of
 *   its rooms but for those another listed account is in
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_logout_finish()
 * @user_data: data for @callback
 *
 * Signs out: stops sync, logs the device out on the server, wipes the
 * tokens from the secret store and removes the account from the list.
 * When the server cannot be reached the local sign-out still happens.
 */
void
lattice_account_logout_async(
	LatticeAccount      *self,
	gboolean             delete_local_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LogoutData *logout;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_logout_async);
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		json_object_set_boolean_member(params, "delete_local", delete_local_data);
		if (delete_local_data)
			g_signal_connect_data(task, "notify::completed", G_CALLBACK(on_remote_logout), dup_room_ids(self),
			                      free_room_ids, 0);
		lattice_remote_account_run(self->remote, "account.logout", params, task);
		return;
	}
	logout = g_new0(LogoutData, 1);
	logout->delete_local = delete_local_data;
	g_task_set_task_data(task, logout, logout_data_free);
	if (self->client != NULL && self->signed_in)
	{
		matrix_client_logout_async(self->client, cancellable, on_server_logout, task);
		return;
	}
	clear_secrets(task);
}

/**
 * lattice_account_logout_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE once signed out locally
 */
gboolean
lattice_account_logout_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
on_rooms_restored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeAccount) self = user_data;
	g_autoptr(GError) error = NULL;

	/* a store that could not be read: the next start of the loop tries it
	 * again, and until then the list is not known to be whole */
	if (!matrix_client_load_from_store_finish(MATRIX_CLIENT(source), result, &error))
	{
		g_debug("the rooms were not restored: %s", error->message);
		return;
	}
	/* signed out (or in again) meanwhile */
	if ((gpointer)source != (gpointer)self->client || self->rooms_known)
		return;
	/* with the rooms came what the last run did not send */
	if (self->bridge != NULL)
		lattice_matrix_bridge_update_held_internal(self->bridge);
	lattice_security_center_data_restored_internal(self->security);
	self->rooms_known = TRUE;
	rooms_are_known(self);
}

/**
 * lattice_account_start_sync:
 * @self: a signed-in #LatticeAccount
 *
 * Starts (or resumes) the sync loop.  While the encryption still starts,
 * the loop starts right after it.
 */
void
lattice_account_start_sync(
	LatticeAccount *self
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	/* the daemon syncs as long as it runs, whatever a client does */
	if (self->remote != NULL)
		return;
	if (self->client == NULL || !self->signed_in || self->proxy_broken)
		return;
	self->sync_stopped = FALSE;
	if (crypto_is_starting(self))
		return;
	if (self->network_id == 0)
		self->network_id = g_signal_connect(g_network_monitor_get_default(), "network-changed",
		                                    G_CALLBACK(on_network_changed), self);
	/* until the first answer, unless it runs already */
	if (matrix_client_get_sync_state(self->client) == MATRIX_SYNC_STATE_STOPPED ||
	    matrix_client_get_sync_state(self->client) == MATRIX_SYNC_STATE_ERROR)
		self->catching_up = TRUE;
	matrix_client_start_sync(self->client);
	/* that restores the rooms, on the store's thread: this joins it */
	if (!self->rooms_known)
		matrix_client_load_from_store_async(self->client, NULL, on_rooms_restored, g_object_ref(self));
}

/**
 * lattice_account_stop_sync:
 * @self: a #LatticeAccount
 *
 * Stops the sync loop (the account stays signed in, shown as offline).
 */
void
lattice_account_stop_sync(
	LatticeAccount *self
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->data != NULL)
		lattice_account_data_flush(self->data);
	if (self->remote != NULL)
		return;
	/* on purpose: no automatic restart */
	self->sync_stopped = TRUE;
	g_clear_handle_id(&self->resync_id, g_source_remove);
	/* what the bridge still holds back (a scheduled message's list,
	 * written 200 ms after a change) goes out now: the account may live
	 * on after this, but quitting does not wait for it (before 0.46.18 a
	 * message scheduled just before quitting could be lost) */
	if (self->bridge != NULL)
		lattice_matrix_bridge_flush_internal(self->bridge);
	if (self->client == NULL)
		return;
	matrix_client_stop_sync(self->client);
	if (self->signed_in)
		set_sync_state(self, LATTICE_SYNC_STATE_OFFLINE);
}

/* ── identity getters ────────────────────────────────────────────────── */

/**
 * lattice_account_get_security:
 * @self: a #LatticeAccount
 *
 * The account's end-to-end encryption: status, recovery, key backup,
 * sessions and verification.  It exists for the account's lifetime and
 * reports %LATTICE_CRYPTO_STATE_UNAVAILABLE while signed out.
 *
 * Returns: (transfer none): the security center
 */
LatticeSecurityCenter *
lattice_account_get_security(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return self->security;
}

/**
 * lattice_account_get_user_id:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer none) (nullable): the user id
 */
const gchar *
lattice_account_get_user_id(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return self->user_id;
}

/**
 * lattice_account_get_homeserver:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer none): the homeserver base URL
 */
const gchar *
lattice_account_get_homeserver(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return self->homeserver;
}

/**
 * lattice_account_get_display_name:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer none) (nullable): the display name, else the user id
 */
const gchar *
lattice_account_get_display_name(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return (self->display_name != NULL && *self->display_name != '\0') ? self->display_name : self->user_id;
}

/**
 * lattice_account_get_avatar_mxc:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer none) (nullable): the avatar's `mxc://` URI
 */
const gchar *
lattice_account_get_avatar_mxc(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return self->avatar_mxc;
}

/**
 * lattice_account_get_label:
 * @self: a #LatticeAccount
 *
 * What a status line says about the account: "Alice (@alice:example.org)".
 *
 * Returns: (transfer full): the label
 */
gchar *
lattice_account_get_label(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->user_id == NULL)
		return g_strdup(self->homeserver);
	if (self->display_name != NULL && *self->display_name != '\0' &&
	    g_strcmp0(self->display_name, self->user_id) != 0)
		return g_strdup_printf("%s (%s)", self->display_name, self->user_id);
	return g_strdup(self->user_id);
}

/**
 * lattice_account_get_sync_state:
 * @self: a #LatticeAccount
 *
 * Returns: the connection state
 */
LatticeSyncState
lattice_account_get_sync_state(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), LATTICE_SYNC_STATE_SIGNED_OUT);
	return self->sync_state;
}

/**
 * lattice_account_get_sync_loading:
 * @self: a #LatticeAccount
 *
 * Returns: whether the first sync of the session is still loading rooms
 */
gboolean
lattice_account_get_sync_loading(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	return self->sync_loading;
}

/**
 * lattice_account_get_sync_rooms_loaded:
 * @self: a #LatticeAccount
 *
 * Returns: rooms loaded so far by the first sync
 */
guint
lattice_account_get_sync_rooms_loaded(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), 0);
	return self->sync_rooms_loaded;
}

/**
 * lattice_account_get_sync_rooms_total:
 * @self: a #LatticeAccount
 *
 * Returns: rooms the first sync loads, or 0 while the server has not
 *   said
 */
guint
lattice_account_get_sync_rooms_total(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), 0);
	return self->sync_rooms_total;
}

/**
 * lattice_account_get_sync_fraction:
 * @self: a #LatticeAccount
 *
 * How far the first sync is, for a progress bar.
 *
 * Returns: 0.0 to 1.0 while the first sync loads (0.0 while the total is
 *   unknown), or -1.0 when nothing loads
 */
gdouble
lattice_account_get_sync_fraction(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), -1.0);
	if (!self->sync_loading)
		return -1.0;
	if (self->sync_rooms_total == 0)
		return 0.0;
	return (gdouble)MIN(self->sync_rooms_loaded, self->sync_rooms_total) / (gdouble)self->sync_rooms_total;
}

/**
 * lattice_account_get_sync_status:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer none) (nullable): one line for a status bar while
 *   the first sync loads ("Syncing 120 of 400 rooms"), or %NULL
 */
const gchar *
lattice_account_get_sync_status(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return self->sync_status;
}

/**
 * lattice_account_get_error:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer none) (nullable): the last problem, or %NULL
 */
const gchar *
lattice_account_get_error(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return self->error;
}

/**
 * lattice_account_get_signed_in:
 * @self: a #LatticeAccount
 *
 * Returns: whether the account holds a valid session
 */
gboolean
lattice_account_get_signed_in(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	return self->signed_in;
}

/**
 * lattice_account_get_pending_uri:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer none) (nullable): the address a browser sign-in
 *   waits on, or %NULL
 */
const gchar *
lattice_account_get_pending_uri(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return self->pending_uri;
}

/**
 * lattice_account_get_sync_api:
 * @self: a #LatticeAccount
 *
 * The sync API the account uses now, chosen from matrix.sync_mode: with
 * `auto`, simplified sliding sync when the server advertises it.
 *
 * Returns: (nullable): "sliding", "v2", or %NULL while signed out
 */
const gchar *
lattice_account_get_sync_api(
	LatticeAccount *self
){
	MatrixSyncProvider *provider;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return self->remote_sync_api;
	if (self->client == NULL)
		return NULL;
	provider = matrix_client_get_sync_provider(self->client);
	if (MATRIX_IS_SLIDING_SYNC(provider))
		return "sliding";
	if (MATRIX_IS_SYNC_V2(provider))
		return "v2";
	return NULL;
}

/**
 * lattice_account_get_notification_settings:
 * @self: a #LatticeAccount
 *
 * The account's notification settings: switches, keywords and room
 * levels, kept as push rules on the homeserver.
 *
 * Returns: (transfer none) (nullable): the settings, or %NULL while
 *   signed out
 */
LatticeNotificationSettings *
lattice_account_get_notification_settings(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return self->notification_settings;
}

/* ── rooms ───────────────────────────────────────────────────────────── */

/**
 * lattice_account_get_rooms:
 * @self: a #LatticeAccount
 *
 * The account's room list; empty while signed out.  It is a different
 * object after #LatticeAccount::rooms-changed.
 *
 * Returns: (transfer none): the room list
 */
LatticeRoomListModel *
lattice_account_get_rooms(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return lattice_remote_account_get_rooms(self->remote);
	return (self->bridge != NULL) ? lattice_matrix_bridge_get_rooms(self->bridge) : self->empty_rooms;
}

/* The account's sync bridge, or NULL while signed out (thread API). */
LatticeMatrixBridge *
lattice_account_get_bridge_internal(
	LatticeAccount *self
){
	return self->bridge;
}

LatticeTimelineModel *
lattice_account_peek_timeline_internal(
	LatticeAccount *self,
	const gchar    *room_id
){
	if (self->remote != NULL)
		return lattice_remote_account_peek_timeline(self->remote, room_id);
	return (self->bridge != NULL) ? lattice_matrix_bridge_peek_timeline(self->bridge, room_id) : NULL;
}

/**
 * lattice_account_get_timeline:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): the room's timeline
 */
LatticeTimelineModel *
lattice_account_get_timeline(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return lattice_remote_account_get_timeline(self->remote, room_id, NULL);
	return (self->bridge != NULL) ? lattice_matrix_bridge_get_timeline(self->bridge, room_id) : NULL;
}

/**
 * lattice_account_get_members:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): a #GListModel of #LatticeMember
 */
GListModel *
lattice_account_get_members(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return lattice_remote_account_get_members(self->remote, room_id);
	return (self->bridge != NULL) ? lattice_matrix_bridge_get_members(self->bridge, room_id) : NULL;
}

/**
 * lattice_account_get_call:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * The room's #LatticeCall (see lattice_app_get_call()).
 *
 * Returns: (transfer none) (nullable): the call, or %NULL
 */
LatticeCall *
lattice_account_get_call(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return lattice_remote_account_get_call(self->remote, room_id);
	return (self->bridge != NULL) ? lattice_matrix_bridge_get_call(self->bridge, room_id) : NULL;
}

/**
 * lattice_account_get_live_locations:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * The room's running live-location shares (MSC3489), kept up to date:
 * who, until when, the last position.  Stop the own one with
 * lattice_chat_controller_stop_live_location().
 *
 * Returns: (transfer none) (nullable): a #GListModel of
 *   #LatticeLiveLocation
 */
GListModel *
lattice_account_get_live_locations(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return lattice_remote_account_get_live(self->remote, room_id);
	return (self->bridge != NULL) ? lattice_matrix_bridge_get_live_locations(self->bridge, room_id) : NULL;
}

/**
 * lattice_account_get_room:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): the room, for settings and
 *   moderation
 */
LatticeRoom *
lattice_account_get_room(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return lattice_remote_account_get_room(self->remote, room_id);
	return (self->bridge != NULL) ? lattice_matrix_bridge_get_room(self->bridge, room_id) : NULL;
}

/**
 * lattice_account_get_typing_label:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * Returns: (transfer full) (nullable): "Alice is typing…", or %NULL
 */
gchar *
lattice_account_get_typing_label(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return lattice_remote_account_get_typing_label(self->remote, room_id);
	return (self->bridge != NULL) ? lattice_matrix_bridge_get_typing_label(self->bridge, room_id) : NULL;
}

/**
 * lattice_account_attach_controller:
 * @self: a #LatticeAccount
 * @controller: the controller of one of the account's rooms
 *
 * Makes the account send what @controller emits.
 */
void
lattice_account_attach_controller(
	LatticeAccount        *self,
	LatticeChatController *controller
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
		lattice_remote_account_attach_controller(self->remote, controller);
	if (self->bridge != NULL)
		lattice_matrix_bridge_attach_controller(self->bridge, controller);
	lattice_account_emotes_attach_internal(self, controller);
}

/**
 * lattice_account_open_room:
 * @self: a #LatticeAccount
 * @room_id: (nullable): the room a frontend now shows, or %NULL when it
 *   shows none
 *
 * Runs the `room_opened` plugin hook and marks the room read.  A client of
 * the daemon tells it so as well: the daemon notifies of a message unless
 * its room is on somebody's screen.  %NULL only takes that back.
 */
void
lattice_account_open_room(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params;

		lattice_daemon_client_set_focus_internal(lattice_account_manager_get_daemon_client_internal(self->manager),
		                                         self, room_id);
		if (room_id == NULL)
			return;
		params = json_object_new();
		lattice_ipc_set_string(params, "room", room_id);
		lattice_remote_account_tell(self->remote, "room.shown", params);
		return;
	}
	if (self->bridge != NULL && room_id != NULL)
		lattice_matrix_bridge_open_room(self->bridge, room_id);
}

/**
 * lattice_account_mark_read:
 * @self: a #LatticeAccount
 * @room_id: a room on screen
 *
 * Moves the read marker and receipt to the newest message (a private
 * receipt when `security.send_read_receipts` is off).
 */
void
lattice_account_mark_read(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "room", room_id);
		lattice_remote_account_tell(self->remote, "room.mark_read", params);
		return;
	}
	if (self->bridge != NULL)
		lattice_matrix_bridge_mark_read(self->bridge, room_id);
}

/**
 * lattice_account_set_room_tag:
 * @self: a #LatticeAccount
 * @room_id: a room
 * @tag: a tag (`m.favourite`, `m.lowpriority`, `u.*`)
 * @add: %TRUE to add it, %FALSE to remove it
 *
 * Changes one of the room's tags (its group in the list) on the server.
 * matrix-glib applies an accepted change at once; a refusal comes back
 * as #LatticeAccount::action-failed.
 */
void
lattice_account_set_room_tag(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *tag,
	gboolean        add
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "room", room_id);
		lattice_ipc_set_string(params, "tag", tag);
		json_object_set_boolean_member(params, "add", add);
		lattice_remote_account_tell(self->remote, "room.tag", params);
		return;
	}
	if (self->bridge != NULL)
		lattice_matrix_bridge_set_room_tag(self->bridge, room_id, tag, add);
}

/**
 * lattice_account_set_room_group_order:
 * @self: a #LatticeAccount
 * @order: (array zero-terminated=1): the order of the room list's groups
 *
 * Stores the order of the groups with the account (account data
 * `org.lattice.room_groups`), so every device of it draws the same list.
 * A refusal comes back as #LatticeAccount::action-failed.
 */
void
lattice_account_set_room_group_order(
	LatticeAccount      *self,
	const gchar * const *order
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_strv(params, "order", order);
		/* shown at once, as without a daemon */
		lattice_room_list_model_set_group_order(lattice_remote_account_get_rooms(self->remote), order);
		lattice_remote_account_tell(self->remote, "rooms.groups", params);
		return;
	}
	if (self->bridge != NULL)
		lattice_matrix_bridge_set_group_order(self->bridge, order);
}

/**
 * lattice_account_set_room_groups_collapsed:
 * @self: a #LatticeAccount
 * @collapsed: (array zero-terminated=1): the groups to show collapsed
 *
 * Stores which of the room list's groups are collapsed with the account
 * (with their order, account data `org.lattice.room_groups`).  A refusal
 * comes back as #LatticeAccount::action-failed.
 */
void
lattice_account_set_room_groups_collapsed(
	LatticeAccount      *self,
	const gchar * const *collapsed
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_strv(params, "collapsed", collapsed);
		lattice_room_list_model_set_collapsed_groups(lattice_remote_account_get_rooms(self->remote), collapsed);
		lattice_remote_account_tell(self->remote, "rooms.groups", params);
		return;
	}
	if (self->bridge != NULL)
		lattice_matrix_bridge_set_collapsed_groups(self->bridge, collapsed);
}

/**
 * lattice_account_set_typing:
 * @self: a #LatticeAccount
 * @room_id: a room
 * @typing: whether the user is typing (call on every edit; %FALSE when
 *   the message was sent or the composer emptied)
 *
 * Debounced typing notifications, honouring `security.send_typing`.
 */
void
lattice_account_set_typing(
	LatticeAccount *self,
	const gchar    *room_id,
	gboolean        typing
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "room", room_id);
		json_object_set_boolean_member(params, "typing", typing);
		lattice_remote_account_tell(self->remote, "room.typing", params);
		return;
	}
	if (self->bridge != NULL)
		lattice_matrix_bridge_set_typing(self->bridge, room_id, typing);
}

/**
 * lattice_account_set_status_message:
 * @self: a #LatticeAccount
 * @status: (nullable): the status ("at lunch"); %NULL or "" clears it
 * @error: return location for a #GError
 *
 * Sets the status shared with presence (`/status`).  Refused with
 * %LATTICE_ERROR_DENIED while `security.send_presence` is off.
 *
 * Returns: %TRUE if it is being set
 */
gboolean
lattice_account_set_status_message(
	LatticeAccount *self,
	const gchar    *status,
	GError        **error
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (self->remote != NULL && !cfg_bool(self, "security.send_presence"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "turn on security.send_presence to share a status");
		return FALSE;
	}
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "status", status);
		lattice_remote_account_tell(self->remote, "account.set_status", params);
		g_free(self->remote_status);
		self->remote_status = (status != NULL && *status != '\0') ? g_strdup(status) : NULL;
		return TRUE;
	}
	if (self->bridge == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return FALSE;
	}
	return lattice_matrix_bridge_set_status(self->bridge, status, error);
}

/**
 * lattice_account_get_status_message:
 * @self: a #LatticeAccount
 *
 * Returns: (nullable): the status set from this lattice, or %NULL
 */
const gchar *
lattice_account_get_status_message(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return self->remote_status;
	return self->bridge != NULL ? lattice_matrix_bridge_get_status(self->bridge) : NULL;
}

/**
 * lattice_account_set_user_active:
 * @self: a #LatticeAccount
 * @active: whether the user is at lattice
 *
 * With `security.send_presence` on, the account shows online while
 * @active and away (unavailable) while not; otherwise nothing is sent.
 * When the user comes back and the connection may be dead by now, the
 * server is asked for news at once.
 */
void
lattice_account_set_user_active(
	LatticeAccount *self,
	gboolean        active
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		lattice_daemon_client_set_active_internal(lattice_account_manager_get_daemon_client_internal(self->manager),
		                                          active);
		return;
	}
	if (self->bridge != NULL)
		lattice_matrix_bridge_set_user_active(self->bridge, active);
	if (!active)
	{
		if (self->away_at == 0)
		{
			self->away_at = g_get_monotonic_time();
			self->away_suspended = lattice_suspended_us_internal();
			retime_route(self);
		}
	}
	else if (self->away_at != 0)
	{
		gboolean waiting = self->sync_state == LATTICE_SYNC_STATE_OFFLINE ||
		                   self->sync_state == LATTICE_SYNC_STATE_CONNECTING;
		gboolean stale = lattice_suspended_us_internal() - self->away_suspended >= SLEPT_US;

#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
		stale = stale || g_get_monotonic_time() - self->away_at >= FROZEN_US;
#endif
		self->away_at = 0;
		retime_route(self);
		if (waiting || stale)
			reconnect(self);
	}
}

/**
 * lattice_account_set_stays_connected:
 * @self: a #LatticeAccount
 * @stays: whether the program goes on while the user is away
 *
 * Android stops a program that is not on the screen unless it says that it
 * goes on.  With @stays the account looks for another network then, too,
 * and connects over it at once.  Other systems tell when the network
 * changes: nothing differs there.
 */
void
lattice_account_set_stays_connected(
	LatticeAccount *self,
	gboolean        stays
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	stays = stays != FALSE;
	if (self->stays == stays || self->remote != NULL)
		return;
	self->stays = stays;
	if (self->away_at != 0)
		retime_route(self);
}

/**
 * lattice_account_check_connection:
 * @self: a #LatticeAccount
 *
 * Asks the server for news at once, on a new connection.  For a system that
 * wakes the program now and then while the device sleeps: the connection
 * may be dead, and no timer ran meanwhile that would have told.
 */
void
lattice_account_check_connection(
	LatticeAccount *self
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote == NULL)
		reconnect(self);
}

/* The one with @id, or NULL. */
static LatticeScheduledMessage *
find_scheduled(
	LatticeAccount  *self,
	const gchar     *id,
	GError         **error
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->remote_scheduled)); i++)
	{
		LatticeScheduledMessage *message = g_list_model_get_item(G_LIST_MODEL(self->remote_scheduled), i);

		if (g_strcmp0(lattice_scheduled_message_get_id(message), id) == 0)
			return message;
		g_object_unref(message);
	}
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such message waits to be sent");
	return NULL;
}

/**
 * lattice_account_get_scheduled_messages:
 * @self: a #LatticeAccount
 *
 * Returns: (transfer none) (nullable): the account's messages waiting to
 *   be sent later (#LatticeScheduledMessage, earliest first), or %NULL
 *   when not signed in
 */
GListModel *
lattice_account_get_scheduled_messages(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
		return G_LIST_MODEL(self->remote_scheduled);
	return self->bridge != NULL ? lattice_matrix_bridge_get_scheduled(self->bridge) : NULL;
}

/**
 * lattice_account_send_scheduled_now:
 * @self: a #LatticeAccount
 * @id: a scheduled message's id
 * @error: return location for a #GError
 *
 * Returns: %TRUE if it was sent (or the server was asked to send it)
 */
gboolean
lattice_account_send_scheduled_now(
	LatticeAccount *self,
	const gchar    *id,
	GError        **error
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (self->remote != NULL)
	{
		g_autoptr(LatticeScheduledMessage) message = find_scheduled(self, id, error);
		JsonObject *params;

		if (message == NULL)
			return FALSE;
		params = json_object_new();
		lattice_ipc_set_string(params, "id", id);
		lattice_remote_account_tell(self->remote, "scheduled.send_now", params);
		return TRUE;
	}
	if (self->bridge == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return FALSE;
	}
	return lattice_matrix_bridge_send_scheduled_now(self->bridge, id, error);
}

/**
 * lattice_account_cancel_scheduled:
 * @self: a #LatticeAccount
 * @id: a scheduled message's id
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the cancelled message's text, or
 *   %NULL on error
 */
gchar *
lattice_account_cancel_scheduled(
	LatticeAccount *self,
	const gchar    *id,
	GError        **error
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (self->remote != NULL)
	{
		g_autoptr(LatticeScheduledMessage) message = find_scheduled(self, id, error);
		JsonObject *params;

		if (message == NULL)
			return NULL;
		params = json_object_new();
		lattice_ipc_set_string(params, "id", id);
		lattice_remote_account_tell(self->remote, "scheduled.cancel", params);
		return g_strdup(lattice_scheduled_message_get_body(message));
	}
	if (self->bridge == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return NULL;
	}
	return lattice_matrix_bridge_cancel_scheduled(self->bridge, id, error);
}

/* ── messages of an earlier run ──────────────────────────────────────── */

void
lattice_account_set_held_internal(
	LatticeAccount *self,
	GPtrArray      *rooms
){
	lattice_held_rooms_update_internal(self->held, rooms);
}

/**
 * lattice_account_get_held_rooms:
 * @self: a #LatticeAccount
 *
 * The rooms with messages an earlier run did not send
 * (#LatticeHeldRoom).  Such messages are never sent by themselves: ask
 * the user, then lattice_account_send_held() or
 * lattice_account_discard_held() (one message:
 * lattice_chat_controller_retry(), lattice_chat_controller_discard()).
 * The list is the same object as long as the account lives, empty while
 * nothing waits; its #GListModel::items-changed says when to look again
 * (the rooms are known a moment after the start, and a count that changed
 * is another #LatticeHeldRoom).
 *
 * Returns: (transfer none): the rooms
 */
GListModel *
lattice_account_get_held_rooms(
	LatticeAccount *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	return G_LIST_MODEL(self->held);
}

/* Whether @room_id (or any room, for NULL) has held messages. */
static gboolean
has_held(
	LatticeAccount  *self,
	const gchar     *room_id,
	GError         **error
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->held)); i++)
	{
		g_autoptr(LatticeHeldRoom) room = g_list_model_get_item(G_LIST_MODEL(self->held), i);

		if (room_id == NULL || g_strcmp0(lattice_held_room_get_room_id(room), room_id) == 0)
			return TRUE;
	}
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no message waits to be sent");
	return FALSE;
}

static gboolean
act_on_held(
	LatticeAccount  *self,
	const gchar     *room_id,
	gboolean         send,
	GError         **error
){
	if (self->remote != NULL)
	{
		JsonObject *params;

		if (!has_held(self, room_id, error))
			return FALSE;
		params = json_object_new();
		lattice_ipc_set_string(params, "room", room_id);
		lattice_remote_account_tell(self->remote, send ? "held.send" : "held.discard", params);
		return TRUE;
	}
	if (self->bridge == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return FALSE;
	}
	return send ? lattice_matrix_bridge_send_held(self->bridge, room_id, error)
	            : lattice_matrix_bridge_discard_held(self->bridge, room_id, error);
}

/**
 * lattice_account_send_held:
 * @self: a #LatticeAccount
 * @room_id: (nullable): a room, or %NULL for every room
 * @error: return location for a #GError
 *
 * Sends the messages an earlier run did not send, in the order they were
 * written.  In a room with sessions the user has not verified the error is
 * %LATTICE_ERROR_NEEDS_CONFIRMATION and its messages stay held (those of
 * the other rooms are sent): open the room and ask, as for any message
 * (lattice_chat_controller_accept_unverified()).  Through the daemon that
 * comes as #LatticeAccount::action-failed.
 *
 * Returns: %TRUE if they were queued
 */
gboolean
lattice_account_send_held(
	LatticeAccount *self,
	const gchar    *room_id,
	GError        **error
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	return act_on_held(self, room_id, TRUE, error);
}

/**
 * lattice_account_discard_held:
 * @self: a #LatticeAccount
 * @room_id: (nullable): a room, or %NULL for every room
 * @error: return location for a #GError
 *
 * Drops the messages an earlier run did not send, from their timelines and
 * from the store.  One that had arrived all the same stays in the room.
 *
 * Returns: %TRUE if there were any
 */
gboolean
lattice_account_discard_held(
	LatticeAccount *self,
	const gchar    *room_id,
	GError        **error
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	return act_on_held(self, room_id, FALSE, error);
}

/**
 * lattice_account_retry_decryption:
 * @self: a #LatticeAccount
 * @room_id: a room
 * @event_id: an encrypted message that could not be decrypted
 *
 * Tries the message again with the keys held now and asks the key backup
 * for its key again (see lattice_app_retry_decryption()).
 *
 * Returns: %TRUE if it decrypted at once or the backup is being asked
 */
gboolean
lattice_account_retry_decryption(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *event_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "room", room_id);
		lattice_ipc_set_string(params, "event_id", event_id);
		lattice_remote_account_tell(self->remote, "timeline.retry_decryption", params);
		return TRUE;
	}
	return self->bridge != NULL && lattice_matrix_bridge_retry_decryption(self->bridge, room_id, event_id);
}

/**
 * lattice_account_can_load_older:
 * @self: a #LatticeAccount
 * @room_id: a room
 *
 * Returns: whether older history may exist and no load is running
 */
gboolean
lattice_account_can_load_older(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (self->remote != NULL)
		return lattice_remote_account_can_load_older(self->remote, room_id, NULL);
	return self->bridge != NULL && lattice_matrix_bridge_can_paginate(self->bridge, room_id);
}

gboolean
lattice_account_has_older_internal(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
){
	if (self->remote != NULL)
		return root_id == NULL && lattice_remote_account_has_older(self->remote, room_id);
	/* a thread says so whether or not a page of it is on its way */
	if (root_id != NULL)
		return lattice_account_can_load_older_thread(self, room_id, root_id);
	return self->bridge != NULL && lattice_matrix_bridge_has_older(self->bridge, room_id);
}

static void
on_loaded_older(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!lattice_matrix_bridge_paginate_finish(LATTICE_MATRIX_BRIDGE(source), result, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/**
 * lattice_account_load_older_async:
 * @self: a #LatticeAccount
 * @room_id: a room
 * @limit: how many events to ask for (0 for the default)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_load_older_finish()
 * @user_data: data for @callback
 *
 * Back-pagination: older events appear at the start of the room's
 * timeline.  Frontends call it when the user scrolls to the top.
 */
void
lattice_account_load_older_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_load_older_async);
	if (self->remote != NULL)
	{
		lattice_remote_account_load_older(self->remote, room_id, NULL, limit, task);
		return;
	}
	if (self->bridge == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		g_object_unref(task);
		return;
	}
	lattice_matrix_bridge_paginate_async(self->bridge, room_id, limit, cancellable, on_loaded_older, task);
}

/**
 * lattice_account_load_older_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the page was loaded (or nothing older exists)
 */
gboolean
lattice_account_load_older_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_account_send_text:
 * @self: a #LatticeAccount
 * @room_id: a room of the account
 * @text: plain text
 * @error: return location for a #GError
 *
 * Sends plain text without the composer (plugin messages).
 *
 * Returns: %TRUE if it was queued
 */
gboolean
lattice_account_send_text(
	LatticeAccount  *self,
	const gchar     *room_id,
	const gchar     *text,
	GError         **error
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (self->remote != NULL && text != NULL && *text != '\0')
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "room", room_id);
		lattice_ipc_set_string(params, "text", text);
		lattice_remote_account_tell(self->remote, "chat.text", params);
		return TRUE;
	}
	if (self->bridge == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		return FALSE;
	}
	if (text == NULL || !g_utf8_validate(text, -1, NULL) || *text == '\0' ||
	    strlen(text) > LATTICE_CHAT_MAX_MESSAGE_BYTES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid message");
		return FALSE;
	}
	return lattice_matrix_bridge_send_text(self->bridge, room_id, text, error);
}

/* ── media ───────────────────────────────────────────────────────────── */

static void
on_media(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	GBytes *bytes;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	bytes = lattice_matrix_bridge_download_finish(LATTICE_MATRIX_BRIDGE(source), result, &error);
	if (bytes == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
}

/**
 * lattice_account_download_media_async:
 * @self: a #LatticeAccount
 * @mxc_uri: an `mxc://` URI from a timeline item (as it gives it,
 *   #LatticeTimelineItem:media-mxc), room or member
 * @thumbnail_width: a thumbnail width, or 0 for the original
 * @thumbnail_height: a thumbnail height, or 0 for the original
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_download_media_finish()
 * @user_data: data for @callback
 *
 * Fetches media through matrix-glib's authenticated media API and
 * encrypted cache (encrypted attachments are decrypted and hash
 * checked).  The bytes are encoded (PNG, JPEG, ...): frontends decode
 * them at display size.  Never fetches `http(s)://` URLs.  The emoji that
 * come with lattice (lattice_sticker_pack_get_builtin()) are not fetched
 * either: lattice has them.
 */
void
lattice_account_download_media_async(
	LatticeAccount      *self,
	const gchar         *mxc_uri,
	guint                thumbnail_width,
	guint                thumbnail_height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	/* an encrypted attachment's address has more than the URI */
	g_autofree gchar *uri = lattice_convert_media_uri(mxc_uri);
	GBytes *builtin;
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_download_media_async);
	/* a picture that comes with lattice is not asked for */
	builtin = lattice_builtin_emoji_get_media(uri);
	if (builtin != NULL)
	{
		g_task_return_pointer(task, builtin, (GDestroyNotify)g_bytes_unref);
		g_object_unref(task);
		return;
	}
	if (self->remote != NULL && uri != NULL && matrix_mxc_uri_is_valid(uri))
	{
		lattice_remote_account_download(self->remote, mxc_uri, thumbnail_width, thumbnail_height, task);
		return;
	}
	if (self->bridge == NULL || uri == NULL || !matrix_mxc_uri_is_valid(uri))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not an mxc:// address");
		g_object_unref(task);
		return;
	}
	lattice_matrix_bridge_download_async(self->bridge, mxc_uri, thumbnail_width, thumbnail_height, cancellable,
	                                     on_media, task);
}

/**
 * lattice_account_download_media_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @mimetype: (out) (optional) (transfer full): the sniffed type
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the encoded bytes
 */
GBytes *
lattice_account_download_media_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	gchar          **mimetype,
	GError         **error
){
	GBytes *bytes;

	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	bytes = g_task_propagate_pointer(G_TASK(result), error);
	if (bytes != NULL && mimetype != NULL)
		*mimetype = lattice_media_sniff_mimetype(bytes, NULL);
	return bytes;
}

/* ── uploads (avatars) ───────────────────────────────────────────────── */

static void
on_avatar_upload(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	gchar *mxc;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	mxc = matrix_media_manager_upload_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	if (mxc == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, mxc, g_free);
}

static void
on_upload_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	g_autoptr(LatticeMediaUpload) upload = NULL;
	GError *error;

	(void)source;
	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	upload = lattice_media_prepare_finish(result, &error);
	if (upload == NULL || self->client == NULL)
	{
		g_task_return_error(task, error != NULL ? error
		                    : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in"));
		g_object_unref(task);
		return;
	}
	if (!upload->is_image)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a PNG, JPEG, GIF or WebP image");
		g_object_unref(task);
		return;
	}
	/* the server's upload limit, before anything is sent */
	if (!lattice_media_check_upload_size(g_bytes_get_size(upload->data), lattice_account_get_upload_limit(self),
	                                     &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	matrix_media_manager_upload_async(matrix_client_get_media_manager(self->client), upload->data, upload->mimetype,
	                                  upload->filename, g_task_get_cancellable(task), on_avatar_upload, task);
}

/*
 * lattice_account_upload_file_async:
 *
 * Uploads a local image (stripped and maybe compressed as attachments
 * are) and returns its mxc:// URI; for avatars.
 */
void
lattice_account_upload_file_async(
	LatticeAccount      *self,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_upload_file_async);
	if (self->client == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		g_object_unref(task);
		return;
	}
	lattice_media_prepare_async(path, cfg_bool(self, "media.strip_metadata"), TRUE, cancellable,
	                            on_upload_prepared, task);
}

gchar *
lattice_account_upload_file_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── creating, joining, directory ────────────────────────────────────── */

static void
on_room_op(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	gchar *room_id;
	GError *error;
	gpointer tag;

	task = G_TASK(user_data);
	error = NULL;
	tag = g_task_get_task_data(task);
	if (tag == (gpointer)lattice_account_create_dm_async)
		room_id = matrix_client_create_dm_finish(MATRIX_CLIENT(source), result, &error);
	else if (tag == (gpointer)lattice_account_join_room_async)
		room_id = matrix_client_join_room_finish(MATRIX_CLIENT(source), result, &error);
	else
		room_id = matrix_client_create_room_finish(MATRIX_CLIENT(source), result, &error);
	if (room_id == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, room_id, g_free);
}

/* A task for an account operation that needs the client. */
static GTask *
client_task(
	LatticeAccount      *self,
	gpointer             tag,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	g_task_set_task_data(task, tag, NULL);
	if (self->client == NULL || !self->signed_in)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		g_object_unref(task);
		return NULL;
	}
	return task;
}

/**
 * lattice_account_create_room_async: (finish-func room_finish)
 * @self: a #LatticeAccount
 * @name: (nullable): the room name
 * @topic: (nullable): the topic
 * @public_room: a public room (anyone may join, listed nowhere until
 *   published) instead of a private, invite-only one
 * @encrypted: turn on end-to-end encryption from the start
 * @invite: (nullable) (array zero-terminated=1): users to invite
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_room_finish()
 * @user_data: data for @callback
 *
 * Creates a room.
 */
void
lattice_account_create_room_async(
	LatticeAccount      *self,
	const gchar         *name,
	const gchar         *topic,
	gboolean             public_room,
	gboolean             encrypted,
	const gchar * const *invite,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		task = g_task_new(self, cancellable, callback, user_data);
		g_task_set_source_tag(task, lattice_account_create_room_async);
		lattice_ipc_set_string(params, "name", name);
		lattice_ipc_set_string(params, "topic", topic);
		json_object_set_boolean_member(params, "public", public_room);
		json_object_set_boolean_member(params, "encrypted", encrypted);
		lattice_ipc_set_strv(params, "invite", invite);
		lattice_remote_account_run_string(self->remote, "room.create", params, "room", task);
		return;
	}
	task = client_task(self, lattice_account_create_room_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	matrix_client_create_room_async(self->client, name, topic,
	                                public_room ? MATRIX_ROOM_PRESET_PUBLIC_CHAT : MATRIX_ROOM_PRESET_PRIVATE_CHAT,
	                                encrypted, invite, FALSE, cancellable, on_room_op, task);
}

/**
 * lattice_account_create_dm_async: (finish-func room_finish)
 * @self: a #LatticeAccount
 * @user_id: the other person
 * @encrypted: turn on end-to-end encryption
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_room_finish()
 * @user_data: data for @callback
 *
 * Starts a direct chat (and records it in `m.direct`).
 */
void
lattice_account_create_dm_async(
	LatticeAccount      *self,
	const gchar         *user_id,
	gboolean             encrypted,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		task = g_task_new(self, cancellable, callback, user_data);
		g_task_set_source_tag(task, lattice_account_create_dm_async);
		lattice_ipc_set_string(params, "user_id", user_id);
		json_object_set_boolean_member(params, "encrypted", encrypted);
		lattice_remote_account_run_string(self->remote, "room.create_dm", params, "room", task);
		return;
	}
	task = client_task(self, lattice_account_create_dm_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	matrix_client_create_dm_async(self->client, user_id, encrypted, cancellable, on_room_op, task);
}

/**
 * lattice_account_join_room_async: (finish-func room_finish)
 * @self: a #LatticeAccount
 * @room_id_or_alias: `!room:server` or `#alias:server`
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_room_finish()
 * @user_data: data for @callback
 *
 * Joins a room.
 */
void
lattice_account_join_room_async(
	LatticeAccount      *self,
	const gchar         *room_id_or_alias,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		task = g_task_new(self, cancellable, callback, user_data);
		g_task_set_source_tag(task, lattice_account_join_room_async);
		lattice_ipc_set_string(params, "room", room_id_or_alias);
		lattice_remote_account_run_string(self->remote, "room.join", params, "room", task);
		return;
	}
	task = client_task(self, lattice_account_join_room_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	matrix_client_join_room_async(self->client, room_id_or_alias, NULL, cancellable, on_room_op, task);
}

/**
 * lattice_account_room_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult of creating, starting or joining a room
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the room id
 */
gchar *
lattice_account_room_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_directory(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GListStore) store = NULL;
	JsonObject *root;
	JsonArray *chunk;
	GError *error;
	guint i;
	guint n;

	task = G_TASK(user_data);
	error = NULL;
	node = matrix_client_query_public_rooms_finish(MATRIX_CLIENT(source), result, &error);
	if (node == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	store = g_list_store_new(LATTICE_TYPE_PUBLIC_ROOM);
	root = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
	chunk = (root != NULL && json_object_has_member(root, "chunk") &&
	         JSON_NODE_HOLDS_ARRAY(json_object_get_member(root, "chunk")))
	        ? json_object_get_array_member(root, "chunk") : NULL;
	n = (chunk != NULL) ? MIN(json_array_get_length(chunk), 500) : 0;
	for (i = 0; i < n; i++)
	{
		JsonNode *entry = json_array_get_element(chunk, i);
		g_autoptr(LatticePublicRoom) room = NULL;

		if (!JSON_NODE_HOLDS_OBJECT(entry))
			continue;
		room = lattice_public_room_new_from_json_internal(json_node_get_object(entry));
		if (room != NULL)
			g_list_store_append(store, room);
	}
	if (root != NULL && json_object_has_member(root, "next_batch"))
	{
		JsonNode *next = json_object_get_member(root, "next_batch");

		if (JSON_NODE_HOLDS_VALUE(next) && json_node_get_value_type(next) == G_TYPE_STRING &&
		    strlen(json_node_get_string(next)) < 1024)
			g_object_set_data_full(G_OBJECT(task), "lattice-next", g_strdup(json_node_get_string(next)), g_free);
	}
	g_task_return_pointer(task, g_steal_pointer(&store), g_object_unref);
}

/* The directory page a daemon answered, as the server's own entries. */
static void
on_remote_directory(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(JsonObject) page = NULL;
	GListStore *rooms;
	JsonArray *list;
	GError *error = NULL;
	guint i;

	(void)source;
	page = g_task_propagate_pointer(G_TASK(result), &error);
	if (page == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	rooms = g_list_store_new(LATTICE_TYPE_PUBLIC_ROOM);
	list = lattice_ipc_get_array(page, "rooms");
	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		g_autoptr(LatticePublicRoom) room = JSON_NODE_HOLDS_OBJECT(node)
			? lattice_public_room_new_from_json_internal(json_node_get_object(node)) : NULL;

		if (room != NULL)
			g_list_store_append(rooms, room);
	}
	g_object_set_data_full(G_OBJECT(task), "lattice-next", g_strdup(lattice_ipc_get_string(page, "next")), g_free);
	g_task_return_pointer(task, rooms, g_object_unref);
}

/**
 * lattice_account_query_directory_async:
 * @self: a #LatticeAccount
 * @server: (nullable): another server's directory, or %NULL for the
 *   homeserver's
 * @filter: (nullable): a search term
 * @limit: entries per page (0 for 30)
 * @since: (nullable): the next-batch token of the previous page
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_query_directory_finish()
 * @user_data: data for @callback
 *
 * Browses the public room directory.
 */
void
lattice_account_query_directory_async(
	LatticeAccount      *self,
	const gchar         *server,
	const gchar         *filter,
	guint                limit,
	const gchar         *since,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "server", server);
		lattice_ipc_set_string(params, "filter", filter);
		lattice_ipc_set_string(params, "since", since);
		json_object_set_int_member(params, "limit", limit);
		task = g_task_new(self, cancellable, callback, user_data);
		g_task_set_source_tag(task, lattice_account_query_directory_async);
		lattice_remote_account_run_object(self->remote, "account.directory", params,
		                                  g_task_new(self, cancellable, on_remote_directory, task));
		return;
	}
	task = client_task(self, lattice_account_query_directory_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	matrix_client_query_public_rooms_async(self->client, server, filter, limit > 0 ? MIN(limit, 500) : 30, since,
	                                       cancellable, on_directory, task);
}

/**
 * lattice_account_query_directory_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @next_batch: (out) (optional) (transfer full) (nullable): the token for
 *   the next page, or %NULL at the end
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a #GListModel of #LatticePublicRoom
 */
GListModel *
lattice_account_query_directory_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	gchar          **next_batch,
	GError         **error
){
	GListModel *rooms;

	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	rooms = g_task_propagate_pointer(G_TASK(result), error);
	if (rooms != NULL && next_batch != NULL)
		*next_batch = g_strdup(g_object_get_data(G_OBJECT(result), "lattice-next"));
	return rooms;
}

/* ── profile ─────────────────────────────────────────────────────────── */

/* The change is made; now the account shows it, too, before the caller
 * hears so.  A profile that does not come back does not undo it. */
static void
on_profile_read_back(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);

	on_profile(source, result, g_object_ref(g_task_get_source_object(task)));
	g_task_return_boolean(task, TRUE);
}

static void
on_profile_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	LatticeAccount *self;
	GError *error;
	gboolean ok;
	gpointer tag;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	tag = g_task_get_task_data(task);
	if (tag == (gpointer)lattice_account_set_display_name_async)
		ok = matrix_client_set_display_name_finish(MATRIX_CLIENT(source), result, &error);
	else
		ok = matrix_client_set_avatar_url_finish(MATRIX_CLIENT(source), result, &error);
	if (!ok)
	{
		g_task_return_error(task, error);
		return;
	}
	if (self->client != NULL)
	{
		matrix_client_get_profile_async(self->client, self->user_id, NULL, on_profile_read_back,
		                                g_steal_pointer(&task));
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_account_set_display_name_async: (finish-func profile_finish)
 * @self: a #LatticeAccount
 * @display_name: the new display name
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_profile_finish()
 * @user_data: data for @callback
 *
 * Changes the user's display name.
 */
void
lattice_account_set_display_name_async(
	LatticeAccount      *self,
	const gchar         *display_name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		task = g_task_new(self, cancellable, callback, user_data);
		g_task_set_source_tag(task, lattice_account_set_display_name_async);
		lattice_ipc_set_string(params, "name", display_name);
		lattice_remote_account_run(self->remote, "account.set_display_name", params, task);
		return;
	}
	task = client_task(self, lattice_account_set_display_name_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (display_name == NULL || !g_utf8_validate(display_name, -1, NULL) || strlen(display_name) > 256)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid display name");
		g_object_unref(task);
		return;
	}
	matrix_client_set_display_name_async(self->client, display_name, cancellable, on_profile_set, task);
}

static void
on_own_avatar_uploaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	g_autofree gchar *mxc = NULL;
	GError *error;

	task = G_TASK(user_data);
	self = LATTICE_ACCOUNT(source);
	error = NULL;
	mxc = lattice_account_upload_file_finish(self, result, &error);
	if (mxc == NULL || self->client == NULL)
	{
		g_task_return_error(task, error != NULL ? error
		                    : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in"));
		g_object_unref(task);
		return;
	}
	matrix_client_set_avatar_url_async(self->client, mxc, g_task_get_cancellable(task), on_profile_set, task);
}

/**
 * lattice_account_set_avatar_async: (finish-func profile_finish)
 * @self: a #LatticeAccount
 * @path: (nullable): a local image (metadata stripped before upload), or
 *   %NULL to remove the avatar
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_profile_finish()
 * @user_data: data for @callback
 *
 * Changes the user's avatar.
 */
void
lattice_account_set_avatar_async(
	LatticeAccount      *self,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (self->remote != NULL)
	{
		JsonObject *params = json_object_new();

		task = g_task_new(self, cancellable, callback, user_data);
		g_task_set_source_tag(task, lattice_account_set_avatar_async);
		lattice_ipc_set_string(params, "path", path);
		lattice_remote_account_run(self->remote, "account.set_avatar", params, task);
		return;
	}
	task = client_task(self, lattice_account_set_avatar_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (path == NULL)
	{
		matrix_client_set_avatar_url_async(self->client, NULL, cancellable, on_profile_set, task);
		return;
	}
	lattice_account_upload_file_async(self, path, cancellable, on_own_avatar_uploaded, task);
}

/**
 * lattice_account_profile_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult of a profile change
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the server accepted the change
 */
gboolean
lattice_account_profile_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── one message, fetched ────────────────────────────────────────────── */

static void
on_event_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;
	LatticeEventData *data = lattice_matrix_bridge_fetch_event_finish(LATTICE_MATRIX_BRIDGE(source), result, &error);

	if (data == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, data, (GDestroyNotify)lattice_event_data_free);
}

/**
 * lattice_account_fetch_event_async:
 * @self: a #LatticeAccount
 * @room_id: a room of the account
 * @event_id: a message of it
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_fetch_event_finish()
 * @user_data: data for @callback
 *
 * One message as lattice shows it, loaded or not: from the timeline if
 * it is there, else from the homeserver, decrypted when encrypted (a
 * pinned message far back in the history).
 */
void
lattice_account_fetch_event_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *event_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_fetch_event_async);
	if (self->remote != NULL)
	{
		lattice_remote_account_fetch_event(self->remote, room_id, event_id, task);
		return;
	}
	if (self->bridge == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "signed out");
		g_object_unref(task);
		return;
	}
	lattice_matrix_bridge_fetch_event_async(self->bridge, room_id, event_id, cancellable, on_event_fetched, task);
}

/**
 * lattice_account_fetch_event_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the message's data
 */
LatticeEventData *
lattice_account_fetch_event_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── an account the daemon has (src/ipc/) ────────────────────────────── */

LatticeRemoteAccount *
lattice_account_get_remote_internal(
	LatticeAccount *self
){
	return self->remote;
}

void
lattice_account_set_remote_internal(
	LatticeAccount      *self,
	LatticeDaemonClient *client
){
	if (self->remote != NULL)
		return;
	self->remote = lattice_remote_account_new(client, self);
	g_clear_object(&self->notification_settings);
	self->notification_settings = lattice_notification_settings_new_remote_internal(self);
	g_clear_object(&self->data);
	self->data = lattice_account_data_new_remote(self);
	g_signal_emit(self, signals[SIGNAL_ROOMS_CHANGED], 0);
}

void
lattice_account_take_remote_internal(
	LatticeAccount *self,
	LatticeAccount *from
){
	g_return_if_fail(self->remote == NULL);
	self->remote = g_steal_pointer(&from->remote);
	if (self->remote != NULL)
	{
		lattice_remote_account_set_account(self->remote, self);
		g_clear_object(&self->notification_settings);
		self->notification_settings = lattice_notification_settings_new_remote_internal(self);
		g_clear_object(&self->data);
		self->data = lattice_account_data_new_remote(self);
	}
	g_signal_emit(from, signals[SIGNAL_ROOMS_CHANGED], 0);
	g_signal_emit(self, signals[SIGNAL_ROOMS_CHANGED], 0);
}

guint64
lattice_account_get_remote_upload_limit_internal(
	LatticeAccount *self
){
	return self->remote_upload_limit;
}

static void
set_boolean_field(
	LatticeAccount *self,
	gboolean       *field,
	gboolean        value,
	guint           prop
){
	if (*field == value)
		return;
	*field = value;
	g_object_notify_by_pspec(G_OBJECT(self), props[prop]);
}

static void
set_uint_field(
	LatticeAccount *self,
	guint          *field,
	guint           value,
	guint           prop
){
	if (*field == value)
		return;
	*field = value;
	g_object_notify_by_pspec(G_OBJECT(self), props[prop]);
}

/* The messages that wait to be sent, all of them. */
static void
take_scheduled(
	LatticeAccount *self,
	JsonArray      *list
){
	g_autoptr(GPtrArray) fresh = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = 0; i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		LatticeScheduledMessage *message;

		if (!JSON_NODE_HOLDS_OBJECT(node))
			continue;
		/* the object a view holds goes on being that message */
		message = find_scheduled(self, lattice_ipc_get_string(json_node_get_object(node), "id"), NULL);
		if (message != NULL)
			lattice_scheduled_message_set_delay_id_internal(message,
			                                                lattice_ipc_get_string(json_node_get_object(node), "delay_id"));
		else
			message = lattice_scheduled_message_from_json_internal(json_node_get_object(node));
		if (message == NULL)
			continue;
		lattice_scheduled_message_set_state_internal(message,
			(LatticeScheduledState)lattice_ipc_get_enum(json_node_get_object(node), "now", LATTICE_TYPE_SCHEDULED_STATE,
			                                            LATTICE_SCHEDULED_STATE_WAITING),
			lattice_ipc_get_string(json_node_get_object(node), "why"));
		g_ptr_array_add(fresh, message);
	}
	g_list_store_splice(self->remote_scheduled, 0, g_list_model_get_n_items(G_LIST_MODEL(self->remote_scheduled)),
	                    fresh->pdata, fresh->len);
}

void
lattice_account_apply_state_internal(
	LatticeAccount *self,
	JsonObject     *state
){
	if (state == NULL)
		return;
	g_object_freeze_notify(G_OBJECT(self));
	set_string_prop(self, &self->user_id, lattice_ipc_get_string(state, "user_id"), PROP_USER_ID);
	set_string_prop(self, &self->homeserver, lattice_ipc_get_string(state, "homeserver"), PROP_HOMESERVER);
	set_string_prop(self, &self->display_name, lattice_ipc_get_string(state, "display_name"), PROP_DISPLAY_NAME);
	set_string_prop(self, &self->avatar_mxc, lattice_ipc_get_string(state, "avatar_mxc"), PROP_AVATAR_MXC);
	set_string_prop(self, &self->sync_status, lattice_ipc_get_string(state, "sync_status"), PROP_SYNC_STATUS);
	set_string_prop(self, &self->remote_sync_api, lattice_ipc_get_string(state, "sync_api"), PROP_SYNC_API);
	set_uint_field(self, &self->sync_rooms_loaded,
	               (guint)CLAMP(lattice_ipc_get_int(state, "sync_rooms_loaded", 0), 0, G_MAXINT),
	               PROP_SYNC_ROOMS_LOADED);
	set_uint_field(self, &self->sync_rooms_total,
	               (guint)CLAMP(lattice_ipc_get_int(state, "sync_rooms_total", 0), 0, G_MAXINT),
	               PROP_SYNC_ROOMS_TOTAL);
	set_boolean_field(self, &self->sync_loading, lattice_ipc_get_bool(state, "sync_loading"), PROP_SYNC_LOADING);
	set_boolean_field(self, &self->signed_in, lattice_ipc_get_bool(state, "signed_in"), PROP_SIGNED_IN);
	set_error(self, lattice_ipc_get_string(state, "error"));
	set_sync_state(self, (LatticeSyncState)lattice_ipc_get_enum(state, "sync_state", LATTICE_TYPE_SYNC_STATE,
	                                                            LATTICE_SYNC_STATE_OFFLINE));
	g_free(self->remote_status);
	self->remote_status = g_strdup(lattice_ipc_get_string(state, "status_message"));
	self->remote_upload_limit = (guint64)MAX(lattice_ipc_get_int(state, "upload_limit", 0), 0);
	g_strfreev(self->remote_ignored);
	self->remote_ignored = lattice_ipc_get_strv(state, "ignored_users");
	self->remote_email_pending = lattice_ipc_get_bool(state, "email_pending");
	if (self->data != NULL && lattice_ipc_get_object(state, "data") != NULL)
		lattice_account_data_apply_json(self->data, lattice_ipc_get_object(state, "data"));
	if (lattice_ipc_get_array(state, "scheduled") != NULL)
		take_scheduled(self, lattice_ipc_get_array(state, "scheduled"));
	if (lattice_ipc_get_array(state, "held") != NULL)
	{
		g_autoptr(GPtrArray) held = lattice_held_rooms_from_json_internal(lattice_ipc_get_array(state, "held"));

		lattice_account_set_held_internal(self, held);
	}
	/* only when they changed */
	if (self->notification_settings != NULL && lattice_ipc_get_object(state, "notifications") != NULL)
		lattice_notification_settings_apply_json_internal(self->notification_settings,
		                                                  lattice_ipc_get_object(state, "notifications"));
	lattice_security_center_apply_remote_internal(self->security, lattice_ipc_get_object(state, "security"));
	lattice_security_center_add_remote_sessions_internal(self->security,
	                                                     lattice_ipc_get_array(state, "verifications"));
	g_object_thaw_notify(G_OBJECT(self));
}

void
lattice_account_set_unreachable_internal(
	LatticeAccount *self,
	const gchar    *why
){
	g_object_freeze_notify(G_OBJECT(self));
	set_error(self, why);
	set_string_prop(self, &self->sync_status, why, PROP_SYNC_STATUS);
	set_boolean_field(self, &self->sync_loading, FALSE, PROP_SYNC_LOADING);
	set_sync_state(self, LATTICE_SYNC_STATE_OFFLINE);
	g_object_thaw_notify(G_OBJECT(self));
	if (self->remote != NULL)
		lattice_remote_account_lost(self->remote);
}

void
lattice_account_emit_open_uri_internal(
	LatticeAccount *self,
	const gchar    *uri
){
	set_pending_uri(self, uri);
	g_signal_emit(self, signals[SIGNAL_OPEN_URI], 0, uri);
}

const gchar *
lattice_account_describe_no_client_internal(
	LatticeAccount *self
){
	return self->remote != NULL
		? "the lattice daemon does not do this"
		: "not signed in";
}

gboolean
lattice_account_get_remote_email_pending_internal(
	LatticeAccount *self
){
	return self->remote_email_pending;
}

void
lattice_account_set_remote_email_pending_internal(
	LatticeAccount *self,
	gboolean        pending
){
	self->remote_email_pending = pending;
}

gchar **
lattice_account_dup_remote_ignored_internal(
	LatticeAccount *self
){
	return self->remote_ignored != NULL ? g_strdupv(self->remote_ignored) : g_new0(gchar *, 1);
}

LatticeAccountData *
lattice_account_get_data_internal(
	LatticeAccount *self
){
	return self->data;
}
