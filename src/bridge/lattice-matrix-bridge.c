/* lattice-matrix-bridge.c - one account's matrix-glib state as lattice models
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The bridge is the only code that turns matrix-glib objects into what
 * the frontends draw (docs/bridge/index.org):
 *
 *   MatrixRoomList  -> LatticeRoomListModel (one LatticeRoomData per room:
 *                      name, alias, avatar, topic, last-message preview,
 *                      unread and highlight counts, DM / encrypted /
 *                      invite / space / favourite / low-priority flags,
 *                      the spaces it belongs to)
 *   MatrixTimeline  -> LatticeTimelineModel, made when a frontend first
 *                      asks for the room and kept in step from then on
 *                      (edits, reactions and redactions as relations,
 *                      local echoes and their send states, receipts,
 *                      the fully-read marker)
 *   room members    -> a GListStore of LatticeMember
 *   typing          -> an activity label
 *
 * and back: LatticeChatController::outgoing becomes matrix-glib sends
 * (text, Markdown, emotes, notices, replies, edits, reactions and their
 * removal, redactions, retries, attachments, stickers), and the room view
 * sends read receipts and typing notifications under the account's
 * privacy settings.
 *
 * Local echoes.  The controller shows its own echo (a lattice transaction
 * id) before ::outgoing; matrix-glib then makes its echo (a matrix
 * transaction id).  The bridge maps the second to the first while the
 * send call runs (sending_txn), so the room shows one row whose state
 * follows MatrixEvent:send-state and which the server's copy takes over
 * in place.
 *
 * End-to-end encryption.  Encrypted rows carry matrix-glib's verdict
 * (lattice_convert_verification()) and are re-rendered in place when a
 * key arrives later (the matrix timeline re-announces the item).  The
 * account's LatticeSecurityCenter tells the bridge when a user's sessions
 * or identity change: room shields (LATTICE_ROOM_FLAGS_VERIFIED /
 * _UNVERIFIED / _IDENTITY_CHANGED), member shields and, for an identity
 * reset, a SECURITY_WARNING row in every encrypted room shared with that
 * user.  Before a message goes out, ::check-trust on the controller asks
 * for the room's unverified sessions (security.warn_unverified_devices);
 * the controller refuses until the user accepts them.
 *
 * Live events.  Events that arrive after the first completed sync are
 * "live": they raise notifications (the rules are in
 * docs/accounts/index.org) and the MESSAGE_RECEIVED plugin hook.  Events
 * from the initial sync, the store and back-pagination never do.
 */

#include "lattice.h"
#include "account/lattice-account-data-private.h"
#include "account/lattice-account-private.h"
#include "bridge/lattice-matrix-bridge-private.h"
#include "bridge/lattice-bridge-threads-private.h"
#include "bridge/lattice-bridge-polls-private.h"
#include "bridge/lattice-bridge-games-private.h"
#include "bridge/lattice-bridge-scheduled-private.h"
#include "model/lattice-chat-actions-private.h"
#include "model/lattice-timeline-model-private.h"
#include "model/lattice-held-private.h"
#include "util/lattice-io.h"
#include "bridge/lattice-event-convert-private.h"
#include "media/lattice-media-private.h"
#include "security/lattice-security-private.h"
#include "call/lattice-call-private.h"

#include <string.h>

/* One room's bridge state. */
typedef struct
{
	LatticeMatrixBridge  *bridge;          /* owner */
	gchar                *room_id;
	MatrixRoom           *room;            /* ref */
	MatrixTimeline       *mtimeline;       /* ref */
	GPtrArray            *mirror;          /* MatrixEvent refs, as in mtimeline */
	LatticeTimelineModel *timeline;        /* NULL until asked for */
	GHashTable           *cleartext;       /* event ids: in clear text after encrypted messages */
	gboolean              secret_seen;     /* the mirror has an encrypted event, or the encryption's start */
	gboolean              feed_late;       /* the event being fed comes after such a one */
	GHashTable           *fed_reactions;   /* target id -> (reaction id -> "sender\nkey") */
	GListStore           *members;         /* LatticeMember, NULL until asked for */
	GListModel           *mmembers;        /* matrix members model (ref) */
	LatticeRoom          *wrapper;         /* NULL until asked for */
	GPtrArray            *pending_notify;  /* live messages of this batch (refs) */
	GPtrArray            *awaiting_keys;   /* AwaitingKey: live, still encrypted */
	guint                 awaiting_id;     /* timeout: judge them as they are */
	GHashTable           *notified;        /* event ids already notified */
	guint                 seen_highlight;
	guint                 seen_notification;
	gchar                *last_read;
	gboolean              typing_sent;
	gint64                typing_sent_at;
	guint                 typing_stop_id;
	gboolean              paginating;
	gboolean              page_stale;      /* the timeline was emptied under the page in flight */
	gboolean              holed;           /* such a page landed: see ..._get_timeline_holed() */
	gboolean              members_loading;  /* the full member list was asked for */
	gboolean              members_complete; /* ... and is here, with the sessions of an encrypted room's */
	gboolean              members_failed;   /* ... or did not come */
	gulong                items_id;
	gulong                notify_id;
	gulong                receipts_id;
	gulong                state_id;
	gulong                members_id;
	GPtrArray            *warnings;        /* LatticeEventData: identity-reset rows */
	LatticeBridgeThreads *threads;         /* the room's threads (lattice-bridge-threads.c) */
	LatticeBridgePolls   *polls;           /* polls and live locations (lattice-bridge-polls.c) */
	LatticeBridgeGames   *games;           /* games (lattice-bridge-games.c) */
	LatticeCall          *call;            /* the room's call (src/call/) */
	gulong                call_ongoing_id;
	gulong                call_ringing_id;
} RoomBridge;

static void load_all_members(RoomBridge *rb);

struct _LatticeMatrixBridge
{
	GObject               parent_instance;

	LatticeAccount       *account;         /* owner, not a reference */
	MatrixClient         *client;          /* ref */
	LatticeConfig        *config;          /* ref */
	LatticeRoomListModel *rooms;
	GHashTable           *room_bridges;    /* room id -> RoomBridge */
	GHashTable           *txn_map;         /* matrix txn id -> lattice txn id */
	GHashTable           *echoes;          /* lattice txn id -> MatrixEvent (ref) */
	gchar                *sending_txn;     /* lattice txn of the send in progress */
	GHashTable           *encrypted_files; /* lattice_convert_media_address() -> MatrixEncryptedFile (ref) */
	GHashTable           *sticker_mxc;     /* file sha256 -> mxc (this session) */
	GHashTable           *previews;        /* url -> LatticeUrlPreview, or the failure marker */
	GHashTable           *preview_waiting; /* url -> GPtrArray of "room id\nevent id" */
	gboolean              no_async_upload; /* the server lacks /media/v1/create (MSC2246) */
	GPtrArray            *controllers;     /* weak */
	LatticeBridgeScheduled *scheduled;     /* send later */
	gboolean              live;
	gboolean              shut_down;
	guint                 held_idle;       /* the held messages are to be counted */
	gulong                held_sent_id;    /* MatrixSendQueue::sent */
	gulong                room_added_id;
	gulong                room_removed_id;
	gulong                synced_id;
	gulong                account_data_id;
	gulong                config_id;
	gulong                presence_id;     /* MatrixClient::presence-changed */
	gulong                send_presence_id;
	gulong                show_presence_id;
	guint                 presence_poll;   /* sliding sync: DM partners asked every minute */
	gboolean              user_inactive;   /* the user is away from lattice (lattice_app_set_user_active()) */
	gint                  put_presence;    /* the presence last PUT, or -1 */
	gchar                *own_status;      /* the status we set (/status), re-sent with presence */
	LatticeSecurityCenter *security;       /* ref */
	GHashTable           *trust_cache;     /* user id -> LatticeTrustLevel + 1 */
	GHashTable           *accepted;        /* "user|device|ed25519" sessions "send anyway" took, or NULL until first used */
	gboolean              accepted_loaded; /* the stored set has been read (or there is no store) */
	gboolean              accepted_dirty;  /* accepted before the read finished: write after merging */
	gulong                devices_id;
	gulong                identity_id;
	gulong                lookup_id;
	MatrixSyncProvider   *provider;        /* ref: whose ::synced we follow */
	gulong                provider_id;     /* notify::sync-provider */
	gulong                rules_id;        /* push rules changed: counts */
	gint64                debug_rooms_us;  /* conversion time since the last ::synced (debug line) */
	guint                 debug_rooms;
	gint64                debug_timeline_us;
	guint                 debug_timeline;
};

G_DEFINE_FINAL_TYPE(LatticeMatrixBridge, lattice_matrix_bridge, G_TYPE_OBJECT)

static void room_bridge_update_list(RoomBridge *rb);
static void room_bridge_update_call(RoomBridge *rb);
static void maybe_preview(RoomBridge *rb, const LatticeEventData *data);
static void on_controller_gone(gpointer data, GObject *where);
static LatticeTrustLevel user_trust(LatticeMatrixBridge *self, const gchar *user_id);
static LatticeTrustLevel room_trust(RoomBridge *rb);
static GHashTable *accepted_sessions(LatticeMatrixBridge *self);
static void on_check_trust(LatticeChatController *controller, gpointer user_data);
static void on_outgoing(LatticeChatController *controller, LatticeEventData *data, const gchar *local_path,
                        gpointer user_data);
static void on_discard(LatticeChatController *controller, const gchar *txn_id, gpointer user_data);
static void on_held_sent(MatrixSendQueue *queue, MatrixEvent *echo, gpointer user_data);
static gboolean on_room_command(LatticeChatController *controller, const gchar *command, const gchar *argument,
                                gpointer user_data);

/* ── helpers ─────────────────────────────────────────────────────────── */

static LatticeConfig *
bridge_config(
	LatticeMatrixBridge *self
){
	return self->config;
}

/* The account's manager, or NULL once it is gone (shutdown order). */
static LatticeAccountManager *
bridge_manager(
	LatticeMatrixBridge *self
){
	return (self->account != NULL) ? lattice_account_get_manager_internal(self->account) : NULL;
}

static LatticePluginManager *
bridge_plugins(
	LatticeMatrixBridge *self
){
	LatticeAccountManager *manager = bridge_manager(self);

	return (manager != NULL) ? lattice_account_manager_get_plugins_internal(manager) : NULL;
}

static LatticeNotifier *
bridge_notifier(
	LatticeMatrixBridge *self
){
	LatticeAccountManager *manager = bridge_manager(self);

	return (manager != NULL) ? lattice_account_manager_get_notifier(manager) : NULL;
}

static gboolean
config_bool(
	LatticeMatrixBridge *self,
	const gchar         *key
){
	LatticeConfig *config;

	config = bridge_config(self);
	return lattice_config_get_boolean(config, key);
}

static const gchar *
own_user_id(
	LatticeMatrixBridge *self
){
	return matrix_client_get_user_id(self->client);
}

static RoomBridge *
lookup_room(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	if (room_id == NULL)
		return NULL;
	return g_hash_table_lookup(self->room_bridges, room_id);
}

/*
 * lattice_matrix_bridge_get_call:
 *
 * The room's LatticeCall, or NULL for an unknown room or a space.
 */
LatticeCall *
lattice_matrix_bridge_get_call(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;

	rb = (room_id != NULL) ? g_hash_table_lookup(self->room_bridges, room_id) : NULL;
	if (rb == NULL || matrix_room_is_space(rb->room) ||
	    matrix_room_get_membership(rb->room) == MATRIX_MEMBERSHIP_INVITE)
		return NULL;
	return rb->call;
}

/*
 * lattice_matrix_bridge_describe_send_error:
 *
 * What a failed send says to the user: never a token, never message
 * content (matrix-glib errors carry neither), and for the encryption
 * refusal a plain explanation.
 */
gchar *
lattice_matrix_bridge_describe_send_error(
	const GError *error
){
	if (error == NULL)
		return g_strdup("Not sent");
	if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_UNTRUSTED))
		return g_strdup("Not sent: this room is end-to-end encrypted, and encryption is not running "
		                "for this account (see Security & Privacy)");
	if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_TOO_LARGE))
		return g_strdup("Not sent: too large");
	if (g_error_matches(error, MATRIX_SERVER_ERROR, MATRIX_SERVER_ERROR_FORBIDDEN))
		return g_strdup("Not sent: you are not allowed to post here");
	{
		g_autofree gchar *line = lattice_convert_clean_line(error->message, 160);

		return g_strdup_printf("Not sent: %s", line);
	}
}

/* ── LatticeMember mirror ────────────────────────────────────────────── */

static LatticeMember *
member_from_matrix(
	MatrixRoom       *room,
	MatrixRoomMember *member
){
	LatticeMember *m;
	const gchar *user_id;

	user_id = matrix_room_member_get_user_id(member);
	m = lattice_member_new(user_id, matrix_room_member_get_display_name(member),
	                       matrix_room_member_get_avatar_url(member));
	lattice_member_set_room_state(m, lattice_membership_from_matrix(matrix_room_member_get_membership(member)),
	                              matrix_room_get_user_power_level(room, user_id));
	return m;
}

/* A member's presence, as matrix-glib last saw it (security.show_presence). */
static void
member_presence(
	LatticeMatrixBridge *self,
	LatticeMember       *m
){
	MatrixPresence presence;
	gint64 ago = -1;
	g_autofree gchar *status = NULL;

	if (self->client == NULL || !config_bool(self, "security.show_presence") ||
	    !matrix_client_get_user_presence(self->client, lattice_member_get_user_id(m), &presence, &ago, NULL,
	                                     &status))
	{
		lattice_member_set_presence(m, LATTICE_PRESENCE_UNKNOWN, 0, NULL);
		return;
	}
	lattice_member_set_presence(m, presence == MATRIX_PRESENCE_ONLINE ? LATTICE_PRESENCE_ONLINE
	                               : presence == MATRIX_PRESENCE_UNAVAILABLE ? LATTICE_PRESENCE_UNAVAILABLE
	                               : LATTICE_PRESENCE_OFFLINE,
	                            ago >= 0 ? g_get_real_time() / 1000 - ago : 0, status);
}

static void
on_members_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	RoomBridge *rb;
	g_autoptr(GPtrArray) fresh = NULL;
	guint i;

	rb = user_data;
	if (rb->members == NULL)
		return;
	fresh = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < added; i++)
	{
		g_autoptr(MatrixRoomMember) member = g_list_model_get_item(model, position + i);

		g_ptr_array_add(fresh, member_from_matrix(rb->room, member));
		member_presence(rb->bridge, fresh->pdata[fresh->len - 1]);
		if (matrix_room_is_encrypted(rb->room))
			lattice_member_set_trust(fresh->pdata[fresh->len - 1],
			                         user_trust(rb->bridge, matrix_room_member_get_user_id(member)));
	}
	g_list_store_splice(rb->members, position, removed, fresh->pdata, fresh->len);
}

/* Power levels changed: every member's level may have moved. */
static void
refresh_member_levels(
	RoomBridge *rb
){
	guint i;
	guint n;

	if (rb->members == NULL)
		return;
	n = g_list_model_get_n_items(G_LIST_MODEL(rb->members));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(G_LIST_MODEL(rb->members), i);
		MatrixRoomMember *mm;

		mm = matrix_room_get_member(rb->room, lattice_member_get_user_id(m));
		lattice_member_set_room_state(m, mm != NULL
		                              ? lattice_membership_from_matrix(matrix_room_member_get_membership(mm))
		                              : lattice_member_get_membership(m),
		                              matrix_room_get_user_power_level(rb->room, lattice_member_get_user_id(m)));
	}
}

/* ── feeding the timeline model ──────────────────────────────────────── */

/* The lattice transaction id a matrix echo or remote echo belongs to. */
static const gchar *
lattice_txn_for(
	LatticeMatrixBridge *self,
	MatrixEvent         *event
){
	const gchar *mtxn;

	mtxn = matrix_event_get_transaction_id(event);
	if (mtxn == NULL)
		return NULL;
	return g_hash_table_lookup(self->txn_map, mtxn);
}

/* Remembers the JWK of an encrypted attachment so it can be downloaded:
 * for every event that becomes a row, wherever it came from. */
void
lattice_matrix_bridge_register_media_internal(
	LatticeMatrixBridge *self,
	MatrixEvent         *event
){
	MatrixEvent *effective;
	g_autoptr(MatrixMediaInfo) info = NULL;
	JsonObject *file_json;
	MatrixEncryptedFile *file;

	effective = lattice_convert_effective_event(event);
	if (!MATRIX_IS_MESSAGE_EVENT(effective))
		return;
	info = matrix_message_event_get_media_info(MATRIX_MESSAGE_EVENT(effective));
	if (info == NULL || !matrix_media_info_is_encrypted(info))
		return;
	file_json = matrix_media_info_get_encrypted_file(info);
	if (file_json == NULL || matrix_media_info_get_url(info) == NULL)
		return;
	file = matrix_encrypted_file_new_from_json(file_json, NULL);
	if (file != NULL)
		g_hash_table_replace(self->encrypted_files, lattice_convert_media_address(info), file);
}

/*
 * sync_reactions:
 *
 * Brings the model's reactions on @event in line with matrix-glib's
 * aggregation: new (key, sender) pairs go in as annotations, vanished
 * ones as redactions of the reaction event.  Reactions still being sent
 * have no event id yet and use a synthetic one until they do.
 */
static void
sync_reactions(
	RoomBridge  *rb,
	MatrixEvent *event
){
	MatrixReactionSummary *summary;
	const gchar *target;
	GHashTable *fed;
	g_autoptr(GHashTable) now = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	target = matrix_event_get_event_id(event);
	if (target == NULL || rb->timeline == NULL)
		return;
	summary = matrix_event_get_reactions(event);
	now = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	if (summary != NULL && !matrix_event_is_redacted(event))
	{
		g_auto(GStrv) keys = matrix_reaction_summary_get_keys(summary);
		guint i;

		for (i = 0; keys != NULL && keys[i] != NULL; i++)
		{
			g_auto(GStrv) senders = matrix_reaction_summary_get_senders(summary, keys[i]);
			guint j;

			for (j = 0; senders != NULL && senders[j] != NULL; j++)
			{
				const gchar *rid;
				gchar *id;

				rid = matrix_reaction_summary_get_reaction_event_id(summary, keys[i], senders[j]);
				id = (rid != NULL) ? g_strdup(rid) : g_strdup_printf("~pending\n%s\n%s", keys[i], senders[j]);
				/* the sender first: a user id has no newline, a key may */
				g_hash_table_replace(now, id, g_strdup_printf("%s\n%s", senders[j], keys[i]));
			}
		}
	}

	fed = g_hash_table_lookup(rb->fed_reactions, target);
	if (fed == NULL)
	{
		fed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		g_hash_table_insert(rb->fed_reactions, g_strdup(target), fed);
	}

	/* gone: redact them in the model */
	g_hash_table_iter_init(&iter, fed);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		g_autoptr(LatticeEventData) data = NULL;

		if (g_hash_table_contains(now, key))
			continue;
		data = lattice_event_data_new(NULL, NULL, matrix_event_get_origin_server_ts(event),
		                              LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_REDACTION, key, NULL);
		lattice_timeline_model_append_event(rb->timeline, data);
		g_hash_table_iter_remove(&iter);
	}

	/* new: annotate */
	g_hash_table_iter_init(&iter, now);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		g_autoptr(LatticeEventData) data = NULL;
		g_auto(GStrv) parts = NULL;

		if (g_hash_table_contains(fed, key))
			continue;
		parts = g_strsplit(value, "\n", 2);
		if (parts[0] == NULL || parts[1] == NULL)
			continue;
		data = lattice_event_data_new(key, parts[0], matrix_event_get_origin_server_ts(event),
		                              LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_ANNOTATION, target, parts[1]);
		lattice_convert_reaction_name(data, matrix_room_get_timeline(rb->room), key);
		lattice_timeline_model_append_event(rb->timeline, data);
		g_hash_table_insert(fed, g_strdup(key), g_strdup(value));
	}
}

/* Applies the relations matrix-glib aggregated onto @event. */
static void
apply_relations(
	RoomBridge  *rb,
	MatrixEvent *event
){
	g_autoptr(LatticeEventData) edit = NULL;

	edit = lattice_convert_edit(rb->room, event);
	if (edit != NULL)
		lattice_timeline_model_append_event(rb->timeline, edit);
	sync_reactions(rb, event);
}

/* Whether @event is a thread reply kept out of the main timeline. */
static gboolean
thread_reply_hidden(
	RoomBridge  *rb,
	MatrixEvent *event
){
	return lattice_bridge_thread_root_of(event) != NULL &&
	       !config_bool(rb->bridge, "ui.thread_replies_in_timeline");
}

/* The send state of a matrix echo, in lattice terms (into the model). */
static void
apply_echo_state(
	RoomBridge  *rb,
	MatrixEvent *echo
){
	LatticeMatrixBridge *self;
	const gchar *txn;

	self = rb->bridge;
	txn = lattice_txn_for(self, echo);
	if (txn == NULL)
		return;
	/* a thread reply's echo lives in its thread view (and inline, maybe) */
	lattice_bridge_threads_apply_echo(rb->threads, echo, txn);
	if (rb->timeline == NULL || thread_reply_hidden(rb, echo))
		return;
	switch (matrix_event_get_send_state(echo))
	{
	case MATRIX_SEND_STATE_FAILED:
	{
		g_autofree gchar *reason = lattice_matrix_bridge_describe_send_error(matrix_event_get_send_error(echo));

		lattice_timeline_model_set_send_failed(rb->timeline, txn, reason);
		lattice_timeline_model_set_held(rb->timeline, txn, lattice_matrix_bridge_held_state_internal(self, echo));
		break;
	}
	case MATRIX_SEND_STATE_CANCELLED:
		lattice_timeline_model_remove_local_echo(rb->timeline, txn);
		break;
	case MATRIX_SEND_STATE_SENT:
		/* the echo now has its event id: it becomes the real row.  Not
		 * while it still has its "$local." id: that is matrix-glib
		 * handing the row to the server's copy (it came through sync
		 * before the send's answer), which takes the row over by its
		 * transaction id right after; giving the row the local id first
		 * made the server's copy a second row */
		if (matrix_event_get_event_id(echo) != NULL && !g_str_has_prefix(matrix_event_get_event_id(echo), "$local."))
		{
			g_autoptr(LatticeEventData) data = lattice_convert_event(rb->room, echo, TRUE);

			if (data != NULL)
			{
				lattice_event_data_set_txn_id(data, txn);
				lattice_timeline_model_append_event(rb->timeline, data);
			}
		}
		break;
	case MATRIX_SEND_STATE_QUEUED:
	case MATRIX_SEND_STATE_SENDING:
	case MATRIX_SEND_STATE_NONE:
	default:
		lattice_timeline_model_set_send_state(rb->timeline, txn, LATTICE_SEND_STATE_SENDING);
		break;
	}
}

/* A local echo: make sure the model shows it, in the right state. */
static void
feed_echo(
	RoomBridge  *rb,
	MatrixEvent *echo
){
	const gchar *txn;

	txn = lattice_txn_for(rb->bridge, echo);
	if (txn == NULL)
		return;
	if (lattice_timeline_model_lookup_txn(rb->timeline, txn) == NULL)
	{
		g_autoptr(LatticeEventData) data = lattice_convert_event(rb->room, echo, TRUE);

		if (data == NULL)
			return;
		g_clear_pointer(&data->event_id, g_free);
		lattice_event_data_set_txn_id(data, txn);
		lattice_timeline_model_add_local_echo(rb->timeline, data);
	}
	apply_echo_state(rb, echo);
}

/*
 * feed_event:
 *
 * One timeline event into the model: a row (appended, or prepended for
 * back-pagination; an event already there is reloaded in place), then
 * its edit and reactions.
 */
/*
 * utd_backup_detail:
 *
 * What an "Unable to decrypt" row says while its key is missing, from
 * the key backup's side (matrix-glib asks the backup for the one key by
 * itself): being looked up, not in the backup, the backup unreachable,
 * or, with no backup key on this device, how to get one.  NULL leaves
 * the converter's reason.
 */
static const gchar *
utd_backup_detail(
	RoomBridge  *rb,
	MatrixEvent *event
){
	MatrixCryptoMachine *machine;
	MatrixEncryptedEvent *encrypted;
	const GError *failure;

	if (!MATRIX_IS_ENCRYPTED_EVENT(event))
		return NULL;
	encrypted = MATRIX_ENCRYPTED_EVENT(event);
	if (matrix_encrypted_event_get_decrypted(encrypted) != NULL)
		return NULL;
	failure = matrix_encrypted_event_get_decryption_error(encrypted);
	if (failure == NULL || failure->domain != MATRIX_ERROR ||
	    (failure->code != MATRIX_ERROR_KEY && failure->code != MATRIX_ERROR_UNKNOWN_MESSAGE_INDEX))
		return NULL;
	machine = lattice_account_get_crypto_internal(rb->bridge->account);
	if (machine == NULL)
		return NULL;
	switch (matrix_crypto_machine_get_backup_lookup(machine, matrix_room_get_room_id(rb->room),
	                                                matrix_encrypted_event_get_session_id(encrypted)))
	{
	case MATRIX_BACKUP_LOOKUP_PENDING:
		return "Looking for the key in your key backup\xe2\x80\xa6";
	case MATRIX_BACKUP_LOOKUP_NOT_FOUND:
		return "The key is not in your key backup; it may still come from another of your sessions "
		       "(Retry decryption asks the backup again)";
	case MATRIX_BACKUP_LOOKUP_FAILED:
		return "Your key backup could not be asked for the key; it is asked again when the message is shown again";
	case MATRIX_BACKUP_LOOKUP_NONE:
	default:
		break;
	}
	if (!matrix_crypto_machine_has_backup_key(machine))
		return "The key has not arrived. To read messages from before this session, verify it with another "
		       "of your sessions or restore your key backup (Security & Privacy)";
	return NULL;
}

/* An encrypted event, or the one that turned encryption on: from there
 * on, a message in clear text does not belong. */
static gboolean
starts_secrecy(
	MatrixEvent *event
){
	return MATRIX_IS_ENCRYPTED_EVENT(event) ||
	       (matrix_event_is_state(event) && g_strcmp0(matrix_event_get_event_type(event), "m.room.encryption") == 0);
}

/* Remembers a clear-text message that comes after encrypted ones, however
 * old it claims to be (its time is the homeserver's word). */
static void
note_cleartext(
	RoomBridge  *rb,
	MatrixEvent *event,
	gboolean     at_start
){
	const gchar *event_id = matrix_event_get_event_id(event);

	if ((at_start ? rb->feed_late : rb->secret_seen) && event_id != NULL &&
	    lattice_convert_may_be_cleartext(rb->room, event) &&
	    /* one that is loaded was judged when it came */
	    (at_start || lattice_timeline_model_lookup(rb->timeline, event_id, NULL) == NULL))
		g_hash_table_add(rb->cleartext, g_strdup(event_id));
	if (starts_secrecy(event))
		rb->secret_seen = TRUE;
}

static void
feed_event(
	RoomBridge  *rb,
	MatrixEvent *event,
	gboolean     at_start
){
	g_autoptr(LatticeEventData) data = NULL;
	const gchar *txn;

	lattice_matrix_bridge_register_media_internal(rb->bridge, event);
	if (rb->timeline == NULL)
		return;
	note_cleartext(rb, event, at_start);
	/* poll tallies and live-location positions (lattice-bridge-polls.c) */
	lattice_bridge_polls_feed(rb->polls, event);
	/* games: start rows and their actions (lattice-bridge-games.c) */
	lattice_bridge_games_feed(rb->games, event);
	/* thread replies live in their thread view unless shown inline too */
	if (thread_reply_hidden(rb, event))
	{
		if (!matrix_event_is_local_echo(event))
			lattice_bridge_threads_feed(rb->threads, event);
		return;
	}
	/* an echo has a placeholder id until the server confirmed it */
	if (matrix_event_is_local_echo(event) && matrix_event_get_send_state(event) != MATRIX_SEND_STATE_SENT)
	{
		feed_echo(rb, event);
		return;
	}
	data = lattice_convert_event(rb->room, event, config_bool(rb->bridge, "ui.show_hidden_events"));
	if (data == NULL)
		return;
	if (matrix_event_get_event_id(event) != NULL &&
	    g_hash_table_contains(rb->cleartext, matrix_event_get_event_id(event)))
		lattice_convert_warn_cleartext(data);
	if (utd_backup_detail(rb, event) != NULL)
		lattice_event_data_set_verification_detail(data, utd_backup_detail(rb, event));
	txn = lattice_txn_for(rb->bridge, event);
	if (txn != NULL)
		lattice_event_data_set_txn_id(data, txn);
	if (at_start)
		lattice_timeline_model_prepend_event(rb->timeline, data);
	else
		lattice_timeline_model_append_event(rb->timeline, data);
	maybe_preview(rb, data);
	apply_relations(rb, event);
	/* a thread root (or an inline reply) is shown in its thread view too */
	lattice_bridge_threads_feed(rb->threads, event);
}

/* The receipts of everyone but us, and the fully-read marker. */
static void
sync_receipts(
	RoomBridge *rb
){
	g_autoptr(GListModel) members = NULL;
	const gchar *own;
	guint i;
	guint n;

	if (rb->timeline == NULL)
		return;
	own = own_user_id(rb->bridge);
	members = g_object_ref(matrix_room_get_members(rb->room));
	n = g_list_model_get_n_items(members);
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixRoomMember) member = g_list_model_get_item(members, i);
		const gchar *user_id;
		const gchar *event_id;

		user_id = matrix_room_member_get_user_id(member);
		if (g_strcmp0(user_id, own) == 0)
			continue;
		event_id = matrix_room_get_user_receipt(rb->room, user_id, MATRIX_RECEIPT_TYPE_READ);
		if (event_id != NULL)
			lattice_timeline_model_set_receipt(rb->timeline, user_id, event_id);
	}
	lattice_timeline_model_set_fully_read(rb->timeline, matrix_room_get_fully_read(rb->room));
}

/* Rebuilds the model from the matrix timeline (gaps, odd splices). */
static void
resync(
	RoomBridge *rb
){
	guint i;
	guint w;

	if (rb->timeline == NULL)
		return;

	lattice_timeline_model_clear(rb->timeline);
	g_hash_table_remove_all(rb->fed_reactions);
	/* the whole timeline again, oldest first */
	rb->secret_seen = FALSE;
	/* everything at once: the rows are worked out one time, not per event */
	lattice_timeline_model_freeze_internal(rb->timeline);
	/* identity-reset rows go back where they happened, by time */
	w = 0;
	for (i = 0; i < rb->mirror->len; i++)
	{
		gint64 ts = matrix_event_get_origin_server_ts(rb->mirror->pdata[i]);

		while (rb->warnings != NULL && w < rb->warnings->len &&
		       ((LatticeEventData *)rb->warnings->pdata[w])->timestamp_ms < ts)
			lattice_timeline_model_append_event(rb->timeline, rb->warnings->pdata[w++]);
		feed_event(rb, rb->mirror->pdata[i], FALSE);
	}
	while (rb->warnings != NULL && w < rb->warnings->len)
		lattice_timeline_model_append_event(rb->timeline, rb->warnings->pdata[w++]);
	sync_receipts(rb);
	lattice_timeline_model_thaw_internal(rb->timeline);
}

/* ── notifications and plugin hooks ──────────────────────────────────── */

/* Whether @body names the user (user id, or display name as a word). */
static gboolean
mentions_me(
	const gchar *body,
	const gchar *user_id,
	const gchar *display_name
){
	g_autofree gchar *lower_body = NULL;
	g_autofree gchar *lower_name = NULL;
	const gchar *hit;
	gsize len;

	if (body == NULL)
		return FALSE;
	if (user_id != NULL && strstr(body, user_id) != NULL)
		return TRUE;
	if (display_name == NULL || g_utf8_strlen(display_name, -1) < 2)
		return FALSE;
	lower_body = g_utf8_casefold(body, -1);
	lower_name = g_utf8_casefold(display_name, -1);
	len = strlen(lower_name);
	for (hit = strstr(lower_body, lower_name); hit != NULL; hit = strstr(hit + 1, lower_name))
	{
		gboolean start_ok;
		gboolean end_ok;

		start_ok = (hit == lower_body) || !g_unichar_isalnum(g_utf8_get_char(g_utf8_prev_char(hit)));
		end_ok = (hit[len] == '\0') || !g_unichar_isalnum(g_utf8_get_char(hit + len));
		if (start_ok && end_ok)
			return TRUE;
	}
	return FALSE;
}

/* The MESSAGE_RECEIVED hook: ids, sender and plain body, never secrets. */
static void
dispatch_message_hook(
	RoomBridge  *rb,
	MatrixEvent *event
){
	LatticePluginManager *plugins;
	MatrixEvent *effective;
	GVariantDict dict;
	g_autofree gchar *name = NULL;

	plugins = bridge_plugins(rb->bridge);
	if (plugins == NULL)
		return;
	effective = lattice_convert_effective_event(event);
	if (!MATRIX_IS_MESSAGE_EVENT(effective))
		return;
	name = lattice_convert_sender_name(rb->room, matrix_event_get_sender(event));
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "room_id", "s", rb->room_id);
	g_variant_dict_insert(&dict, "event_id", "s", matrix_event_get_event_id(event));
	g_variant_dict_insert(&dict, "sender", "s", matrix_event_get_sender(event));
	g_variant_dict_insert(&dict, "name", "s", name);
	if (matrix_message_event_get_body(MATRIX_MESSAGE_EVENT(effective)) != NULL)
		g_variant_dict_insert(&dict, "body", "s", matrix_message_event_get_body(MATRIX_MESSAGE_EVENT(effective)));
	lattice_plugin_manager_dispatch(plugins, LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED, g_variant_dict_end(&dict));
}

/*
 * notify_message:
 *
 * Builds and shows one notification.  The body is included only with
 * notifications.show_content, and only for content that is not still
 * encrypted (a decrypted message may show; an undecryptable one never).
 * The sound plays when notifications.sound is on and the push rule that
 * matched asked for one.
 */
static void
notify_message(
	RoomBridge                *rb,
	MatrixEvent               *event,
	LatticeNotificationReason  reason,
	gboolean                   rule_sound
){
	LatticeNotifier *notifier;
	MatrixEvent *effective;
	g_autoptr(LatticeNotification) notification = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sender = NULL;
	g_autofree gchar *room_name = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *body = NULL;
	const gchar *event_id;

	/* never twice for one event (late decryption, a re-announced item) */
	event_id = matrix_event_get_event_id(event);
	if (event_id == NULL || g_hash_table_contains(rb->notified, event_id))
		return;
	if (g_hash_table_size(rb->notified) >= LATTICE_BRIDGE_MAX_NOTIFIED)
		g_hash_table_remove_all(rb->notified);
	g_hash_table_add(rb->notified, g_strdup(event_id));

	notifier = bridge_notifier(rb->bridge);
	if (notifier == NULL)
		return;
	/* the app lock is closed: nothing about the message leaves */
	if (bridge_manager(rb->bridge) != NULL &&
	    lattice_account_manager_get_content_locked_internal(bridge_manager(rb->bridge)))
	{
		notification = lattice_notification_new(lattice_account_get_user_id(rb->bridge->account), rb->room_id,
		                                         event_id, "New message", NULL, reason);
		lattice_notification_set_sound(notification,
		                               rule_sound && config_bool(rb->bridge, "notifications.sound"));
		if (!lattice_notifier_show(notifier, notification, &error))
			g_debug("notification not shown: %s", error->message);
		return;
	}
	sender = lattice_convert_sender_name(rb->room, matrix_event_get_sender(event));
	room_name = lattice_convert_clean_line(matrix_room_get_display_name(rb->room), 64);
	if (matrix_room_is_direct(rb->room) || g_strcmp0(sender, room_name) == 0)
		title = g_strdup(sender);
	else
		title = g_strdup_printf("%s in %s", sender, room_name);

	effective = lattice_convert_effective_event(event);
	if (config_bool(rb->bridge, "notifications.show_content") && MATRIX_IS_MESSAGE_EVENT(effective))
	{
		const gchar *text;

		text = matrix_message_event_get_body(MATRIX_MESSAGE_EVENT(effective));
		if (text != NULL)
			body = lattice_convert_clean_line(text, 200);
	}
	notification = lattice_notification_new(lattice_account_get_user_id(rb->bridge->account), rb->room_id,
	                                         event_id, title, body, reason);
	lattice_notification_set_sound(notification, rule_sound && config_bool(rb->bridge, "notifications.sound"));
	/* the text for AI triage (when it is on for this room's kind), whether
	 * or not the notification shows it; never shown, wiped with it */
	if (MATRIX_IS_MESSAGE_EVENT(effective) && matrix_message_event_get_body(MATRIX_MESSAGE_EVENT(effective)) != NULL)
	{
		g_autofree gchar *text = lattice_convert_clean_line(
			matrix_message_event_get_body(MATRIX_MESSAGE_EVENT(effective)), 2000);

		lattice_notification_set_triage_text(notification, text);
	}
	if (!lattice_notifier_show(notifier, notification, &error))
		g_debug("notification not shown: %s", error->message);
}

/* Whether @event is encrypted and its plaintext has not arrived yet. */
static gboolean
awaits_key(
	MatrixEvent *event
){
	return MATRIX_IS_ENCRYPTED_EVENT(event) && matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(event)) == NULL;
}

/* Whether a message names the user (m.mentions, else id or name in the body). */
static gboolean
event_mentions_me(
	RoomBridge  *rb,
	MatrixEvent *event
){
	MatrixEvent *effective;
	const gchar *own;
	g_autofree gchar *own_name = NULL;
	g_auto(GStrv) ids = NULL;

	effective = lattice_convert_effective_event(event);
	if (!MATRIX_IS_MESSAGE_EVENT(effective))
		return FALSE;
	own = own_user_id(rb->bridge);
	ids = matrix_message_event_get_mentioned_user_ids(MATRIX_MESSAGE_EVENT(effective));
	if (ids != NULL && g_strv_contains((const gchar * const *)ids, own))
		return TRUE;
	if (matrix_message_event_has_mentions(MATRIX_MESSAGE_EVENT(effective)))
		return FALSE;
	own_name = lattice_convert_sender_name(rb->room, own);
	return mentions_me(matrix_message_event_get_body(MATRIX_MESSAGE_EVENT(effective)), own, own_name);
}

static gchar **spaces_of(LatticeMatrixBridge *self, RoomBridge *rb);

/*
 * in_muted_space:
 *
 * Whether the room is in a space of notifications.muted_spaces, or in a
 * space that is in one.  Spaces are strangers' state and may contain each
 * other: each is looked at once.
 */
static gboolean
in_muted_space(
	RoomBridge *rb
){
	LatticeMatrixBridge *self = rb->bridge;
	LatticeConfig *config = bridge_config(self);
	g_auto(GStrv) muted = NULL;
	g_autoptr(GHashTable) seen = NULL;
	g_autoptr(GQueue) queue = NULL;
	RoomBridge *at;

	muted = config != NULL ? lattice_config_get_string_list(config, "notifications.muted_spaces") : NULL;
	if (muted == NULL || muted[0] == NULL)
		return FALSE;
	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	queue = g_queue_new();
	g_queue_push_tail(queue, rb);
	while ((at = g_queue_pop_head(queue)) != NULL)
	{
		g_auto(GStrv) parents = spaces_of(self, at);
		guint i;

		for (i = 0; parents[i] != NULL; i++)
		{
			RoomBridge *space;

			if (g_strv_contains((const gchar * const *)muted, parents[i]))
				return TRUE;
			if (!g_hash_table_add(seen, g_strdup(parents[i])))
				continue;
			space = g_hash_table_lookup(self->room_bridges, parents[i]);
			if (space != NULL)
				g_queue_push_tail(queue, space);
		}
	}
	return FALSE;
}

/* Whether the room itself is in notifications.muted_rooms. */
static gboolean
is_muted_room(
	RoomBridge *rb
){
	LatticeConfig *config = bridge_config(rb->bridge);
	g_auto(GStrv) muted = config != NULL ? lattice_config_get_string_list(config, "notifications.muted_rooms") : NULL;

	return muted != NULL && g_strv_contains((const gchar * const *)muted, rb->room_id);
}

/*
 * decide:
 *
 * The notification an event deserves, from the account's push rules
 * (matrix-glib's evaluator, on the plaintext when the event was
 * decrypted): -1 for none, else the reason.  A direct chat is DIRECT; a
 * highlighting rule is MENTION when the message names the user, else
 * HIGHLIGHT (keywords, @room); any other notifying rule is MESSAGE, which
 * notifications.mentions_only drops.  Nothing in a room or a space muted
 * on this device notifies (notifications.muted_rooms, .muted_spaces).
 *
 * Room-specific rules (the mute override, room rules) are matrix-glib's:
 * since v0.6.2 its evaluator falls back to the room's id for events
 * from /sync, which carry none.
 */
static gint
decide(
	RoomBridge  *rb,
	MatrixEvent *event,
	gboolean    *sound
){
	LatticeMatrixBridge *self;
	MatrixPushRules *rules;
	g_autoptr(MatrixPushResult) result = NULL;
	gboolean notify;
	gboolean highlight;

	self = rb->bridge;
	*sound = FALSE;
	if (self->client == NULL)
		return -1;
	rules = matrix_client_get_push_rules(self->client);
	result = matrix_push_rules_evaluate(rules, event, rb->room, own_user_id(self));
	if (result == NULL)
		return -1;
	notify = matrix_push_result_get_notify(result);
	highlight = matrix_push_result_get_highlight(result);
	*sound = (matrix_push_result_get_sound(result) != NULL);
	if (!notify || is_muted_room(rb) || in_muted_space(rb))
	{
		*sound = FALSE;
		return -1;
	}
	if (matrix_room_is_direct(rb->room))
		return LATTICE_NOTIFICATION_REASON_DIRECT;
	if (highlight)
		return event_mentions_me(rb, event) ? LATTICE_NOTIFICATION_REASON_MENTION
		                                    : LATTICE_NOTIFICATION_REASON_HIGHLIGHT;
	if (config_bool(self, "notifications.mentions_only"))
		return -1;
	return LATTICE_NOTIFICATION_REASON_MESSAGE;
}

/* ── encrypted messages waiting for their key ────────────────────────── */

typedef struct
{
	MatrixEvent *event;     /* ref */
	gint64       deadline;  /* monotonic, microseconds */
} AwaitingKey;

static void
awaiting_key_free(
	gpointer data
){
	AwaitingKey *a;

	a = data;
	g_object_unref(a->event);
	g_free(a);
}

static gboolean on_awaiting_timeout(gpointer user_data);

/* (Re)arms the room's timer for its earliest deadline. */
static void
schedule_awaiting(
	RoomBridge *rb
){
	gint64 earliest;
	gint64 now;
	guint i;

	if (rb->awaiting_id != 0)
	{
		g_source_remove(rb->awaiting_id);
		rb->awaiting_id = 0;
	}
	if (rb->awaiting_keys->len == 0)
		return;
	earliest = G_MAXINT64;
	for (i = 0; i < rb->awaiting_keys->len; i++)
		earliest = MIN(earliest, ((AwaitingKey *)rb->awaiting_keys->pdata[i])->deadline);
	now = g_get_monotonic_time();
	rb->awaiting_id = g_timeout_add((guint)MAX((earliest - now) / 1000, 0) + 1, on_awaiting_timeout, rb);
}

/*
 * settle_awaiting:
 *
 * Judges the waiting messages whose plaintext arrived, and those whose
 * wait ran out, as they are then:
 * a late key lets keyword and room-level rules see the text; a key that
 * never comes leaves the server's view (.m.rule.encrypted).  Each is a
 * batch of its own: MESSAGE notifies too.
 */
static void
settle_awaiting(
	RoomBridge *rb
){
	gint64 now;
	guint i;

	now = g_get_monotonic_time();
	for (i = rb->awaiting_keys->len; i > 0; i--)
	{
		AwaitingKey *a = rb->awaiting_keys->pdata[i - 1];
		gboolean sound;
		gint reason;

		if (awaits_key(a->event) && now < a->deadline)
			continue;
		if (config_bool(rb->bridge, "notifications.enabled"))
		{
			reason = decide(rb, a->event, &sound);
			if (reason >= 0)
				notify_message(rb, a->event, (LatticeNotificationReason)reason, sound);
		}
		g_ptr_array_remove_index(rb->awaiting_keys, i - 1);
	}
	schedule_awaiting(rb);
}

static gboolean
on_awaiting_timeout(
	gpointer user_data
){
	RoomBridge *rb;

	rb = user_data;
	rb->awaiting_id = 0;
	settle_awaiting(rb);
	return G_SOURCE_REMOVE;
}

/* Parks a still-encrypted live message until its key or its deadline. */
static void
await_key(
	RoomBridge  *rb,
	MatrixEvent *event
){
	AwaitingKey *a;
	guint i;

	for (i = 0; i < rb->awaiting_keys->len; i++)
		if (((AwaitingKey *)rb->awaiting_keys->pdata[i])->event == event)
			return;
	if (rb->awaiting_keys->len >= LATTICE_BRIDGE_MAX_AWAITING)
		return;
	a = g_new0(AwaitingKey, 1);
	a->event = g_object_ref(event);
	a->deadline = g_get_monotonic_time() + (gint64)LATTICE_BRIDGE_DECRYPT_WAIT_MS * 1000;
	g_ptr_array_add(rb->awaiting_keys, a);
	schedule_awaiting(rb);
}

/*
 * flush_notifications:
 *
 * At the end of a sync batch, decides which of the room's new live
 * messages notify (docs/accounts/index.org, "Notifications"):
 *
 *   - never with notifications.enabled off, never for own messages;
 *   - the account's push rules decide, evaluated by matrix-glib on the
 *     plaintext: a message still encrypted waits up to
 *     LATTICE_BRIDGE_DECRYPT_WAIT_MS for its key (settle_awaiting());
 *   - DIRECT, MENTION and HIGHLIGHT notify for every such message;
 *   - MESSAGE (unless notifications.mentions_only) for the newest one of
 *     the batch only;
 *   - at most LATTICE_BRIDGE_MAX_NOTIFY_PER_BATCH per room and batch, and
 *     never twice for one event.
 */
static void
flush_notifications(
	RoomBridge *rb
){
	LatticeMatrixBridge *self;
	MatrixEvent *last_message;
	gboolean last_sound;
	guint shown;
	guint i;

	self = rb->bridge;
	rb->seen_highlight = matrix_room_get_highlight_count(rb->room);
	rb->seen_notification = matrix_room_get_notification_count(rb->room);
	if (rb->pending_notify->len == 0)
		return;
	if (!config_bool(self, "notifications.enabled"))
	{
		g_ptr_array_set_size(rb->pending_notify, 0);
		return;
	}

	last_message = NULL;
	last_sound = FALSE;
	shown = 0;
	for (i = 0; i < rb->pending_notify->len && shown < LATTICE_BRIDGE_MAX_NOTIFY_PER_BATCH; i++)
	{
		MatrixEvent *event;
		gboolean sound;
		gint reason;

		event = rb->pending_notify->pdata[i];
		if (awaits_key(event))
		{
			await_key(rb, event);
			continue;
		}
		reason = decide(rb, event, &sound);
		if (reason < 0)
			continue;
		if (reason == LATTICE_NOTIFICATION_REASON_MESSAGE)
		{
			last_message = event;
			last_sound = sound;
			continue;
		}
		notify_message(rb, event, (LatticeNotificationReason)reason, sound);
		shown++;
	}
	if (last_message != NULL && shown < LATTICE_BRIDGE_MAX_NOTIFY_PER_BATCH)
		notify_message(rb, last_message, LATTICE_NOTIFICATION_REASON_MESSAGE, last_sound);
	g_ptr_array_set_size(rb->pending_notify, 0);
}

/* A live event appended by sync: hooks now, notification at batch end. */
static void
live_event(
	RoomBridge  *rb,
	MatrixEvent *event
){
	if (matrix_event_is_local_echo(event) || matrix_event_get_event_id(event) == NULL ||
	    !lattice_convert_is_message(event))
		return;
	dispatch_message_hook(rb, event);
	if (g_strcmp0(matrix_event_get_sender(event), own_user_id(rb->bridge)) == 0)
		return;
	if (rb->pending_notify->len < 100)
		g_ptr_array_add(rb->pending_notify, g_object_ref(event));
}

/* ── URL previews (security.url_previews) ────────────────────────────── */

/* the most previews (and failures) remembered per session */
#define LATTICE_BRIDGE_MAX_PREVIEWS (256)

/* A failed preview is remembered as this object, so it is not asked again. */
static GObject *
preview_failed_marker(void)
{
	static GObject *marker;

	if (g_once_init_enter_pointer(&marker))
		g_once_init_leave_pointer(&marker, g_object_new(G_TYPE_OBJECT, NULL));
	return marker;
}

typedef struct
{
	LatticeMatrixBridge *self;   /* ref */
	gchar               *url;
} PreviewJob;

static void
on_url_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PreviewJob *job;
	LatticeMatrixBridge *self;
	g_autoptr(MatrixUrlPreview) preview = NULL;
	g_autoptr(LatticeUrlPreview) shown = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	gchar *key = NULL;
	guint i;

	job = user_data;
	self = job->self;
	preview = matrix_media_manager_get_url_preview_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	if (preview != NULL)
		shown = lattice_url_preview_new(job->url, matrix_url_preview_get_title(preview),
		                                matrix_url_preview_get_description(preview),
		                                matrix_url_preview_get_site_name(preview),
		                                matrix_url_preview_get_image_url(preview),
		                                matrix_url_preview_get_image_width(preview),
		                                matrix_url_preview_get_image_height(preview));
	else
		g_debug("no link preview: %s", error->message);
	if (g_hash_table_size(self->previews) >= LATTICE_BRIDGE_MAX_PREVIEWS)
		g_hash_table_remove_all(self->previews);
	g_hash_table_replace(self->previews, g_strdup(job->url),
	                     shown != NULL ? g_object_ref(G_OBJECT(shown)) : g_object_ref(preview_failed_marker()));
	if (g_hash_table_steal_extended(self->preview_waiting, job->url, (gpointer *)&key, (gpointer *)&waiting))
		g_free(key);
	for (i = 0; shown != NULL && !self->shut_down && waiting != NULL && i < waiting->len; i++)
	{
		g_auto(GStrv) parts = g_strsplit(waiting->pdata[i], "\n", 2);
		RoomBridge *rb = (parts[0] != NULL && parts[1] != NULL) ? lookup_room(self, parts[0]) : NULL;

		/* the room may have turned encrypted meanwhile: never then */
		if (rb != NULL && !matrix_room_is_encrypted(rb->room))
			lattice_timeline_model_set_url_preview(rb->timeline, parts[1], shown);
	}
	g_object_unref(job->self);
	g_free(job->url);
	g_free(job);
}

/*
 * maybe_preview:
 *
 * security.url_previews: the first link of a message in an unencrypted
 * room is previewed through the homeserver (matrix-glib's
 * MatrixUrlPreview), once per link per session; rows with the same link
 * share the answer.  Never in an encrypted room: lattice does not ask,
 * and matrix-glib refuses as well.
 */
static void
maybe_preview(
	RoomBridge             *rb,
	const LatticeEventData *data
){
	LatticeMatrixBridge *self;
	MatrixMediaManager *media;
	g_autofree gchar *url = NULL;
	GObject *cached;
	GPtrArray *waiting;
	PreviewJob *job;

	self = rb->bridge;
	if (self->client == NULL || !config_bool(self, "security.url_previews") || matrix_room_is_encrypted(rb->room))
		return;
	if (data->event_id == NULL || data->event_id[0] != '$' ||
	    (data->kind != LATTICE_TIMELINE_ITEM_KIND_TEXT && data->kind != LATTICE_TIMELINE_ITEM_KIND_NOTICE &&
	     data->kind != LATTICE_TIMELINE_ITEM_KIND_EMOTE))
		return;
	url = lattice_url_preview_find_link(data->body);
	if (url == NULL)
		return;
	cached = g_hash_table_lookup(self->previews, url);
	if (cached != NULL)
	{
		if (cached != preview_failed_marker())
			lattice_timeline_model_set_url_preview(rb->timeline, data->event_id, LATTICE_URL_PREVIEW(cached));
		return;
	}
	waiting = g_hash_table_lookup(self->preview_waiting, url);
	if (waiting != NULL)
	{
		if (waiting->len < 64)
			g_ptr_array_add(waiting, g_strdup_printf("%s\n%s", rb->room_id, data->event_id));
		return;
	}
	waiting = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(waiting, g_strdup_printf("%s\n%s", rb->room_id, data->event_id));
	g_hash_table_insert(self->preview_waiting, g_strdup(url), waiting);
	media = matrix_client_get_media_manager(self->client);
	/* matrix-glib asks only when the client allows it: the option says so */
	matrix_media_manager_set_allow_url_previews(media, TRUE);
	job = g_new0(PreviewJob, 1);
	job->self = g_object_ref(self);
	job->url = g_steal_pointer(&url);
	matrix_media_manager_get_url_preview_async(media, job->url, data->timestamp_ms, FALSE, NULL, on_url_preview, job);
}

/* ── the matrix timeline ─────────────────────────────────────────────── */

static void on_echo_state(GObject *object, GParamSpec *pspec, gpointer user_data);

/* A new echo: map its txn to the send in progress, follow its state. */
static void
watch_echo(
	RoomBridge  *rb,
	MatrixEvent *event
){
	LatticeMatrixBridge *self;
	const gchar *mtxn;

	self = rb->bridge;
	mtxn = matrix_event_get_transaction_id(event);
	if (mtxn == NULL)
		return;
	if (!g_hash_table_contains(self->txn_map, mtxn))
	{
		const gchar *ltxn;

		ltxn = (self->sending_txn != NULL) ? self->sending_txn : mtxn;
		g_hash_table_insert(self->txn_map, g_strdup(mtxn), g_strdup(ltxn));
		g_hash_table_replace(self->echoes, g_strdup(ltxn), g_object_ref(event));
		g_clear_pointer(&self->sending_txn, g_free);
	}
	g_signal_handlers_disconnect_by_func(event, on_echo_state, rb);
	g_signal_connect(event, "notify::send-state", G_CALLBACK(on_echo_state), rb);
}

static void
on_echo_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	apply_echo_state(user_data, MATRIX_EVENT(object));
}

static gboolean
mirror_contains(
	RoomBridge  *rb,
	MatrixEvent *event
){
	guint i;

	for (i = 0; i < rb->mirror->len; i++)
		if (rb->mirror->pdata[i] == event)
			return TRUE;
	return FALSE;
}

/*
 * on_timeline_items_changed:
 *
 * Mirrors the matrix timeline's splice, then translates it: appends and
 * prepends feed the model in order; an item re-announced in place
 * (edits, reactions, redaction, decryption, send state) is reloaded; an
 * echo replaced by its remote copy is taken over; removed echoes leave
 * the model; anything else (a gap reset) rebuilds it.
 */
static void
timeline_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	RoomBridge *rb;
	g_autoptr(GPtrArray) gone = NULL;
	guint n_old;
	guint i;
	gboolean same_objects;

	rb = user_data;
	n_old = rb->mirror->len;
	/* A change to a message that is in the timeline, but not announced yet
	 * (its session was verified, or its key came, while the batch was taken
	 * in).  The announcement follows, and brings it as it is by then.
	 * Taking the timeline over here would add the batch twice: the copies
	 * stayed at the end, and the room list showed the last of them for
	 * good, whatever came after. */
	if (removed > 0 && removed == added && position >= n_old)
		return;
	if (position + removed > n_old || n_old - removed + added > g_list_model_get_n_items(model))
	{
		/* out of step: start over from the model */
		g_ptr_array_set_size(rb->mirror, 0);
		for (i = 0; i < g_list_model_get_n_items(model); i++)
			g_ptr_array_add(rb->mirror, g_list_model_get_item(model, i));
		resync(rb);
		room_bridge_update_list(rb);
		return;
	}

	/* the mirror follows the splice exactly */
	gone = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < removed; i++)
		g_ptr_array_add(gone, g_ptr_array_steal_index(rb->mirror, position));
	for (i = 0; i < added; i++)
	{
		MatrixEvent *event = g_list_model_get_item(model, position + i);

		g_ptr_array_insert(rb->mirror, (gint)(position + i), event);
		if (matrix_event_is_local_echo(event))
			watch_echo(rb, event);
	}
	for (i = 0; i < gone->len; i++)
		if (!mirror_contains(rb, gone->pdata[i]))
			g_signal_handlers_disconnect_by_func(gone->pdata[i], on_echo_state, rb);

	/* live messages at the end of the timeline */
	if (rb->bridge->live && removed == 0 && position == n_old)
		for (i = 0; i < added; i++)
			live_event(rb, rb->mirror->pdata[position + i]);

	if (rb->timeline != NULL)
	{
		same_objects = (removed == added);
		for (i = 0; same_objects && i < removed; i++)
			if (gone->pdata[i] != rb->mirror->pdata[position + i])
				same_objects = FALSE;

		if (removed == 0 && position == n_old)
		{
			for (i = 0; i < added; i++)
				feed_event(rb, rb->mirror->pdata[position + i], FALSE);
		}
		else if (removed == 0 && position == 0)
		{
			guint secret = 0;

			/* a page of history: one change to the rows.  What comes
			 * after its first encrypted event should be, too */
			while (secret < added && !starts_secrecy(rb->mirror->pdata[secret]))
				secret++;
			lattice_timeline_model_freeze_internal(rb->timeline);
			for (i = added; i > 0; i--)
			{
				rb->feed_late = i - 1 > secret;
				feed_event(rb, rb->mirror->pdata[i - 1], TRUE);
			}
			lattice_timeline_model_thaw_internal(rb->timeline);
		}
		else if (removed == added)
		{
			/* in place: a reload, or an echo taken over by its remote copy */
			for (i = 0; i < added; i++)
				feed_event(rb, rb->mirror->pdata[position + i], FALSE);
			(void)same_objects;
		}
		else if (added == 0)
		{
			for (i = 0; i < gone->len; i++)
			{
				MatrixEvent *event = gone->pdata[i];
				const gchar *txn;

				if (mirror_contains(rb, event))
					continue;
				txn = lattice_txn_for(rb->bridge, event);
				if (txn != NULL && lattice_timeline_model_remove_local_echo(rb->timeline, txn))
					continue;
				if (matrix_event_get_event_id(event) != NULL && !matrix_event_is_local_echo(event))
					lattice_timeline_model_remove_event(rb->timeline, matrix_event_get_event_id(event));
			}
		}
		else
			resync(rb);
	}
	/* a re-announced item may be a waiting message that just decrypted */
	if (rb->awaiting_keys->len > 0)
		settle_awaiting(rb);
	room_bridge_update_list(rb);
}

/* Times the conversion for the per-batch debug line (on_synced()). */
static void
on_timeline_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	RoomBridge *rb;
	gint64 started;

	rb = user_data;
	started = g_get_monotonic_time();
	/* emptied: the homeserver skipped messages, the timeline starts again */
	if (removed > 0 && added == 0 && g_list_model_get_n_items(model) == 0)
	{
		rb->page_stale = rb->paginating;
		rb->holed = FALSE;
	}
	timeline_items_changed(model, position, removed, added, user_data);
	rb->bridge->debug_timeline_us += g_get_monotonic_time() - started;
	rb->bridge->debug_timeline++;
}


/* ── end-to-end encryption: shields, warnings, the send gate ─────────── */

/* The trust of @user_id, cached until their sessions change. */
static LatticeTrustLevel
user_trust(
	LatticeMatrixBridge *self,
	const gchar         *user_id
){
	gpointer cached;
	LatticeTrustLevel level;

	if (self->security == NULL || user_id == NULL)
		return LATTICE_TRUST_LEVEL_NONE;
	if (g_hash_table_lookup_extended(self->trust_cache, user_id, NULL, &cached))
		return (LatticeTrustLevel)(GPOINTER_TO_INT(cached) - 1);
	level = lattice_security_center_get_user_trust(self->security, user_id);
	g_hash_table_insert(self->trust_cache, g_strdup(user_id), GINT_TO_POINTER((gint)level + 1));
	return level;
}

/* Joined and invited members: the people who receive room keys. */
static GPtrArray *
key_recipients(
	RoomBridge *rb
){
	GPtrArray *ids;
	GListModel *members;
	guint i;

	ids = g_ptr_array_new_with_free_func(g_free);
	members = rb->mmembers;
	for (i = 0; members != NULL && i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(MatrixRoomMember) member = g_list_model_get_item(members, i);
		MatrixMembership membership = matrix_room_member_get_membership(member);

		if (membership == MATRIX_MEMBERSHIP_JOIN || membership == MATRIX_MEMBERSHIP_INVITE)
			g_ptr_array_add(ids, g_strdup(matrix_room_member_get_user_id(member)));
	}
	return ids;
}

/* Whether key_recipients() names everybody: the full list was loaded, or
 * is as long as the server says it is (members are lazy-loaded). */
static gboolean
knows_everybody(
	RoomBridge *rb,
	guint       n_recipients
){
	return rb->members_complete ||
	       n_recipients >= (guint64)matrix_room_get_joined_member_count(rb->room) +
	                       matrix_room_get_invited_member_count(rb->room);
}

/*
 * room_trust:
 *
 * An identity reset of anyone in the room outranks an unverified session,
 * which outranks "all verified".  A member whose sessions are not known
 * yet counts as unverified, and so does one who is not known: the shield
 * never claims more than is known.
 */
static LatticeTrustLevel
room_trust(
	RoomBridge *rb
){
	g_autoptr(GPtrArray) ids = NULL;
	LatticeTrustLevel worst;
	guint i;

	if (!matrix_room_is_encrypted(rb->room) || rb->bridge->security == NULL ||
	    lattice_security_center_get_crypto_state(rb->bridge->security) != LATTICE_CRYPTO_STATE_READY)
		return LATTICE_TRUST_LEVEL_NONE;
	ids = key_recipients(rb);
	worst = knows_everybody(rb, ids->len) ? LATTICE_TRUST_LEVEL_VERIFIED : LATTICE_TRUST_LEVEL_UNVERIFIED;
	for (i = 0; i < ids->len; i++)
	{
		LatticeTrustLevel level = user_trust(rb->bridge, ids->pdata[i]);

		if (level == LATTICE_TRUST_LEVEL_IDENTITY_CHANGED)
			return level;
		if (level != LATTICE_TRUST_LEVEL_VERIFIED)
			worst = LATTICE_TRUST_LEVEL_UNVERIFIED;
	}
	return worst;
}

/* Whether @user_id is in the room (joined or invited). */
static gboolean
room_has_member(
	RoomBridge  *rb,
	const gchar *user_id
){
	MatrixRoomMember *member;
	MatrixMembership membership;

	member = matrix_room_get_member(rb->room, user_id);
	if (member == NULL)
		return FALSE;
	membership = matrix_room_member_get_membership(member);
	return membership == MATRIX_MEMBERSHIP_JOIN || membership == MATRIX_MEMBERSHIP_INVITE;
}

/* Brings the member shields of one room up to date. */
static void
refresh_member_trust(
	RoomBridge *rb
){
	guint i;
	guint n;

	if (rb->members == NULL || !matrix_room_is_encrypted(rb->room))
		return;
	n = g_list_model_get_n_items(G_LIST_MODEL(rb->members));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(G_LIST_MODEL(rb->members), i);

		lattice_member_set_trust(m, user_trust(rb->bridge, lattice_member_get_user_id(m)));
	}
}

/*
 * unverified_sessions:
 *
 * The room's key recipients' sessions that are neither verified nor
 * blocked (this session excluded): an opaque key naming the set and one
 * line for the user.  NULL key when there are none.
 */
static void
unverified_sessions(
	RoomBridge  *rb,
	gchar      **key,
	gchar      **description
){
	LatticeMatrixBridge *self;
	MatrixCryptoMachine *machine;
	g_autoptr(GPtrArray) ids = NULL;
	g_autoptr(GPtrArray) parts = NULL;
	g_autoptr(GString) who = NULL;
	guint people;
	guint sessions;
	guint i;

	*key = NULL;
	*description = NULL;
	self = rb->bridge;
	machine = lattice_account_get_crypto_internal(self->account);
	if (machine == NULL || !matrix_room_is_encrypted(rb->room))
		return;
	ids = key_recipients(rb);
	parts = g_ptr_array_new_with_free_func(g_free);
	who = g_string_new(NULL);
	people = 0;
	sessions = 0;
	for (i = 0; i < ids->len; i++)
	{
		g_autoptr(GListModel) devices = matrix_crypto_machine_get_devices(machine, ids->pdata[i]);
		guint mine;
		guint j;

		mine = 0;
		for (j = 0; devices != NULL && j < g_list_model_get_n_items(devices); j++)
		{
			g_autoptr(MatrixDevice) device = g_list_model_get_item(devices, j);
			g_autofree gchar *session = NULL;

			if (matrix_device_is_verified(device) || matrix_device_is_blocked(device))
				continue;
			if (g_strcmp0(ids->pdata[i], own_user_id(self)) == 0 &&
			    g_strcmp0(matrix_device_get_device_id(device), matrix_crypto_machine_get_device_id(machine)) == 0)
				continue;
			/* the session by its key too: a device id that comes back
			 * with another key is another session, and asks again */
			session = g_strconcat((const gchar *)ids->pdata[i], "|", matrix_device_get_device_id(device), "|",
			                      matrix_device_get_ed25519_key(device) != NULL
			                      ? matrix_device_get_ed25519_key(device) : "", NULL);
			if (g_hash_table_contains(accepted_sessions(self), session))
				continue;
			g_ptr_array_add(parts, g_steal_pointer(&session));
			mine++;
		}
		if (mine == 0)
			continue;
		sessions += mine;
		if (++people <= 3)
		{
			g_autofree gchar *name = g_strcmp0(ids->pdata[i], own_user_id(self)) == 0
			                         ? g_strdup("you") : lattice_convert_sender_name(rb->room, ids->pdata[i]);

			if (who->len > 0)
				g_string_append(who, ", ");
			g_string_append_printf(who, "%s (%u)", name, mine);
		}
	}
	if (parts->len == 0)
		return;
	g_ptr_array_sort_values(parts, (GCompareFunc)g_strcmp0);
	g_ptr_array_add(parts, NULL);
	*key = g_strjoinv(",", (gchar **)parts->pdata);
	if (people > 3)
		g_string_append_printf(who, " and %u more", people - 3);
	*description = g_strdup_printf(sessions == 1
	                               ? "%u session in this room is not verified: %s. Send anyway, or verify first?"
	                               : "%u sessions in this room are not verified: %s. Send anyway, or verify first?",
	                               sessions, who->str);
}

/* The account's store key for the sessions "send anyway" accepted. */
#define ACCEPTED_SESSIONS_KEY "lattice.accepted_sessions"
#define MAX_ACCEPTED_SESSIONS (10000)

/*
 * accepted_sessions:
 *
 * The sessions the user accepted with "send anyway", "user|device|ed25519"
 * strings, kept in the account's store (encrypted at rest, beside the rest
 * of the account's state).  A file of our own would let anyone who can
 * write to it silence the warning; the store is the account's.  The set is
 * read on lattice's I/O thread when the bridge starts (load_accepted());
 * until then it holds only what was accepted this run, so the gate asks
 * rather than stays quiet.  Without a store (a test client), memory only.
 *
 * Returns: (transfer none): the set
 */
static GHashTable *
accepted_sessions(
	LatticeMatrixBridge *self
){
	if (self->accepted == NULL)
		self->accepted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	return self->accepted;
}

/* One read or write of the accepted set on the I/O thread. */
typedef struct
{
	MatrixStore *store;
	gchar       *json;   /* to write; NULL to read */
} AcceptedJob;

static void
accepted_job_free(
	gpointer data
){
	AcceptedJob *job = data;

	g_clear_object(&job->store);
	g_free(job->json);
	g_free(job);
}

/* Runs on lattice's I/O thread with its own store handle. */
static void
accepted_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	AcceptedJob *job = task_data;
	g_autoptr(MatrixStore) handle = NULL;
	g_autoptr(GError) error = NULL;
	gchar *json;

	(void)source;
	(void)cancellable;
	handle = matrix_store_open_thread_handle(job->store, &error);
	if (handle == NULL)
	{
		/* a memory store (tests, the demo): nothing kept across starts */
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	if (job->json != NULL)
	{
		if (!matrix_store_set_value(handle, ACCEPTED_SESSIONS_KEY, job->json, &error))
			g_warning("Could not store the accepted sessions: %s", error->message);
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	json = matrix_store_get_value(handle, ACCEPTED_SESSIONS_KEY, &error);
	if (json == NULL && error != NULL)
		g_warning("Could not read the accepted sessions: %s", error->message);
	g_task_return_pointer(task, json, g_free);
}

/* Writes the whole set on the I/O thread; ordered after any earlier job. */
static void
save_accepted(
	LatticeMatrixBridge *self
){
	MatrixStore *store;
	g_autoptr(JsonArray) array = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GTask) task = NULL;
	GHashTableIter iter;
	gpointer session;
	AcceptedJob *job;

	store = self->client != NULL ? matrix_client_get_store(self->client) : NULL;
	if (store == NULL)
		return;
	array = json_array_new();
	g_hash_table_iter_init(&iter, accepted_sessions(self));
	while (g_hash_table_iter_next(&iter, &session, NULL))
		json_array_add_string_element(array, session);
	node = json_node_new(JSON_NODE_ARRAY);
	json_node_take_array(node, g_steal_pointer(&array));
	job = g_new0(AcceptedJob, 1);
	job->store = g_object_ref(store);
	job->json = json_to_string(node, FALSE);
	task = g_task_new(NULL, NULL, NULL, NULL);
	g_task_set_task_data(task, job, accepted_job_free);
	lattice_io_run_in_thread(task, accepted_in_thread);
}

static void on_check_trust(LatticeChatController *controller, gpointer user_data);

/*
 * on_accepted_loaded:
 *
 * The stored set arrived: merged with anything accepted meanwhile (which
 * is then written back, so the early acceptances are not lost), and the
 * open composers re-check their gate.
 */
static void
on_accepted_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeMatrixBridge) self = user_data;
	g_autofree gchar *json = NULL;
	g_autoptr(JsonNode) root = NULL;
	GHashTable *set;
	guint i;

	(void)source;
	json = g_task_propagate_pointer(G_TASK(result), NULL);
	self->accepted_loaded = TRUE;
	if (self->shut_down)
		return;
	set = accepted_sessions(self);
	root = json != NULL ? json_from_string(json, NULL) : NULL;
	if (root != NULL && JSON_NODE_HOLDS_ARRAY(root))
		for (i = 0; i < json_array_get_length(json_node_get_array(root)) &&
		            g_hash_table_size(set) < MAX_ACCEPTED_SESSIONS; i++)
		{
			JsonNode *item = json_array_get_element(json_node_get_array(root), i);
			const gchar *session = JSON_NODE_HOLDS_VALUE(item) ? json_node_get_string(item) : NULL;

			/* "user|device|key", no separators inside the parts */
			if (session != NULL && strlen(session) < 1024 && g_utf8_validate(session, -1, NULL) &&
			    strchr(session, ',') == NULL)
				g_hash_table_add(set, g_strdup(session));
		}
	if (self->accepted_dirty)
		save_accepted(self);
	self->accepted_dirty = FALSE;
	for (i = 0; i < self->controllers->len; i++)
		if (self->controllers->pdata[i] != NULL)
			on_check_trust(self->controllers->pdata[i], self);
}

/* Starts the read of the stored set (once, when the bridge is made). */
static void
load_accepted(
	LatticeMatrixBridge *self
){
	MatrixStore *store;
	g_autoptr(GTask) task = NULL;
	AcceptedJob *job;

	store = self->client != NULL ? matrix_client_get_store(self->client) : NULL;
	if (store == NULL)
	{
		self->accepted_loaded = TRUE;
		return;
	}
	job = g_new0(AcceptedJob, 1);
	job->store = g_object_ref(store);
	task = g_task_new(NULL, NULL, on_accepted_loaded, g_object_ref(self));
	g_task_set_task_data(task, job, accepted_job_free);
	lattice_io_run_in_thread(task, accepted_in_thread);
}

/*
 * on_unverified_accepted:
 *
 * LatticeChatController::unverified-accepted: the sessions in @key (the
 * "," joined list unverified_sessions() made) no longer ask, now and
 * after a restart.  Written at once on the I/O thread (after the stored
 * set has been read, so nothing stored is overwritten).
 */
static void
on_unverified_accepted(
	LatticeChatController *controller,
	const gchar           *key,
	gpointer               user_data
){
	LatticeMatrixBridge *self = LATTICE_MATRIX_BRIDGE(user_data);
	GHashTable *set = accepted_sessions(self);
	g_auto(GStrv) sessions = NULL;
	guint i;

	(void)controller;
	if (key == NULL || *key == '\0')
		return;
	sessions = g_strsplit(key, ",", -1);
	for (i = 0; sessions[i] != NULL; i++)
		if (*sessions[i] != '\0' && g_hash_table_size(set) < MAX_ACCEPTED_SESSIONS)
			g_hash_table_add(set, g_strdup(sessions[i]));
	if (self->accepted_loaded)
		save_accepted(self);
	else
		self->accepted_dirty = TRUE;
}

/* LatticeChatController::check-trust: refresh the gate for its room. */
static void
on_check_trust(
	LatticeChatController *controller,
	gpointer               user_data
){
	LatticeMatrixBridge *self;
	RoomBridge *rb;
	g_autofree gchar *key = NULL;
	g_autofree gchar *description = NULL;

	self = LATTICE_MATRIX_BRIDGE(user_data);
	rb = lookup_room(self, lattice_chat_controller_get_room_id(controller));
	if (rb != NULL && config_bool(self, "security.warn_unverified_devices"))
		unverified_sessions(rb, &key, &description);
	lattice_chat_controller_set_unverified(controller, key, description);
}

/* The identity-reset rows of @user_id go: the user said they saw it, or
 * verified them again. */
static void
withdraw_warnings(
	RoomBridge  *rb,
	const gchar *user_id
){
	guint i;

	for (i = rb->warnings != NULL ? rb->warnings->len : 0; i > 0; i--)
	{
		LatticeEventData *data = rb->warnings->pdata[i - 1];

		if (g_strcmp0(data->sender, user_id) != 0)
			continue;
		if (rb->timeline != NULL)
			lattice_timeline_model_remove_event(rb->timeline, data->event_id);
		g_ptr_array_remove_index(rb->warnings, i - 1);
	}
}

/* Someone's sessions or trust changed: shields of the rooms they are in. */
static void
on_trust_changed(
	LatticeSecurityCenter *security,
	const gchar           *user_id,
	gpointer               user_data
){
	LatticeMatrixBridge *self;
	GHashTableIter iter;
	gpointer value;
	gboolean own;
	gboolean settled;
	guint i;

	self = LATTICE_MATRIX_BRIDGE(user_data);
	if (self->shut_down)
		return;
	settled = lattice_security_center_get_crypto_state(security) == LATTICE_CRYPTO_STATE_READY &&
	          lattice_security_center_get_user_trust(security, user_id) != LATTICE_TRUST_LEVEL_IDENTITY_CHANGED;
	/* everybody we verified is trusted through our own identity: with it,
	 * the trust of them all changes */
	own = g_strcmp0(user_id, own_user_id(self)) == 0;
	if (own)
		g_hash_table_remove_all(self->trust_cache);
	else
		g_hash_table_remove(self->trust_cache, user_id);
	g_hash_table_iter_init(&iter, self->room_bridges);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		RoomBridge *rb = value;

		if (settled)
			withdraw_warnings(rb, user_id);
		if (!matrix_room_is_encrypted(rb->room) || (!own && !room_has_member(rb, user_id)))
			continue;
		refresh_member_trust(rb);
		room_bridge_update_list(rb);
	}
	/* open composers show the new gate state */
	for (i = 0; i < self->controllers->len; i++)
		if (self->controllers->pdata[i] != NULL)
			on_check_trust(self->controllers->pdata[i], self);
}

/*
 * on_identity_changed:
 *
 * An identity reset: a warning row in every encrypted room shared with
 * the user (kept across timeline rebuilds, until on_trust_changed() finds
 * the matter settled), then the shields.
 */
/*
 * lattice_matrix_bridge_retry_decryption:
 *
 * "Retry decryption" on an undecryptable message: decrypts it again with
 * the keys held now, and asks the key backup for its key again even if
 * the backup did not hold it last time.  Returns TRUE when the message
 * decrypted at once or a lookup was started.
 */
gboolean
lattice_matrix_bridge_retry_decryption(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *event_id
){
	MatrixCryptoMachine *machine;
	MatrixEncryptedEvent *encrypted;
	RoomBridge *rb;
	gboolean started;
	guint i;

	g_return_val_if_fail(LATTICE_IS_MATRIX_BRIDGE(self), FALSE);
	machine = lattice_account_get_crypto_internal(self->account);
	rb = (room_id != NULL) ? g_hash_table_lookup(self->room_bridges, room_id) : NULL;
	if (machine == NULL || rb == NULL || event_id == NULL)
		return FALSE;
	encrypted = NULL;
	for (i = 0; i < rb->mirror->len && encrypted == NULL; i++)
	{
		MatrixEvent *event = rb->mirror->pdata[i];

		if (MATRIX_IS_ENCRYPTED_EVENT(event) && g_strcmp0(matrix_event_get_event_id(event), event_id) == 0)
			encrypted = MATRIX_ENCRYPTED_EVENT(event);
	}
	if (encrypted == NULL || matrix_encrypted_event_get_decrypted(encrypted) != NULL)
		return FALSE;
	/* 1. the backup first, so the retry below does not ask it twice */
	started = matrix_crypto_machine_retry_backup_lookup(machine, room_id,
	                                                   matrix_encrypted_event_get_session_id(encrypted));
	/* 2. again with the keys held now (the timeline reloads the row) */
	if (matrix_crypto_machine_decrypt_room_event(machine, encrypted, NULL))
		return TRUE;
	feed_event(rb, MATRIX_EVENT(encrypted), FALSE);
	return started;
}

/*
 * on_backup_lookup_changed:
 *
 * The key backup is being asked for a missing room key, or answered: the
 * room's undecryptable rows of that key are reloaded so they say so.
 * (A key that was found decrypts them by itself through the timeline.)
 */
static void
on_backup_lookup_changed(
	LatticeSecurityCenter *security,
	const gchar           *room_id,
	const gchar           *session_id,
	gpointer               user_data
){
	LatticeMatrixBridge *self = LATTICE_MATRIX_BRIDGE(user_data);
	RoomBridge *rb;
	guint i;

	(void)security;
	if (self->shut_down || room_id == NULL || session_id == NULL)
		return;
	rb = g_hash_table_lookup(self->room_bridges, room_id);
	if (rb == NULL || rb->timeline == NULL)
		return;
	for (i = 0; i < rb->mirror->len; i++)
	{
		MatrixEvent *event = rb->mirror->pdata[i];

		if (MATRIX_IS_ENCRYPTED_EVENT(event) &&
		    matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(event)) == NULL &&
		    g_strcmp0(matrix_encrypted_event_get_session_id(MATRIX_ENCRYPTED_EVENT(event)), session_id) == 0)
			feed_event(rb, event, FALSE);
	}
}

static void
on_identity_changed(
	LatticeSecurityCenter *security,
	const gchar           *user_id,
	gboolean               was_verified,
	gpointer               user_data
){
	LatticeMatrixBridge *self;
	GHashTableIter iter;
	gpointer value;
	gint64 now;

	self = LATTICE_MATRIX_BRIDGE(user_data);
	if (self->shut_down)
		return;
	now = g_get_real_time() / 1000;
	g_hash_table_iter_init(&iter, self->room_bridges);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		RoomBridge *rb = value;
		g_autoptr(LatticeEventData) data = NULL;
		g_autofree gchar *name = NULL;
		g_autofree gchar *id = NULL;
		g_autofree gchar *body = NULL;

		if (!matrix_room_is_encrypted(rb->room) || !room_has_member(rb, user_id))
			continue;
		name = lattice_convert_sender_name(rb->room, user_id);
		id = g_strdup_printf("$lattice.identity.%" G_GINT64_FORMAT ".%u", now,
		                     rb->warnings != NULL ? rb->warnings->len : 0);
		body = was_verified
		       ? g_strdup_printf("%s's encryption identity changed. You had verified them: verify them again "
		                         "before trusting new messages.", name)
		       : g_strdup_printf("%s's encryption identity changed. If you did not expect this, check with "
		                         "them another way.", name);
		data = lattice_event_data_new(id, user_id, now, LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING);
		lattice_event_data_set_body(data, body, NULL);
		lattice_event_data_set_encryption(data, TRUE, LATTICE_VERIFICATION_NONE);
		if (rb->warnings == NULL)
			rb->warnings = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_event_data_free);
		g_ptr_array_add(rb->warnings, lattice_event_data_copy(data));
		if (rb->timeline != NULL)
			lattice_timeline_model_append_event(rb->timeline, data);
	}
	on_trust_changed(security, user_id, self);
}

/* ── the room list ───────────────────────────────────────────────────── */

/* The spaces @room_id is a child of (by the spaces' m.space.child). */
static gchar **
spaces_of(
	LatticeMatrixBridge *self,
	RoomBridge          *rb
){
	g_autoptr(GPtrArray) out = NULL;
	g_auto(GStrv) parents = NULL;
	GHashTableIter iter;
	gpointer value;
	guint i;

	out = g_ptr_array_new();
	parents = matrix_room_get_space_parents(rb->room);
	for (i = 0; parents != NULL && parents[i] != NULL; i++)
		g_ptr_array_add(out, g_strdup(parents[i]));
	g_hash_table_iter_init(&iter, self->room_bridges);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		RoomBridge *space = value;
		g_auto(GStrv) children = NULL;
		guint j;
		gboolean known;

		if (!matrix_room_is_space(space->room))
			continue;
		children = matrix_room_get_space_children(space->room);
		if (children == NULL || !g_strv_contains((const gchar * const *)children, rb->room_id))
			continue;
		known = FALSE;
		for (j = 0; j < out->len; j++)
			if (g_strcmp0(out->pdata[j], space->room_id) == 0)
				known = TRUE;
		if (!known)
			g_ptr_array_add(out, g_strdup(space->room_id));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

/* Publishes the room's LatticeRoomData. */
/* ── calls ───────────────────────────────────────────────────────────── */

static void
on_call_ongoing(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	room_bridge_update_list(user_data);
}

static void
on_call_ringing(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	RoomBridge *rb;

	(void)pspec;
	rb = user_data;
	if (lattice_call_get_ringing(LATTICE_CALL(object)))
		lattice_account_emit_incoming_call_internal(rb->bridge->account, LATTICE_CALL(object));
}

/*
 * room_bridge_update_call:
 *
 * Keeps the room's LatticeCall in step with the room: encryption and
 * direct-chat state while not joined, and the MatrixRTC watcher once the
 * room is joined (never for spaces or invitations, never with
 * calls.enabled off or in a CALLS=0 build).
 */
static void
room_bridge_update_call(
	RoomBridge *rb
){
	LatticeCall *call;
	gboolean encrypted;

	call = rb->call;
	if (call == NULL)
		return;
	encrypted = matrix_room_is_encrypted(rb->room);
	if (!lattice_call_get_joined(call))
	{
		call->is_direct = matrix_room_is_direct(rb->room);
		lattice_call_set_encrypted_internal(call, encrypted, encrypted);
	}
	if (call->rtc == NULL && lattice_call_is_supported() && !matrix_room_is_space(rb->room) &&
	    matrix_room_get_membership(rb->room) == MATRIX_MEMBERSHIP_JOIN &&
	    lattice_config_get_boolean(rb->bridge->config, "calls.enabled"))
		call->rtc = lattice_call_rtc_new(call, rb->bridge->account, rb->bridge->client, rb->room);
}

/*
 * other_member:
 *
 * The one other person in the room: from the server's heroes (without
 * the own user, which a server may list), else from the members known
 * (joined or invited).  %NULL when there is not exactly one.
 */
static MatrixRoomMember *
other_member(
	RoomBridge *rb
){
	const gchar *own = own_user_id(rb->bridge);
	g_auto(GStrv) heroes = matrix_room_get_heroes(rb->room);
	MatrixRoomMember *found = NULL;
	GListModel *members;
	guint i;
	guint n;

	if (heroes != NULL)
	{
		const gchar *other = NULL;

		for (i = 0; heroes[i] != NULL; i++)
		{
			if (g_strcmp0(heroes[i], own) == 0)
				continue;
			if (other != NULL)
				return NULL;
			other = heroes[i];
		}
		if (other != NULL)
			return matrix_room_get_member(rb->room, other);
	}
	members = matrix_room_get_members(rb->room);
	n = (members != NULL) ? g_list_model_get_n_items(members) : 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixRoomMember) member = g_list_model_get_item(members, i);
		MatrixMembership membership = matrix_room_member_get_membership(member);

		if (g_strcmp0(matrix_room_member_get_user_id(member), own) == 0 ||
		    (membership != MATRIX_MEMBERSHIP_JOIN && membership != MATRIX_MEMBERSHIP_INVITE))
			continue;
		if (found != NULL)
			return NULL;
		found = member;
	}
	return found;
}

/*
 * room_avatar:
 *
 * The room's avatar, and without one (most direct chats never set it)
 * the other person's, as Element shows it: in a direct chat or a room
 * of two, the one other member's avatar.
 */
static const gchar *
room_avatar(
	RoomBridge *rb
){
	const gchar *url;
	MatrixRoomMember *member;

	url = matrix_room_get_avatar_url(rb->room);
	if (url != NULL && *url != '\0')
		return url;
	if (matrix_room_is_space(rb->room))
		return NULL;
	if (!matrix_room_is_direct(rb->room) &&
	    matrix_room_get_joined_member_count(rb->room) + matrix_room_get_invited_member_count(rb->room) > 2)
		return NULL;
	member = other_member(rb);
	if (member == NULL)
		return NULL;
	url = matrix_room_member_get_avatar_url(member);
	return (url != NULL && *url != '\0') ? url : NULL;
}

/* ── presence ────────────────────────────────────────────────────────── */

/*
 * update_dm_presence:
 *
 * A direct chat's row shows the other person's presence and status, as
 * matrix-glib last saw it (sync, or the poll below), unless
 * security.show_presence is off.
 */
static void
update_dm_presence(
	RoomBridge *rb
){
	LatticeMatrixBridge *self = rb->bridge;
	MatrixRoomMember *member;
	MatrixPresence presence;
	g_autofree gchar *status = NULL;
	LatticePresence shown = LATTICE_PRESENCE_UNKNOWN;

	if (self->client == NULL)
		return;
	member = (matrix_room_is_direct(rb->room) && config_bool(self, "security.show_presence")) ? other_member(rb) : NULL;
	if (member != NULL && matrix_client_get_user_presence(self->client, matrix_room_member_get_user_id(member),
	                                                      &presence, NULL, NULL, &status))
		shown = presence == MATRIX_PRESENCE_ONLINE ? LATTICE_PRESENCE_ONLINE
		      : presence == MATRIX_PRESENCE_UNAVAILABLE ? LATTICE_PRESENCE_UNAVAILABLE : LATTICE_PRESENCE_OFFLINE;
	lattice_room_list_model_set_presence(self->rooms, rb->room_id, shown,
	                                     shown != LATTICE_PRESENCE_UNKNOWN ? status : NULL);
}

/*
 * counts_are_local:
 *
 * Whether the server's unread counts of this room say nothing.  It cannot
 * read an encrypted room, and over sliding sync Synapse sends 0 for every
 * room.  matrix-glib then counts with the push rules, from the user's read
 * position.
 */
static gboolean
counts_are_local(
	RoomBridge *rb
){
	MatrixClient *client = rb->bridge->client;

	return matrix_room_is_encrypted(rb->room) ||
	       (client != NULL && MATRIX_IS_SLIDING_SYNC(matrix_client_get_sync_provider(client)));
}

/* When the user's receipt for @event_id was sent, or 0. */
static gint64
receipt_time(
	RoomBridge  *rb,
	const gchar *event_id
){
	MatrixReceipt **receipts = matrix_room_get_receipts(rb->room, event_id);
	const gchar *own = own_user_id(rb->bridge);
	gint64 ts = 0;
	guint i;

	for (i = 0; receipts != NULL && receipts[i] != NULL; i++)
	{
		if (g_strcmp0(matrix_receipt_get_user_id(receipts[i]), own) == 0)
			ts = MAX(ts, matrix_receipt_get_ts(receipts[i]));
		matrix_receipt_unref(receipts[i]);
	}
	g_free(receipts);
	return ts;
}

/*
 * room_has_unread:
 *
 * Whether a message of somebody else came after the user's read position:
 * the newest of the read receipts, the fully-read marker, what this device
 * just marked and the user's own newest message.  Unlike the counts it
 * asks no push rule, so a muted room is unread too.  State, reactions,
 * deleted messages and thread replies (their threads say so) do not make a
 * room unread.  A room without any read position is not called unread:
 * it was never read, nor was anything missed in it.
 */
static gboolean
room_has_unread(
	RoomBridge *rb
){
	const gchar *own = own_user_id(rb->bridge);
	const gchar *markers[6];
	gint64 newest = 0;
	gint64 read_ts = 0;
	gboolean found = FALSE;
	guint n = 0;
	guint i;
	guint k;

	markers[n++] = matrix_room_get_user_receipt(rb->room, own, MATRIX_RECEIPT_TYPE_READ);
	markers[n++] = matrix_room_get_user_receipt(rb->room, own, MATRIX_RECEIPT_TYPE_READ_PRIVATE);
	markers[n++] = matrix_room_get_user_thread_receipt(rb->room, own, MATRIX_RECEIPT_TYPE_READ, "main");
	markers[n++] = matrix_room_get_user_thread_receipt(rb->room, own, MATRIX_RECEIPT_TYPE_READ_PRIVATE, "main");
	markers[n++] = matrix_room_get_fully_read(rb->room);
	markers[n++] = rb->last_read;

	/* from the newest event back to the first read position */
	for (i = rb->mirror->len; i > 0; i--)
	{
		MatrixEvent *event = rb->mirror->pdata[i - 1];
		gboolean threaded;

		if (matrix_event_is_local_echo(event))
			continue;
		for (k = 0; k < n; k++)
			if (markers[k] != NULL && g_strcmp0(markers[k], matrix_event_get_event_id(event)) == 0)
				return found;
		threaded = lattice_bridge_thread_root_of(event) != NULL;
		if (threaded || matrix_event_is_state(event))
			continue;
		if (g_strcmp0(matrix_event_get_sender(event), own) == 0)
			return found;
		if (!found && !matrix_event_is_redacted(event))
		{
			g_autofree gchar *line = lattice_convert_preview(rb->room, event, own);

			found = line != NULL;
			newest = matrix_event_get_origin_server_ts(event);
		}
	}
	/* the position is older than what is loaded, or of an event that is
	 * not here: then the time of the receipt tells */
	if (!found)
		return FALSE;
	found = FALSE;
	for (k = 0; k < n; k++)
		if (markers[k] != NULL)
		{
			found = TRUE;
			read_ts = MAX(read_ts, receipt_time(rb, markers[k]));
		}
	return found && newest > read_ts;
}

static void
room_bridge_update_list(
	RoomBridge *rb
){
	LatticeMatrixBridge *self;
	g_autoptr(LatticeRoomData) data = NULL;
	g_auto(GStrv) spaces = NULL;
	g_autofree gchar *name = NULL;
	LatticeRoomFlags flags;
	gint64 last_ts;
	g_autofree gchar *preview = NULL;
	guint i;

	self = rb->bridge;
	if (self->shut_down)
		return;
	name = lattice_convert_clean_line(matrix_room_get_display_name(rb->room), 256);
	data = lattice_room_data_new(rb->room_id, name);
	lattice_room_data_set_alias(data, matrix_room_get_canonical_alias(rb->room));
	lattice_room_data_set_details(data, room_avatar(rb), matrix_room_get_topic(rb->room));

	/* the newest event that makes a preview */
	last_ts = 0;
	for (i = rb->mirror->len; i > 0 && preview == NULL; i--)
	{
		MatrixEvent *event = rb->mirror->pdata[i - 1];

		preview = lattice_convert_preview(rb->room, event, own_user_id(self));
		if (preview != NULL)
			last_ts = matrix_event_get_origin_server_ts(event);
	}
	if (preview == NULL && matrix_room_get_membership(rb->room) == MATRIX_MEMBERSHIP_INVITE)
		preview = g_strdup("Invitation");
	lattice_room_data_set_activity(data, last_ts, preview);
	if (counts_are_local(rb))
	{
		guint notifications;
		guint highlights;

		notifications = 0;
		highlights = 0;
		matrix_room_compute_unread_counts(rb->room, NULL, &notifications, &highlights);
		lattice_room_data_set_counts(data, notifications, highlights);
	}
	else
		lattice_room_data_set_counts(data, matrix_room_get_notification_count(rb->room),
		                             matrix_room_get_highlight_count(rb->room));

	flags = LATTICE_ROOM_FLAGS_NONE;
	if (matrix_room_get_membership(rb->room) == MATRIX_MEMBERSHIP_JOIN && !matrix_room_is_space(rb->room) &&
	    room_has_unread(rb))
		flags |= LATTICE_ROOM_FLAGS_UNREAD;
	if (matrix_room_is_direct(rb->room))
		flags |= LATTICE_ROOM_FLAGS_DM;
	if (matrix_room_is_favourite(rb->room))
		flags |= LATTICE_ROOM_FLAGS_FAVOURITE;
	if (matrix_room_is_low_priority(rb->room))
		flags |= LATTICE_ROOM_FLAGS_LOW_PRIORITY;
	if (matrix_room_get_membership(rb->room) == MATRIX_MEMBERSHIP_INVITE)
		flags |= LATTICE_ROOM_FLAGS_INVITE;
	if (matrix_room_is_encrypted(rb->room))
		flags |= LATTICE_ROOM_FLAGS_ENCRYPTED;
	if (matrix_room_is_space(rb->room))
		flags |= LATTICE_ROOM_FLAGS_SPACE;
	if (matrix_room_is_encrypted(rb->room))
	{
		switch (room_trust(rb))
		{
		case LATTICE_TRUST_LEVEL_IDENTITY_CHANGED:
			flags |= LATTICE_ROOM_FLAGS_IDENTITY_CHANGED | LATTICE_ROOM_FLAGS_UNVERIFIED;
			break;
		case LATTICE_TRUST_LEVEL_VERIFIED:
			flags |= LATTICE_ROOM_FLAGS_VERIFIED;
			break;
		case LATTICE_TRUST_LEVEL_UNVERIFIED:
		case LATTICE_TRUST_LEVEL_NONE:
		default:
			flags |= LATTICE_ROOM_FLAGS_UNVERIFIED;
			break;
		}
	}
	room_bridge_update_call(rb);
	if (rb->call != NULL && lattice_call_get_ongoing(rb->call))
		flags |= LATTICE_ROOM_FLAGS_CALL;
	lattice_room_data_set_flags(data, flags);
	spaces = spaces_of(self, rb);
	lattice_room_data_set_spaces(data, (const gchar * const *)spaces);
	/* its tags decide its group (m.favourite, m.lowpriority, u.*) */
	{
		g_auto(GStrv) tags = matrix_room_get_tags(rb->room);

		lattice_room_data_set_tags(data, tags != NULL ? (const gchar * const *)tags
		                                              : (const gchar * const []){ NULL });
	}
	lattice_room_list_model_update_room(self->rooms, data);
	update_dm_presence(rb);
}

static void
update_all_rooms(
	LatticeMatrixBridge *self
){
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->room_bridges);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		room_bridge_update_list(value);
}

/* Somebody's presence changed: the direct chats with them follow. */
static void
on_presence_changed(
	MatrixClient *client,
	const gchar  *user_id,
	gpointer      user_data
){
	LatticeMatrixBridge *self = LATTICE_MATRIX_BRIDGE(user_data);
	GHashTableIter iter;
	gpointer value;

	(void)client;
	if (self->shut_down)
		return;
	g_hash_table_iter_init(&iter, self->room_bridges);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		RoomBridge *rb = value;
		MatrixRoomMember *member = matrix_room_is_direct(rb->room) ? other_member(rb) : NULL;

		if (member != NULL && g_strcmp0(matrix_room_member_get_user_id(member), user_id) == 0)
			update_dm_presence(rb);
		/* an open member list follows too */
		if (rb->members != NULL)
		{
			guint n = g_list_model_get_n_items(G_LIST_MODEL(rb->members));
			guint i;

			for (i = 0; i < n; i++)
			{
				g_autoptr(LatticeMember) m = g_list_model_get_item(G_LIST_MODEL(rb->members), i);

				if (g_strcmp0(lattice_member_get_user_id(m), user_id) == 0)
					member_presence(self, m);
			}
		}
	}
}

/* The presence lattice tells the server, from the options and activity. */
static MatrixPresence
own_presence(
	LatticeMatrixBridge *self
){
	if (!config_bool(self, "security.send_presence"))
		return MATRIX_PRESENCE_OFFLINE;
	return self->user_inactive ? MATRIX_PRESENCE_UNAVAILABLE : MATRIX_PRESENCE_ONLINE;
}

static void
on_presence_put(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_client_set_presence_finish(MATRIX_CLIENT(source), result, &error))
		g_debug("presence not set: %s", error->message);
}

/*
 * apply_own_presence:
 *
 * security.send_presence off (the default): every /sync says
 * set_presence=offline, so the server does not show us online just for
 * syncing, and nothing else is sent (once, when turning it off: offline).
 * On: online, or unavailable while the user is away from lattice, on
 * /sync and with PUT /presence when it changes.
 */
static void
apply_own_presence(
	LatticeMatrixBridge *self
){
	MatrixPresence want;

	if (self->client == NULL || self->shut_down)
		return;
	want = own_presence(self);
	matrix_client_set_sync_presence(self->client, want);
	if (self->put_presence == (gint)want)
		return;
	/* never published: nothing to take back */
	if (want == MATRIX_PRESENCE_OFFLINE && self->put_presence < 0)
		return;
	self->put_presence = (gint)want;
	matrix_client_set_presence_async(self->client, want, want != MATRIX_PRESENCE_OFFLINE ? self->own_status : NULL,
	                                 NULL, on_presence_put, NULL);
}

static void
on_presence_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeMatrixBridge *self = LATTICE_MATRIX_BRIDGE(user_data);

	(void)config;
	if (g_strcmp0(key, "security.send_presence") == 0)
		apply_own_presence(self);
	else
	{
		GHashTableIter iter;
		gpointer value;

		update_all_rooms(self);
		/* open member lists show it, or stop showing it */
		g_hash_table_iter_init(&iter, self->room_bridges);
		while (g_hash_table_iter_next(&iter, NULL, &value))
		{
			RoomBridge *rb = value;
			guint n = rb->members != NULL ? g_list_model_get_n_items(G_LIST_MODEL(rb->members)) : 0;
			guint i;

			for (i = 0; i < n; i++)
			{
				g_autoptr(LatticeMember) m = g_list_model_get_item(G_LIST_MODEL(rb->members), i);

				member_presence(self, m);
			}
		}
	}
}

static void
on_presence_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_client_fetch_presence_finish(MATRIX_CLIENT(source), result, &error))
		g_debug("presence not fetched: %s", error->message);
}

/*
 * poll_presence:
 *
 * Simplified sliding sync brings no presence: every minute the other
 * people of up to LATTICE_PRESENCE_POLL_MAX direct chats are asked
 * (GET /presence/{user}/status), only while security.show_presence is on.
 */
#define LATTICE_PRESENCE_POLL_MAX (50)

/*
 * lattice_matrix_bridge_poll_presence_internal:
 *
 * One round of the poll (the minute timer's, and the test suite's): asks
 * for the presence of the other people of up to LATTICE_PRESENCE_POLL_MAX
 * direct chats.  Returns how many it asked: 0 off sliding sync or with
 * security.show_presence off.
 */
guint
lattice_matrix_bridge_poll_presence_internal(
	LatticeMatrixBridge *self
){
	MatrixSyncProvider *provider;
	GHashTableIter iter;
	gpointer value;
	guint asked = 0;

	g_return_val_if_fail(LATTICE_IS_MATRIX_BRIDGE(self), 0);
	if (self->client == NULL || self->shut_down)
		return 0;
	provider = matrix_client_get_sync_provider(self->client);
	if (!config_bool(self, "security.show_presence") || provider == NULL || !MATRIX_IS_SLIDING_SYNC(provider))
		return 0;
	g_hash_table_iter_init(&iter, self->room_bridges);
	while (g_hash_table_iter_next(&iter, NULL, &value) && asked < LATTICE_PRESENCE_POLL_MAX)
	{
		RoomBridge *rb = value;
		MatrixRoomMember *member = matrix_room_is_direct(rb->room) ? other_member(rb) : NULL;

		if (member == NULL)
			continue;
		matrix_client_fetch_presence_async(self->client, matrix_room_member_get_user_id(member), NULL,
		                                   on_presence_fetched, NULL);
		asked++;
	}
	return asked;
}

static gboolean
poll_presence(
	gpointer user_data
){
	(void)lattice_matrix_bridge_poll_presence_internal(LATTICE_MATRIX_BRIDGE(user_data));
	return G_SOURCE_CONTINUE;
}

/*
 * lattice_matrix_bridge_flush_internal:
 *
 * What the bridge still holds back for a moment goes out now: the
 * scheduled messages' list, written to the store.  For an account that
 * stops (signing out, quitting), whose bridge may outlive the stop.
 */
void
lattice_matrix_bridge_flush_internal(
	LatticeMatrixBridge *self
){
	g_return_if_fail(LATTICE_IS_MATRIX_BRIDGE(self));
	lattice_bridge_scheduled_flush(self->scheduled);
}

/*
 * lattice_matrix_bridge_set_user_active:
 *
 * The user is at lattice (a focused window) or away: with
 * security.send_presence on, online or unavailable.
 */
void
lattice_matrix_bridge_set_user_active(
	LatticeMatrixBridge *self,
	gboolean             active
){
	g_return_if_fail(LATTICE_IS_MATRIX_BRIDGE(self));
	if (self->user_inactive == !active)
		return;
	self->user_inactive = !active;
	apply_own_presence(self);
}

static void
on_room_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	RoomBridge *rb;
	const gchar *name;

	(void)object;
	rb = user_data;
	name = g_param_spec_get_name(pspec);
	if (g_strcmp0(name, "typing-user-ids") == 0)
	{
		lattice_account_emit_typing_changed_internal(rb->bridge->account, rb->room_id);
		return;
	}
	if (g_strcmp0(name, "fully-read") == 0)
	{
		if (rb->timeline != NULL)
			lattice_timeline_model_set_fully_read(rb->timeline, matrix_room_get_fully_read(rb->room));
		/* what is unread, and the local counts, also
		 * start at the fully-read marker (another client may move only it) */
		room_bridge_update_list(rb);
		return;
	}
	if (g_strcmp0(name, "encrypted") == 0)
	{
		guint i;

		for (i = 0; i < rb->bridge->controllers->len; i++)
		{
			LatticeChatController *c = rb->bridge->controllers->pdata[i];

			if (g_strcmp0(lattice_chat_controller_get_room_id(c), rb->room_id) == 0)
				lattice_chat_controller_set_encrypted(c, matrix_room_is_encrypted(rb->room));
		}
	}
	room_bridge_update_list(rb);
}

static void
on_receipts_changed(
	MatrixRoom *room,
	gpointer    user_data
){
	RoomBridge *rb;

	(void)room;
	rb = user_data;
	sync_receipts(rb);
	lattice_bridge_threads_update_counts(rb->threads);
	/* what is unread, and the local counts, start at
	 * the receipt */
	room_bridge_update_list(rb);
}

static void
on_state_changed(
	MatrixRoom  *room,
	const gchar *event_type,
	const gchar *state_key,
	gpointer     user_data
){
	RoomBridge *rb;

	(void)room;
	(void)state_key;
	rb = user_data;
	if (g_strcmp0(event_type, "m.room.power_levels") == 0)
		refresh_member_levels(rb);
	lattice_bridge_polls_state_changed(rb->polls, event_type);
	/* a space's children decide other rooms' spaces */
	if (g_strcmp0(event_type, "m.space.child") == 0 || g_strcmp0(event_type, "m.space.parent") == 0)
		update_all_rooms(rb->bridge);
	else
		room_bridge_update_list(rb);
}

static void
room_bridge_free(
	gpointer data
){
	RoomBridge *rb;
	guint i;

	rb = data;
	if (rb->typing_stop_id != 0)
		g_source_remove(rb->typing_stop_id);
	if (rb->awaiting_id != 0)
		g_source_remove(rb->awaiting_id);
	g_ptr_array_unref(rb->awaiting_keys);
	g_hash_table_unref(rb->cleartext);
	g_hash_table_unref(rb->notified);
	g_clear_signal_handler(&rb->items_id, rb->mtimeline);
	g_clear_signal_handler(&rb->notify_id, rb->room);
	g_clear_signal_handler(&rb->receipts_id, rb->room);
	g_clear_signal_handler(&rb->state_id, rb->room);
	g_clear_signal_handler(&rb->members_id, rb->mmembers);
	for (i = 0; i < rb->mirror->len; i++)
		g_signal_handlers_disconnect_by_func(rb->mirror->pdata[i], on_echo_state, rb);
	g_ptr_array_unref(rb->mirror);
	g_ptr_array_unref(rb->pending_notify);
	g_hash_table_unref(rb->fed_reactions);
	g_clear_pointer(&rb->warnings, g_ptr_array_unref);
	g_clear_pointer(&rb->threads, lattice_bridge_threads_free);
	g_clear_pointer(&rb->polls, lattice_bridge_polls_free);
	g_clear_pointer(&rb->games, lattice_bridge_games_free);
	if (rb->call != NULL)
	{
		g_clear_signal_handler(&rb->call_ongoing_id, rb->call);
		g_clear_signal_handler(&rb->call_ringing_id, rb->call);
		lattice_call_shutdown_internal(rb->call);
		g_clear_object(&rb->call);
	}
	g_clear_object(&rb->timeline);
	g_clear_object(&rb->members);
	g_clear_object(&rb->mmembers);
	g_clear_object(&rb->wrapper);
	g_clear_object(&rb->mtimeline);
	g_clear_object(&rb->room);
	g_free(rb->last_read);
	g_free(rb->room_id);
	g_free(rb);
}

static void
add_room(
	LatticeMatrixBridge *self,
	MatrixRoom          *room
){
	RoomBridge *rb;
	guint i;
	guint n;

	if (g_hash_table_contains(self->room_bridges, matrix_room_get_room_id(room)))
		return;
	rb = g_new0(RoomBridge, 1);
	rb->bridge = self;
	rb->room_id = g_strdup(matrix_room_get_room_id(room));
	rb->room = g_object_ref(room);
	rb->mtimeline = g_object_ref(matrix_room_get_timeline(room));
	rb->mirror = g_ptr_array_new_with_free_func(g_object_unref);
	rb->pending_notify = g_ptr_array_new_with_free_func(g_object_unref);
	rb->awaiting_keys = g_ptr_array_new_with_free_func(awaiting_key_free);
	rb->notified = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	rb->cleartext = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	rb->fed_reactions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
	rb->mmembers = g_object_ref(matrix_room_get_members(room));
	rb->seen_highlight = matrix_room_get_highlight_count(room);
	rb->seen_notification = matrix_room_get_notification_count(room);
	n = g_list_model_get_n_items(G_LIST_MODEL(rb->mtimeline));
	for (i = 0; i < n; i++)
	{
		MatrixEvent *event = g_list_model_get_item(G_LIST_MODEL(rb->mtimeline), i);

		g_ptr_array_add(rb->mirror, event);
		lattice_matrix_bridge_register_media_internal(self, event);
		if (matrix_event_is_local_echo(event))
			watch_echo(rb, event);
	}
	g_hash_table_insert(self->room_bridges, g_strdup(rb->room_id), rb);
	rb->threads = lattice_bridge_threads_new(self, room);
	rb->polls = lattice_bridge_polls_new(self->account, room, own_user_id(self));
	rb->games = lattice_bridge_games_new(self->account, room, own_user_id(self));
	rb->call = lattice_call_new_internal(rb->room_id, self->config, matrix_room_is_encrypted(room),
	                                     matrix_room_is_direct(room));
	rb->call_ongoing_id = g_signal_connect(rb->call, "notify::ongoing", G_CALLBACK(on_call_ongoing), rb);
	rb->call_ringing_id = g_signal_connect(rb->call, "notify::ringing", G_CALLBACK(on_call_ringing), rb);
	rb->items_id = g_signal_connect(rb->mtimeline, "items-changed", G_CALLBACK(on_timeline_items_changed), rb);
	rb->notify_id = g_signal_connect(room, "notify", G_CALLBACK(on_room_notify), rb);
	rb->receipts_id = g_signal_connect(room, "receipts-changed", G_CALLBACK(on_receipts_changed), rb);
	rb->state_id = g_signal_connect(room, "state-changed", G_CALLBACK(on_state_changed), rb);
	rb->members_id = g_signal_connect(rb->mmembers, "items-changed", G_CALLBACK(on_members_changed), rb);
	if (matrix_room_is_space(room))
		update_all_rooms(self);
	else
		room_bridge_update_list(rb);
}

static void
on_room_added(
	MatrixClient *client,
	MatrixRoom   *room,
	gpointer      user_data
){
	LatticeMatrixBridge *self;
	gint64 started;

	(void)client;
	self = LATTICE_MATRIX_BRIDGE(user_data);
	started = g_get_monotonic_time();
	add_room(self, room);
	self->debug_rooms_us += g_get_monotonic_time() - started;
	self->debug_rooms++;
}

static void
on_room_removed(
	MatrixClient *client,
	MatrixRoom   *room,
	gpointer      user_data
){
	LatticeMatrixBridge *self;
	const gchar *room_id;

	(void)client;
	self = LATTICE_MATRIX_BRIDGE(user_data);
	room_id = matrix_room_get_room_id(room);
	lattice_room_list_model_remove_room(self->rooms, room_id);
	g_hash_table_remove(self->room_bridges, room_id);
}

/* End of a sync batch: from now on events are live; flush notifications. */
static void
on_synced(
	MatrixSyncProvider *provider,
	gboolean            initial,
	gpointer            user_data
){
	LatticeMatrixBridge *self;
	GHashTableIter iter;
	gpointer value;

	(void)provider;
	(void)initial;
	self = LATTICE_MATRIX_BRIDGE(user_data);
	/* what the batch cost the bridge (matrix-glib logs its own stages) */
	if (self->debug_rooms > 0 || self->debug_timeline > 0)
		g_debug("bridge: %u rooms added in %.1f ms, %u timeline updates in %.1f ms", self->debug_rooms,
		        self->debug_rooms_us / 1000.0, self->debug_timeline, self->debug_timeline_us / 1000.0);
	self->debug_rooms = self->debug_timeline = 0;
	self->debug_rooms_us = self->debug_timeline_us = 0;
	/* per-thread unread counts (the server's, or local ones) after a batch */
	g_hash_table_iter_init(&iter, self->room_bridges);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		lattice_bridge_threads_update_counts(((RoomBridge *)value)->threads);
	if (self->live)
	{
		g_hash_table_iter_init(&iter, self->room_bridges);
		while (g_hash_table_iter_next(&iter, NULL, &value))
			flush_notifications(value);
		/* the batch's messages to the index at once (never waits for the
		 * disk), then the smart folders' watches may look at them */
		if (self->client != NULL && matrix_client_get_index_events(self->client))
		{
			g_autoptr(GError) error = NULL;

			if (!matrix_client_flush_event_index(self->client, &error))
				g_debug("bridge: the event index was not flushed: %s", error->message);
			if (self->account != NULL && lattice_account_get_data_internal(self->account) != NULL)
				lattice_account_data_emit_indexed(lattice_account_get_data_internal(self->account));
		}
	}
	else
	{
		/* the first batch is history: only remember the counts */
		g_hash_table_iter_init(&iter, self->room_bridges);
		while (g_hash_table_iter_next(&iter, NULL, &value))
		{
			RoomBridge *rb = value;

			rb->seen_highlight = matrix_room_get_highlight_count(rb->room);
			rb->seen_notification = matrix_room_get_notification_count(rb->room);
			g_ptr_array_set_size(rb->pending_notify, 0);
		}
		self->live = TRUE;
	}
	if (self->account != NULL && lattice_account_get_data_internal(self->account) != NULL)
		lattice_account_data_emit_synced(lattice_account_get_data_internal(self->account));
}

/*
 * follow_provider:
 *
 * ::synced of the provider that runs now.  matrix-glib may switch
 * providers (auto mode learning that the server has sliding sync, or
 * matrix.sync_mode changing); live events and notifications must follow.
 */
static void
follow_provider(
	LatticeMatrixBridge *self
){
	MatrixSyncProvider *provider;

	provider = matrix_client_get_sync_provider(self->client);
	if (provider == self->provider)
		return;
	if (self->provider != NULL)
		g_clear_signal_handler(&self->synced_id, self->provider);
	g_set_object(&self->provider, provider);
	if (provider != NULL)
		self->synced_id = g_signal_connect(provider, "synced", G_CALLBACK(on_synced), self);
}

static void
on_provider_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	follow_provider(LATTICE_MATRIX_BRIDGE(user_data));
}

/* The push rules changed: encrypted rooms' local counts follow them. */
static void
on_push_rules_changed(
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
	update_all_rooms(LATTICE_MATRIX_BRIDGE(user_data));
}

/*
 * apply_group_order:
 *
 * The order of the room list's groups and the collapsed ones, from the
 * account (org.lattice.room_groups: {"order": ["m.favourite", "people",
 * ...], "collapsed": ["m.lowpriority"]}).
 * Untrusted: only strings are taken, at most LATTICE_ROOM_GROUP_MAX_GROUPS
 * of them, and the model keeps only ids that are groups
 * (lattice_room_group_normalize_order()).  None stored: the default.
 */
static void
apply_group_order(
	LatticeMatrixBridge *self
){
	JsonObject *content;
	JsonArray *order;
	g_autoptr(GPtrArray) ids = g_ptr_array_new();
	guint i;

	if (self->client == NULL || self->rooms == NULL)
		return;
	content = matrix_client_get_account_data(self->client, LATTICE_ROOM_GROUPS_EVENT);
	order = (content != NULL && json_object_has_member(content, "order") &&
	         JSON_NODE_HOLDS_ARRAY(json_object_get_member(content, "order")))
	        ? json_object_get_array_member(content, "order") : NULL;
	for (i = 0; order != NULL && i < json_array_get_length(order) && ids->len < LATTICE_ROOM_GROUP_MAX_GROUPS; i++)
	{
		JsonNode *node = json_array_get_element(order, i);

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			g_ptr_array_add(ids, (gpointer)json_node_get_string(node));
	}
	g_ptr_array_add(ids, NULL);
	lattice_room_list_model_set_group_order(self->rooms, (const gchar * const *)ids->pdata);

	/* the collapsed groups, the same way */
	g_ptr_array_set_size(ids, 0);
	order = (content != NULL && json_object_has_member(content, "collapsed") &&
	         JSON_NODE_HOLDS_ARRAY(json_object_get_member(content, "collapsed")))
	        ? json_object_get_array_member(content, "collapsed") : NULL;
	for (i = 0; order != NULL && i < json_array_get_length(order) && ids->len < LATTICE_ROOM_GROUP_MAX_GROUPS; i++)
	{
		JsonNode *node = json_array_get_element(order, i);

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			g_ptr_array_add(ids, (gpointer)json_node_get_string(node));
	}
	g_ptr_array_add(ids, NULL);
	lattice_room_list_model_set_collapsed_groups(self->rooms, (const gchar * const *)ids->pdata);
}

static void
on_account_data_changed(
	MatrixClient *client,
	const gchar  *event_type,
	gpointer      user_data
){
	(void)client;
	if (g_strcmp0(event_type, "m.direct") == 0)
		update_all_rooms(LATTICE_MATRIX_BRIDGE(user_data));
	else if (g_strcmp0(event_type, LATTICE_ROOM_GROUPS_EVENT) == 0)
		apply_group_order(LATTICE_MATRIX_BRIDGE(user_data));
}

/* ui.show_hidden_events changes which rows exist: rebuild open timelines. */
static void
on_show_hidden_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeMatrixBridge *self;
	GHashTableIter iter;
	gpointer value;

	(void)config;
	(void)key;
	self = LATTICE_MATRIX_BRIDGE(user_data);
	g_hash_table_iter_init(&iter, self->room_bridges);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		resync(value);
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_matrix_bridge_dispose(
	GObject *object
){
	lattice_matrix_bridge_shutdown(LATTICE_MATRIX_BRIDGE(object));
	G_OBJECT_CLASS(lattice_matrix_bridge_parent_class)->dispose(object);
}

static void
lattice_matrix_bridge_finalize(
	GObject *object
){
	LatticeMatrixBridge *self;

	self = LATTICE_MATRIX_BRIDGE(object);
	g_free(self->own_status);
	g_hash_table_unref(self->room_bridges);
	g_hash_table_unref(self->txn_map);
	g_hash_table_unref(self->echoes);
	g_hash_table_unref(self->encrypted_files);
	g_hash_table_unref(self->sticker_mxc);
	g_hash_table_unref(self->previews);
	g_hash_table_unref(self->preview_waiting);
	g_ptr_array_unref(self->controllers);
	g_hash_table_unref(self->trust_cache);
	g_clear_pointer(&self->accepted, g_hash_table_unref);
	g_free(self->sending_txn);
	g_clear_object(&self->provider);
	g_clear_object(&self->rooms);
	g_clear_object(&self->config);
	G_OBJECT_CLASS(lattice_matrix_bridge_parent_class)->finalize(object);
}

static void
lattice_matrix_bridge_class_init(
	LatticeMatrixBridgeClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_matrix_bridge_dispose;
	G_OBJECT_CLASS(klass)->finalize = lattice_matrix_bridge_finalize;
}

static void
lattice_matrix_bridge_init(
	LatticeMatrixBridge *self
){
	self->rooms = lattice_room_list_model_new();
	self->room_bridges = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, room_bridge_free);
	self->txn_map = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->echoes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->encrypted_files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                              (GDestroyNotify)matrix_encrypted_file_unref);
	self->sticker_mxc = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->previews = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->preview_waiting = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->controllers = g_ptr_array_new();
	self->trust_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/*
 * lattice_matrix_bridge_new:
 *
 * Bridges @client's rooms.  Rooms already known (restored from the store)
 * are published at once; the rest follow MatrixClient::room-added.
 */
LatticeMatrixBridge *
lattice_matrix_bridge_new(
	LatticeAccount *account,
	MatrixClient   *client
){
	LatticeMatrixBridge *self;
	GListModel *rooms;
	guint i;
	guint n;

	self = g_object_new(LATTICE_TYPE_MATRIX_BRIDGE, NULL);
	self->account = account;
	self->client = g_object_ref(client);
	self->config = g_object_ref(lattice_account_manager_get_config(lattice_account_get_manager_internal(account)));
	self->scheduled = lattice_bridge_scheduled_new(self, client, self->config);
	load_accepted(self);
	self->room_added_id = g_signal_connect(client, "room-added", G_CALLBACK(on_room_added), self);
	self->room_removed_id = g_signal_connect(client, "room-removed", G_CALLBACK(on_room_removed), self);
	self->account_data_id = g_signal_connect(client, "account-data-changed",
	                                         G_CALLBACK(on_account_data_changed), self);
	follow_provider(self);
	self->provider_id = g_signal_connect(client, "notify::sync-provider", G_CALLBACK(on_provider_changed), self);
	self->rules_id = g_signal_connect(matrix_client_get_push_rules(client), "items-changed",
	                                  G_CALLBACK(on_push_rules_changed), self);
	self->put_presence = -1;
	self->presence_id = g_signal_connect(client, "presence-changed", G_CALLBACK(on_presence_changed), self);
	self->send_presence_id = g_signal_connect(bridge_config(self), "changed::security.send_presence",
	                                          G_CALLBACK(on_presence_option), self);
	self->show_presence_id = g_signal_connect(bridge_config(self), "changed::security.show_presence",
	                                          G_CALLBACK(on_presence_option), self);
	apply_own_presence(self);
	/* every minute; the test suite shortens it (LATTICE_TEST_PRESENCE_POLL_MS) */
	{
		const gchar *poll_ms = g_getenv("LATTICE_TEST_PRESENCE_POLL_MS");

		self->presence_poll = poll_ms != NULL && g_ascii_strtoull(poll_ms, NULL, 10) > 0
		                      ? g_timeout_add((guint)g_ascii_strtoull(poll_ms, NULL, 10), poll_presence, self)
		                      : g_timeout_add_seconds(60, poll_presence, self);
	}
	self->config_id = g_signal_connect(bridge_config(self), "changed::ui.show_hidden_events",
	                                   G_CALLBACK(on_show_hidden_changed), self);
	self->security = g_object_ref(lattice_account_get_security(account));
	self->devices_id = g_signal_connect(self->security, "devices-changed", G_CALLBACK(on_trust_changed), self);
	self->identity_id = g_signal_connect(self->security, "identity-changed", G_CALLBACK(on_identity_changed),
	                                     self);
	self->lookup_id = g_signal_connect(self->security, "backup-lookup-changed", G_CALLBACK(on_backup_lookup_changed),
	                                   self);
	self->held_sent_id = g_signal_connect(matrix_client_get_send_queue(client), "sent", G_CALLBACK(on_held_sent),
	                                      self);
	lattice_matrix_bridge_update_held_internal(self);
	/* the stored order of the groups first, so rooms sort into it */
	apply_group_order(self);
	rooms = matrix_client_get_rooms(client);
	n = g_list_model_get_n_items(rooms);
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);

		add_room(self, room);
	}
	return self;
}

/* Disconnects from matrix-glib and the controllers; idempotent. */
void
lattice_matrix_bridge_shutdown(
	LatticeMatrixBridge *self
){
	guint i;

	if (self->shut_down)
		return;
	self->shut_down = TRUE;
	for (i = 0; i < self->controllers->len; i++)
	{
		g_signal_handlers_disconnect_by_data(self->controllers->pdata[i], self);
		g_object_weak_unref(self->controllers->pdata[i], on_controller_gone, self);
	}
	g_ptr_array_set_size(self->controllers, 0);
	if (self->client != NULL)
	{
		g_clear_signal_handler(&self->room_added_id, self->client);
		g_clear_signal_handler(&self->room_removed_id, self->client);
		g_clear_signal_handler(&self->account_data_id, self->client);
		g_clear_signal_handler(&self->provider_id, self->client);
		g_clear_signal_handler(&self->rules_id, matrix_client_get_push_rules(self->client));
		if (self->provider != NULL)
			g_clear_signal_handler(&self->synced_id, self->provider);
		g_clear_object(&self->provider);
	}
	if (self->config_id != 0 && self->config != NULL)
		g_clear_signal_handler(&self->config_id, self->config);
	if (self->config != NULL)
	{
		g_clear_signal_handler(&self->send_presence_id, self->config);
		g_clear_signal_handler(&self->show_presence_id, self->config);
	}
	g_clear_handle_id(&self->presence_poll, g_source_remove);
	g_clear_handle_id(&self->held_idle, g_source_remove);
	if (self->client != NULL)
		g_clear_signal_handler(&self->held_sent_id, matrix_client_get_send_queue(self->client));
	if (self->client != NULL)
		g_clear_signal_handler(&self->presence_id, self->client);
	if (self->security != NULL)
	{
		g_clear_signal_handler(&self->devices_id, self->security);
		g_clear_signal_handler(&self->lookup_id, self->security);
		g_clear_signal_handler(&self->identity_id, self->security);
		g_clear_object(&self->security);
	}
	g_clear_pointer(&self->scheduled, lattice_bridge_scheduled_free);
	g_hash_table_remove_all(self->room_bridges);
	g_clear_object(&self->client);
}

/* ── public (internal) API ───────────────────────────────────────────── */

LatticeRoomListModel *
lattice_matrix_bridge_get_rooms(
	LatticeMatrixBridge *self
){
	return self->rooms;
}

gboolean
lattice_matrix_bridge_has_room(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	return lookup_room(self, room_id) != NULL;
}

LatticeTimelineModel *
lattice_matrix_bridge_peek_timeline(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb = lookup_room(self, room_id);

	return rb != NULL ? rb->timeline : NULL;
}

/*
 * lattice_matrix_bridge_get_timeline:
 *
 * The room's LatticeTimelineModel, built from the matrix timeline the
 * first time it is asked for.
 */
LatticeTimelineModel *
lattice_matrix_bridge_get_timeline(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;
	g_autofree gchar *mono = NULL;

	rb = lookup_room(self, room_id);
	if (rb == NULL)
		return NULL;
	if (rb->timeline == NULL)
	{
		rb->timeline = lattice_timeline_model_new(own_user_id(self));
		mono = lattice_config_get_string(bridge_config(self), "ui.monospace_font");
		lattice_timeline_model_set_monospace_family(rb->timeline, mono);
		/* root rows carry their thread summaries */
		lattice_bridge_threads_attach_main(rb->threads, rb->timeline);
		/* poll rows carry their live tallies */
		lattice_bridge_polls_attach_main(rb->polls, rb->timeline);
		/* game rows carry their live games */
		lattice_bridge_games_attach_main(rb->games, rb->timeline);
		resync(rb);
	}
	return rb->timeline;
}

GListModel *
lattice_matrix_bridge_get_members(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;

	rb = lookup_room(self, room_id);
	if (rb == NULL)
		return NULL;
	if (rb->members == NULL)
	{
		rb->members = g_list_store_new(LATTICE_TYPE_MEMBER);
		on_members_changed(rb->mmembers, 0, 0, g_list_model_get_n_items(rb->mmembers), rb);
	}
	return G_LIST_MODEL(rb->members);
}

LatticeRoom *
lattice_matrix_bridge_get_room(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;

	rb = lookup_room(self, room_id);
	if (rb == NULL)
		return NULL;
	if (rb->wrapper == NULL)
		rb->wrapper = lattice_room_new_internal(self->account, rb->room,
		                                        lattice_matrix_bridge_get_members(self, room_id));
	return rb->wrapper;
}

/* "Alice is typing…", without the user; NULL when nobody types. */
gchar *
lattice_matrix_bridge_get_typing_label(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;
	g_auto(GStrv) ids = NULL;
	g_autoptr(GPtrArray) names = NULL;
	guint i;

	rb = lookup_room(self, room_id);
	if (rb == NULL)
		return NULL;
	ids = matrix_room_get_typing_user_ids(rb->room);
	names = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; ids != NULL && ids[i] != NULL; i++)
		if (g_strcmp0(ids[i], own_user_id(self)) != 0)
			g_ptr_array_add(names, lattice_convert_sender_name(rb->room, ids[i]));
	if (names->len == 0)
		return NULL;
	g_ptr_array_add(names, NULL);
	return lattice_text_typing_summary((const gchar * const *)names->pdata);
}

/* LatticeChatController::poll: lattice-bridge-polls.c sends it. */
static gboolean
on_poll_action(
	LatticeChatController *controller,
	LatticePollAction      action,
	LatticePoll           *poll,
	GStrv                  answer_ids,
	gpointer               user_data
){
	RoomBridge *rb;

	rb = lookup_room(LATTICE_MATRIX_BRIDGE(user_data), lattice_chat_controller_get_room_id(controller));
	if (rb == NULL)
		return FALSE;
	lattice_bridge_polls_run_poll(rb->polls, action, poll, (const gchar * const *)answer_ids);
	return TRUE;
}

/*
 * LatticeChatController::game: lattice-bridge-games.c sends it.  The own
 * user takes the first seat; with nobody named in a direct chat, the
 * other joined or invited member is invited.
 */
static gboolean
on_game_action(
	LatticeChatController *controller,
	LatticeGameKind        kind,
	GStrv                  invitees,
	gpointer               user_data
){
	LatticeMatrixBridge *self;
	RoomBridge *rb;
	g_autoptr(GPtrArray) seats = NULL;
	guint i;

	self = LATTICE_MATRIX_BRIDGE(user_data);
	rb = lookup_room(self, lattice_chat_controller_get_room_id(controller));
	if (rb == NULL)
		return FALSE;
	seats = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(seats, g_strdup(own_user_id(self)));
	for (i = 0; invitees != NULL && invitees[i] != NULL; i++)
		g_ptr_array_add(seats, g_strdup(invitees[i]));
	if (seats->len == 1 && lattice_game_kind_get_min_players(kind) > 1 && matrix_room_is_direct(rb->room))
	{
		GListModel *members = matrix_room_get_members(rb->room);
		guint n = members != NULL ? g_list_model_get_n_items(members) : 0;

		for (i = 0; i < n; i++)
		{
			g_autoptr(MatrixRoomMember) m = g_list_model_get_item(members, i);
			MatrixMembership ms = matrix_room_member_get_membership(m);

			if ((ms == MATRIX_MEMBERSHIP_JOIN || ms == MATRIX_MEMBERSHIP_INVITE)
			    && g_strcmp0(matrix_room_member_get_user_id(m), own_user_id(self)) != 0)
			{
				g_ptr_array_add(seats, g_strdup(matrix_room_member_get_user_id(m)));
				break;
			}
		}
	}
	g_ptr_array_add(seats, NULL);
	lattice_bridge_games_start(rb->games, kind, (const gchar * const *)seats->pdata);
	return TRUE;
}

/* LatticeChatController::location: lattice-bridge-polls.c sends it. */
static gboolean
on_location_action(
	LatticeChatController *controller,
	LatticeLocationAction  action,
	LatticeLocation       *location,
	const gchar           *description,
	gint64                 duration_ms,
	gpointer               user_data
){
	RoomBridge *rb;

	rb = lookup_room(LATTICE_MATRIX_BRIDGE(user_data), lattice_chat_controller_get_room_id(controller));
	if (rb == NULL)
		return FALSE;
	lattice_bridge_polls_run_location(rb->polls, action, location, description, duration_ms);
	return TRUE;
}

/*
 * lattice_matrix_bridge_get_live_locations:
 *
 * The room's running live-location shares (LatticeLiveLocation), built on
 * first use and kept in step with beacon_info state and beacons.
 */
GListModel *
lattice_matrix_bridge_get_live_locations(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;

	rb = lookup_room(self, room_id);
	if (rb == NULL)
		return NULL;
	return lattice_bridge_polls_get_live(rb->polls);
}

static void
on_controller_gone(
	gpointer  data,
	GObject  *where
){
	LatticeMatrixBridge *self;

	self = data;
	g_ptr_array_remove(self->controllers, where);
}

static gboolean send_message(RoomBridge *rb, LatticeEventData *data, GError **error);
static JsonObject *mention_content(RoomBridge *rb, const LatticeEventData *data, const gchar *body);
static void report(LatticeMatrixBridge *self, const gchar *what, const GError *error);

/* ── send later ──────────────────────────────────────────────────────── */

/* A controller prepared a message to send later: kept by the scheduler. */
static gboolean
on_schedule(
	LatticeChatController *controller,
	LatticeEventData      *data,
	gint64                 send_at,
	gpointer               user_data
){
	LatticeMatrixBridge *self = LATTICE_MATRIX_BRIDGE(user_data);
	g_autoptr(GError) error = NULL;

	if (self->scheduled == NULL)
		return FALSE;
	if (!lattice_bridge_scheduled_add(self->scheduled, lattice_chat_controller_get_room_id(controller), data, send_at,
	                                  &error))
	{
		report(self, "Could not schedule the message", error);
		return TRUE;   /* handled: said why */
	}
	return TRUE;
}

/*
 * check_sessions:
 *
 * For a message that goes out without a composer: the same
 * unverified-session gate the composer applies, so which room is open
 * never decides whether a new session gets the room key without the user
 * being asked.  It needs the full list of members, which is asked for
 * when it is not here.
 */
static gboolean
check_sessions(
	RoomBridge  *rb,
	GError     **error
){
	g_autofree gchar *key = NULL;
	g_autofree gchar *description = NULL;

	if (!config_bool(rb->bridge, "security.warn_unverified_devices"))
		return TRUE;
	if (matrix_room_is_encrypted(rb->room) && !rb->members_complete)
	{
		gboolean failed = rb->members_failed;

		load_all_members(rb);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                    failed ? "who is in this room could not be loaded, so nobody checked their sessions"
		                           : "who is in this room is still being loaded; try again in a moment");
		return FALSE;
	}
	unverified_sessions(rb, &key, &description);
	if (key == NULL)
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
	                    description != NULL ? description : "This room has sessions you have not verified");
	return FALSE;
}

/* The content a scheduled message is sent with (the server keeps it). */
JsonObject *
lattice_matrix_bridge_scheduled_content_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	LatticeEventData    *data
){
	RoomBridge *rb = lookup_room(self, room_id);

	if (rb == NULL)
		return NULL;
	return mention_content(rb, data, data->body != NULL ? data->body : "");
}

/*
 * lattice_matrix_bridge_send_scheduled_internal:
 *
 * A scheduled message's time came (or "send now"): through the room's
 * chat controller when one is open (its echo, the unverified-session
 * check), else straight to the send queue.
 */
gboolean
lattice_matrix_bridge_send_scheduled_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	LatticeEventData    *data,
	GError             **error
){
	RoomBridge *rb = lookup_room(self, room_id);
	guint i;

	if (rb == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "you are no longer in that room");
		return FALSE;
	}
	for (i = 0; i < self->controllers->len; i++)
	{
		LatticeChatController *c = self->controllers->pdata[i];

		if (g_strcmp0(lattice_chat_controller_get_room_id(c), room_id) == 0 &&
		    lattice_chat_controller_get_thread_root(c) == NULL)
			return lattice_chat_controller_queue_prepared_internal(c, data, error);
	}
	/* no composer open for the room */
	if (!check_sessions(rb, error))
		return FALSE;
	if (data->txn_id == NULL)
	{
		g_autofree gchar *txn = g_uuid_string_random();

		lattice_event_data_set_txn_id(data, txn);
	}
	/* a refusal has no row to be shown at: the caller keeps the message */
	return send_message(rb, data, error);
}

gboolean
lattice_matrix_bridge_not_ready_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb = lookup_room(self, room_id);

	if (rb == NULL || self->security == NULL || !matrix_room_is_encrypted(rb->room))
		return FALSE;
	if (lattice_security_center_get_crypto_state(self->security) == LATTICE_CRYPTO_STATE_STARTING)
		return TRUE;
	/* the gate below needs everybody; a list that did not come is the
	 * gate's to refuse */
	if (!config_bool(self, "security.warn_unverified_devices") || rb->members_complete || rb->members_failed)
		return FALSE;
	load_all_members(rb);
	return TRUE;
}

void
lattice_matrix_bridge_report_internal(
	LatticeMatrixBridge *self,
	const gchar         *what,
	const gchar         *why
){
	g_autoptr(GError) error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, why);

	report(self, what, error);
}

/*
 * lattice_matrix_bridge_get_scheduled:
 *
 * Returns: (transfer none) (nullable): the account's scheduled messages
 */
GListModel *
lattice_matrix_bridge_get_scheduled(
	LatticeMatrixBridge *self
){
	return self->scheduled != NULL ? lattice_bridge_scheduled_get_model(self->scheduled) : NULL;
}

gboolean
lattice_matrix_bridge_send_scheduled_now(
	LatticeMatrixBridge *self,
	const gchar         *id,
	GError             **error
){
	if (self->scheduled == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return FALSE;
	}
	return lattice_bridge_scheduled_send_now(self->scheduled, id, error);
}

gchar *
lattice_matrix_bridge_cancel_scheduled(
	LatticeMatrixBridge *self,
	const gchar         *id,
	GError             **error
){
	if (self->scheduled == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return NULL;
	}
	return lattice_bridge_scheduled_cancel(self->scheduled, id, error);
}

/* ── messages of an earlier run ──────────────────────────────────────── */

LatticeHeldState
lattice_matrix_bridge_held_state_internal(
	LatticeMatrixBridge *self,
	MatrixEvent         *echo
){
	gboolean maybe = FALSE;

	if (self->client == NULL || !matrix_send_queue_is_held(matrix_client_get_send_queue(self->client), echo, &maybe))
		return LATTICE_HELD_STATE_NONE;
	return maybe ? LATTICE_HELD_STATE_MAYBE_SENT : LATTICE_HELD_STATE_UNSENT;
}

/* The echoes held in @room_id, or in every room for NULL (never NULL). */
GPtrArray *
lattice_matrix_bridge_get_held_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	GPtrArray *echoes = self->client != NULL
	                    ? matrix_send_queue_get_held(matrix_client_get_send_queue(self->client))
	                    : g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = echoes->len; room_id != NULL && i > 0; i--)
		if (g_strcmp0(matrix_event_get_room_id(echoes->pdata[i - 1]), room_id) != 0)
			g_ptr_array_remove_index(echoes, i - 1);
	return echoes;
}

static void
on_held_state(
	GObject    *echo,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)echo;
	(void)pspec;
	lattice_matrix_bridge_update_held_internal(user_data);
}

/* One of them came with a sync after all: it leaves the queue like this. */
static void
on_held_sent(
	MatrixSendQueue *queue,
	MatrixEvent     *echo,
	gpointer         user_data
){
	LatticeMatrixBridge *self = LATTICE_MATRIX_BRIDGE(user_data);

	(void)queue;
	(void)echo;
	if (g_list_model_get_n_items(lattice_account_get_held_rooms(self->account)) > 0)
		lattice_matrix_bridge_update_held_internal(self);
}

/* The rooms with held messages, counted, into the account's list. */
static gboolean
count_held(
	gpointer user_data
){
	LatticeMatrixBridge *self = LATTICE_MATRIX_BRIDGE(user_data);
	g_autoptr(GPtrArray) echoes = NULL;
	g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;
	guint j;

	self->held_idle = 0;
	if (self->shut_down)
		return G_SOURCE_REMOVE;
	echoes = lattice_matrix_bridge_get_held_internal(self, NULL);
	for (i = 0; i < echoes->len; i++)
	{
		const gchar *room_id = matrix_event_get_room_id(echoes->pdata[i]);
		guint messages = 0;
		guint maybe = 0;
		gboolean seen = FALSE;

		/* sent, dropped or gone: count again */
		g_signal_handlers_disconnect_by_func(echoes->pdata[i], on_held_state, self);
		g_signal_connect_object(echoes->pdata[i], "notify::send-state", G_CALLBACK(on_held_state), self, 0);
		for (j = 0; j < rooms->len && !seen; j++)
			seen = g_strcmp0(lattice_held_room_get_room_id(rooms->pdata[j]), room_id) == 0;
		if (seen)
			continue;
		for (j = i; j < echoes->len; j++)
			if (g_strcmp0(matrix_event_get_room_id(echoes->pdata[j]), room_id) == 0)
			{
				messages++;
				if (lattice_matrix_bridge_held_state_internal(self, echoes->pdata[j]) == LATTICE_HELD_STATE_MAYBE_SENT)
					maybe++;
			}
		g_ptr_array_add(rooms, lattice_held_room_new_internal(room_id, messages, maybe));
		/* sending them asks the unverified-session gate, which needs
		 * everybody in the room */
		if (lookup_room(self, room_id) != NULL && matrix_room_is_encrypted(lookup_room(self, room_id)->room))
			load_all_members(lookup_room(self, room_id));
	}
	lattice_account_set_held_internal(self->account, rooms);
	return G_SOURCE_REMOVE;
}

/* Soon, once for all the changes of this turn of the loop. */
void
lattice_matrix_bridge_update_held_internal(
	LatticeMatrixBridge *self
){
	if (self->held_idle == 0 && !self->shut_down)
		self->held_idle = g_idle_add(count_held, self);
}

/*
 * act_on_held:
 *
 * Sends or drops what is held in @room_id, or in every room for NULL.
 * Sending asks the unverified-session gate per room; a room that does not
 * pass keeps its messages and the others are sent all the same.
 */
static gboolean
act_on_held(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	gboolean             send,
	GError             **error
){
	MatrixSendQueue *queue;
	g_autoptr(GPtrArray) echoes = NULL;
	g_autoptr(GHashTable) refused = NULL;
	g_autoptr(GError) why = NULL;
	guint i;

	if (self->client == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return FALSE;
	}
	queue = matrix_client_get_send_queue(self->client);
	echoes = lattice_matrix_bridge_get_held_internal(self, room_id);
	if (echoes->len == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no message waits to be sent");
		return FALSE;
	}
	refused = g_hash_table_new(g_str_hash, g_str_equal);
	for (i = 0; i < echoes->len; i++)
	{
		const gchar *in = matrix_event_get_room_id(echoes->pdata[i]);
		RoomBridge *rb = lookup_room(self, in);

		if (!send)
		{
			matrix_send_queue_cancel(queue, echoes->pdata[i], NULL);
			continue;
		}
		if (rb == NULL || g_hash_table_contains(refused, in))
			continue;
		if (!check_sessions(rb, why == NULL ? &why : NULL))
			g_hash_table_add(refused, (gpointer)in);
		else if (!matrix_send_queue_retry(queue, echoes->pdata[i], why == NULL ? &why : NULL))
			g_debug("a held message was not sent again");
	}
	if (why != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&why));
		return FALSE;
	}
	return TRUE;
}

gboolean
lattice_matrix_bridge_send_held(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	GError             **error
){
	return act_on_held(self, room_id, TRUE, error);
}

gboolean
lattice_matrix_bridge_discard_held(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	GError             **error
){
	return act_on_held(self, room_id, FALSE, error);
}

/* Whether the bridge knows @event_id came in clear text among encrypted
 * messages (note_cleartext()). */
gboolean
lattice_matrix_bridge_is_cleartext_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *event_id
){
	RoomBridge *rb = lookup_room(self, room_id);

	return rb != NULL && event_id != NULL && g_hash_table_contains(rb->cleartext, event_id);
}

/*
 * lattice_matrix_bridge_attach_controller:
 *
 * Sends what @controller emits on ::outgoing (and ::discard) to its room.
 */
void
lattice_matrix_bridge_attach_controller(
	LatticeMatrixBridge   *self,
	LatticeChatController *controller
){
	RoomBridge *rb;
	g_autofree gchar *own_name = NULL;

	if (g_ptr_array_find(self->controllers, controller, NULL))
		return;
	g_ptr_array_add(self->controllers, controller);
	g_object_weak_ref(G_OBJECT(controller), on_controller_gone, self);
	g_signal_connect(controller, "outgoing", G_CALLBACK(on_outgoing), self);
	g_signal_connect(controller, "discard", G_CALLBACK(on_discard), self);
	g_signal_connect(controller, "room-command", G_CALLBACK(on_room_command), self);
	g_signal_connect(controller, "check-trust", G_CALLBACK(on_check_trust), self);
	g_signal_connect(controller, "unverified-accepted", G_CALLBACK(on_unverified_accepted), self);
	g_signal_connect(controller, "poll", G_CALLBACK(on_poll_action), self);
	g_signal_connect(controller, "location", G_CALLBACK(on_location_action), self);
	g_signal_connect(controller, "game", G_CALLBACK(on_game_action), self);
	g_signal_connect(controller, "schedule", G_CALLBACK(on_schedule), self);
	rb = lookup_room(self, lattice_chat_controller_get_room_id(controller));
	if (rb != NULL)
	{
		lattice_chat_controller_set_encrypted(controller, matrix_room_is_encrypted(rb->room));
		own_name = lattice_convert_sender_name(rb->room, own_user_id(self));
		lattice_chat_controller_set_own_name(controller, own_name);
	}
}

/*
 * lattice_matrix_bridge_open_room:
 *
 * A frontend shows @room_id: the ROOM_OPENED plugin hook (room id and
 * name only) and the read marker.
 */
void
lattice_matrix_bridge_open_room(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;
	LatticePluginManager *plugins;

	rb = lookup_room(self, room_id);
	if (rb == NULL)
		return;
	plugins = bridge_plugins(self);
	if (plugins != NULL)
	{
		GVariantDict dict;
		g_autofree gchar *name = lattice_convert_clean_line(matrix_room_get_display_name(rb->room), 256);

		g_variant_dict_init(&dict, NULL);
		g_variant_dict_insert(&dict, "room_id", "s", rb->room_id);
		g_variant_dict_insert(&dict, "name", "s", name);
		lattice_plugin_manager_dispatch(plugins, LATTICE_PLUGIN_HOOK_ROOM_OPENED, g_variant_dict_end(&dict));
	}
	load_all_members(rb);
	lattice_matrix_bridge_mark_read(self, room_id);
}

/* Everybody in the room is known, or could not be loaded (lazy members stay
 * usable). */
static void
members_settled(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	gboolean             complete
){
	RoomBridge *rb = lookup_room(self, room_id);
	guint i;

	if (self->shut_down || rb == NULL)
		return;
	rb->members_loading = FALSE;
	rb->members_complete = complete;
	rb->members_failed = !complete;
	if (!complete || !matrix_room_is_encrypted(rb->room))
		return;
	/* the shield and the open composers' gate now know them */
	room_bridge_update_list(rb);
	for (i = 0; i < self->controllers->len; i++)
		if (self->controllers->pdata[i] != NULL)
			on_check_trust(self->controllers->pdata[i], self);
}

/* The members whose sessions a query asked for. */
typedef struct
{
	LatticeMatrixBridge *self;
	gchar               *room_id;
} MemberKeys;

static void
on_member_keys(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	MemberKeys *keys = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = matrix_crypto_machine_query_keys_finish(MATRIX_CRYPTO_MACHINE(source), result, &error);

	if (!ok)
		g_debug("Could not load the members' sessions: %s", error->message);
	members_settled(keys->self, keys->room_id, ok);
	g_object_unref(keys->self);
	g_free(keys->room_id);
	g_free(keys);
}

/*
 * on_members_loaded:
 *
 * The full member list arrived.  In an encrypted room the sessions of the
 * members nobody asked about yet come next: the shield and the gate are
 * about sessions.
 */
static void
on_members_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeMatrixBridge) self = LATTICE_MATRIX_BRIDGE(user_data);
	g_autoptr(GError) error = NULL;
	RoomBridge *rb = lookup_room(self, matrix_room_get_room_id(MATRIX_ROOM(source)));
	gint added;
	guint i;

	added = matrix_room_load_members_finish(MATRIX_ROOM(source), result, &error);
	if (added < 0)
		g_debug("Could not load the full member list: %s", error->message);
	if (self->shut_down || rb == NULL)
		return;
	if (added >= 0 && matrix_room_is_encrypted(rb->room))
	{
		MatrixCryptoMachine *machine = lattice_account_get_crypto_internal(self->account);
		g_autoptr(GPtrArray) ids = key_recipients(rb);
		g_autoptr(GPtrArray) unknown = g_ptr_array_new();
		MemberKeys *keys;

		/* encryption not running: asked again when a message needs it */
		if (machine == NULL || !matrix_crypto_machine_is_ready(machine))
		{
			members_settled(self, rb->room_id, FALSE);
			return;
		}
		for (i = 0; i < ids->len; i++)
		{
			g_autoptr(GListModel) devices = matrix_crypto_machine_get_devices(machine, ids->pdata[i]);

			if (devices == NULL || g_list_model_get_n_items(devices) == 0)
				g_ptr_array_add(unknown, ids->pdata[i]);
		}
		if (unknown->len > 0)
		{
			g_ptr_array_add(unknown, NULL);
			keys = g_new0(MemberKeys, 1);
			keys->self = g_object_ref(self);
			keys->room_id = g_strdup(rb->room_id);
			matrix_crypto_machine_query_keys_async(machine, (const gchar * const *)unknown->pdata, NULL,
			                                       on_member_keys, keys);
			return;
		}
	}
	members_settled(self, rb->room_id, added >= 0);
}

/*
 * load_all_members:
 *
 * With lazy-loaded members a room knows only who spoke recently; the
 * first time a room is opened this session, ask for everyone so
 * @-mentions and the member list cover the whole room.  The members
 * model follows by itself (on_members_changed()).
 */
static void
load_all_members(
	RoomBridge *rb
){
	if (rb->members_loading || rb->members_complete)
		return;
	rb->members_loading = TRUE;
	matrix_room_load_members_async(rb->room, NULL, on_members_loaded, g_object_ref(rb->bridge));
}

/* A read marker on its way: what to forget if the server refuses it. */
typedef struct
{
	GWeakRef  bridge;
	gchar    *room_id;
	gchar    *event_id;
} MarkRead;

static void
mark_read_free(
	MarkRead *mark
){
	g_weak_ref_clear(&mark->bridge);
	g_free(mark->room_id);
	g_free(mark->event_id);
	g_free(mark);
}

/*
 * on_marked_read:
 *
 * Accepted, matrix-glib has applied the receipt to the room (its
 * receipts-changed and count notifications update the room list at
 * once).  Refused (a 429 while "Mark all as read" sends one per room, a
 * dropped connection), the room's last_read is forgotten so the next
 * mark sends it again instead of thinking it already went out.
 */
static void
on_marked_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeMatrixBridge) self = NULL;
	MarkRead *mark;
	RoomBridge *rb;

	mark = user_data;
	if (!matrix_room_set_fully_read_finish(MATRIX_ROOM(source), result, &error))
	{
		g_debug("read marker not sent: %s", error->message);
		self = g_weak_ref_get(&mark->bridge);
		rb = (self != NULL && !self->shut_down) ? lookup_room(self, mark->room_id) : NULL;
		if (rb != NULL && g_strcmp0(rb->last_read, mark->event_id) == 0)
			g_clear_pointer(&rb->last_read, g_free);
	}
	mark_read_free(mark);
}

/*
 * lattice_matrix_bridge_mark_read:
 *
 * The room is on screen: move the fully-read marker and the read receipt
 * to the newest event from the server.  The receipt is m.read, or
 * m.read.private when security.send_read_receipts is off.  Shown
 * notifications for the room are withdrawn.
 */
void
lattice_matrix_bridge_mark_read(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;
	const gchar *event_id;
	MatrixReceiptType type;
	LatticeNotifier *notifier;
	MarkRead *mark;
	guint i;

	rb = lookup_room(self, room_id);
	if (rb == NULL || matrix_room_get_membership(rb->room) != MATRIX_MEMBERSHIP_JOIN)
		return;
	event_id = NULL;
	for (i = rb->mirror->len; i > 0 && event_id == NULL; i--)
	{
		MatrixEvent *event = rb->mirror->pdata[i - 1];

		if (!matrix_event_is_local_echo(event))
			event_id = matrix_event_get_event_id(event);
	}
	notifier = bridge_notifier(self);
	if (notifier != NULL)
		lattice_notifier_withdraw(notifier, lattice_account_get_user_id(self->account), room_id);
	if (event_id == NULL || g_strcmp0(event_id, rb->last_read) == 0)
		return;
	g_free(rb->last_read);
	rb->last_read = g_strdup(event_id);
	type = config_bool(self, "security.send_read_receipts") ? MATRIX_RECEIPT_TYPE_READ
	                                                        : MATRIX_RECEIPT_TYPE_READ_PRIVATE;
	mark = g_new0(MarkRead, 1);
	g_weak_ref_init(&mark->bridge, self);
	mark->room_id = g_strdup(rb->room_id);
	mark->event_id = g_strdup(event_id);
	matrix_room_set_fully_read_async(rb->room, event_id, event_id, type, NULL, on_marked_read, mark);
}

static void
on_typing_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_room_set_typing_finish(MATRIX_ROOM(source), result, &error))
		g_debug("typing notification not sent: %s", error->message);
}

static gboolean
on_typing_idle(
	gpointer user_data
){
	RoomBridge *rb;

	rb = user_data;
	rb->typing_stop_id = 0;
	lattice_matrix_bridge_set_typing(rb->bridge, rb->room_id, FALSE);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_matrix_bridge_set_typing:
 *
 * Debounced typing notifications (security.send_typing): "typing" goes
 * out once and again only every LATTICE_BRIDGE_TYPING_RESEND_US while the
 * user keeps typing; "stopped" goes out after LATTICE_BRIDGE_TYPING_IDLE_S
 * without a keystroke, or at once when told (message sent, composer
 * cleared).
 */
void
lattice_matrix_bridge_set_typing(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	gboolean             typing
){
	RoomBridge *rb;
	gint64 now;

	rb = lookup_room(self, room_id);
	if (rb == NULL || matrix_room_get_membership(rb->room) != MATRIX_MEMBERSHIP_JOIN)
		return;
	if (typing && !config_bool(self, "security.send_typing"))
		return;
	if (rb->typing_stop_id != 0)
	{
		g_source_remove(rb->typing_stop_id);
		rb->typing_stop_id = 0;
	}
	if (!typing)
	{
		if (rb->typing_sent)
			matrix_room_set_typing_async(rb->room, FALSE, 0, NULL, on_typing_sent, NULL);
		rb->typing_sent = FALSE;
		return;
	}
	now = g_get_monotonic_time();
	if (!rb->typing_sent || now - rb->typing_sent_at > LATTICE_BRIDGE_TYPING_RESEND_US)
	{
		matrix_room_set_typing_async(rb->room, TRUE, LATTICE_BRIDGE_TYPING_TIMEOUT_MS, NULL, on_typing_sent, NULL);
		rb->typing_sent = TRUE;
		rb->typing_sent_at = now;
	}
	rb->typing_stop_id = g_timeout_add_seconds(LATTICE_BRIDGE_TYPING_IDLE_S, on_typing_idle, rb);
}

gboolean
lattice_matrix_bridge_can_paginate(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;

	rb = lookup_room(self, room_id);
	return rb != NULL && !rb->paginating && matrix_timeline_can_paginate_backwards(rb->mtimeline);
}

gboolean
lattice_matrix_bridge_has_older(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;

	rb = lookup_room(self, room_id);
	return rb != NULL && matrix_timeline_can_paginate_backwards(rb->mtimeline);
}

typedef struct
{
	LatticeMatrixBridge *self;
	gchar               *room_id;
} PageData;

static void
page_data_free(
	gpointer data
){
	PageData *page;

	page = data;
	g_object_unref(page->self);
	g_free(page->room_id);
	g_free(page);
}

static void
on_paginated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	PageData *page;
	RoomBridge *rb;
	GError *error;
	gboolean ok;

	task = G_TASK(user_data);
	page = g_task_get_task_data(task);
	rb = lookup_room(page->self, page->room_id);
	error = NULL;
	ok = matrix_timeline_paginate_backwards_finish(MATRIX_TIMELINE(source), result, &error);
	/* before the answer: its callback may ask for the next page at once */
	if (rb != NULL)
	{
		if (ok && rb->page_stale)
			rb->holed = TRUE;
		rb->paginating = rb->page_stale = FALSE;
	}
	if (!ok)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/*
 * lattice_matrix_bridge_get_timeline_holed:
 *
 * Whether the room's loaded timeline has a hole in it that nothing
 * marks.  When the homeserver skips messages (a limited sync) the
 * timeline is emptied and starts again; a page asked for just before
 * then still lands in front of the new events, with the skipped messages
 * missing between the two.  It stays so until the timeline is emptied
 * again (or lattice restarts).
 */
gboolean
lattice_matrix_bridge_get_timeline_holed(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;

	rb = lookup_room(self, room_id);
	return rb != NULL && rb->holed;
}

/*
 * lattice_matrix_bridge_paginate_async:
 *
 * Loads older events (the store first, then the server); they reach the
 * model through items-changed.  A second request while one runs
 * completes at once.
 */
void
lattice_matrix_bridge_paginate_async(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	RoomBridge *rb;
	PageData *page;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_matrix_bridge_paginate_async);
	rb = lookup_room(self, room_id);
	if (rb == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "unknown room");
		return;
	}
	if (rb->paginating || !matrix_timeline_can_paginate_backwards(rb->mtimeline))
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	rb->paginating = TRUE;
	page = g_new0(PageData, 1);
	page->self = g_object_ref(self);
	page->room_id = g_strdup(room_id);
	g_task_set_task_data(task, page, page_data_free);
	matrix_timeline_paginate_backwards_async(rb->mtimeline, limit > 0 ? limit : LATTICE_BRIDGE_PAGE_SIZE,
	                                         cancellable, on_paginated, g_steal_pointer(&task));
}

gboolean
lattice_matrix_bridge_paginate_finish(
	LatticeMatrixBridge  *self,
	GAsyncResult         *result,
	GError              **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* Plugin messages: plain text from the user's account. */
gboolean
lattice_matrix_bridge_send_text(
	LatticeMatrixBridge  *self,
	const gchar          *room_id,
	const gchar          *text,
	GError              **error
){
	RoomBridge *rb;
	g_autoptr(MatrixEvent) echo = NULL;

	rb = lookup_room(self, room_id);
	if (rb == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "unknown room");
		return FALSE;
	}
	echo = matrix_room_send_text(rb->room, text, NULL, error);
	return echo != NULL;
}

/* ── outgoing ────────────────────────────────────────────────────────── */

static void
report(
	LatticeMatrixBridge *self,
	const gchar         *what,
	const GError        *error
){
	g_autofree gchar *line = lattice_convert_clean_line(error != NULL ? error->message : "failed", 160);
	g_autofree gchar *text = NULL;

	/* a reply that lands after sign-out: the account may be gone, and
	 * the bridge holds no reference to it */
	if (self->shut_down)
		return;
	text = g_strdup_printf("%s: %s", what, line);
	lattice_account_report_internal(self->account, text);
}

static void
fail_echo(
	RoomBridge   *rb,
	const gchar  *txn,
	const GError *error
){
	g_autofree gchar *reason = lattice_matrix_bridge_describe_send_error(error);

	if (rb->timeline != NULL)
		lattice_timeline_model_set_send_failed(rb->timeline, txn, reason);
}

/* The m.room.message content of a reply of another kind than text. */
static JsonObject *
reply_content(
	const gchar *msgtype,
	const gchar *body,
	const gchar *formatted,
	const gchar *reply_to
){
	JsonObject *content;
	JsonObject *relates;
	JsonObject *in_reply_to;

	content = json_object_new();
	json_object_set_string_member(content, "msgtype", msgtype);
	json_object_set_string_member(content, "body", body);
	if (formatted != NULL)
	{
		json_object_set_string_member(content, "format", LATTICE_MARKDOWN_FORMAT);
		json_object_set_string_member(content, "formatted_body", formatted);
	}
	in_reply_to = json_object_new();
	json_object_set_string_member(in_reply_to, "event_id", reply_to);
	relates = json_object_new();
	json_object_set_object_member(relates, "m.in_reply_to", in_reply_to);
	json_object_set_object_member(content, "m.relates_to", relates);
	json_object_set_object_member(content, "m.mentions", json_object_new());
	return content;
}

/*
 * send_edit:
 *
 * An edit of an own message, through matrix_room_send_edit(): since
 * matrix-glib v0.6.2 it checks an encrypted original on its decrypted
 * event (own sender, a message, its msgtype kept), so an original whose
 * remote copy replaced the local echo is edited like any other.
 *
 * matrix-glib's builder names nobody, so an edit with mentions (pills) is
 * built here: `m.new_content` names everyone the message now mentions, the
 * outer `m.mentions` only those it did not mention before, as the
 * specification asks (nobody is notified twice).
 */
static MatrixEvent *
send_edit(
	LatticeMatrixBridge    *self,
	RoomBridge             *rb,
	const LatticeEventData *data,
	GError                **error
){
	const gchar *body;
	const gchar *msgtype = "m.text";
	MatrixEvent *original;
	MatrixEvent *subject;
	JsonArray *before = NULL;
	JsonArray *added;
	JsonArray *all;
	JsonObject *mentions;
	JsonObject *relates;
	JsonObject *new_content;
	g_autoptr(JsonObject) content = NULL;
	g_autofree gchar *fallback = NULL;
	guint i;

	body = (data->body != NULL) ? data->body : "";
	original = data->relates_to != NULL ? matrix_timeline_lookup_event(rb->mtimeline, data->relates_to) : NULL;
	subject = original;
	if (original != NULL && MATRIX_IS_ENCRYPTED_EVENT(original))
		subject = matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(original));
	/* nobody named; or nothing to check it against, or not ours: matrix-glib
	 * says so */
	if (data->mentions == NULL || data->mentions[0] == NULL || subject == NULL || !MATRIX_IS_MESSAGE_EVENT(subject) ||
	    g_strcmp0(matrix_event_get_sender(original), own_user_id(self)) != 0 ||
	    g_strcmp0(matrix_event_get_sender(subject), matrix_event_get_sender(original)) != 0)
		return matrix_room_send_edit(rb->room, data->relates_to, body, data->formatted_body, error);

	/* the kind it has, and whom it names now (its latest edit) */
	{
		JsonObject *effective = matrix_event_get_effective_content(subject);
		JsonNode *node = json_object_get_member(effective, "msgtype");

		if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
		    (g_strcmp0(json_node_get_string(node), "m.emote") == 0 ||
		     g_strcmp0(json_node_get_string(node), "m.notice") == 0))
			msgtype = json_node_get_string(node);
		node = json_object_get_member(effective, "m.mentions");
		if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
			node = json_object_get_member(json_node_get_object(node), "user_ids");
		else
			node = NULL;
		if (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
			before = json_node_get_array(node);
	}
	all = json_array_new();
	added = json_array_new();
	for (i = 0; data->mentions[i] != NULL; i++)
	{
		gboolean had = FALSE;
		guint j;

		if (!matrix_id_is_valid_user_id(data->mentions[i]))
			continue;
		json_array_add_string_element(all, data->mentions[i]);
		for (j = 0; before != NULL && j < json_array_get_length(before); j++)
		{
			JsonNode *node = json_array_get_element(before, j);

			had = had || (JSON_NODE_HOLDS_VALUE(node) &&
			              g_strcmp0(json_node_get_string(node), data->mentions[i]) == 0);
		}
		if (!had)
			json_array_add_string_element(added, data->mentions[i]);
	}

	new_content = json_object_new();
	json_object_set_string_member(new_content, "msgtype", msgtype);
	json_object_set_string_member(new_content, "body", body);
	content = json_object_new();
	fallback = g_strconcat("* ", body, NULL);
	json_object_set_string_member(content, "msgtype", msgtype);
	json_object_set_string_member(content, "body", fallback);
	if (data->formatted_body != NULL)
	{
		g_autofree gchar *html = g_strconcat("* ", data->formatted_body, NULL);

		json_object_set_string_member(new_content, "format", LATTICE_MARKDOWN_FORMAT);
		json_object_set_string_member(new_content, "formatted_body", data->formatted_body);
		json_object_set_string_member(content, "format", LATTICE_MARKDOWN_FORMAT);
		json_object_set_string_member(content, "formatted_body", html);
	}
	mentions = json_object_new();
	json_object_set_array_member(mentions, "user_ids", all);
	json_object_set_object_member(new_content, "m.mentions", mentions);
	json_object_set_object_member(content, "m.new_content", new_content);
	mentions = json_object_new();
	if (json_array_get_length(added) > 0)
		json_object_set_array_member(mentions, "user_ids", added);
	else
		json_array_unref(added);
	json_object_set_object_member(content, "m.mentions", mentions);
	relates = json_object_new();
	json_object_set_string_member(relates, "rel_type", "m.replace");
	json_object_set_string_member(relates, "event_id", data->relates_to);
	json_object_set_object_member(content, "m.relates_to", relates);
	return matrix_room_send_event(rb->room, "m.room.message", content, error);
}

/*
 * thread_content:
 *
 * An emote or notice in a thread (matrix-glib sends text thread replies
 * itself): `m.thread` on @root with the reply fallback, as the spec asks;
 * an explicit @reply_to makes it a real rich reply inside the thread.
 */
static JsonObject *
thread_content(
	const gchar *msgtype,
	const gchar *body,
	const gchar *formatted,
	const gchar *root,
	const gchar *reply_to
){
	JsonObject *content;
	JsonObject *relates;
	JsonObject *in_reply_to;

	content = json_object_new();
	json_object_set_string_member(content, "msgtype", msgtype);
	json_object_set_string_member(content, "body", body);
	if (formatted != NULL)
	{
		json_object_set_string_member(content, "format", LATTICE_MARKDOWN_FORMAT);
		json_object_set_string_member(content, "formatted_body", formatted);
	}
	in_reply_to = json_object_new();
	json_object_set_string_member(in_reply_to, "event_id", reply_to != NULL ? reply_to : root);
	relates = json_object_new();
	json_object_set_string_member(relates, "rel_type", "m.thread");
	json_object_set_string_member(relates, "event_id", root);
	json_object_set_boolean_member(relates, "is_falling_back", reply_to == NULL);
	json_object_set_object_member(relates, "m.in_reply_to", in_reply_to);
	json_object_set_object_member(content, "m.relates_to", relates);
	json_object_set_object_member(content, "m.mentions", json_object_new());
	return content;
}

static void set_mentions(RoomBridge *rb, const LatticeEventData *data, JsonObject *content);

/*
 * mention_content:
 *
 * The content of a text, emote or notice that mentions users (pills):
 * the same body, formatting, reply or thread relation matrix-glib would
 * build, plus `m.mentions.user_ids` (the replied-to sender included, as
 * the specification asks for replies).
 */
static JsonObject *
mention_content(
	RoomBridge             *rb,
	const LatticeEventData *data,
	const gchar            *body
){
	const gchar *msgtype;
	JsonObject *content;

	msgtype = data->kind == LATTICE_TIMELINE_ITEM_KIND_EMOTE ? "m.emote"
	        : data->kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE ? "m.notice" : "m.text";
	if (data->thread_root != NULL)
		content = thread_content(msgtype, body, data->formatted_body, data->thread_root, data->reply_to);
	else if (data->reply_to != NULL)
		content = reply_content(msgtype, body, data->formatted_body, data->reply_to);
	else
	{
		content = json_object_new();
		json_object_set_string_member(content, "msgtype", msgtype);
		json_object_set_string_member(content, "body", body);
		if (data->formatted_body != NULL)
		{
			json_object_set_string_member(content, "format", LATTICE_MARKDOWN_FORMAT);
			json_object_set_string_member(content, "formatted_body", data->formatted_body);
		}
	}
	set_mentions(rb, data, content);
	return content;
}

/* @content's `m.mentions` for @data. */
static void
set_mentions(
	RoomBridge             *rb,
	const LatticeEventData *data,
	JsonObject             *content
){
	JsonObject *mentions;
	JsonArray *users;
	g_autoptr(GPtrArray) ids = g_ptr_array_new();
	guint i;
	guint j;

	/* the users named, valid ids only, each once; the replied-to sender too */
	for (i = 0; data->mentions != NULL && data->mentions[i] != NULL; i++)
		if (matrix_id_is_valid_user_id(data->mentions[i]))
			g_ptr_array_add(ids, data->mentions[i]);
	if (data->reply_to != NULL)
	{
		MatrixEvent *original = matrix_timeline_lookup_event(rb->mtimeline, data->reply_to);
		const gchar *sender = (original != NULL) ? matrix_event_get_sender(original) : NULL;

		if (sender != NULL && g_strcmp0(sender, own_user_id(rb->bridge)) != 0)
			g_ptr_array_add(ids, (gpointer)sender);
	}
	users = json_array_new();
	for (i = 0; i < ids->len; i++)
	{
		gboolean seen = FALSE;

		for (j = 0; j < i; j++)
			seen = seen || strcmp(ids->pdata[j], ids->pdata[i]) == 0;
		if (!seen)
			json_array_add_string_element(users, ids->pdata[i]);
	}
	mentions = json_object_new();
	json_object_set_array_member(mentions, "user_ids", users);
	json_object_set_object_member(content, "m.mentions", mentions);
}

/*
 * send_media_related:
 *
 * An attachment, a voice message or a sticker that answers a message or
 * mentions users: matrix-glib's media functions take neither, so the
 * content they would build is built here with both.  An encrypted room
 * takes only an encrypted file, as there; a sticker's image may be a
 * pack's, which everybody can read.
 */
static MatrixEvent *
send_media_related(
	RoomBridge              *rb,
	const LatticeEventData  *data,
	MatrixMsgType            msgtype,
	const gchar             *body,
	const gchar             *formatted,
	MatrixMediaInfo         *info,
	GError                 **error
){
	gboolean sticker = data->kind == LATTICE_TIMELINE_ITEM_KIND_STICKER;
	const gchar *type = matrix_msg_type_to_string(msgtype);
	g_autoptr(JsonObject) content = NULL;

	if (!sticker && matrix_room_is_encrypted(rb->room) && !matrix_media_info_is_encrypted(info))
	{
		g_set_error_literal(error, MATRIX_ERROR, MATRIX_ERROR_UNTRUSTED,
		                    "Refusing to send an unencrypted attachment to an encrypted room");
		return NULL;
	}
	/* the relation, then the media over it */
	if (data->thread_root != NULL)
		content = thread_content(type, body, formatted, data->thread_root, data->reply_to);
	else if (data->reply_to != NULL)
		content = reply_content(type, body, formatted, data->reply_to);
	else
	{
		content = json_object_new();
		json_object_set_string_member(content, "msgtype", type);
		json_object_set_string_member(content, "body", body);
		if (formatted != NULL)
		{
			json_object_set_string_member(content, "format", LATTICE_MARKDOWN_FORMAT);
			json_object_set_string_member(content, "formatted_body", formatted);
		}
	}
	if (sticker)
		json_object_remove_member(content, "msgtype");
	matrix_media_info_write_to_content(info, content);
	set_mentions(rb, data, content);
	/* MSC3245, as matrix_room_send_voice_message() writes it */
	if (data->voice)
	{
		gint64 duration = CLAMP((gint64)data->audio_duration_ms, 0, MATRIX_VOICE_MAX_DURATION_MS);
		JsonObject *audio = json_object_new();
		JsonArray *samples = json_array_new();
		guint i;

		if (json_object_has_member(content, "info"))
			json_object_set_int_member(json_object_get_object_member(content, "info"), "duration", duration);
		for (i = 0; i < MIN(data->n_waveform, MATRIX_VOICE_WAVEFORM_MAX_SAMPLES); i++)
			json_array_add_int_element(samples, MIN(data->waveform[i], MATRIX_VOICE_WAVEFORM_MAX_VALUE));
		json_object_set_int_member(audio, "duration", duration);
		json_object_set_array_member(audio, "waveform", samples);
		json_object_set_string_member(content, "org.matrix.msc1767.text", body);
		json_object_set_object_member(content, "org.matrix.msc1767.audio", audio);
		json_object_set_object_member(content, "org.matrix.msc3245.voice", json_object_new());
	}
	return matrix_room_send_event(rb->room, sticker ? "m.sticker" : "m.room.message", content, error);
}

/* Whether @data needs send_media_related(). */
static gboolean
is_related(
	const LatticeEventData *data
){
	return data->reply_to != NULL || data->thread_root != NULL || (data->mentions != NULL && data->mentions[0] != NULL);
}

/*
 * send_message:
 *
 * Sends a message: the matrix echo is mapped to @txn while the call runs.
 * What matrix-glib refuses is a failed row, when there is one, and FALSE.
 */
static gboolean
send_message(
	RoomBridge        *rb,
	LatticeEventData  *data,
	GError           **failure
){
	LatticeMatrixBridge *self;
	g_autoptr(MatrixEvent) echo = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *body;

	self = rb->bridge;
	body = (data->body != NULL) ? data->body : "";
	g_free(self->sending_txn);
	self->sending_txn = g_strdup(data->txn_id);
	/* pills: matrix-glib's builders send an empty m.mentions */
	if (data->mentions != NULL && data->mentions[0] != NULL &&
	    (data->kind == LATTICE_TIMELINE_ITEM_KIND_TEXT || data->kind == LATTICE_TIMELINE_ITEM_KIND_EMOTE ||
	     data->kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE))
	{
		g_autoptr(JsonObject) content = mention_content(rb, data, body);

		echo = matrix_room_send_event(rb->room, "m.room.message", content, &error);
	}
	/* a reply in a thread (from a thread controller) */
	else if (data->thread_root != NULL &&
	    (data->kind == LATTICE_TIMELINE_ITEM_KIND_TEXT || data->kind == LATTICE_TIMELINE_ITEM_KIND_EMOTE ||
	     data->kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE))
	{
		if (data->kind == LATTICE_TIMELINE_ITEM_KIND_TEXT)
			echo = matrix_room_send_thread_reply(rb->room, data->thread_root, data->reply_to, body,
			                                     data->formatted_body, &error);
		else
		{
			g_autoptr(JsonObject) content = NULL;

			content = thread_content(data->kind == LATTICE_TIMELINE_ITEM_KIND_EMOTE ? "m.emote" : "m.notice", body,
			                         data->formatted_body, data->thread_root, data->reply_to);
			echo = matrix_room_send_event(rb->room, "m.room.message", content, &error);
		}
	}
	else switch (data->kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:
		if (data->reply_to != NULL)
		{
			g_autoptr(JsonObject) content = reply_content("m.emote", body, data->formatted_body, data->reply_to);

			echo = matrix_room_send_event(rb->room, "m.room.message", content, &error);
		}
		else
			echo = matrix_room_send_emote(rb->room, body, data->formatted_body, &error);
		break;
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE:
		if (data->reply_to != NULL)
		{
			g_autoptr(JsonObject) content = reply_content("m.notice", body, data->formatted_body, data->reply_to);

			echo = matrix_room_send_event(rb->room, "m.room.message", content, &error);
		}
		else
			echo = matrix_room_send_notice(rb->room, body, data->formatted_body, &error);
		break;
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
	{
		g_autoptr(MatrixMediaInfo) info = NULL;

		info = matrix_media_info_new(data->media_mxc, data->media_mimetype, &error);
		if (info != NULL)
		{
			if (data->media_width > 0 && data->media_height > 0)
				matrix_media_info_set_dimensions(info, (gint)data->media_width, (gint)data->media_height);
			if (data->media_size > 0)
				matrix_media_info_set_size(info, (gint64)data->media_size);
			echo = is_related(data)
			       ? send_media_related(rb, data, MATRIX_MSG_TYPE_IMAGE, body, NULL, info, &error)
			       : matrix_room_send_sticker(rb->room, body, info, &error);
		}
		break;
	}
	case LATTICE_TIMELINE_ITEM_KIND_TEXT:
	default:
		if (data->reply_to != NULL)
			echo = matrix_room_send_reply(rb->room, data->reply_to, body, data->formatted_body, &error);
		else
			echo = matrix_room_send_text(rb->room, body, data->formatted_body, &error);
		break;
	}
	g_clear_pointer(&self->sending_txn, g_free);

	if (echo == NULL)
	{
		fail_echo(rb, data->txn_id, error);
		g_propagate_error(failure, g_steal_pointer(&error));
		return FALSE;
	}
	/* the echo was mapped when it entered the timeline; make sure */
	if (matrix_event_get_transaction_id(echo) != NULL &&
	    !g_hash_table_contains(self->txn_map, matrix_event_get_transaction_id(echo)))
	{
		g_hash_table_insert(self->txn_map, g_strdup(matrix_event_get_transaction_id(echo)), g_strdup(data->txn_id));
		g_hash_table_replace(self->echoes, g_strdup(data->txn_id), g_object_ref(echo));
	}
	return TRUE;
}

/* ── forwarding ──────────────────────────────────────────────────────── */

/* @body without a reply's quoted fallback ("> <@alice:x> ..." lines, then
 * a blank line) */
static gchar *
strip_reply_body(
	const gchar *body
){
	const gchar *p = body;

	if (body == NULL || !g_str_has_prefix(body, "> <"))
		return g_strdup(body);
	while (*p == '>')
	{
		const gchar *end = strchr(p, '\n');

		if (end == NULL)
			return g_strdup("");
		p = end + 1;
	}
	if (*p == '\n')
		p++;
	return g_strdup(p);
}

/* @html without a reply's <mx-reply>...</mx-reply> fallback */
static gchar *
strip_reply_html(
	const gchar *html
){
	const gchar *end;

	if (html == NULL || !g_str_has_prefix(html, "<mx-reply>"))
		return g_strdup(html);
	end = strstr(html, "</mx-reply>");
	return g_strdup(end != NULL ? end + strlen("</mx-reply>") : html);
}

/*
 * send_forward:
 *
 * A forward (LatticeEventData:forward_event_id): the original event's
 * content as it shows now (its latest edit; decrypted, with an encrypted
 * attachment's key), sent again into @rb's room without its relations
 * (no reply, thread or edit), without a reply's quoted fallback, and
 * mentioning nobody (a forward pings no one).
 */
static void
send_forward(
	RoomBridge       *rb,
	LatticeEventData *data
){
	LatticeMatrixBridge *self = rb->bridge;
	RoomBridge *from = lookup_room(self, data->forward_room_id);
	MatrixEvent *original = NULL;
	g_autoptr(MatrixEvent) echo = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) content = NULL;
	g_autoptr(GList) members = NULL;
	JsonObject *source;
	JsonObject *relates;
	const gchar *type;
	gboolean was_reply;
	GList *l;

	if (from != NULL && from->mtimeline != NULL)
		original = matrix_timeline_lookup_event(from->mtimeline, data->forward_event_id);
	if (original != NULL && MATRIX_IS_ENCRYPTED_EVENT(original))
		original = matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(original));
	type = original != NULL ? matrix_event_get_event_type(original) : NULL;
	if (g_strcmp0(type, "m.room.message") != 0 && g_strcmp0(type, "m.sticker") != 0)
	{
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                            "the message to forward is not loaded (or cannot be forwarded)");
		fail_echo(rb, data->txn_id, error);
		return;
	}
	source = matrix_event_get_effective_content(original);
	relates = json_object_has_member(matrix_event_get_content(original), "m.relates_to")
	          ? json_object_get_object_member(matrix_event_get_content(original), "m.relates_to") : NULL;
	was_reply = relates != NULL && json_object_has_member(relates, "m.in_reply_to");
	content = json_object_new();
	members = json_object_get_members(source);
	for (l = members; l != NULL; l = l->next)
	{
		const gchar *name = l->data;

		if (strcmp(name, "m.relates_to") == 0 || strcmp(name, "m.new_content") == 0 || strcmp(name, "m.mentions") == 0)
			continue;
		if (was_reply && strcmp(name, "body") == 0 && JSON_NODE_HOLDS_VALUE(json_object_get_member(source, name)))
		{
			g_autofree gchar *body = strip_reply_body(json_object_get_string_member(source, name));

			json_object_set_string_member(content, name, body != NULL ? body : "");
			continue;
		}
		if (was_reply && strcmp(name, "formatted_body") == 0 && JSON_NODE_HOLDS_VALUE(json_object_get_member(source, name)))
		{
			g_autofree gchar *html = strip_reply_html(json_object_get_string_member(source, name));

			json_object_set_string_member(content, name, html != NULL ? html : "");
			continue;
		}
		json_object_set_member(content, name, json_node_copy(json_object_get_member(source, name)));
	}
	json_object_set_object_member(content, "m.mentions", json_object_new());

	g_free(self->sending_txn);
	self->sending_txn = g_strdup(data->txn_id);
	echo = matrix_room_send_event(rb->room, type, content, &error);
	g_clear_pointer(&self->sending_txn, g_free);
	if (echo == NULL)
	{
		fail_echo(rb, data->txn_id, error);
		return;
	}
	if (matrix_event_get_transaction_id(echo) != NULL &&
	    !g_hash_table_contains(self->txn_map, matrix_event_get_transaction_id(echo)))
	{
		g_hash_table_insert(self->txn_map, g_strdup(matrix_event_get_transaction_id(echo)), g_strdup(data->txn_id));
		g_hash_table_replace(self->echoes, g_strdup(data->txn_id), g_object_ref(echo));
	}
}

/* ── attachments ─────────────────────────────────────────────────────── */

typedef struct
{
	LatticeMatrixBridge *self;
	gchar               *room_id;
	LatticeEventData    *data;
	gchar               *path;
	gchar               *sha;      /* sticker cache key, or NULL */
	LatticeMediaUpload  *upload;
	gboolean             encrypted;
	gchar               *reserved;  /* the mxc:// URI an MSC2246 upload fills */
} AttachData;

static void
attach_data_free(
	AttachData *a
){
	g_object_unref(a->self);
	g_free(a->room_id);
	lattice_event_data_free(a->data);
	g_free(a->path);
	g_free(a->sha);
	lattice_media_upload_free(a->upload);
	g_free(a->reserved);
	g_free(a);
}

/* Fails the echo of an attachment and frees @a. */
static void
attach_fail(
	AttachData   *a,
	const GError *error
){
	RoomBridge *rb;

	rb = lookup_room(a->self, a->room_id);
	if (rb != NULL)
		fail_echo(rb, a->data->txn_id, error);
	attach_data_free(a);
}

/* The upload is done (@info has its source): send the event. */
static void
attach_send(
	AttachData      *a,
	MatrixMediaInfo *info
){
	RoomBridge *rb;
	LatticeMatrixBridge *self;
	g_autoptr(MatrixEvent) echo = NULL;
	g_autoptr(GError) error = NULL;
	MatrixMsgType msgtype;
	const gchar *body;

	self = a->self;
	rb = lookup_room(self, a->room_id);
	if (rb == NULL)
	{
		attach_data_free(a);
		return;
	}
	if (a->upload->filename != NULL)
		matrix_media_info_set_filename(info, a->upload->filename);
	matrix_media_info_set_size(info, (gint64)g_bytes_get_size(a->upload->data));
	if (a->upload->width > 0 && a->upload->height > 0)
		matrix_media_info_set_dimensions(info, (gint)a->upload->width, (gint)a->upload->height);
	if (a->upload->blurhash != NULL)
		matrix_media_info_set_blurhash(info, a->upload->blurhash);

	body = (a->data->body != NULL && *a->data->body != '\0') ? a->data->body : a->upload->filename;
	g_free(self->sending_txn);
	self->sending_txn = g_strdup(a->data->txn_id);
	if (a->data->kind == LATTICE_TIMELINE_ITEM_KIND_STICKER)
		echo = is_related(a->data)
		       ? send_media_related(rb, a->data, MATRIX_MSG_TYPE_IMAGE, body, NULL, info, &error)
		       : matrix_room_send_sticker(rb->room, body, info, &error);
	else if (a->data->voice && is_related(a->data))
		echo = send_media_related(rb, a->data, MATRIX_MSG_TYPE_AUDIO, "Voice message", NULL, info, &error);
	else if (a->data->voice)
		echo = matrix_room_send_voice_message(rb->room, info, a->data->audio_duration_ms, a->data->waveform,
		                                      a->data->n_waveform, NULL, &error);
	else
	{
		gboolean caption = a->data->media_filename != NULL && a->upload->filename != NULL &&
		                   a->data->body != NULL && *a->data->body != '\0' &&
		                   strcmp(a->data->body, a->data->media_filename) != 0;

		/* no caption: the name it goes out with (a HEIC became a .jpg),
		 * or the old one would be read as a caption */
		if (!caption && a->data->media_filename != NULL && a->upload->filename != NULL)
			body = a->upload->filename;
		/* the sniffed type decides: a renamed file is not an image */
		if (a->upload->is_image)
			msgtype = MATRIX_MSG_TYPE_IMAGE;
		else if (g_str_has_prefix(a->upload->mimetype, "video/"))
			msgtype = MATRIX_MSG_TYPE_VIDEO;
		else if (g_str_has_prefix(a->upload->mimetype, "audio/"))
			msgtype = MATRIX_MSG_TYPE_AUDIO;
		else
			msgtype = MATRIX_MSG_TYPE_FILE;
		/* a caption (the body differs from the file's name): body is the
		 * caption, filename the name, formatted_body the rendered caption */
		if (is_related(a->data))
			echo = send_media_related(rb, a->data, msgtype, body, caption ? a->data->formatted_body : NULL, info,
			                          &error);
		else if (caption)
			echo = matrix_room_send_media_with_caption(rb->room, msgtype, info, a->data->body,
			                                           a->data->formatted_body, &error);
		else
			echo = matrix_room_send_media(rb->room, msgtype, body, info, &error);
	}
	g_clear_pointer(&self->sending_txn, g_free);
	if (echo == NULL)
	{
		fail_echo(rb, a->data->txn_id, error);
		attach_data_free(a);
		return;
	}
	if (matrix_event_get_transaction_id(echo) != NULL &&
	    !g_hash_table_contains(self->txn_map, matrix_event_get_transaction_id(echo)))
	{
		g_hash_table_insert(self->txn_map, g_strdup(matrix_event_get_transaction_id(echo)),
		                    g_strdup(a->data->txn_id));
		g_hash_table_replace(self->echoes, g_strdup(a->data->txn_id), g_object_ref(echo));
	}
	attach_data_free(a);
}

static void
on_uploaded_encrypted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachData *a;
	g_autoptr(MatrixEncryptedFile) file = NULL;
	g_autoptr(MatrixMediaInfo) info = NULL;
	g_autoptr(JsonObject) json = NULL;
	g_autoptr(GError) error = NULL;

	a = user_data;
	file = matrix_media_manager_upload_encrypted_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	if (file == NULL)
	{
		attach_fail(a, error);
		return;
	}
	json = matrix_encrypted_file_to_json(file);
	info = matrix_media_info_new_encrypted(json, a->upload->mimetype, &error);
	if (info == NULL)
	{
		attach_fail(a, error);
		return;
	}
	attach_send(a, info);
}

static void
on_uploaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachData *a;
	g_autofree gchar *mxc = NULL;
	g_autoptr(MatrixMediaInfo) info = NULL;
	g_autoptr(GError) error = NULL;

	a = user_data;
	mxc = matrix_media_manager_upload_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	if (mxc == NULL)
	{
		attach_fail(a, error);
		return;
	}
	if (a->sha != NULL)
		g_hash_table_replace(a->self->sticker_mxc, g_strdup(a->sha), g_strdup(mxc));
	info = matrix_media_info_new(mxc, a->upload->mimetype, &error);
	if (info == NULL)
	{
		attach_fail(a, error);
		return;
	}
	attach_send(a, info);
}

/*
 * The plain upload of an attachment through MSC2246 (asynchronous
 * uploads): the mxc:// URI is reserved first (POST /media/v1/create),
 * then the bytes go to it (PUT /media/v3/upload/{server}/{id}).  A
 * server without /create answers with an error: the bridge falls back
 * to the one-shot upload for this and every later attachment.
 */
static void
on_uploaded_to(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachData *a;
	g_autoptr(MatrixMediaInfo) info = NULL;
	g_autoptr(GError) error = NULL;

	a = user_data;
	if (!matrix_media_manager_upload_to_finish(MATRIX_MEDIA_MANAGER(source), result, &error))
	{
		attach_fail(a, error);
		return;
	}
	if (a->sha != NULL)
		g_hash_table_replace(a->self->sticker_mxc, g_strdup(a->sha), g_strdup(a->reserved));
	info = matrix_media_info_new(a->reserved, a->upload->mimetype, &error);
	if (info == NULL)
	{
		attach_fail(a, error);
		return;
	}
	attach_send(a, info);
}

static void
on_content_created(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachData *a;
	MatrixMediaManager *media;
	g_autoptr(GError) error = NULL;

	a = user_data;
	media = MATRIX_MEDIA_MANAGER(source);
	a->reserved = matrix_media_manager_create_content_finish(media, result, NULL, &error);
	if (a->reserved == NULL)
	{
		/* no MSC2246 here: the one-shot upload, now and from now on */
		g_debug("asynchronous upload unavailable (%s); uploading in one request", error->message);
		a->self->no_async_upload = TRUE;
		matrix_media_manager_upload_async(media, a->upload->data, a->upload->mimetype, a->upload->filename, NULL,
		                                  on_uploaded, a);
		return;
	}
	matrix_media_manager_upload_to_async(media, a->reserved, a->upload->data, a->upload->mimetype,
	                                     a->upload->filename, NULL, on_uploaded_to, a);
}

static void
on_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachData *a;
	MatrixMediaManager *media;
	g_autoptr(GError) error = NULL;

	(void)source;
	a = user_data;
	a->upload = lattice_media_prepare_finish(result, &error);
	/* a voice recording was read: wipe it (paths outside lattice-voice- are left alone) */
	if (a->data->voice)
		lattice_voice_recording_discard_in_background(a->path);
	if (a->upload == NULL || a->self->client == NULL)
	{
		attach_fail(a, error);
		return;
	}
	/* a voice message is an Ogg stream (checked again on what is sent) */
	if (a->data->voice)
	{
		gsize len = 0;
		const guint8 *d = g_bytes_get_data(a->upload->data, &len);

		if (d == NULL || len < 4 || memcmp(d, "OggS", 4) != 0)
		{
			error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "a voice message must be Ogg");
			attach_fail(a, error);
			return;
		}
		g_free(a->upload->mimetype);
		a->upload->mimetype = g_strdup("audio/ogg");
	}

	/* a sticker image this session already uploaded */
	if (a->sha != NULL && g_hash_table_contains(a->self->sticker_mxc, a->sha))
	{
		g_autoptr(MatrixMediaInfo) info = NULL;

		info = matrix_media_info_new(g_hash_table_lookup(a->self->sticker_mxc, a->sha), a->upload->mimetype, &error);
		if (info == NULL)
		{
			attach_fail(a, error);
			return;
		}
		attach_send(a, info);
		return;
	}

	/* the server's limit (m.upload.size), checked on what would be sent */
	if (!lattice_media_check_upload_size(g_bytes_get_size(a->upload->data),
	                                     matrix_media_manager_get_server_upload_limit(
	                                             matrix_client_get_media_manager(a->self->client)),
	                                     &error))
	{
		attach_fail(a, error);
		return;
	}

	media = matrix_client_get_media_manager(a->self->client);
	if (a->encrypted)
		matrix_media_manager_upload_encrypted_async(media, a->upload->data, a->upload->filename, NULL,
		                                            on_uploaded_encrypted, a);
	else if (!a->self->no_async_upload)
		matrix_media_manager_create_content_async(media, NULL, on_content_created, a);
	else
		matrix_media_manager_upload_async(media, a->upload->data, a->upload->mimetype, a->upload->filename, NULL,
		                                  on_uploaded, a);
}

/* Reads, sniffs and strips the attachment on a worker thread. */
static void
attach_prepare(
	AttachData *a
){
	lattice_media_prepare_async(a->path, config_bool(a->self, "media.strip_metadata"),
	                            config_bool(a->self, "media.compress_images"), NULL, on_prepared, a);
}

/* The sticker's hash is known: on to preparing it. */
static void
on_attach_hashed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachData *a = user_data;

	(void)source;
	a->sha = lattice_file_sha256_finish(result, NULL);
	attach_prepare(a);
}

/*
 * send_attachment:
 *
 * Reads, sniffs, strips (media.strip_metadata) and maybe compresses
 * (media.compress_images) the file on a worker thread, uploads it
 * (encrypted for encrypted rooms) and sends the event.  An encrypted room
 * without an encryptor fails before anything is uploaded.
 */
static void
send_attachment(
	RoomBridge       *rb,
	LatticeEventData *data,
	const gchar      *path
){
	AttachData *a;
	LatticeMatrixBridge *self;

	self = rb->bridge;
	if (matrix_room_is_encrypted(rb->room) && matrix_client_get_encryptor(self->client) == NULL)
	{
		g_autoptr(GError) error = g_error_new_literal(MATRIX_ERROR, MATRIX_ERROR_UNTRUSTED, "encrypted room");

		fail_echo(rb, data->txn_id, error);
		return;
	}
	a = g_new0(AttachData, 1);
	a->self = g_object_ref(self);
	a->room_id = g_strdup(rb->room_id);
	a->data = lattice_event_data_copy(data);
	a->path = g_strdup(path);
	a->encrypted = matrix_room_is_encrypted(rb->room);
	/* a sticker in a plain room is uploaded once per file: its hash
	 * names the earlier upload (read on a worker thread, never here) */
	if (data->kind == LATTICE_TIMELINE_ITEM_KIND_STICKER && !a->encrypted)
	{
		lattice_file_sha256_async(path, NULL, on_attach_hashed, a);
		return;
	}
	attach_prepare(a);
}

static void
on_redacted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	LatticeMatrixBridge *self;

	self = LATTICE_MATRIX_BRIDGE(user_data);
	if (!matrix_room_redact_finish(MATRIX_ROOM(source), result, &error))
		report(self, "Could not delete", error);
	g_object_unref(self);
}

/* A reaction being sent, and the message it belongs to. */
typedef struct
{
	LatticeMatrixBridge *self;
	gchar               *room_id;
	gchar               *target;
} ReactionWatch;

static void
reaction_watch_free(
	gpointer  data,
	GClosure *closure
){
	ReactionWatch *watch;

	(void)closure;
	watch = data;
	g_object_unref(watch->self);
	g_free(watch->room_id);
	g_free(watch->target);
	g_free(watch);
}

/*
 * on_reaction_echo_state:
 *
 * The own reaction was sent (its placeholder id became the real one),
 * failed or was cancelled: re-read the target's aggregated reactions so
 * the model holds the id a later "take it back" must redact.
 */
static void
on_reaction_echo_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	ReactionWatch *watch;
	RoomBridge *rb;
	MatrixEvent *target;

	(void)pspec;
	watch = user_data;
	/* matrix-glib (v0.3.2) gives the sent reaction its real id itself */
	rb = lookup_room(watch->self, watch->room_id);
	if (rb == NULL)
		return;
	target = matrix_timeline_lookup_event(rb->mtimeline, watch->target);
	if (target != NULL)
		sync_reactions(rb, target);
}

/*
 * on_outgoing:
 *
 * LatticeChatController::outgoing for this account's rooms.
 */
static void
on_outgoing(
	LatticeChatController *controller,
	LatticeEventData      *data,
	const gchar           *local_path,
	gpointer               user_data
){
	LatticeMatrixBridge *self;
	RoomBridge *rb;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeEventData) kept = NULL;
	g_autofree gchar *kept_path = NULL;

	self = LATTICE_MATRIX_BRIDGE(user_data);
	rb = lookup_room(self, lattice_chat_controller_get_room_id(controller));
	if (rb == NULL || self->client == NULL)
		return;

	switch (data->relation)
	{
	case LATTICE_EVENT_RELATION_REPLACE:
	{
		g_autoptr(MatrixEvent) echo = NULL;

		echo = send_edit(self, rb, data, &error);
		if (echo == NULL)
			report(self, "Could not edit", error);
		return;
	}
	case LATTICE_EVENT_RELATION_ANNOTATION:
	{
		g_autoptr(MatrixEvent) echo = NULL;
		ReactionWatch *watch;

		echo = lattice_convert_send_reaction(rb->room, data, &error);
		if (echo == NULL)
		{
			report(self, "Could not react", error);
			return;
		}
		/* a reaction echo is no row: follow it to refresh its target */
		watch = g_new0(ReactionWatch, 1);
		watch->self = g_object_ref(self);
		watch->room_id = g_strdup(rb->room_id);
		watch->target = g_strdup(data->relates_to);
		g_signal_connect_data(echo, "notify::send-state", G_CALLBACK(on_reaction_echo_state), watch,
		                      reaction_watch_free, 0);
		return;
	}
	case LATTICE_EVENT_RELATION_REDACTION:
		if (data->relates_to == NULL || g_str_has_prefix(data->relates_to, "~pending") ||
		    g_str_has_prefix(data->relates_to, "$local."))
		{
			error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "the reaction is still being sent");
			report(self, "Could not remove the reaction", error);
			return;
		}
		matrix_room_redact_async(rb->room, data->relates_to, data->body, NULL, on_redacted, g_object_ref(self));
		return;
	case LATTICE_EVENT_RELATION_NONE:
	default:
		break;
	}

	/* a retry of a message matrix-glib still holds as failed */
	if (data->txn_id != NULL)
	{
		MatrixEvent *echo = g_hash_table_lookup(self->echoes, data->txn_id);

		if (echo != NULL && matrix_event_get_send_state(echo) == MATRIX_SEND_STATE_FAILED)
		{
			if (!matrix_send_queue_retry(matrix_client_get_send_queue(self->client), echo, &error))
				fail_echo(rb, data->txn_id, error);
			return;
		}
	}
	/* as it was written first: a client of the daemon started since makes
	 * a second try from the row, which knows no file and no forward */
	{
		const gchar *path = NULL;
		const LatticeEventData *first = lattice_chat_controller_get_unsent_internal(controller, data->txn_id, &path);

		if (first != NULL)
		{
			kept = lattice_event_data_copy(first);
			kept_path = g_strdup(path);
			data = kept;
			local_path = kept_path;
		}
	}
	if (data->forward_event_id != NULL)
		send_forward(rb, data);
	else if (local_path != NULL)
		send_attachment(rb, data, local_path);
	else if (data->kind != LATTICE_TIMELINE_ITEM_KIND_TEXT && data->kind != LATTICE_TIMELINE_ITEM_KIND_EMOTE &&
	         data->kind != LATTICE_TIMELINE_ITEM_KIND_NOTICE && data->kind != LATTICE_TIMELINE_ITEM_KIND_STICKER)
	{
		/* never its file name or caption as a text in its place */
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                            "lattice no longer has what this message was made of: discard it and send it anew");
		fail_echo(rb, data->txn_id, error);
	}
	else
		send_message(rb, data, NULL);
}

/* LatticeChatController::discard: cancel what matrix-glib still holds. */
static void
on_discard(
	LatticeChatController *controller,
	const gchar           *txn_id,
	gpointer               user_data
){
	LatticeMatrixBridge *self;
	MatrixEvent *echo;

	(void)controller;
	self = LATTICE_MATRIX_BRIDGE(user_data);
	echo = (txn_id != NULL) ? g_hash_table_lookup(self->echoes, txn_id) : NULL;
	if (echo != NULL && self->client != NULL)
		matrix_send_queue_cancel(matrix_client_get_send_queue(self->client), echo, NULL);
}

/* ── room commands ───────────────────────────────────────────────────── */

typedef struct
{
	LatticeMatrixBridge *self;
	gchar               *what;   /* "/join", for error lines */
	GObject             *asker;  /* on whose behalf (lattice_account_get_asker_internal()), or NULL */
} CommandData;

static CommandData *
command_data_new(
	LatticeMatrixBridge *self,
	const gchar         *command
){
	CommandData *c;

	c = g_new0(CommandData, 1);
	c->self = g_object_ref(self);
	c->what = g_strdup_printf("/%s", command);
	g_set_object(&c->asker, lattice_account_get_asker_internal(self->account));
	return c;
}

static void
command_data_free(
	CommandData *c
){
	g_object_unref(c->self);
	g_clear_object(&c->asker);
	g_free(c->what);
	g_free(c);
}

/* The room a command made or joined: who gave the command may go there. */
static void
room_ready(
	CommandData *c,
	const gchar *room_id
){
	if (c->self->shut_down)
		return;
	lattice_account_set_asker_internal(c->self->account, c->asker);
	lattice_account_emit_room_joined_internal(c->self->account, room_id);
	lattice_account_set_asker_internal(c->self->account, NULL);
}

/* A room action finished: report a failure, free the command. */
static void
room_command_done(
	CommandData *c,
	gboolean     ok,
	GError      *error
){
	if (!ok)
		report(c->self, c->what, error);
	g_clear_error(&error);
	command_data_free(c);
}

/* One completion per matrix-glib action, each with its own finish. */
#define ROOM_COMMAND_DONE(action) \
	static void \
	on_room_command_done_##action( \
		GObject      *source, \
		GAsyncResult *result, \
		gpointer      user_data \
	){ \
		GError *error = NULL; \
		gboolean ok = matrix_room_##action##_finish(MATRIX_ROOM(source), result, &error); \
		room_command_done(user_data, ok, error); \
	}

ROOM_COMMAND_DONE(leave)
ROOM_COMMAND_DONE(set_tag)
ROOM_COMMAND_DONE(remove_tag)
ROOM_COMMAND_DONE(invite)
ROOM_COMMAND_DONE(kick)
ROOM_COMMAND_DONE(ban)
ROOM_COMMAND_DONE(unban)

static void
on_room_command_done_topic(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	gboolean ok = matrix_room_set_topic_finish(MATRIX_ROOM(source), result, &error);

	room_command_done(user_data, ok, error);
}

/* join / createroom / dm finished: the frontend may switch to the room. */
static void
on_client_command_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CommandData *c;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	c = user_data;
	if (g_strcmp0(c->what, "/join") == 0)
		room_id = matrix_client_join_room_finish(MATRIX_CLIENT(source), result, &error);
	else if (g_strcmp0(c->what, "/dm") == 0)
		room_id = matrix_client_create_dm_finish(MATRIX_CLIENT(source), result, &error);
	else
		room_id = matrix_client_create_room_finish(MATRIX_CLIENT(source), result, &error);
	if (room_id == NULL)
		report(c->self, c->what, error);
	else
		room_ready(c, room_id);
	command_data_free(c);
}

/* /delpack finished. */
static void
on_delpack_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CommandData *c;
	g_autoptr(GError) error = NULL;

	c = user_data;
	if (!lattice_account_publish_sticker_pack_finish(LATTICE_ACCOUNT(source), result, &error))
		report(c->self, c->what, error);
	command_data_free(c);
}

/* /createspace finished: like a created room, the frontend may switch to it. */
static void
on_space_command_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CommandData *c;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	c = user_data;
	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
		report(c->self, c->what, error);
	else
		room_ready(c, room_id);
	command_data_free(c);
}

static void
on_nick_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CommandData *c;
	g_autoptr(GError) error = NULL;

	c = user_data;
	if (!matrix_client_set_display_name_finish(MATRIX_CLIENT(source), result, &error))
		report(c->self, c->what, error);
	command_data_free(c);
}

static void
on_status_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeMatrixBridge) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!matrix_client_set_presence_finish(MATRIX_CLIENT(source), result, &error) && !self->shut_down)
		report(self, "Status not set", error);
}

/*
 * lattice_matrix_bridge_set_status:
 *
 * /status and the profile's status: part of presence, so shared only with
 * security.send_presence on; NULL or "" clears it.
 */
gboolean
lattice_matrix_bridge_set_status(
	LatticeMatrixBridge *self,
	const gchar         *status,
	GError             **error
){
	g_return_val_if_fail(LATTICE_IS_MATRIX_BRIDGE(self), FALSE);
	if (self->client == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return FALSE;
	}
	if (!config_bool(self, "security.send_presence"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "turn on security.send_presence to share a status");
		return FALSE;
	}
	if (status != NULL && !g_utf8_validate(status, -1, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid text");
		return FALSE;
	}
	g_free(self->own_status);
	{
		g_autofree gchar *trimmed = g_strstrip(g_strdup(status != NULL ? status : ""));

		/* g_utf8_substring() does not stop at the end of a shorter text */
		if (*trimmed == '\0')
			self->own_status = NULL;
		else if (g_utf8_strlen(trimmed, -1) > 256)
			self->own_status = g_utf8_substring(trimmed, 0, 256);
		else
			self->own_status = g_steal_pointer(&trimmed);
	}
	self->put_presence = (gint)own_presence(self);
	matrix_client_set_presence_async(self->client, own_presence(self),
	                                 self->own_status != NULL ? self->own_status : "", NULL, on_status_done,
	                                 g_object_ref(self));
	return TRUE;
}

/* the status set with /status or the profile, or NULL */
const gchar *
lattice_matrix_bridge_get_status(
	LatticeMatrixBridge *self
){
	g_return_val_if_fail(LATTICE_IS_MATRIX_BRIDGE(self), NULL);
	return self->own_status;
}

/*
 * presence_command:
 *
 * /presence online|away|offline: online or away (sharing on); offline
 * turns sharing off (security.send_presence).  Alone, it says where you
 * stand.
 */
static gboolean
presence_command(
	LatticeMatrixBridge *self,
	const gchar         *argument,
	GError             **error
){
	g_autofree gchar *word = g_strstrip(g_strdup(argument != NULL ? argument : ""));

	if (g_ascii_strcasecmp(word, "offline") == 0)
		return lattice_config_set_boolean(bridge_config(self), "security.send_presence", FALSE, error);
	if (g_ascii_strcasecmp(word, "online") != 0 && g_ascii_strcasecmp(word, "away") != 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s (/presence online, away or offline)",
		            !config_bool(self, "security.send_presence") ? "you share no presence"
		            : self->user_inactive ? "you show as away" : "you show as online");
		return FALSE;
	}
	if (!config_bool(self, "security.send_presence"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "turn on security.send_presence to share your presence");
		return FALSE;
	}
	lattice_matrix_bridge_set_user_active(self, g_ascii_strcasecmp(word, "online") == 0);
	return TRUE;
}

static void
on_notify_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CommandData *c;
	g_autoptr(GError) error = NULL;

	c = user_data;
	if (!lattice_notification_settings_finish(LATTICE_NOTIFICATION_SETTINGS(source), result, &error))
		report(c->self, c->what, error);
	command_data_free(c);
}

/* /notify all|mentions|mute|default: the room's notification level. */
static gboolean
notify_command(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *argument
){
	LatticeNotificationSettings *settings;
	LatticeRoomNotificationLevel level;
	g_autoptr(GError) error = NULL;

	settings = lattice_account_get_notification_settings(self->account);
	if (settings == NULL || room_id == NULL)
		return FALSE;
	if (!lattice_room_notification_level_from_string(argument, &level, &error))
	{
		report(self, "/notify", error);
		return TRUE;
	}
	lattice_notification_settings_set_room_level_async(settings, room_id, level, NULL, on_notify_done,
	                                                   command_data_new(self, "notify"));
	return TRUE;
}

/*
 * on_room_command:
 *
 * LatticeChatController::room-command: everything but `directory` and
 * `export`, which the frontend draws and runs.  Identifiers are validated by matrix-glib before
 * any request; failures come back as LatticeAccount::action-failed.
 */
static gboolean
on_room_command(
	LatticeChatController *controller,
	const gchar           *command,
	const gchar           *argument,
	gpointer               user_data
){
	LatticeMatrixBridge *self;
	RoomBridge *rb;
	g_auto(GStrv) words = NULL;
	const gchar *target;
	const gchar *reason;
	CommandData *c;

	self = LATTICE_MATRIX_BRIDGE(user_data);
	/* the frontends draw these: the directory, exports, the sticker
	 * picker, and the calls (lattice_call_run_command()) */
	if (g_strcmp0(command, "directory") == 0 || g_strcmp0(command, "export") == 0 ||
	    g_strcmp0(command, "sticker") == 0 || lattice_call_is_command(command) || self->client == NULL)
		return FALSE;
	if (g_strcmp0(command, "notify") == 0)
		return notify_command(self, lattice_chat_controller_get_room_id(controller), argument);
	if (lattice_moderation_room_command_internal(self->account, lattice_chat_controller_get_room_id(controller),
	                                             command, argument))
		return TRUE;
	rb = lookup_room(self, lattice_chat_controller_get_room_id(controller));
	words = g_strsplit(argument != NULL ? argument : "", " ", 2);
	target = words[0];
	reason = (words[0] != NULL && words[1] != NULL && *words[1] != '\0') ? words[1] : NULL;
	c = command_data_new(self, command);

	if (g_strcmp0(command, "join") == 0)
		matrix_client_join_room_async(self->client, target, NULL, NULL, on_client_command_done, c);
	else if (g_strcmp0(command, "createroom") == 0)
		matrix_client_create_room_async(self->client, argument, NULL, MATRIX_ROOM_PRESET_PRIVATE_CHAT, TRUE, NULL,
		                                FALSE, NULL, on_client_command_done, c);
	else if (g_strcmp0(command, "delpack") == 0)
		/* "/delpack" alone deletes the room's default pack (state key "") */
		lattice_account_delete_room_pack_async(self->account, lattice_chat_controller_get_room_id(controller),
		                                       argument != NULL ? argument : "", NULL, on_delpack_done, c);
	else if (g_strcmp0(command, "createspace") == 0)
	{
		/* "/createspace + name": this room becomes the space's first room */
		const gchar *name = argument != NULL ? argument : "";
		const gchar *here[2] = { NULL, NULL };

		if (g_str_has_prefix(name, "+ "))
		{
			here[0] = lattice_chat_controller_get_room_id(controller);
			name += 2;
		}
		lattice_account_create_space_async(self->account, name, NULL, FALSE, here[0] != NULL ? here : NULL, NULL,
		                                   on_space_command_done, c);
	}
	else if (g_strcmp0(command, "dm") == 0)
		/* private chats are encrypted by default */
		matrix_client_create_dm_async(self->client, target, TRUE, NULL, on_client_command_done, c);
	else if (g_strcmp0(command, "nick") == 0)
		matrix_client_set_display_name_async(self->client, argument, NULL, on_nick_done, c);
	else if (g_strcmp0(command, "status") == 0)
	{
		g_autoptr(GError) refused = NULL;

		if (!lattice_matrix_bridge_set_status(self, argument, &refused))
			report(self, c->what, refused);
		command_data_free(c);
	}
	else if (g_strcmp0(command, "presence") == 0)
	{
		g_autoptr(GError) refused = NULL;

		if (!presence_command(self, argument, &refused))
			report(self, c->what, refused);
		command_data_free(c);
	}
	else if (rb == NULL)
	{
		command_data_free(c);
		return FALSE;
	}
	else
	{
		if (g_strcmp0(command, "leave") == 0)
			matrix_room_leave_async(rb->room, NULL, NULL, on_room_command_done_leave, c);
		else if (g_strcmp0(command, "invite") == 0)
			matrix_room_invite_async(rb->room, target, NULL, NULL, on_room_command_done_invite, c);
		else if (g_strcmp0(command, "kick") == 0)
			matrix_room_kick_async(rb->room, target, reason, NULL, on_room_command_done_kick, c);
		else if (g_strcmp0(command, "ban") == 0)
			matrix_room_ban_async(rb->room, target, reason, NULL, on_room_command_done_ban, c);
		else if (g_strcmp0(command, "unban") == 0)
			matrix_room_unban_async(rb->room, target, NULL, NULL, on_room_command_done_unban, c);
		else if (g_strcmp0(command, "topic") == 0)
			matrix_room_set_topic_async(rb->room, argument, NULL, on_room_command_done_topic, c);
		else
		{
			command_data_free(c);
			return FALSE;
		}
	}
	return TRUE;
}

/* ── room groups ─────────────────────────────────────────────────────── */

/*
 * lattice_matrix_bridge_set_room_tag:
 *
 * One tag of a room on or off (its group in the list).  matrix-glib
 * applies an accepted change at once, so the room moves without waiting
 * for sync; a refusal is reported as "/group: ...".
 */
void
lattice_matrix_bridge_set_room_tag(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *tag,
	gboolean             add
){
	RoomBridge *rb = lookup_room(self, room_id);

	if (rb == NULL || tag == NULL)
		return;
	if (add)
		matrix_room_set_tag_async(rb->room, tag, -1.0, NULL, on_room_command_done_set_tag,
		                          command_data_new(self, "group"));
	else
		matrix_room_remove_tag_async(rb->room, tag, NULL, on_room_command_done_remove_tag,
		                             command_data_new(self, "group"));
}

static void
on_group_order_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	gboolean ok = matrix_client_set_account_data_finish(MATRIX_CLIENT(source), result, &error);

	room_command_done(user_data, ok, error);
}

/* Stores the list's groups as the model has them: the order and the
 * collapsed ones, one event (org.lattice.room_groups). */
static void
save_groups(
	LatticeMatrixBridge *self
){
	g_autoptr(JsonObject) content = json_object_new();
	JsonArray *order = json_array_new();
	JsonArray *collapsed = json_array_new();
	const gchar * const *ids;
	guint i;

	ids = lattice_room_list_model_get_group_order(self->rooms);
	for (i = 0; ids[i] != NULL && i < LATTICE_ROOM_GROUP_MAX_GROUPS; i++)
		json_array_add_string_element(order, ids[i]);
	ids = lattice_room_list_model_get_collapsed_groups(self->rooms);
	for (i = 0; ids[i] != NULL && i < LATTICE_ROOM_GROUP_MAX_GROUPS; i++)
		json_array_add_string_element(collapsed, ids[i]);
	json_object_set_array_member(content, "order", order);
	json_object_set_array_member(content, "collapsed", collapsed);
	matrix_client_set_account_data_async(self->client, LATTICE_ROOM_GROUPS_EVENT, content, NULL,
	                                     on_group_order_saved, command_data_new(self, "groups"));
}

/*
 * lattice_matrix_bridge_set_group_order:
 *
 * The order of the groups, shown at once (the model) and stored with the
 * account (org.lattice.room_groups) for every device of it.
 */
void
lattice_matrix_bridge_set_group_order(
	LatticeMatrixBridge *self,
	const gchar * const *order
){
	if (self->rooms == NULL)
		return;
	lattice_room_list_model_set_group_order(self->rooms, order);
	if (self->client != NULL)
		save_groups(self);
}

/*
 * lattice_matrix_bridge_set_collapsed_groups:
 *
 * The collapsed groups, shown at once and stored with the order.
 */
void
lattice_matrix_bridge_set_collapsed_groups(
	LatticeMatrixBridge *self,
	const gchar * const *collapsed
){
	if (self->rooms == NULL)
		return;
	lattice_room_list_model_set_collapsed_groups(self->rooms, collapsed);
	if (self->client != NULL)
		save_groups(self);
}

/* ── media download ──────────────────────────────────────────────────── */

enum
{
	DOWNLOAD_PLAIN = 1,
	DOWNLOAD_THUMBNAIL,
	DOWNLOAD_ENCRYPTED
};

static void
on_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	GBytes *bytes;
	GError *error;
	gint mode;

	task = G_TASK(user_data);
	error = NULL;
	mode = GPOINTER_TO_INT(g_task_get_task_data(task));
	if (mode == DOWNLOAD_ENCRYPTED)
		bytes = matrix_media_manager_download_encrypted_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	else if (mode == DOWNLOAD_THUMBNAIL)
		bytes = matrix_media_manager_thumbnail_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	else
		bytes = matrix_media_manager_download_finish(MATRIX_MEDIA_MANAGER(source), result, &error);
	if (bytes == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
}

/*
 * lattice_matrix_bridge_download_async:
 *
 * An mxc:// file through matrix-glib's authenticated media path and
 * encrypted cache: decrypted when @mxc_uri is the address of an encrypted
 * attachment (lattice_convert_media_address()), a server-side thumbnail
 * when a size is given.
 */
void
lattice_matrix_bridge_download_async(
	LatticeMatrixBridge *self,
	const gchar         *mxc_uri,
	guint                width,
	guint                height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixMediaManager *media;
	MatrixEncryptedFile *file;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_matrix_bridge_download_async);
	if (self->client == NULL || mxc_uri == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such media");
		g_object_unref(task);
		return;
	}
	media = matrix_client_get_media_manager(self->client);
	file = g_hash_table_lookup(self->encrypted_files, mxc_uri);
	/* never the bytes as the server has them for the file itself */
	if (file == NULL && strchr(mxc_uri, '#') != NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                        "the key of this attachment is not loaded; open its message again");
		g_object_unref(task);
		return;
	}
	if (file != NULL)
	{
		g_task_set_task_data(task, GINT_TO_POINTER(DOWNLOAD_ENCRYPTED), NULL);
		matrix_media_manager_download_encrypted_async(media, file, cancellable, on_downloaded, task);
	}
	else if (width > 0 && height > 0)
	{
		g_task_set_task_data(task, GINT_TO_POINTER(DOWNLOAD_THUMBNAIL), NULL);
		matrix_media_manager_thumbnail_async(media, mxc_uri, MIN(width, 4096), MIN(height, 4096),
		                                     MATRIX_THUMBNAIL_METHOD_SCALE, cancellable, on_downloaded, task);
	}
	else
	{
		g_task_set_task_data(task, GINT_TO_POINTER(DOWNLOAD_PLAIN), NULL);
		matrix_media_manager_download_async(media, mxc_uri, cancellable, on_downloaded, task);
	}
}

GBytes *
lattice_matrix_bridge_download_finish(
	LatticeMatrixBridge  *self,
	GAsyncResult         *result,
	GError              **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── threads (lattice-bridge-threads.c) ──────────────────────────────── */

/* The lattice transaction of a matrix echo or its remote copy, or NULL. */
const gchar *
lattice_matrix_bridge_txn_for_internal(
	LatticeMatrixBridge *self,
	MatrixEvent         *event
){
	return lattice_txn_for(self, event);
}

const gchar *
lattice_matrix_bridge_own_user_id_internal(
	LatticeMatrixBridge *self
){
	return own_user_id(self);
}

gboolean
lattice_matrix_bridge_config_bool_internal(
	LatticeMatrixBridge *self,
	const gchar         *key
){
	return config_bool(self, key);
}

/* The threads of @room_id, or NULL for a room the bridge does not know. */
LatticeBridgeThreads *
lattice_matrix_bridge_get_threads_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id
){
	RoomBridge *rb;

	rb = lookup_room(self, room_id);
	return (rb != NULL) ? rb->threads : NULL;
}

/*
 * lattice_matrix_bridge_lookup_upload:
 *
 * The mxc:// URI this session already uploaded a local image (by its
 * SHA-256) to: stickers and published packs share one upload.
 */
const gchar *
lattice_matrix_bridge_lookup_upload(
	LatticeMatrixBridge *self,
	const gchar         *sha256
){
	g_return_val_if_fail(LATTICE_IS_MATRIX_BRIDGE(self), NULL);
	return (sha256 != NULL) ? g_hash_table_lookup(self->sticker_mxc, sha256) : NULL;
}

/* Records an upload for lattice_matrix_bridge_lookup_upload(). */
void
lattice_matrix_bridge_remember_upload(
	LatticeMatrixBridge *self,
	const gchar         *sha256,
	const gchar         *mxc
){
	g_return_if_fail(LATTICE_IS_MATRIX_BRIDGE(self));
	if (sha256 != NULL && mxc != NULL)
		g_hash_table_replace(self->sticker_mxc, g_strdup(sha256), g_strdup(mxc));
}

/* ── one message, fetched (a pinned one not loaded) ──────────────────── */

typedef struct
{
	MatrixRoom  *room;
	MatrixEvent *event;
	gulong       decrypted_id;
	guint        timeout_id;
} FetchEvent;

static void
fetch_event_free(
	gpointer data
){
	FetchEvent *f = data;

	if (f->decrypted_id != 0)
		g_signal_handler_disconnect(f->event, f->decrypted_id);
	g_clear_handle_id(&f->timeout_id, g_source_remove);
	g_clear_object(&f->event);
	g_clear_object(&f->room);
	g_free(f);
}

/* the event as lattice shows it (decrypted, or the reason it is not) */
static void
fetch_event_done(
	GTask *task
){
	FetchEvent *f = g_task_get_task_data(task);
	LatticeEventData *data = lattice_convert_event(f->room, f->event, FALSE);

	if (f->decrypted_id != 0)
	{
		g_signal_handler_disconnect(f->event, f->decrypted_id);
		f->decrypted_id = 0;
	}
	g_clear_handle_id(&f->timeout_id, g_source_remove);
	if (data == NULL)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "that is not a message");
	else
	{
		lattice_matrix_bridge_register_media_internal(g_task_get_source_object(task), f->event);
		g_task_return_pointer(task, data, (GDestroyNotify)lattice_event_data_free);
	}
}

static void
on_fetched_decrypted(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	GTask *task = user_data;

	(void)object;
	(void)pspec;
	fetch_event_done(task);
	g_object_unref(task);
}

static gboolean
on_fetch_decrypt_timeout(
	gpointer user_data
){
	GTask *task = user_data;
	FetchEvent *f = g_task_get_task_data(task);

	f->timeout_id = 0;
	/* not decrypted in time: shown as undecryptable, with its reason */
	fetch_event_done(task);
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

/* @event found: converted now, or once it is decrypted (10 s at most) */
static void
fetch_event_found(
	GTask       *task,
	MatrixEvent *event
){
	FetchEvent *f = g_task_get_task_data(task);

	f->event = g_object_ref(event);
	if (MATRIX_IS_ENCRYPTED_EVENT(event) && matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(event)) == NULL)
	{
		/* the task's one reference waits: whichever of the decryption
		 * and the timeout comes first finishes it (undoing the other)
		 * and lets it go */
		f->decrypted_id = g_signal_connect(event, "notify::decrypted", G_CALLBACK(on_fetched_decrypted), task);
		f->timeout_id = g_timeout_add_seconds(10, on_fetch_decrypt_timeout, task);
		return;
	}
	fetch_event_done(task);
	g_object_unref(task);
}

static void
on_event_context(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GListModel) events = NULL;
	const gchar *event_id = g_object_get_data(G_OBJECT(task), "lattice-event");
	guint position = 0;
	guint i;

	events = matrix_room_get_event_context_finish(MATRIX_ROOM(source), result, &position, NULL, NULL, &error);
	if (events == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(events); i++)
	{
		g_autoptr(MatrixEvent) e = g_list_model_get_item(events, i);

		if (g_strcmp0(matrix_event_get_event_id(e), event_id) == 0)
		{
			fetch_event_found(task, e);
			return;
		}
	}
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the message was not found");
	g_object_unref(task);
}

/*
 * lattice_matrix_bridge_fetch_event_async:
 *
 * One message of a room, as lattice shows it: from the loaded timeline,
 * else from the homeserver (its context, /context with no neighbours),
 * decrypted when encrypted (or shown undecryptable after 10 s).
 */
void
lattice_matrix_bridge_fetch_event_async(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *event_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	RoomBridge *rb = lookup_room(self, room_id);
	FetchEvent *f;
	MatrixEvent *loaded;

	g_task_set_source_tag(task, lattice_matrix_bridge_fetch_event_async);
	if (rb == NULL || rb->room == NULL || event_id == NULL || event_id[0] != '$')
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the message was not found");
		g_object_unref(task);
		return;
	}
	f = g_new0(FetchEvent, 1);
	f->room = g_object_ref(rb->room);
	g_task_set_task_data(task, f, fetch_event_free);
	g_object_set_data_full(G_OBJECT(task), "lattice-event", g_strdup(event_id), g_free);
	loaded = rb->mtimeline != NULL ? matrix_timeline_lookup_event(rb->mtimeline, event_id) : NULL;
	if (loaded != NULL)
	{
		fetch_event_found(task, loaded);
		return;
	}
	matrix_room_get_event_context_async(rb->room, event_id, 0, cancellable, on_event_context, task);
}

LatticeEventData *
lattice_matrix_bridge_fetch_event_finish(
	LatticeMatrixBridge  *self,
	GAsyncResult         *result,
	GError              **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
