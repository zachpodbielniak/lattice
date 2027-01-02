/* lattice-chat-controller.c - what the composer's actions do in one room
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The composer of either frontend hands its text here and shows what
 * comes back; every decision about sending lives in this file:
 *
 *   - slash commands: the built-ins (/me, /shrug, /plain, /md-off,
 *     /md-on), then the commands plugins registered; "//" sends a
 *     leading slash as text; an unknown command is refused, never sent;
 *   - the plugin `before_send` chain (rewrite or veto);
 *   - Markdown or org (`composer.markdown` on/off and `composer.syntax`,
 *     per room with /md-on, /md-off, /org-on and /org-off) into body and
 *     formatted_body;
 *   - the bounds: empty and whitespace-only text, invalid UTF-8 and text
 *     over LATTICE_CHAT_MAX_MESSAGE_BYTES are refused;
 *   - the local echo, appended to the timeline in state SENDING;
 *   - the composer's mode: replying to an event, or editing one;
 *   - the unverified-session gate (`security.warn_unverified_devices`):
 *     before a message goes out the controller emits ::check-trust; the
 *     sync bridge answers with lattice_chat_controller_set_unverified()
 *     and, while the room holds sessions the user has not accepted, a
 *     send is refused with %LATTICE_ERROR_NEEDS_CONFIRMATION until
 *     lattice_chat_controller_accept_unverified() (the frontend's "send
 *     anyway").  Reactions and redactions are not gated.
 *
 * Nothing here talks to a homeserver.  Every intent leaves through
 * LatticeChatController::outgoing as plain LatticeEventData; the sync
 * bridge (or, offline, the demo account) sends it and appends the remote
 * echo, which takes the local echo over in place.
 */

#include "lattice.h"
#include "model/lattice-chat-actions-private.h"

#include <string.h>

/**
 * LatticeChatController:
 *
 * The composer's actions for one room.
 */
struct _LatticeChatController
{
	GObject               parent_instance;

	gchar                *room_id;
	LatticeTimelineModel *timeline;
	LatticePluginManager *plugins;   /* nullable */
	gboolean              markdown;  /* formatting on (composer.markdown, /md-off) */
	LatticeComposerSyntax syntax;    /* what formatting reads (composer.syntax, /org-on) */
	gboolean              encrypted;
	gchar                *reply_to;
	gint64                schedule_at; /* while scheduling: unix ms, else 0 */
	gchar                *editing;
	gchar                *own_name;
	guint                 txn_counter;
	gchar                *unverified_key;      /* the room's unaccepted session set, or NULL */
	gchar                *unverified_text;     /* what it says to the user */
	gchar                *accepted_key;        /* the set the user said "send anyway" to */
	gchar                *thread_root;         /* sends are replies in this thread, or NULL */
	GListModel           *custom_emoji;        /* LatticeStickerPack: emoticons sent inline, or NULL */
	guint64               upload_limit;        /* the server's m.upload.size, 0 unknown */
	gboolean              compress_images;     /* media.compress_images: images may shrink */
	GListModel           *members;             /* LatticeMember: names for pills, or NULL */
	LatticeChatCommandHook command_hook;       /* /group, /ungroup, /groups: the app's (lattice-app-groups.c) */
	gpointer              command_hook_data;
	GDestroyNotify        command_hook_destroy;
	LatticeChatPeopleFunc people_func;         /* whom /invite and /dm offer: the app's */
	gpointer              people_data;         /* the LatticeApp (weak) */
	GHashTable           *unsent;              /* transaction id -> Unsent: what went out and is not sent */
};

/*
 * A message as it left (::outgoing), kept until the server has it.  Its row
 * knows neither the file nor the forward, the voice message or whom it
 * mentions, so a second try needs this.
 */
typedef struct
{
	LatticeEventData *data;
	gchar            *path;   /* the file to upload, or NULL */
} Unsent;

static void
unsent_free(
	gpointer data
){
	Unsent *unsent = data;

	lattice_event_data_free(unsent->data);
	g_free(unsent->path);
	g_free(unsent);
}

G_DEFINE_FINAL_TYPE(LatticeChatController, lattice_chat_controller, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ROOM_ID,
	PROP_MARKDOWN,
	PROP_SYNTAX,
	PROP_ENCRYPTED,
	PROP_REPLY_TO,
	PROP_EDITING,
	PROP_UNVERIFIED,
	PROP_THREAD_ROOT,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_OUTGOING,
	SIGNAL_DISCARD,
	SIGNAL_ROOM_COMMAND,
	SIGNAL_CHECK_TRUST,
	SIGNAL_UNVERIFIED_ACCEPTED,
	SIGNAL_POLL,
	SIGNAL_LOCATION,
	SIGNAL_GAME,
	SIGNAL_SCHEDULE,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* The built-in commands, in the order completion offers them. */
typedef enum
{
	BUILTIN_NONE,
	BUILTIN_ME,
	BUILTIN_SHRUG,
	BUILTIN_PLAIN,
	BUILTIN_MD_OFF,
	BUILTIN_MD_ON,
	BUILTIN_ORG_ON,
	BUILTIN_ORG_OFF,
	BUILTIN_ROOM,      /* a room or account command, run by the sync bridge */
	BUILTIN_ROOM_ARG,  /* the same, with a required argument */
	BUILTIN_POLL,      /* /poll: lattice-chat-actions.c */
	BUILTIN_LOCATION,  /* /location: lattice-chat-actions.c */
	BUILTIN_VOTE,      /* /vote: lattice-chat-actions.c */
	BUILTIN_END_POLL,  /* /endpoll: lattice-chat-actions.c */
	BUILTIN_GAME,      /* /game: lattice-chat-actions.c */
	BUILTIN_REACT,     /* /react: the reply target, else the newest message of someone else */
	BUILTIN_LATER,     /* /later: send later */
	BUILTIN_HOOK       /* /group, /ungroup, /groups: the app's command hook */
} Builtin;

static const struct
{
	const gchar *name;
	Builtin      id;
	const gchar *description;
} builtins[] = {
	{ "me", BUILTIN_ME, "Send an action: /me waves" },
	{ "later", BUILTIN_LATER, "Send later: /later 30m text, /later tomorrow 9:00 text, /later mon 18:30 text (M-x scheduled-messages lists them)" },
	{ "react", BUILTIN_REACT, "React: /react \xf0\x9f\x91\x8d or /react :thumbs_up: (to the message you reply to, else the newest one)" },
	{ "shrug", BUILTIN_SHRUG, "Put " LATTICE_CHAT_SHRUG " in front of the message" },
	{ "plain", BUILTIN_PLAIN, "Send the text as typed, without formatting" },
	{ "md-off", BUILTIN_MD_OFF, "Turn formatting off in this room" },
	{ "md-on", BUILTIN_MD_ON, "Write Markdown in this room" },
	{ "org-on", BUILTIN_ORG_ON, "Write org-mode in this room" },
	{ "org-off", BUILTIN_ORG_OFF, "Go back to Markdown in this room" },
	{ "join", BUILTIN_ROOM_ARG, "Join a room: /join #room:server" },
	{ "leave", BUILTIN_ROOM, "Leave this room" },
	{ "invite", BUILTIN_ROOM_ARG, "Invite someone: /invite @user:server" },
	{ "kick", BUILTIN_ROOM_ARG, "Remove someone: /kick @user:server [reason]" },
	{ "ban", BUILTIN_ROOM_ARG, "Ban someone: /ban @user:server [reason]" },
	{ "unban", BUILTIN_ROOM_ARG, "Lift a ban: /unban @user:server" },
	{ "topic", BUILTIN_ROOM_ARG, "Set the room topic: /topic text" },
	{ "nick", BUILTIN_ROOM_ARG, "Set your display name: /nick name" },
	{ "presence", BUILTIN_ROOM, "Your presence: /presence online|away|offline (offline stops sharing it; security.send_presence)" },
	{ "status", BUILTIN_ROOM, "Set your status (shared with presence, security.send_presence): /status at lunch; /status alone clears it" },
	{ "createroom", BUILTIN_ROOM_ARG, "Create a room: /createroom name" },
	{ "createspace", BUILTIN_ROOM_ARG, "Create a space: /createspace name (/createspace + name adds this room)" },
	{ "dm", BUILTIN_ROOM_ARG, "Start a direct chat: /dm @user:server" },
	{ "notify", BUILTIN_ROOM_ARG, "Room notifications: /notify all|mentions|mute|default" },
	{ "knock", BUILTIN_ROOM_ARG, "Ask to join a room: /knock #room:server [reason]" },
	{ "report", BUILTIN_ROOM, "Report to the server admins: /report [@user|$event] [reason] (no target: this room)" },
	{ "ignore", BUILTIN_ROOM_ARG, "Hide everything from a user: /ignore @user:server" },
	{ "unignore", BUILTIN_ROOM_ARG, "Stop ignoring a user: /unignore @user:server" },
	{ "preview", BUILTIN_ROOM_ARG, "What a room is before joining: /preview #room:server" },
	{ "space", BUILTIN_ROOM_ARG, "Show one space's rooms: /space name|all (terminal)" },
	{ "sticker", BUILTIN_ROOM, "Send a sticker: /sticker name (no name: the picker, or the list)" },
	{ "delpack", BUILTIN_ROOM, "Delete this room's image pack: /delpack [state key] (needs the power to change it)" },
	{ "threads", BUILTIN_ROOM, "This room's threads" },
	{ "thread", BUILTIN_ROOM, "Reply in a thread on the newest message (terminal; elsewhere: the message's own menu)" },
	{ "voice", BUILTIN_ROOM, "Record a voice message (terminal; GTK: the microphone button)" },
	{ "play", BUILTIN_ROOM, "Play the newest voice message, or stop (terminal)" },
	{ "read", BUILTIN_ROOM, "Read the newest text file sent here: Markdown, org, plain text, code" },
	{ "acl", BUILTIN_ROOM, "Edit the room's server ACL (terminal; GTK: Room settings)" },
	{ "restricted", BUILTIN_ROOM, "Let members of spaces join this room (terminal; GTK: Room settings)" },
	{ "upgrade", BUILTIN_ROOM, "Upgrade this room to a new version (terminal; GTK: Room settings)" },
	{ "pushers", BUILTIN_ROOM, "Push gateways: list, add (UnifiedPush or your own), remove" },
	{ "plugins", BUILTIN_ROOM, "Plugins and what they may do: grant or take back capabilities" },
	{ "lock", BUILTIN_ROOM, "Lock lattice now (security.app_lock; needs a PIN or the start-up passphrase)" },
	{ "lockpin", BUILTIN_ROOM, "Set the app-lock PIN or passphrase" },
	{ "poll", BUILTIN_POLL, "Start a poll: /poll [--undisclosed] [--multi N] Question? | Answer | Answer" },
	{ "vote", BUILTIN_VOTE, "Vote in the newest poll: /vote N (the answer's number)" },
	{ "endpoll", BUILTIN_END_POLL, "End the newest poll you started (or moderate)" },
	{ "location", BUILTIN_LOCATION, "Share a location: /location lat,lon [description] | live MINUTES | update lat,lon | stop" },
	{ "game", BUILTIN_GAME, "Start a game: /game chess|battleship|blackjack|poker [@user:server ...] (in a DM: the other person)" },
	{ "group", BUILTIN_HOOK, "Move this room to a group: /group name (a new name makes the group; no name: where it is)" },
	{ "ungroup", BUILTIN_HOOK, "Take this room out of its group (back to People or Rooms)" },
	{ "groups", BUILTIN_HOOK, "The room list's groups: /groups [up|down name | collapse|expand name | rename old = new | delete name]" },
	{ "directory", BUILTIN_ROOM, "Browse public rooms: /directory [search]" },
	{ "search", BUILTIN_ROOM, "Search this room's messages: /search words from:alice has:image since:7d" },
	{ "searchall", BUILTIN_ROOM, "Search every room's messages: /searchall words" },
	{ "find", BUILTIN_ROOM, "Find attachments: /find [words] (images, files, audio, video)" },
	{ "query", BUILTIN_ROOM, "Open the query pane: /query [LQL], e.g. /query attachments | filter kind == \"image\"" },
	{ "export", BUILTIN_ROOM, "Export this room: /export [org|json|html|text] [path] [--media] [--no-state] [--days N]" },
	{ "call", BUILTIN_ROOM, "Start or join this room's voice call" },
	{ "videocall", BUILTIN_ROOM, "Start or join this room's video call (the camera turns on)" },
	{ "hangup", BUILTIN_ROOM, "Leave the call" },
	{ "mute", BUILTIN_ROOM, "Mute or unmute the microphone in a call: /mute [on|off]" },
	{ "camera", BUILTIN_ROOM, "Turn the camera on or off in a video call: /camera [on|off]" },
	{ "screenshare", BUILTIN_ROOM, "Share a screen or window in the call (the desktop asks which): /screenshare [on|off]" },
	{ "answer", BUILTIN_ROOM, "Answer the call ringing in this room" },
	{ "decline", BUILTIN_ROOM, "Decline the call ringing in this room" },
};

/* ── GObject ─────────────────────────────────────────────────────────── */

/*
 * lattice_chat_controller_real_outgoing:
 *
 * The first handler of ::outgoing: a message is kept as it is, for
 * lattice_chat_controller_retry().  The first form stays: a client that
 * was started since makes a later one from the row, and knows less.  What
 * the server has, or was discarded, is let go here.
 */
static void
lattice_chat_controller_real_outgoing(
	LatticeChatController *self,
	LatticeEventData      *data,
	const gchar           *local_path
){
	GHashTableIter iter;
	gpointer key;
	Unsent *unsent;

	if (self->timeline == NULL)
		return;
	g_hash_table_iter_init(&iter, self->unsent);
	while (g_hash_table_iter_next(&iter, &key, NULL))
	{
		LatticeTimelineItem *item = lattice_timeline_model_lookup_txn(self->timeline, key);

		if (item == NULL || lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT)
			g_hash_table_iter_remove(&iter);
	}
	if (data->relation != LATTICE_EVENT_RELATION_NONE || data->txn_id == NULL ||
	    g_hash_table_contains(self->unsent, data->txn_id))
		return;
	unsent = g_new0(Unsent, 1);
	unsent->data = lattice_event_data_copy(data);
	unsent->path = g_strdup(local_path);
	g_hash_table_insert(self->unsent, g_strdup(data->txn_id), unsent);
}

/* (lattice-chat-actions-private.h) */
const LatticeEventData *
lattice_chat_controller_get_unsent_internal(
	LatticeChatController  *self,
	const gchar            *txn_id,
	const gchar           **local_path
){
	Unsent *unsent = txn_id != NULL ? g_hash_table_lookup(self->unsent, txn_id) : NULL;

	*local_path = unsent != NULL ? unsent->path : NULL;
	return unsent != NULL ? unsent->data : NULL;
}

static void
lattice_chat_controller_dispose(
	GObject *object
){
	LatticeChatController *self;

	self = LATTICE_CHAT_CONTROLLER(object);
	g_clear_object(&self->timeline);
	g_clear_object(&self->plugins);
	g_clear_object(&self->custom_emoji);
	g_clear_object(&self->members);
	lattice_chat_controller_set_command_hook_internal(self, NULL, NULL, NULL);
	lattice_chat_controller_set_people_func_internal(self, NULL, NULL);
	G_OBJECT_CLASS(lattice_chat_controller_parent_class)->dispose(object);
}

static void
lattice_chat_controller_finalize(
	GObject *object
){
	LatticeChatController *self;

	self = LATTICE_CHAT_CONTROLLER(object);
	g_free(self->room_id);
	g_free(self->reply_to);
	g_free(self->editing);
	g_free(self->own_name);
	g_free(self->unverified_key);
	g_free(self->unverified_text);
	g_free(self->accepted_key);
	g_free(self->thread_root);
	g_hash_table_unref(self->unsent);
	G_OBJECT_CLASS(lattice_chat_controller_parent_class)->finalize(object);
}

static void
lattice_chat_controller_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeChatController *self;

	self = LATTICE_CHAT_CONTROLLER(object);
	switch (prop_id)
	{
	case PROP_ROOM_ID:
		g_value_set_string(value, self->room_id);
		break;
	case PROP_MARKDOWN:
		g_value_set_boolean(value, self->markdown);
		break;
	case PROP_SYNTAX:
		g_value_set_enum(value, (gint)self->syntax);
		break;
	case PROP_ENCRYPTED:
		g_value_set_boolean(value, self->encrypted);
		break;
	case PROP_REPLY_TO:
		g_value_set_string(value, self->reply_to);
		break;
	case PROP_EDITING:
		g_value_set_string(value, self->editing);
		break;
	case PROP_UNVERIFIED:
		g_value_set_string(value, lattice_chat_controller_get_unverified(self));
		break;
	case PROP_THREAD_ROOT:
		g_value_set_string(value, self->thread_root);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_chat_controller_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	LatticeChatController *self;

	self = LATTICE_CHAT_CONTROLLER(object);
	switch (prop_id)
	{
	case PROP_MARKDOWN:
		lattice_chat_controller_set_markdown(self, g_value_get_boolean(value));
		break;
	case PROP_SYNTAX:
		lattice_chat_controller_set_syntax(self, (LatticeComposerSyntax)g_value_get_enum(value));
		break;
	case PROP_ENCRYPTED:
		lattice_chat_controller_set_encrypted(self, g_value_get_boolean(value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_chat_controller_class_init(
	LatticeChatControllerClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_chat_controller_dispose;
	object_class->finalize = lattice_chat_controller_finalize;
	object_class->get_property = lattice_chat_controller_get_property;
	object_class->set_property = lattice_chat_controller_set_property;

	/**
	 * LatticeChatController:room-id:
	 *
	 * The room this controller sends to.
	 */
	props[PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL,
	                                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeChatController:markdown:
	 *
	 * Whether composer text is formatted (`composer.markdown`, toggled per
	 * room with /md-off and /md-on).  What it is read as is
	 * #LatticeChatController:syntax.
	 */
	props[PROP_MARKDOWN] = g_param_spec_boolean("markdown", NULL, NULL, TRUE,
	                                            G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
	                                            G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeChatController:syntax:
	 *
	 * The markup formatted text is read as: Markdown or org
	 * (`composer.syntax`, switched per room with /org-on, /org-off and
	 * /md-on).
	 */
	props[PROP_SYNTAX] = g_param_spec_enum("syntax", NULL, NULL, LATTICE_TYPE_COMPOSER_SYNTAX,
	                                       LATTICE_COMPOSER_SYNTAX_MARKDOWN,
	                                       G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
	                                       G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeChatController:encrypted:
	 *
	 * Whether the room is end-to-end encrypted; local echoes carry it.
	 */
	props[PROP_ENCRYPTED] = g_param_spec_boolean("encrypted", NULL, NULL, FALSE,
	                                             G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
	                                             G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeChatController:reply-to:
	 *
	 * The event the next message replies to, or %NULL.
	 */
	props[PROP_REPLY_TO] = g_param_spec_string("reply-to", NULL, NULL, NULL,
	                                           G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                           G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeChatController:editing:
	 *
	 * The own event the composer is editing, or %NULL.
	 */
	props[PROP_EDITING] = g_param_spec_string("editing", NULL, NULL, NULL,
	                                          G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                          G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeChatController:unverified:
	 *
	 * While the room holds sessions the user has not verified (and not
	 * accepted with lattice_chat_controller_accept_unverified()), one line
	 * of plain text naming them; %NULL otherwise.  A send then fails with
	 * %LATTICE_ERROR_NEEDS_CONFIRMATION.
	 */
	props[PROP_UNVERIFIED] = g_param_spec_string("unverified", NULL, NULL, NULL,
	                                             G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                             G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeChatController:thread-root:
	 *
	 * The thread this controller writes into (its messages are thread
	 * replies, `m.thread`), or %NULL for the room's main timeline.
	 */
	props[PROP_THREAD_ROOT] = g_param_spec_string("thread-root", NULL, NULL, NULL,
	                                              G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                              G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeChatController::outgoing:
	 * @self: the controller
	 * @data: what to send: a message (with a transaction id, and a local
	 *   echo already in the timeline), or a relation (an edit, a reaction,
	 *   a redaction) whose @relates_to names the target
	 * @local_path: (nullable): a file to upload first (attachments and
	 *   local stickers), else %NULL
	 *
	 * Every intent leaves the controller here.  The sync bridge sends
	 * @data to the room and appends the remote echo to the timeline (or
	 * marks the transaction %LATTICE_SEND_STATE_FAILED); offline, the demo
	 * account acknowledges it.  With no handler nothing is sent.
	 */
	signals[SIGNAL_OUTGOING] = g_signal_new_class_handler("outgoing", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST,
	                                                      G_CALLBACK(lattice_chat_controller_real_outgoing),
	                                                      NULL, NULL, NULL, G_TYPE_NONE, 2,
	                                                      LATTICE_TYPE_EVENT_DATA | G_SIGNAL_TYPE_STATIC_SCOPE,
	                                                      G_TYPE_STRING);

	/**
	 * LatticeChatController::schedule:
	 * @self: the controller
	 * @data: the message as it would be sent now (body, formatting, kind,
	 *   reply, thread, mentions); no echo is in the timeline
	 * @send_at: when to send it, in milliseconds since the Unix epoch
	 *
	 * lattice_chat_controller_schedule_text() prepared a message to send
	 * later.  The sync bridge keeps it (lattice_app_get_scheduled_messages())
	 * and returns %TRUE; with no handler scheduling fails.
	 *
	 * Returns: %TRUE if the message is now scheduled
	 */
	signals[SIGNAL_SCHEDULE] = g_signal_new("schedule", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                        g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 2,
	                                        LATTICE_TYPE_EVENT_DATA | G_SIGNAL_TYPE_STATIC_SCOPE,
	                                        G_TYPE_INT64);

	/**
	 * LatticeChatController::discard:
	 * @self: the controller
	 * @txn_id: the transaction of a message that will not be sent
	 *
	 * A failed or queued message was discarded
	 * (lattice_chat_controller_discard()); the sync bridge cancels it in
	 * its send queue.  The local echo is already gone.
	 */
	signals[SIGNAL_DISCARD] = g_signal_new("discard", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                       NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * LatticeChatController::room-command:
	 * @self: the controller
	 * @command: the command without its slash (`join`, `leave`, `invite`,
	 *   `kick`, `ban`, `unban`, `topic`, `nick`, `createroom`, `createspace`, `dm`,
	 *   `directory`, `export`)
	 * @argument: what followed it, trimmed (possibly empty)
	 *
	 * A room or account command was typed.  The sync bridge runs the ones
	 * that talk to the server (errors arrive as
	 * #LatticeAccount::action-failed); a frontend handles `directory`
	 * (opening its room directory with @argument as the search) and
	 * `export` (lattice_export_parse_arguments(), then
	 * lattice_room_export_async() after asking about plaintext).  A
	 * handler returns %TRUE when it took the command; with none, the
	 * command fails with %LATTICE_ERROR_NOT_SUPPORTED.
	 *
	 * Returns: %TRUE if a handler took the command
	 */
	signals[SIGNAL_ROOM_COMMAND] = g_signal_new("room-command", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                            g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 2,
	                                            G_TYPE_STRING, G_TYPE_STRING);

	/**
	 * LatticeChatController::check-trust:
	 * @self: the controller
	 *
	 * A message is about to be sent: the sync bridge refreshes what it
	 * knows about the room's sessions now, by calling
	 * lattice_chat_controller_set_unverified().
	 */
	signals[SIGNAL_CHECK_TRUST] = g_signal_new("check-trust", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                           NULL, NULL, NULL, G_TYPE_NONE, 0);

	/**
	 * LatticeChatController::unverified-accepted:
	 * @self: the controller
	 * @key: the accepted sessions, as the sync bridge described them to
	 *   lattice_chat_controller_set_unverified()
	 *
	 * The user chose "send anyway" (lattice_chat_controller_accept_unverified()):
	 * the sync bridge remembers these sessions for the account, so they
	 * do not ask again after a restart.  A session not in @key still asks.
	 */
	signals[SIGNAL_UNVERIFIED_ACCEPTED] = g_signal_new("unverified-accepted", G_TYPE_FROM_CLASS(klass),
	                                                   G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
	                                                   G_TYPE_STRING);

	/**
	 * LatticeChatController::poll:
	 * @self: the controller
	 * @action: start, vote or end
	 * @poll: for %LATTICE_POLL_ACTION_START a draft (question, answers,
	 *   kind, max selections; no event id), otherwise the poll acted on
	 * @answer_ids: (nullable) (array zero-terminated=1): the vote for
	 *   %LATTICE_POLL_ACTION_VOTE (empty withdraws it), else %NULL
	 *
	 * A poll action, validated by the controller
	 * (lattice_chat_controller_send_poll(), _vote_poll(), _end_poll(),
	 * /poll).  The sync bridge sends it; the demo account plays the
	 * server.  A handler returns %TRUE when it took the action.
	 *
	 * Returns: %TRUE if a handler took the action
	 */
	signals[SIGNAL_POLL] = g_signal_new("poll", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                    g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 3,
	                                    LATTICE_TYPE_POLL_ACTION, LATTICE_TYPE_POLL, G_TYPE_STRV);

	/**
	 * LatticeChatController::location:
	 * @self: the controller
	 * @action: share, start live, update live or stop live
	 * @location: (nullable): the place (share, update; optional for start)
	 * @description: (nullable): the live share's description
	 * @duration_ms: how long a live share runs (start only), else 0
	 *
	 * A location action, validated by the controller
	 * (lattice_chat_controller_share_location() and the live-location
	 * calls, /location).  A handler returns %TRUE when it took it.
	 *
	 * Returns: %TRUE if a handler took the action
	 */
	signals[SIGNAL_LOCATION] = g_signal_new("location", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                        g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 4,
	                                        LATTICE_TYPE_LOCATION_ACTION, LATTICE_TYPE_LOCATION, G_TYPE_STRING,
	                                        G_TYPE_INT64);

	/**
	 * LatticeChatController::game:
	 * @self: the controller
	 * @kind: the game
	 * @invitees: (array zero-terminated=1): who to invite (the own user
	 *   takes the first seat); empty in a direct chat means the other
	 *   person
	 *
	 * A new game, validated by the controller
	 * (lattice_chat_controller_start_game(), /game).  The sync bridge
	 * sends the start event.  A handler returns %TRUE when it took it.
	 *
	 * Returns: %TRUE if a handler took the action
	 */
	signals[SIGNAL_GAME] = g_signal_new("game", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                    g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 2,
	                                    LATTICE_TYPE_GAME_KIND, G_TYPE_STRV);
}

static void
lattice_chat_controller_init(
	LatticeChatController *self
){
	self->markdown = TRUE;
	self->unsent = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, unsent_free);
}

/* ── helpers ─────────────────────────────────────────────────────────── */

/*
 * new_txn_id:
 *
 * A transaction id unique to this process run: the wall clock in
 * microseconds when the controller first sends, and a counter.
 */
static gchar *
new_txn_id(
	LatticeChatController *self
){
	self->txn_counter++;
	return g_strdup_printf("lattice.%" G_GINT64_FORMAT ".%u", g_get_real_time(), self->txn_counter);
}

/* A base event from the own user, now, with a fresh transaction id. */
static LatticeEventData *
own_event(
	LatticeChatController   *self,
	LatticeTimelineItemKind  kind
){
	LatticeEventData *data;
	g_autofree gchar *txn = NULL;

	data = lattice_event_data_new(NULL, lattice_timeline_model_get_own_user_id(self->timeline),
	                              g_get_real_time() / 1000, kind);
	txn = new_txn_id(self);
	lattice_event_data_set_txn_id(data, txn);
	lattice_event_data_set_sender_profile(data, self->own_name, NULL);
	lattice_event_data_set_encryption(data, self->encrypted, LATTICE_VERIFICATION_NONE);
	return data;
}

static void
set_string_prop(
	LatticeChatController  *self,
	gchar                 **field,
	const gchar            *value,
	guint                   prop
){
	if (g_strcmp0(*field, value) == 0)
		return;
	g_free(*field);
	*field = g_strdup(value);
	g_object_notify_by_pspec(G_OBJECT(self), props[prop]);
}

/*
 * check_body:
 *
 * The bounds every outgoing text meets: valid UTF-8, something other than
 * whitespace, at most LATTICE_CHAT_MAX_MESSAGE_BYTES.
 */
static gboolean
check_body(
	const gchar  *text,
	GError      **error
){
	const gchar *p;
	gsize len;

	if (!g_utf8_validate(text, -1, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the message is not valid UTF-8");
		return FALSE;
	}
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (!g_unichar_isspace(g_utf8_get_char(p)))
			break;
	}
	if (*p == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "nothing to send");
		return FALSE;
	}
	len = strlen(text);
	if (len > LATTICE_CHAT_MAX_MESSAGE_BYTES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "the message is too long (%" G_GSIZE_FORMAT " bytes; at most %d)",
		            len, LATTICE_CHAT_MAX_MESSAGE_BYTES);
		return FALSE;
	}
	return TRUE;
}

/* Text without leading and trailing whitespace (newlines included). */
static gchar *
trimmed(
	const gchar *text
){
	return g_strstrip(g_strdup(text));
}

/*
 * render_mentions:
 *
 * Plain body and, when formatting is on and the text has formatting, the
 * formatted body, with pills: the room's members' ids become links with
 * their display names as text, and every mentioned user id is returned for
 * m.mentions.  Without formatting the body goes out as typed; the ids
 * it names are still mentions.  Formatted text is read as the room's
 * syntax.
 */
static void
render_mentions(
	LatticeChatController  *self,
	const gchar            *text,
	gboolean                markdown,
	gchar                 **body,
	gchar                 **formatted,
	gchar                ***mentions
){
	g_autoptr(GHashTable) names = NULL;
	guint i;

	*formatted = NULL;
	*mentions = NULL;
	names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	for (i = 0; self->members != NULL && i < g_list_model_get_n_items(self->members); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(self->members, i);
		const gchar *name = lattice_member_get_display_name(member);

		if (name != NULL && *name != '\0' && lattice_member_get_user_id(member) != NULL)
			g_hash_table_replace(names, g_strdup(lattice_member_get_user_id(member)), g_strdup(name));
	}
	if (markdown && self->syntax == LATTICE_COMPOSER_SYNTAX_ORG &&
	    lattice_org_render_mentions(text, names, body, formatted, mentions))
		return;
	if (markdown && self->syntax != LATTICE_COMPOSER_SYNTAX_ORG &&
	    lattice_markdown_render_mentions(text, names, body, formatted, mentions))
		return;
	g_clear_pointer(formatted, g_free);
	if (*body == NULL)
		*body = g_strdup(text);
	if (*mentions == NULL)
	{
		/* plain text: the ids typed are the mentions */
		GPtrArray *ids = g_ptr_array_new();
		gsize from = 0;
		gsize start;
		gsize end;

		while (lattice_markdown_next_mention(text, from, &start, &end))
		{
			gchar *id = g_strndup(text + start, end - start);
			gboolean seen = FALSE;

			from = end;
			for (i = 0; i < ids->len; i++)
				seen = seen || strcmp(ids->pdata[i], id) == 0;
			if (id[0] == '@' && !seen)
				g_ptr_array_add(ids, id);
			else
				g_free(id);
		}
		g_ptr_array_add(ids, NULL);
		*mentions = (gchar **)g_ptr_array_free(ids, FALSE);
	}
}

/*
 * apply_custom_emoji:
 *
 * `:shortcode:` naming a custom emoji of the room's packs becomes an
 * inline `<img data-mx-emoticon>` in the formatted body (the plain body
 * keeps the shortcode).
 */
static void
apply_custom_emoji(
	LatticeChatController  *self,
	const gchar            *body,
	gchar                 **formatted
){
	gchar *with;

	if (self->custom_emoji == NULL || body == NULL)
		return;
	with = lattice_sticker_packs_render_emoticons(self->custom_emoji, body, *formatted);
	if (with == NULL)
		return;
	g_free(*formatted);
	*formatted = with;
}

/*
 * parse_command:
 *
 * Splits "/name args" into its parts.  Not a command: no leading "/",
 * a "//" escape, or a first word with another "/" in it (a path).
 */
static gboolean
parse_command(
	const gchar  *text,
	gchar       **name,
	gchar       **args
){
	const gchar *end;
	g_autofree gchar *word = NULL;

	*name = NULL;
	*args = NULL;
	if (text[0] != '/' || text[1] == '/' || text[1] == '\0' || g_ascii_isspace(text[1]))
		return FALSE;
	end = text + 1;
	while (*end != '\0' && !g_ascii_isspace(*end))
		end++;
	word = g_strndup(text + 1, (gsize)(end - text - 1));
	if (strchr(word, '/') != NULL)
		return FALSE;
	*name = g_ascii_strdown(word, -1);
	*args = trimmed(end);
	return TRUE;
}

static Builtin
lookup_builtin(
	const gchar *name
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(builtins); i++)
	{
		if (strcmp(builtins[i].name, name) == 0)
			return builtins[i].id;
	}
	return BUILTIN_NONE;
}

/* The item of @event_id, or NULL. */
static LatticeTimelineItem *
lookup(
	LatticeChatController *self,
	const gchar           *event_id
){
	return lattice_timeline_model_lookup(self->timeline, event_id, NULL);
}

static gboolean
is_message_kind(
	LatticeTimelineItemKind kind
){
	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_TEXT:
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE:
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
	case LATTICE_TIMELINE_ITEM_KIND_POLL:
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
	case LATTICE_TIMELINE_ITEM_KIND_GAME:
		return TRUE;
	default:
		return FALSE;
	}
}

/*
 * newest_reaction_target:
 *
 * The event /react reacts to without a reply target: the newest message
 * someone else sent that the server has (an event id), skipping state,
 * dividers and our own lines.  NULL when there is none.
 */
static const gchar *
newest_reaction_target(
	LatticeChatController *self
){
	guint n;
	guint i;

	if (self->timeline == NULL)
		return NULL;
	n = g_list_model_get_n_items(G_LIST_MODEL(self->timeline));
	for (i = n; i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(self->timeline), i - 1);
		LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);

		if (kind == LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER || kind == LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER ||
		    kind == LATTICE_TIMELINE_ITEM_KIND_STATE || kind == LATTICE_TIMELINE_ITEM_KIND_CALL ||
		    kind == LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING)
			continue;
		if (lattice_timeline_item_get_is_own(item) || lattice_timeline_item_get_event_id(item) == NULL)
			continue;
		/* the item outlives this frame: the model holds it */
		return lattice_timeline_item_get_event_id(item);
	}
	return NULL;
}

/* the longest thing /react is asked with: a shortcode, or a custom emoji's URI */
#define MAX_REACTION_ARGUMENT (512)

/*
 * run_react:
 *
 * /react KEY: toggles the reaction KEY (an emoji, or the :shortcode: of a
 * custom emoji or one the emoji table knows) on the message being replied to, else on the newest
 * message of someone else.  The reply target is consumed.  A frontend
 * without a reaction picker (the terminal) reacts with this.
 */
static gboolean
run_react(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
){
	g_autofree gchar *key = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *emoji = NULL;

	key = g_strstrip(g_strdup(args));
	if (*key == '\0' || strchr(key, ' ') != NULL || strlen(key) > MAX_REACTION_ARGUMENT)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/react needs one emoji: /react :thumbs_up:");
		return FALSE;
	}
	emoji = lattice_chat_controller_find_reaction_key(self, key);
	if (emoji == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no emoji called %s", key);
		return FALSE;
	}
	target = g_strdup(self->reply_to != NULL ? self->reply_to : newest_reaction_target(self));
	if (target == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "nothing to react to here");
		return FALSE;
	}
	if (!lattice_chat_controller_toggle_reaction(self, target, emoji, error))
		return FALSE;
	if (self->reply_to != NULL)
		set_string_prop(self, &self->reply_to, NULL, PROP_REPLY_TO);
	if (feedback != NULL)
	{
		g_autofree gchar *name = lattice_chat_controller_describe_reaction(self, emoji);

		*feedback = g_strdup_printf("Reacted with %s", name);
	}
	return TRUE;
}

/*
 * lattice_chat_controller_check_trust_internal:
 *
 * The unverified-session gate: asks the bridge for the room's state, then
 * refuses while the room holds sessions the user has not accepted.
 * Everything with content of the user's passes it: messages of every kind,
 * edits, new polls and places.  Reactions, removals, votes, the end of a
 * poll and games do not (docs/e2ee-ux/index.org).
 */
gboolean
lattice_chat_controller_check_trust_internal(
	LatticeChatController  *self,
	GError                **error
){
	g_signal_emit(self, signals[SIGNAL_CHECK_TRUST], 0);
	if (self->unverified_key == NULL || g_strcmp0(self->unverified_key, self->accepted_key) == 0)
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
	                    self->unverified_text != NULL ? self->unverified_text
	                                                  : "This room has sessions you have not verified");
	return FALSE;
}

/*
 * queue_message:
 *
 * The end of every send: the local echo goes into the timeline in state
 * SENDING, the reply target is consumed, and the intent leaves through
 * ::outgoing.
 */
static gboolean
queue_message(
	LatticeChatController  *self,
	LatticeEventData       *data,
	const gchar            *local_path,
	GError                **error
){
	if (!lattice_chat_controller_check_trust_internal(self, error))
		return FALSE;
	if (self->reply_to != NULL && data->reply_to == NULL)
		lattice_event_data_set_reply(data, self->reply_to, NULL);
	/* a thread controller's messages are replies in its thread */
	if (self->thread_root != NULL && data->thread_root == NULL)
		lattice_event_data_set_reply(data, data->reply_to, self->thread_root);
	/* send later: the bridge keeps it (or hands it to the server); no echo */
	if (self->schedule_at > 0)
	{
		gboolean handled = FALSE;

		g_signal_emit(self, signals[SIGNAL_SCHEDULE], 0, data, self->schedule_at, &handled);
		if (!handled)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
			                    "sending later needs a signed-in account");
			return FALSE;
		}
		set_string_prop(self, &self->reply_to, NULL, PROP_REPLY_TO);
		return TRUE;
	}
	if (!lattice_timeline_model_add_local_echo(self->timeline, data))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "could not queue the message");
		return FALSE;
	}
	set_string_prop(self, &self->reply_to, NULL, PROP_REPLY_TO);
	g_signal_emit(self, signals[SIGNAL_OUTGOING], 0, data, local_path);
	return TRUE;
}

/*
 * on_format_option:
 *
 * `composer.markdown` or `composer.syntax` changed (Settings, or the
 * file reloaded): the new value applies to this room too, replacing
 * what /md-off or /org-on chose here.
 */
static void
on_format_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeChatController *self = LATTICE_CHAT_CONTROLLER(user_data);
	g_autofree gchar *syntax = NULL;

	if (g_strcmp0(key, "composer.markdown") == 0)
	{
		lattice_chat_controller_set_markdown(self, lattice_config_get_boolean(config, "composer.markdown"));
		return;
	}
	syntax = lattice_config_get_string(config, "composer.syntax");
	lattice_chat_controller_set_syntax(self, lattice_composer_syntax_from_string(syntax));
}

/* ── public API ──────────────────────────────────────────────────────── */

/**
 * lattice_chat_controller_new:
 * @room_id: the room
 * @timeline: the room's timeline; local echoes go into it
 * @config: (nullable): the configuration (`composer.markdown`,
 *   `composer.syntax`); %NULL
 *   for defaults
 * @plugins: (nullable): the plugin manager whose commands and
 *   `before_send` chain apply, or %NULL for none
 *
 * Returns: (transfer full): a new controller
 */
LatticeChatController *
lattice_chat_controller_new(
	const gchar          *room_id,
	LatticeTimelineModel *timeline,
	LatticeConfig        *config,
	LatticePluginManager *plugins
){
	LatticeChatController *self;

	g_return_val_if_fail(room_id != NULL, NULL);
	g_return_val_if_fail(LATTICE_IS_TIMELINE_MODEL(timeline), NULL);
	g_return_val_if_fail(config == NULL || LATTICE_IS_CONFIG(config), NULL);
	g_return_val_if_fail(plugins == NULL || LATTICE_IS_PLUGIN_MANAGER(plugins), NULL);

	self = g_object_new(LATTICE_TYPE_CHAT_CONTROLLER, NULL);
	self->room_id = g_strdup(room_id);
	self->timeline = g_object_ref(timeline);
	self->plugins = (plugins != NULL) ? g_object_ref(plugins) : NULL;
	if (config != NULL)
	{
		g_autofree gchar *syntax = lattice_config_get_string(config, "composer.syntax");

		self->markdown = lattice_config_get_boolean(config, "composer.markdown");
		self->syntax = lattice_composer_syntax_from_string(syntax);
		/* a change in Settings reaches rooms already open */
		g_signal_connect_object(config, "changed::composer.markdown", G_CALLBACK(on_format_option), self, 0);
		g_signal_connect_object(config, "changed::composer.syntax", G_CALLBACK(on_format_option), self, 0);
		self->compress_images = lattice_config_get_boolean(config, "media.compress_images");
	}
	return self;
}

/**
 * lattice_chat_controller_get_room_id:
 * @self: a #LatticeChatController
 *
 * Returns: (transfer none): the room id
 */
const gchar *
lattice_chat_controller_get_room_id(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	return self->room_id;
}

/**
 * lattice_chat_controller_get_timeline:
 * @self: a #LatticeChatController
 *
 * Returns: (transfer none): the room's timeline
 */
LatticeTimelineModel *
lattice_chat_controller_get_timeline(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	return self->timeline;
}

/**
 * lattice_chat_controller_get_markdown:
 * @self: a #LatticeChatController
 *
 * Returns: whether text is formatted (as #LatticeChatController:syntax)
 */
gboolean
lattice_chat_controller_get_markdown(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	return self->markdown;
}

/**
 * lattice_chat_controller_set_markdown:
 * @self: a #LatticeChatController
 * @markdown: whether to format text
 *
 * Turns formatting on or off for this room (what /md-off does; /md-on
 * and /org-on turn it on).
 */
void
lattice_chat_controller_set_markdown(
	LatticeChatController *self,
	gboolean               markdown
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	markdown = !!markdown;
	if (self->markdown == markdown)
		return;
	self->markdown = markdown;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_MARKDOWN]);
}

/**
 * lattice_chat_controller_get_syntax:
 * @self: a #LatticeChatController
 *
 * Returns: the markup formatted text is read as in this room
 */
LatticeComposerSyntax
lattice_chat_controller_get_syntax(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), LATTICE_COMPOSER_SYNTAX_MARKDOWN);
	return self->syntax;
}

/**
 * lattice_chat_controller_set_syntax:
 * @self: a #LatticeChatController
 * @syntax: the markup to read formatted text as
 *
 * Switches this room between Markdown and org (what /org-on, /org-off
 * and /md-on do).  Whether text is formatted at all is
 * lattice_chat_controller_set_markdown().
 */
void
lattice_chat_controller_set_syntax(
	LatticeChatController *self,
	LatticeComposerSyntax  syntax
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	if (syntax != LATTICE_COMPOSER_SYNTAX_ORG)
		syntax = LATTICE_COMPOSER_SYNTAX_MARKDOWN;
	if (self->syntax == syntax)
		return;
	self->syntax = syntax;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNTAX]);
}

/**
 * lattice_chat_controller_set_own_name:
 * @self: a #LatticeChatController
 * @display_name: (nullable): the own user's display name
 *
 * The name local echoes carry until the server's echo replaces them.
 */
void
lattice_chat_controller_set_own_name(
	LatticeChatController *self,
	const gchar           *display_name
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	g_free(self->own_name);
	self->own_name = g_strdup(display_name);
}

/**
 * lattice_chat_controller_get_encrypted:
 * @self: a #LatticeChatController
 *
 * Returns: whether the room is marked encrypted
 */
gboolean
lattice_chat_controller_get_encrypted(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	return self->encrypted;
}

/**
 * lattice_chat_controller_set_encrypted:
 * @self: a #LatticeChatController
 * @encrypted: whether the room is end-to-end encrypted
 *
 * Local echoes carry this (the bridge sets it from room state).
 */
void
lattice_chat_controller_set_encrypted(
	LatticeChatController *self,
	gboolean               encrypted
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	encrypted = !!encrypted;
	if (self->encrypted == encrypted)
		return;
	self->encrypted = encrypted;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ENCRYPTED]);
}

/**
 * lattice_chat_controller_get_reply_to:
 * @self: a #LatticeChatController
 *
 * Returns: (transfer none) (nullable): the event the next message
 *   replies to
 */
const gchar *
lattice_chat_controller_get_reply_to(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	return self->reply_to;
}

/**
 * lattice_chat_controller_set_reply_to:
 * @self: a #LatticeChatController
 * @event_id: (nullable): the event to reply to, %NULL to stop replying
 *
 * Puts the composer in reply mode (leaving edit mode).  An event that
 * cannot be replied to (not loaded, a divider, deleted, still being sent)
 * is refused.
 *
 * Returns: %TRUE if the composer now replies to @event_id (or, for
 *   %NULL, no longer replies)
 */
gboolean
lattice_chat_controller_set_reply_to(
	LatticeChatController *self,
	const gchar           *event_id
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	if (event_id != NULL && !lattice_chat_controller_can_reply(self, lookup(self, event_id)))
		return FALSE;
	if (event_id != NULL)
		set_string_prop(self, &self->editing, NULL, PROP_EDITING);
	set_string_prop(self, &self->reply_to, event_id, PROP_REPLY_TO);
	return TRUE;
}

/**
 * lattice_chat_controller_get_editing:
 * @self: a #LatticeChatController
 *
 * Returns: (transfer none) (nullable): the own event being edited
 */
const gchar *
lattice_chat_controller_get_editing(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	return self->editing;
}

/**
 * lattice_chat_controller_start_edit:
 * @self: a #LatticeChatController
 * @event_id: an own message
 * @text: (out) (optional) (transfer full): the message's current text,
 *   for the composer
 *
 * Puts the composer in edit mode for @event_id (leaving reply mode): the
 * next lattice_chat_controller_send_text() edits it instead of sending.
 *
 * Returns: %FALSE if @event_id cannot be edited (see
 *   lattice_chat_controller_can_edit())
 */
gboolean
lattice_chat_controller_start_edit(
	LatticeChatController  *self,
	const gchar            *event_id,
	gchar                 **text
){
	LatticeTimelineItem *item;

	if (text != NULL)
		*text = NULL;
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	item = lookup(self, event_id);
	if (!lattice_chat_controller_can_edit(self, item))
		return FALSE;
	set_string_prop(self, &self->reply_to, NULL, PROP_REPLY_TO);
	set_string_prop(self, &self->editing, event_id, PROP_EDITING);
	if (text != NULL)
		*text = g_strdup(lattice_timeline_item_get_body(item));
	return TRUE;
}

/**
 * lattice_chat_controller_start_edit_last:
 * @self: a #LatticeChatController
 * @text: (out) (optional) (transfer full): the message's current text
 *
 * Edits the newest own message (what Up in an empty composer does).
 *
 * Returns: %FALSE if there is nothing to edit
 */
gboolean
lattice_chat_controller_start_edit_last(
	LatticeChatController  *self,
	gchar                 **text
){
	LatticeTimelineItem *item;

	if (text != NULL)
		*text = NULL;
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	item = lattice_chat_controller_get_last_editable(self);
	if (item == NULL)
		return FALSE;
	return lattice_chat_controller_start_edit(self, lattice_timeline_item_get_event_id(item), text);
}

/**
 * lattice_chat_controller_cancel:
 * @self: a #LatticeChatController
 *
 * Leaves reply and edit mode (Escape).
 */
void
lattice_chat_controller_cancel(
	LatticeChatController *self
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	set_string_prop(self, &self->reply_to, NULL, PROP_REPLY_TO);
	set_string_prop(self, &self->editing, NULL, PROP_EDITING);
}

/**
 * lattice_chat_controller_describe_mode:
 * @self: a #LatticeChatController
 *
 * The banner over the composer: "Replying to Alice: first line" or
 * "Editing your message", plain text; %NULL in the normal mode.
 *
 * Returns: (transfer full) (nullable): the banner text
 */
gchar *
lattice_chat_controller_describe_mode(
	LatticeChatController *self
){
	LatticeTimelineItem *item;
	g_autofree gchar *first = NULL;
	const gchar *body;
	gchar *nl;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	if (self->editing != NULL)
		return g_strdup("Editing your message");
	if (self->reply_to == NULL)
		return NULL;
	item = lookup(self, self->reply_to);
	if (item == NULL)
		return g_strdup("Replying");
	body = lattice_timeline_item_get_body(item);
	first = g_strdup(body != NULL ? body : "");
	nl = strchr(first, '\n');
	if (nl != NULL)
		*nl = '\0';
	if (g_utf8_strlen(first, -1) > 80)
	{
		g_autofree gchar *cut = g_utf8_substring(first, 0, 80);

		g_free(first);
		first = g_strconcat(cut, "\xe2\x80\xa6", NULL);
	}
	return g_strdup_printf("Replying to %s: %s", lattice_timeline_item_get_sender_name(item), first);
}

/* ── send later ──────────────────────────────────────────────────────── */

/* (lattice-chat-actions-private.h) */
gboolean
lattice_chat_controller_queue_prepared_internal(
	LatticeChatController  *self,
	LatticeEventData       *data,
	GError                **error
){
	g_autofree gchar *txn = new_txn_id(self);

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	lattice_event_data_set_txn_id(data, txn);
	lattice_event_data_set_sender_profile(data, self->own_name, NULL);
	lattice_event_data_set_encryption(data, self->encrypted, LATTICE_VERIFICATION_NONE);
	return queue_message(self, data, NULL, error);
}

/**
 * lattice_chat_controller_schedule_text:
 * @self: a #LatticeChatController
 * @text: the message, as typed in the composer (Markdown, mentions;
 *   /me, /shrug and /plain work, other commands do not)
 * @send_at: when to send it, in milliseconds since the Unix epoch (at
 *   least a minute ahead)
 * @error: return location for a #GError
 *
 * Prepares @text exactly as lattice_chat_controller_send_text() would
 * (formatting, mentions, the plugins' before_send, the reply or thread it
 * belongs to, the unverified-session check), then schedules it instead of
 * sending it: #LatticeChatController::schedule.  The account keeps it on
 * the homeserver when it supports delayed events (sent even while lattice
 * is closed), else in its encrypted store (sent while lattice runs).
 *
 * |[<!-- language="C" -->
 * gint64 in_an_hour = g_get_real_time () / 1000 + 60 * 60 * 1000;
 * if (!lattice_chat_controller_schedule_text (controller, "stand-up moved to 9", in_an_hour, &error))
 *   g_warning ("%s", error->message);
 * ]|
 *
 * Returns: %TRUE if it was scheduled
 */
gboolean
lattice_chat_controller_schedule_text(
	LatticeChatController  *self,
	const gchar            *text,
	gint64                  send_at,
	GError                **error
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *args = NULL;
	g_autofree gchar *line = NULL;
	gboolean ok;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(text != NULL, FALSE);
	if (self->editing != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "an edit cannot be sent later");
		return FALSE;
	}
	if (send_at < g_get_real_time() / 1000 + 59 * 1000)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "pick a time at least a minute ahead");
		return FALSE;
	}
	line = trimmed(text);
	if (*line == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "nothing to send later");
		return FALSE;
	}
	/* messages only: a command would run now, not later */
	if (!(line[0] == '/' && line[1] == '/') && parse_command(line, &name, &args) &&
	    lookup_builtin(name) != BUILTIN_ME && lookup_builtin(name) != BUILTIN_SHRUG &&
	    lookup_builtin(name) != BUILTIN_PLAIN)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/%s cannot be sent later: only messages can", name);
		return FALSE;
	}
	self->schedule_at = send_at;
	ok = lattice_chat_controller_send_text(self, line, NULL, error);
	self->schedule_at = 0;
	return ok;
}

/* /later WHEN TEXT */
static gboolean
run_later(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) at = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *when = NULL;

	if (!lattice_when_parse(args, now, &at, &message, error))
		return FALSE;
	if (message == NULL || *message == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/later WHEN TEXT: what should be sent?");
		return FALSE;
	}
	if (!lattice_chat_controller_schedule_text(self, message, g_date_time_to_unix(at) * 1000, error))
		return FALSE;
	when = lattice_when_describe(at, now);
	if (feedback != NULL)
		*feedback = g_strdup_printf("Scheduled for %s (M-x scheduled-messages lists them)", when);
	return TRUE;
}

/**
 * lattice_chat_controller_send_text:
 * @self: a #LatticeChatController
 * @text: what the composer holds
 * @feedback: (out) (optional) (nullable) (transfer full): plain text to
 *   show the user (a command's output, "Markdown is off"), never sent
 * @error: return location for a #GError
 *
 * Does what pressing Send means.  In edit mode the text replaces the
 * edited message.  Otherwise a command runs (built-in, then plugin;
 * "//text" sends "/text"), or the text passes the plugins' `before_send`
 * chain, is rendered as Markdown (unless /plain or /md-off) and is queued:
 * a local echo in state %LATTICE_SEND_STATE_SENDING and
 * #LatticeChatController::outgoing.
 *
 * Refused, with the composer's text to be kept: empty or whitespace-only
 * text, invalid UTF-8, a body over %LATTICE_CHAT_MAX_MESSAGE_BYTES
 * (%LATTICE_ERROR_INVALID); an unknown command (%LATTICE_ERROR_NOT_FOUND);
 * a plugin veto (%LATTICE_ERROR_DENIED, the message says who and why); a
 * failing plugin command (its error).
 *
 * Returns: %TRUE if the text was consumed (sent, edited, or a command
 *   ran): the composer clears
 */
gboolean
lattice_chat_controller_send_text(
	LatticeChatController  *self,
	const gchar            *text,
	gchar                 **feedback,
	GError                **error
){
	g_autofree gchar *line = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *args = NULL;
	g_autofree gchar *chosen = NULL;
	g_autofree gchar *rewritten = NULL;
	g_autofree gchar *reason = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *formatted = NULL;
	g_auto(GStrv) mentions = NULL;
	g_autoptr(LatticeEventData) data = NULL;
	LatticeTimelineItemKind kind;
	gboolean markdown;
	gboolean shrug;

	if (feedback != NULL)
		*feedback = NULL;
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(text != NULL, FALSE);

	if (!check_body(text, error))
		return FALSE;
	line = trimmed(text);

	/* edit mode: the text replaces the message being edited */
	if (self->editing != NULL)
	{
		g_autofree gchar *target = g_strdup(self->editing);

		if (!lattice_chat_controller_edit(self, target, line, error))
			return FALSE;
		set_string_prop(self, &self->editing, NULL, PROP_EDITING);
		return TRUE;
	}

	kind = LATTICE_TIMELINE_ITEM_KIND_TEXT;
	markdown = self->markdown;
	shrug = FALSE;

	if (line[0] == '/' && line[1] == '/')
	{
		/* "//text" is the escape for a message that starts with "/" */
		chosen = g_strdup(line + 1);
	}
	else if (parse_command(line, &name, &args))
	{
		switch (lookup_builtin(name))
		{
		case BUILTIN_ME:
			if (*args == '\0')
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/me needs some text");
				return FALSE;
			}
			kind = LATTICE_TIMELINE_ITEM_KIND_EMOTE;
			chosen = g_strdup(args);
			break;
		case BUILTIN_SHRUG:
			shrug = TRUE;
			chosen = g_strdup(args);
			break;
		case BUILTIN_PLAIN:
			if (*args == '\0')
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/plain needs some text");
				return FALSE;
			}
			markdown = FALSE;
			chosen = g_strdup(args);
			break;
		case BUILTIN_MD_OFF:
			/* formatting off; the syntax stays for when it comes back */
			lattice_chat_controller_set_markdown(self, FALSE);
			if (feedback != NULL)
				*feedback = g_strdup("Formatting is off in this room");
			return TRUE;
		case BUILTIN_MD_ON:
		case BUILTIN_ORG_OFF:
			/* Markdown, and formatting on */
			lattice_chat_controller_set_syntax(self, LATTICE_COMPOSER_SYNTAX_MARKDOWN);
			lattice_chat_controller_set_markdown(self, TRUE);
			if (feedback != NULL)
				*feedback = g_strdup("Markdown is on in this room");
			return TRUE;
		case BUILTIN_ORG_ON:
			lattice_chat_controller_set_syntax(self, LATTICE_COMPOSER_SYNTAX_ORG);
			lattice_chat_controller_set_markdown(self, TRUE);
			if (feedback != NULL)
				*feedback = g_strdup("Org is on in this room");
			return TRUE;
		case BUILTIN_ROOM_ARG:
		case BUILTIN_ROOM:
		{
			static const gchar *const views[] = { "directory", "export", "read", "sticker", "thread", "threads", NULL };
			gboolean handled;

			if (lookup_builtin(name) == BUILTIN_ROOM_ARG && *args == '\0')
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/%s needs an argument", name);
				return FALSE;
			}
			if (!g_utf8_validate(args, -1, NULL) || strlen(args) > 4096)
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid argument");
				return FALSE;
			}
			handled = FALSE;
			g_signal_emit(self, signals[SIGNAL_ROOM_COMMAND], 0, name, args, &handled);
			if (!handled)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
				            g_strv_contains(views, name) ? "/%s is not available here" : "/%s needs a signed-in account",
				            name);
				return FALSE;
			}
			/* the frontend draws the directory, the threads, the sticker picker, a text file, runs
			 * exports and the call commands (lattice_call_run_command())
			 * itself; the rest wait on the server */
			if (feedback != NULL && !g_strv_contains(views, name) && !lattice_call_is_command(name))
				*feedback = g_strdup_printf("/%s: working on it", name);
			return TRUE;
		}
		case BUILTIN_HOOK:
			if (self->command_hook == NULL)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "/%s is not available here", name);
				return FALSE;
			}
			if (!g_utf8_validate(args, -1, NULL) || strlen(args) > 4096)
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid argument");
				return FALSE;
			}
			return self->command_hook(self, name, args, feedback, error, self->command_hook_data);
		case BUILTIN_POLL:
			return lattice_chat_controller_run_poll_command_internal(self, args, feedback, error);
		case BUILTIN_LOCATION:
			return lattice_chat_controller_run_location_command_internal(self, args, feedback, error);
		case BUILTIN_GAME:
			return lattice_chat_controller_run_game_command_internal(self, args, feedback, error);
		case BUILTIN_VOTE:
			return lattice_chat_controller_run_vote_command_internal(self, args, feedback, error);
		case BUILTIN_END_POLL:
			return lattice_chat_controller_run_end_poll_command_internal(self, args, feedback, error);
		case BUILTIN_REACT:
			return run_react(self, args, feedback, error);
		case BUILTIN_LATER:
			return run_later(self, args, feedback, error);
		case BUILTIN_NONE:
		default:
			if (self->plugins != NULL && lattice_plugin_manager_is_command(self->plugins, line))
				return lattice_plugin_manager_run_command(self->plugins, self->room_id, line, feedback, error);
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
			            "unknown command /%s (start with // to send it as text)", name);
			return FALSE;
		}
	}
	else
	{
		chosen = g_strdup(line);
	}

	/* the plugins' before_send chain sees the text as it will be sent */
	if (*chosen != '\0' && self->plugins != NULL)
	{
		if (!lattice_plugin_manager_run_before_send(self->plugins, self->room_id, chosen, &rewritten, &reason))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "not sent: %s",
			            reason != NULL ? reason : "a plugin vetoed it");
			return FALSE;
		}
		if (rewritten != NULL)
		{
			g_free(chosen);
			chosen = g_steal_pointer(&rewritten);
		}
	}
	if (!shrug && !check_body(chosen, error))
		return FALSE;

	/* Markdown with pills, then the shrug in front of both renderings */
	if (*chosen != '\0')
	{
		render_mentions(self, chosen, markdown, &body, &formatted, &mentions);
		apply_custom_emoji(self, body, &formatted);
	}
	else
		body = g_strdup("");
	if (shrug)
	{
		gchar *with;

		with = (*body != '\0') ? g_strconcat(LATTICE_CHAT_SHRUG, " ", body, NULL) : g_strdup(LATTICE_CHAT_SHRUG);
		g_free(body);
		body = with;
		if (formatted != NULL)
		{
			with = g_strconcat(LATTICE_CHAT_SHRUG, " ", formatted, NULL);
			g_free(formatted);
			formatted = with;
		}
		if (!check_body(body, error))
			return FALSE;
	}

	data = own_event(self, kind);
	lattice_event_data_set_body(data, body, formatted);
	lattice_event_data_set_mentions(data, (const gchar * const *)mentions);
	return queue_message(self, data, NULL, error);
}

/**
 * lattice_chat_controller_send_notice:
 * @self: a #LatticeChatController
 * @text: the notice, plain text
 * @error: return location for a #GError
 *
 * Sends @text as an `m.notice` as it is: no commands, no Markdown, no
 * plugin's before_send.  For lattice's own announcements in a room
 * (a call being recorded).
 *
 * Returns: %TRUE if it was queued
 */
gboolean
lattice_chat_controller_send_notice(
	LatticeChatController  *self,
	const gchar            *text,
	GError                **error
){
	g_autoptr(LatticeEventData) data = NULL;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(text != NULL, FALSE);
	if (!check_body(text, error))
		return FALSE;
	data = own_event(self, LATTICE_TIMELINE_ITEM_KIND_NOTICE);
	lattice_event_data_set_body(data, text, NULL);
	return queue_message(self, data, NULL, error);
}

/**
 * lattice_chat_controller_edit:
 * @self: a #LatticeChatController
 * @event_id: an own message
 * @text: its new text (Markdown and mentions as for sending)
 * @error: return location for a #GError
 *
 * Emits an edit (`m.replace`) of @event_id through
 * #LatticeChatController::outgoing.  The timeline changes when the
 * server's echo of the edit arrives.
 *
 * Returns: %TRUE if the edit was queued
 */
gboolean
lattice_chat_controller_edit(
	LatticeChatController  *self,
	const gchar            *event_id,
	const gchar            *text,
	GError                **error
){
	g_autoptr(LatticeEventData) data = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *formatted = NULL;
	g_auto(GStrv) mentions = NULL;
	LatticeTimelineItem *item;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(text != NULL, FALSE);
	item = lookup(self, event_id);
	if (!lattice_chat_controller_can_edit(self, item))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "that message cannot be edited");
		return FALSE;
	}
	if (!check_body(text, error))
		return FALSE;
	if (!lattice_chat_controller_check_trust_internal(self, error))
		return FALSE;
	line = trimmed(text);
	render_mentions(self, line, self->markdown, &body, &formatted, &mentions);
	apply_custom_emoji(self, body, &formatted);

	data = own_event(self, lattice_timeline_item_get_kind(item));
	lattice_event_data_set_body(data, body, formatted);
	lattice_event_data_set_mentions(data, (const gchar * const *)mentions);
	lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_REPLACE, event_id, NULL);
	g_signal_emit(self, signals[SIGNAL_OUTGOING], 0, data, NULL);
	return TRUE;
}

/**
 * lattice_chat_controller_find_reaction_key:
 * @self: a #LatticeChatController
 * @text: what the user typed or chose: an emoji, or a `:shortcode:`
 *
 * What lattice_chat_controller_toggle_reaction() takes for @text.  A
 * `:shortcode:` is that of one of the room's custom emoji first, as in
 * completion, else a Unicode emoji's; anything else is returned as it is.
 *
 * Returns: (transfer full) (nullable): the key, or %NULL when no emoji has
 *   that shortcode
 */
gchar *
lattice_chat_controller_find_reaction_key(
	LatticeChatController *self,
	const gchar           *text
){
	gsize len;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	g_return_val_if_fail(text != NULL, NULL);
	if (*text != ':')
		return g_strdup(text);
	len = strlen(text);
	if (self->custom_emoji != NULL && len > 2 && text[len - 1] == ':')
	{
		g_autofree gchar *code = g_strndup(text + 1, len - 2);
		g_autoptr(LatticeSticker) sticker = lattice_sticker_packs_find_emoticon(self->custom_emoji, code);

		if (sticker != NULL)
			return g_strdup(lattice_sticker_get_url(sticker));
	}
	return g_strdup(lattice_emoji_lookup(text));
}

/* ":name:" of the custom emoji with the picture @image in the room's
 * packs, or NULL. */
static gchar *
pack_name(
	LatticeChatController *self,
	const gchar           *image
){
	g_autoptr(LatticeSticker) sticker = NULL;

	if (self->custom_emoji != NULL)
		sticker = lattice_sticker_packs_find_image(self->custom_emoji, image);
	return sticker != NULL ? g_strdup_printf(":%s:", lattice_sticker_get_shortcode(sticker)) : NULL;
}

/**
 * lattice_chat_controller_describe_reaction:
 * @self: a #LatticeChatController
 * @key: a reaction's key
 *
 * @key in words, for where its picture is not drawn: a custom emoji's
 * `:shortcode:` when one of the room's packs has it, else "custom emoji".
 * A key that is no custom emoji is returned as it is: plain text of a
 * stranger, never markup.
 *
 * Returns: (transfer full): the text
 */
gchar *
lattice_chat_controller_describe_reaction(
	LatticeChatController *self,
	const gchar           *key
){
	gchar *name;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	g_return_val_if_fail(key != NULL, NULL);
	if (!lattice_sticker_validate_mxc_uri(key, NULL))
		return g_strdup(key);
	name = pack_name(self, key);
	return name != NULL ? name : g_strdup("custom emoji");
}

/* What a custom emoji is called: the user's packs know it, else someone
 * who reacted with it said so.  NULL when neither does. */
static gchar *
custom_name(
	LatticeChatController *self,
	LatticeReaction       *reaction
){
	gchar *name = pack_name(self, lattice_reaction_get_key(reaction));

	if (name == NULL && lattice_reaction_get_shortcode(reaction) != NULL)
		name = g_strdup_printf(":%s:", lattice_reaction_get_shortcode(reaction));
	return name;
}

/**
 * lattice_chat_controller_name_reaction:
 * @self: a #LatticeChatController
 * @reaction: a reaction of one of the room's messages
 *
 * As lattice_chat_controller_describe_reaction(), and for a custom emoji
 * none of the packs has, the name it was sent with.  Plain text, never
 * markup.
 *
 * Returns: (transfer full): the text
 *
 * Since: 0.73.0
 */
gchar *
lattice_chat_controller_name_reaction(
	LatticeChatController *self,
	LatticeReaction       *reaction
){
	gchar *name = NULL;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	g_return_val_if_fail(LATTICE_IS_REACTION(reaction), NULL);
	if (lattice_reaction_get_image(reaction) != NULL)
		name = custom_name(self, reaction);
	return name != NULL ? name : lattice_chat_controller_describe_reaction(self, lattice_reaction_get_key(reaction));
}

/* the names lattice_chat_controller_describe_reactors() has room for */
#define REACTORS_NAMED (10)

static gint
by_collation(
	gconstpointer a,
	gconstpointer b
){
	return g_utf8_collate(*(const gchar * const *)a, *(const gchar * const *)b);
}

/**
 * lattice_chat_controller_describe_reactors:
 * @self: a #LatticeChatController
 * @reaction: a reaction of one of the room's messages
 * @names_length: (out) (optional): how many bytes at the start are the
 *   names, to set them apart
 *
 * Who reacted with what: "You, Alice and Bob reacted with :party:".  The
 * user comes first, then the others by their names in the room (their user
 * ids for whoever it does not list); at most ten are named, the rest
 * counted.  Plain text of strangers, never markup.  Asked when it is
 * shown: members and packs come after the messages.
 *
 * Returns: (transfer full): the sentence
 *
 * Since: 0.73.0
 */
gchar *
lattice_chat_controller_describe_reactors(
	LatticeChatController *self,
	LatticeReaction       *reaction,
	gsize                 *names_length
){
	g_auto(GStrv) senders = NULL;
	g_autoptr(GHashTable) left = NULL;
	g_autoptr(GPtrArray) names = NULL;
	g_autofree gchar *what = NULL;
	GHashTableIter iter;
	gpointer sender;
	GString *text;
	gboolean mine;
	guint total;
	guint shown;
	guint i;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	g_return_val_if_fail(LATTICE_IS_REACTION(reaction), NULL);

	senders = lattice_reaction_get_senders(reaction);
	left = g_hash_table_new(g_str_hash, g_str_equal);
	names = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; senders[i] != NULL; i++)
		g_hash_table_add(left, senders[i]);
	mine = g_hash_table_remove(left, lattice_timeline_model_get_own_user_id(self->timeline));

	/* once through the room, however many reacted */
	for (i = 0; self->members != NULL && g_hash_table_size(left) > 0 &&
	            i < g_list_model_get_n_items(self->members); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(self->members, i);
		const gchar *id = lattice_member_get_user_id(member);
		const gchar *name = lattice_member_get_display_name(member);

		if (id != NULL && name != NULL && *name != '\0' && g_hash_table_remove(left, id))
			g_ptr_array_add(names, g_strdup(name));
	}
	g_hash_table_iter_init(&iter, left);
	while (g_hash_table_iter_next(&iter, &sender, NULL))
		g_ptr_array_add(names, g_strdup(sender));
	g_ptr_array_sort(names, by_collation);
	if (mine)
		g_ptr_array_insert(names, 0, g_strdup("You"));

	total = names->len;
	/* "and 1 other" would take the place of the name */
	shown = total > REACTORS_NAMED + 1 ? REACTORS_NAMED : total;
	text = g_string_new(NULL);
	for (i = 0; i < shown; i++)
	{
		if (i > 0)
			g_string_append(text, i == total - 1 ? " and " : ", ");
		g_string_append(text, g_ptr_array_index(names, i));
	}
	if (total > shown)
		g_string_append_printf(text, " and %u others", total - shown);
	if (names_length != NULL)
		*names_length = text->len;

	if (lattice_reaction_get_image(reaction) != NULL)
		what = custom_name(self, reaction);
	else
	{
		/* an emoji by its name; any other text is itself */
		what = lattice_emoji_describe(lattice_reaction_get_key(reaction));
		if (what == NULL)
			what = g_strdup(lattice_reaction_get_key(reaction));
	}
	g_string_append_printf(text, " reacted with %s", what != NULL ? what : "a custom emoji");
	return g_string_free(text, FALSE);
}

/**
 * lattice_chat_controller_toggle_reaction:
 * @self: a #LatticeChatController
 * @event_id: the message reacted to
 * @key: the reaction: an emoji, or a custom emoji's `mxc://` URI
 *   (lattice_reaction_key_is_valid())
 * @error: return location for a #GError
 *
 * Adds the own reaction @key to @event_id, or takes it back (a redaction
 * of the reaction event) when the own user already reacted with it.
 *
 * Returns: %TRUE if a reaction or its redaction was queued
 */
gboolean
lattice_chat_controller_toggle_reaction(
	LatticeChatController  *self,
	const gchar            *event_id,
	const gchar            *key,
	GError                **error
){
	g_autoptr(LatticeEventData) data = NULL;
	LatticeTimelineItem *item;
	GListModel *reactions;
	const gchar *existing;
	gboolean mine;
	guint i;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	item = lookup(self, event_id);
	if (!lattice_chat_controller_can_reply(self, item) || !lattice_reaction_key_is_valid(key))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "cannot react to that");
		return FALSE;
	}

	/* is the own reaction already there? */
	mine = FALSE;
	reactions = lattice_timeline_item_get_reactions(item);
	for (i = 0; i < g_list_model_get_n_items(reactions); i++)
	{
		g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, i);

		if (g_strcmp0(lattice_reaction_get_key(r), key) == 0 && lattice_reaction_get_mine(r))
			mine = TRUE;
	}
	if (mine)
	{
		existing = lattice_timeline_model_find_reaction(self->timeline, event_id, key, NULL);
		if (existing == NULL)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
			                    "the reaction is still being sent");
			return FALSE;
		}
		data = own_event(self, LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_REDACTION, existing, NULL);
	}
	else
	{
		data = own_event(self, LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_ANNOTATION, event_id, key);
		/* its name goes along, for whoever has not the pack */
		if (lattice_sticker_validate_mxc_uri(key, NULL))
		{
			g_autofree gchar *name = pack_name(self, key);

			lattice_event_data_set_reaction_shortcode(data, name);
		}
	}
	g_signal_emit(self, signals[SIGNAL_OUTGOING], 0, data, NULL);
	return TRUE;
}

/**
 * lattice_chat_controller_redact:
 * @self: a #LatticeChatController
 * @event_id: an own message
 * @reason: (nullable): why, sent with the redaction
 * @error: return location for a #GError
 *
 * Deletes an own message (an `m.room.redaction`).
 *
 * Returns: %TRUE if the redaction was queued
 */
gboolean
lattice_chat_controller_redact(
	LatticeChatController  *self,
	const gchar            *event_id,
	const gchar            *reason,
	GError                **error
){
	g_autoptr(LatticeEventData) data = NULL;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	if (!lattice_chat_controller_can_redact(self, lookup(self, event_id)))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "that message cannot be deleted");
		return FALSE;
	}
	data = own_event(self, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_REDACTION, event_id, NULL);
	if (reason != NULL && g_utf8_validate(reason, -1, NULL))
		lattice_event_data_set_body(data, reason, NULL);
	g_signal_emit(self, signals[SIGNAL_OUTGOING], 0, data, NULL);
	return TRUE;
}

/**
 * lattice_chat_controller_retry:
 * @self: a #LatticeChatController
 * @txn_id: the transaction of a message in state
 *   %LATTICE_SEND_STATE_FAILED
 * @error: return location for a #GError
 *
 * Sends a failed message again: back to %LATTICE_SEND_STATE_SENDING and
 * out through #LatticeChatController::outgoing with the same transaction
 * id, so the server cannot store it twice.  It passes the
 * unverified-session gate again (%LATTICE_ERROR_NEEDS_CONFIRMATION): a
 * session may have come since the user was asked.  An attachment, a voice
 * message or a forward goes out as what it was: the file is read again
 * where it is.
 *
 * Returns: %TRUE if the message was queued again
 */
gboolean
lattice_chat_controller_retry(
	LatticeChatController  *self,
	const gchar            *txn_id,
	GError                **error
){
	g_autoptr(LatticeEventData) data = NULL;
	LatticeTimelineItem *item;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	item = lattice_timeline_model_lookup_txn(self->timeline, txn_id);
	if (item == NULL || lattice_timeline_item_get_send_state(item) != LATTICE_SEND_STATE_FAILED)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no failed message to retry");
		return FALSE;
	}
	/* the room may have other sessions since it was written */
	if (!lattice_chat_controller_check_trust_internal(self, error))
		return FALSE;
	{
		const gchar *kept_path = NULL;
		const LatticeEventData *kept = lattice_chat_controller_get_unsent_internal(self, txn_id, &kept_path);

		if (kept != NULL)
		{
			g_autofree gchar *path = g_strdup(kept_path);

			/* copies: a handler may discard the message */
			data = lattice_event_data_copy(kept);
			lattice_timeline_model_set_send_state(self->timeline, txn_id, LATTICE_SEND_STATE_SENDING);
			g_signal_emit(self, signals[SIGNAL_OUTGOING], 0, data, path);
			return TRUE;
		}
	}
	lattice_timeline_model_set_send_state(self->timeline, txn_id, LATTICE_SEND_STATE_SENDING);

	/* not sent by this controller: rebuilt from the echo (the sync layer
	 * still has the event itself, or refuses what the row cannot say) */
	data = lattice_event_data_new(NULL, lattice_timeline_item_get_sender_id(item),
	                              lattice_timeline_item_get_timestamp(item), lattice_timeline_item_get_kind(item));
	lattice_event_data_set_txn_id(data, txn_id);
	lattice_event_data_set_body(data, lattice_timeline_item_get_body(item),
	                            lattice_timeline_item_get_formatted_body(item));
	lattice_event_data_set_reply(data, lattice_timeline_item_get_reply_to(item),
	                             lattice_timeline_item_get_thread_root(item));
	lattice_event_data_set_media(data, lattice_timeline_item_get_media_mxc(item),
	                             lattice_timeline_item_get_media_mimetype(item),
	                             lattice_timeline_item_get_media_size(item),
	                             lattice_timeline_item_get_media_width(item),
	                             lattice_timeline_item_get_media_height(item),
	                             lattice_timeline_item_get_media_blurhash(item));
	lattice_event_data_set_encryption(data, lattice_timeline_item_get_encrypted(item), LATTICE_VERIFICATION_NONE);
	g_signal_emit(self, signals[SIGNAL_OUTGOING], 0, data, NULL);
	return TRUE;
}

/**
 * lattice_chat_controller_discard:
 * @self: a #LatticeChatController
 * @txn_id: the transaction of a message in state
 *   %LATTICE_SEND_STATE_FAILED (or still %LATTICE_SEND_STATE_SENDING)
 * @error: return location for a #GError
 *
 * Gives up on a message that has not reached the server: its row leaves
 * the timeline and #LatticeChatController::discard tells the sync layer
 * to drop it from its queue.
 *
 * Returns: %TRUE if the message was discarded
 */
gboolean
lattice_chat_controller_discard(
	LatticeChatController  *self,
	const gchar            *txn_id,
	GError                **error
){
	LatticeTimelineItem *item;
	g_autofree gchar *id = NULL;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	item = lattice_timeline_model_lookup_txn(self->timeline, txn_id);
	if (item == NULL || lattice_timeline_item_get_event_id(item) != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no unsent message to discard");
		return FALSE;
	}
	/* @txn_id is mostly the row's own, and the row goes with the signal */
	id = g_strdup(txn_id);
	g_hash_table_remove(self->unsent, id);
	g_signal_emit(self, signals[SIGNAL_DISCARD], 0, id);
	lattice_timeline_model_remove_local_echo(self->timeline, id);
	return TRUE;
}

/**
 * lattice_chat_controller_send_attachment:
 * @self: a #LatticeChatController
 * @path: a local file
 * @error: return location for a #GError
 *
 * lattice_chat_controller_send_attachment_with_caption() without a
 * caption.
 *
 * Returns: %TRUE if the file was queued
 */
gboolean
lattice_chat_controller_send_attachment(
	LatticeChatController  *self,
	const gchar            *path,
	GError                **error
){
	return lattice_chat_controller_send_attachment_with_caption(self, path, NULL, error);
}

/*
 * FileFacts:
 * What sending a file needs to know from the disk, found by inspect_file()
 * (a worker thread for the asynchronous forms).
 */
typedef struct
{
	guint64  size;
	gchar   *content_type;  /* (nullable) */
} FileFacts;

static void
file_facts_free(
	gpointer data
){
	FileFacts *facts = data;

	g_free(facts->content_type);
	g_free(facts);
}

/*
 * inspect_file:
 *
 * The file at @path: a regular file, its size and content type; for a
 * voice message (@voice) also an Ogg stream (its first bytes "OggS"), and
 * a symbolic link is not followed.  Reads the disk: never the main loop
 * in a frontend.
 */
static FileFacts *
inspect_file(
	const gchar  *path,
	gboolean      voice,
	GError      **error
){
	g_autoptr(GFile) file = NULL;
	g_autoptr(GFileInfo) info = NULL;
	FileFacts *facts;

	file = g_file_new_for_path(path);
	info = g_file_query_info(file, voice ? G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE
	                                     : G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE ","
	                                       G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
	                         voice ? G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS : G_FILE_QUERY_INFO_NONE, NULL, error);
	if (info == NULL)
		return NULL;
	if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a regular file");
		return NULL;
	}
	if (voice)
	{
		g_autoptr(GFileInputStream) stream = NULL;
		guint8 magic[4];
		gsize got = 0;

		/* an Ogg stream, nothing else, goes out as a voice message */
		stream = g_file_read(file, NULL, error);
		if (stream == NULL)
			return NULL;
		if (!g_input_stream_read_all(G_INPUT_STREAM(stream), magic, sizeof magic, &got, NULL, error))
			return NULL;
		if (got != sizeof magic || memcmp(magic, "OggS", 4) != 0)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                    "a voice message must be an Ogg recording");
			return NULL;
		}
	}
	facts = g_new0(FileFacts, 1);
	facts->size = (guint64)g_file_info_get_size(info);
	if (!voice && g_file_info_get_content_type(info) != NULL)
		facts->content_type = g_strdup(g_file_info_get_content_type(info));
	return facts;
}

/* the checks that need no disk: a thread is refused, the caption checked */
static gboolean
check_attachment(
	LatticeChatController  *self,
	const gchar            *caption,
	GError                **error
){
	g_autofree gchar *trimmed = NULL;

	if (self->thread_root != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "Attachments cannot be sent into a thread yet");
		return FALSE;
	}
	trimmed = (caption != NULL) ? g_strstrip(g_strdup(caption)) : NULL;
	return trimmed == NULL || *trimmed == '\0' || check_body(trimmed, error);
}

/* the attachment's event, from what the disk said: main loop, no I/O */
static gboolean
compose_attachment(
	LatticeChatController  *self,
	const gchar            *path,
	const gchar            *caption,
	const FileFacts        *facts,
	GError                **error
){
	g_autofree gchar *trimmed = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *formatted = NULL;
	g_auto(GStrv) mentions = NULL;
	g_autoptr(LatticeEventData) data = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *mime = NULL;
	const gchar *type;
	LatticeTimelineItemKind kind;

	if (!check_attachment(self, caption, error))
		return FALSE;
	/* the caption: checked and rendered as a message would be */
	trimmed = (caption != NULL) ? g_strstrip(g_strdup(caption)) : NULL;
	if (trimmed != NULL && *trimmed == '\0')
		g_clear_pointer(&trimmed, g_free);
	if (trimmed != NULL)
	{
		render_mentions(self, trimmed, self->markdown, &body, &formatted, &mentions);
		apply_custom_emoji(self, body, &formatted);
	}

	type = facts->content_type;
	/*
	 * The server's limit, before anything is queued: only an image that
	 * media.compress_images may still shrink is let through to the upload
	 * path, which checks again after preparing it.
	 */
	if (self->upload_limit > 0 && facts->size > self->upload_limit &&
	    !(self->compress_images && type != NULL && g_content_type_is_mime_type(type, "image/*")) &&
	    !lattice_media_check_upload_size(facts->size, self->upload_limit, error))
		return FALSE;
	mime = (type != NULL) ? g_content_type_get_mime_type(type) : NULL;
	if (mime == NULL)
		mime = g_strdup("application/octet-stream");
	if (g_str_has_prefix(mime, "image/"))
		kind = LATTICE_TIMELINE_ITEM_KIND_IMAGE;
	else if (g_str_has_prefix(mime, "video/"))
		kind = LATTICE_TIMELINE_ITEM_KIND_VIDEO;
	else if (g_str_has_prefix(mime, "audio/"))
		kind = LATTICE_TIMELINE_ITEM_KIND_AUDIO;
	else
		kind = LATTICE_TIMELINE_ITEM_KIND_FILE;

	name = g_filename_display_basename(path);
	data = own_event(self, kind);
	if (body != NULL && strcmp(body, name) != 0)
	{
		lattice_event_data_set_body(data, body, formatted);
		lattice_event_data_set_mentions(data, (const gchar * const *)mentions);
	}
	else
		lattice_event_data_set_body(data, name, NULL);
	lattice_event_data_set_media(data, NULL, mime, facts->size, 0, 0, NULL);
	lattice_event_data_set_media_filename(data, name);
	return queue_message(self, data, path, error);
}

/**
 * lattice_chat_controller_send_attachment_with_caption:
 * @self: a #LatticeChatController
 * @path: a local file
 * @caption: (nullable): text to send with it, or %NULL (blank is none)
 * @error: return location for a #GError
 *
 * Queues a file for upload: an `m.image`, `m.video`, `m.audio` or
 * `m.file` local echo named after the file, and
 * #LatticeChatController::outgoing with @path.  Only regular files are
 * accepted.
 *
 * With a caption (spec v1.10, "Media captions") the event's body is the
 * caption, rendered like a message (Markdown with pills and custom
 * emoji when composer.markdown is on; the same size limit), and its
 * `filename` the file's name.  Clients that know no captions show the
 * caption where they would show the name.
 *
 * This looks at the file on the caller's thread (blocking): it is for
 * scripts and tests.  A frontend uses
 * lattice_chat_controller_send_attachment_async().
 *
 * Returns: %TRUE if the file was queued
 */
gboolean
lattice_chat_controller_send_attachment_with_caption(
	LatticeChatController  *self,
	const gchar            *path,
	const gchar            *caption,
	GError                **error
){
	FileFacts *facts;
	gboolean ok;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	if (!check_attachment(self, caption, error))
		return FALSE;
	facts = inspect_file(path, FALSE, error);
	if (facts == NULL)
		return FALSE;
	ok = compose_attachment(self, path, caption, facts, error);
	file_facts_free(facts);
	return ok;
}

/* the asynchronous sends: what the call asked for, kept for the answer */
typedef struct
{
	gchar   *path;
	gchar   *caption;
	gboolean voice;
	gint64   duration_ms;
	guint16 *waveform;
	guint    n_waveform;
} SendFile;

static void
send_file_free(
	gpointer data
){
	SendFile *send = data;

	g_free(send->path);
	g_free(send->caption);
	g_free(send->waveform);
	g_free(send);
}

static void
inspect_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	SendFile *send = data;
	GError *error = NULL;
	FileFacts *facts;

	(void)source;
	(void)cancellable;
	facts = inspect_file(send->path, send->voice, &error);
	if (facts == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, facts, file_facts_free);
}

static gboolean compose_voice(LatticeChatController *self, const gchar *path, gint64 duration_ms,
                              const guint16 *waveform, guint n_waveform, const FileFacts *facts, GError **error);

/* the disk answered: the event is made and queued on the main loop */
static void
on_inspected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	LatticeChatController *self = LATTICE_CHAT_CONTROLLER(source);
	SendFile *send = g_task_get_task_data(task);
	FileFacts *facts;
	GError *error = NULL;
	gboolean ok;

	facts = g_task_propagate_pointer(G_TASK(result), &error);
	if (facts == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	if (send->voice)
		ok = compose_voice(self, send->path, send->duration_ms, send->waveform, send->n_waveform, facts, &error);
	else
		ok = compose_attachment(self, send->path, send->caption, facts, &error);
	file_facts_free(facts);
	if (ok)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
send_file_start(
	LatticeChatController *self,
	GTask                 *task,
	SendFile              *send
){
	g_autoptr(GTask) inspect = NULL;

	g_task_set_task_data(task, send, send_file_free);
	inspect = g_task_new(self, g_task_get_cancellable(task), on_inspected, g_object_ref(task));
	g_task_set_task_data(inspect, send, NULL);
	g_task_run_in_thread(inspect, inspect_thread);
}

/**
 * lattice_chat_controller_send_attachment_async: (finish-func send_file_finish)
 * @self: a #LatticeChatController
 * @path: a local file
 * @caption: (nullable): text to send with it, or %NULL (blank is none)
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called once the file is queued (or refused)
 * @user_data: data for @callback
 *
 * lattice_chat_controller_send_attachment_with_caption() with the file
 * looked at on a worker thread: the local echo appears when the answer
 * comes, and the caller's thread never waits for the disk.
 */
void
lattice_chat_controller_send_attachment_async(
	LatticeChatController *self,
	const gchar           *path,
	const gchar           *caption,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error = NULL;
	SendFile *send;

	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	g_return_if_fail(path != NULL);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_chat_controller_send_attachment_async);
	if (!check_attachment(self, caption, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	send = g_new0(SendFile, 1);
	send->path = g_strdup(path);
	send->caption = g_strdup(caption);
	send_file_start(self, task, send);
}

/**
 * lattice_chat_controller_send_file_finish:
 * @self: a #LatticeChatController
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * The end of lattice_chat_controller_send_attachment_async() and
 * lattice_chat_controller_send_voice_async().
 *
 * Returns: %TRUE if the file was queued
 */
gboolean
lattice_chat_controller_send_file_finish(
	LatticeChatController  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* the checks of a voice message that need no disk */
static gboolean
check_voice(
	LatticeChatController  *self,
	gint64                  duration_ms,
	const guint16          *waveform,
	guint                   n_waveform,
	GError                **error
){
	guint i;

	if (self->thread_root != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "Voice messages cannot be sent into a thread yet");
		return FALSE;
	}
	if (duration_ms <= 0 || duration_ms > LATTICE_VOICE_MAX_DURATION_MS || n_waveform > LATTICE_VOICE_WAVEFORM_MAX ||
	    (waveform == NULL && n_waveform > 0))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid voice message duration or waveform");
		return FALSE;
	}
	for (i = 0; i < n_waveform; i++)
		if (waveform[i] > LATTICE_VOICE_WAVEFORM_MAX)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "waveform samples are 0..1024");
			return FALSE;
		}
	return TRUE;
}

/* the voice message's event, from what the disk said: main loop, no I/O */
static gboolean
compose_voice(
	LatticeChatController  *self,
	const gchar            *path,
	gint64                  duration_ms,
	const guint16          *waveform,
	guint                   n_waveform,
	const FileFacts        *facts,
	GError                **error
){
	g_autoptr(LatticeEventData) data = NULL;

	if (!check_voice(self, duration_ms, waveform, n_waveform, error))
		return FALSE;
	if (self->upload_limit > 0 && !lattice_media_check_upload_size(facts->size, self->upload_limit, error))
		return FALSE;
	data = own_event(self, LATTICE_TIMELINE_ITEM_KIND_AUDIO);
	lattice_event_data_set_body(data, "Voice message", NULL);
	lattice_event_data_set_media(data, NULL, "audio/ogg", facts->size, 0, 0, NULL);
	lattice_event_data_set_voice(data, duration_ms, waveform, n_waveform);
	return queue_message(self, data, path, error);
}

/**
 * lattice_chat_controller_send_voice:
 * @self: a #LatticeChatController
 * @path: the recording: Ogg (Opus), as the frontends record it
 * @duration_ms: its duration, 1..%LATTICE_VOICE_MAX_DURATION_MS
 * @waveform: (array length=n_waveform) (nullable): its waveform
 *   (lattice_waveform_builder_finish()), samples 0..1024
 * @n_waveform: the number of samples (at most 1024)
 * @error: return location for a #GError
 *
 * Queues a voice message (MSC3245): the bridge uploads @path (encrypted
 * in an encrypted room) and sends it with matrix_room_send_voice_message().
 * The local echo is a voice row at once.  Refused before anything is
 * queued: not a regular Ogg file (%LATTICE_ERROR_INVALID), a duration or
 * waveform out of range (%LATTICE_ERROR_INVALID), larger than the
 * server's upload limit (%LATTICE_ERROR_TOO_LARGE), or a thread
 * (%LATTICE_ERROR_NOT_SUPPORTED).  A recording made at
 * lattice_voice_recording_path_new() is wiped by the library once it has
 * been read for the upload; other files are left alone.
 *
 * This reads the file on the caller's thread (blocking): it is for
 * scripts and tests.  A frontend uses
 * lattice_chat_controller_send_voice_async().
 *
 * Returns: %TRUE if the voice message was queued
 */
gboolean
lattice_chat_controller_send_voice(
	LatticeChatController  *self,
	const gchar            *path,
	gint64                  duration_ms,
	const guint16          *waveform,
	guint                   n_waveform,
	GError                **error
){
	FileFacts *facts;
	gboolean ok;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	if (!check_voice(self, duration_ms, waveform, n_waveform, error))
		return FALSE;
	facts = inspect_file(path, TRUE, error);
	if (facts == NULL)
		return FALSE;
	ok = compose_voice(self, path, duration_ms, waveform, n_waveform, facts, error);
	file_facts_free(facts);
	return ok;
}

/**
 * lattice_chat_controller_send_voice_async: (finish-func send_file_finish)
 * @self: a #LatticeChatController
 * @path: the recording: Ogg (Opus)
 * @duration_ms: its duration, 1..%LATTICE_VOICE_MAX_DURATION_MS
 * @waveform: (array length=n_waveform) (nullable): its waveform
 * @n_waveform: the number of samples (at most 1024)
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called once it is queued (or refused)
 * @user_data: data for @callback
 *
 * lattice_chat_controller_send_voice() with the file checked on a worker
 * thread; finish with lattice_chat_controller_send_file_finish().
 */
void
lattice_chat_controller_send_voice_async(
	LatticeChatController *self,
	const gchar           *path,
	gint64                 duration_ms,
	const guint16         *waveform,
	guint                  n_waveform,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error = NULL;
	SendFile *send;

	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	g_return_if_fail(path != NULL);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_chat_controller_send_voice_async);
	if (!check_voice(self, duration_ms, waveform, n_waveform, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	send = g_new0(SendFile, 1);
	send->path = g_strdup(path);
	send->voice = TRUE;
	send->duration_ms = duration_ms;
	send->n_waveform = n_waveform;
	send->waveform = n_waveform > 0 ? g_memdup2(waveform, n_waveform * sizeof(guint16)) : NULL;
	send_file_start(self, task, send);
}

/**
 * lattice_chat_controller_send_sticker:
 * @self: a #LatticeChatController
 * @sticker: a sticker from a pack
 * @error: return location for a #GError
 *
 * Queues an `m.sticker`: its `mxc://` URL when the pack has one,
 * otherwise its local image as the upload.
 *
 * Returns: %TRUE if the sticker was queued
 */
gboolean
lattice_chat_controller_send_sticker(
	LatticeChatController  *self,
	LatticeSticker         *sticker,
	GError                **error
){
	g_autoptr(LatticeEventData) data = NULL;
	const gchar *body;
	const gchar *path;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_STICKER(sticker), FALSE);
	if (self->thread_root != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "Stickers cannot be sent into a thread yet");
		return FALSE;
	}

	path = lattice_sticker_get_path(sticker);
	if (lattice_sticker_get_url(sticker) == NULL && path == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the sticker has no image");
		return FALSE;
	}
	if (lattice_sticker_get_url(sticker) == NULL &&
	    !lattice_media_check_upload_size((guint64)MAX(lattice_sticker_get_size(sticker), 0), self->upload_limit, error))
		return FALSE;
	body = lattice_sticker_get_body(sticker);
	data = own_event(self, LATTICE_TIMELINE_ITEM_KIND_STICKER);
	lattice_event_data_set_body(data, (body != NULL && *body != '\0') ? body : lattice_sticker_get_shortcode(sticker),
	                            NULL);
	lattice_event_data_set_media(data, lattice_sticker_get_url(sticker), lattice_sticker_get_mimetype(sticker),
	                             (guint64)MAX(lattice_sticker_get_size(sticker), 0),
	                             (guint)MAX(lattice_sticker_get_width(sticker), 0),
	                             (guint)MAX(lattice_sticker_get_height(sticker), 0), NULL);
	return queue_message(self, data, lattice_sticker_get_url(sticker) == NULL ? path : NULL, error);
}

/**
 * lattice_chat_controller_can_forward:
 * @self: a #LatticeChatController (any room's)
 * @item: (nullable): a timeline row
 *
 * Whether the row is a message that can be forwarded to another room:
 * text, a notice, an emote, an image, a file, a video, an audio clip, a
 * sticker or a location, on the server (it has an event id) and not
 * deleted.  Polls, state, calls and undecryptable messages cannot.
 *
 * Returns: %TRUE if it can be forwarded
 */
gboolean
lattice_chat_controller_can_forward(
	LatticeChatController *self,
	LatticeTimelineItem   *item
){
	const gchar *event_id;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	if (item == NULL)
		return FALSE;
	event_id = lattice_timeline_item_get_event_id(item);
	if (event_id == NULL || g_str_has_prefix(event_id, "~") || g_str_has_prefix(event_id, "$local."))
		return FALSE;
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_TEXT:
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE:
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
		return TRUE;
	default:
		return FALSE;
	}
}

/**
 * lattice_chat_controller_forward:
 * @self: the controller of the room to forward into
 * @item: the message (lattice_chat_controller_can_forward())
 * @from_room_id: the room @item is in
 * @confirmed: the user agreed to forward an encrypted message into a room
 *   that is not encrypted
 * @error: return location for a #GError
 *
 * Forwards @item into this controller's room: a new message from the
 * user with the original's content (its text, its attachment with its
 * key when encrypted), without its reply, thread or edit relations.  The
 * local echo shows at once; the backend sends the original content.
 *
 * An encrypted message is not forwarded into a room that is not
 * encrypted unless @confirmed: its text, and an attachment's decryption
 * key, would be readable by that room's server.  Without @confirmed the
 * call fails with %LATTICE_ERROR_NEEDS_CONFIRMATION, the message saying
 * why.
 *
 * Returns: %TRUE if the forward was queued
 */
gboolean
lattice_chat_controller_forward(
	LatticeChatController  *self,
	LatticeTimelineItem    *item,
	const gchar            *from_room_id,
	gboolean                confirmed,
	GError                **error
){
	g_autoptr(LatticeEventData) data = NULL;
	LatticeTimelineItemKind kind;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(item), FALSE);
	g_return_val_if_fail(from_room_id != NULL, FALSE);
	if (!lattice_chat_controller_can_forward(self, item))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "that message cannot be forwarded");
		return FALSE;
	}
	if (self->thread_root != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "forward to the room, not a thread");
		return FALSE;
	}
	if (lattice_timeline_item_get_encrypted(item) && !self->encrypted && !confirmed)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
		                    "This room is not encrypted: the forwarded message (and an attachment's key) "
		                    "will be readable by its server.");
		return FALSE;
	}
	kind = lattice_timeline_item_get_kind(item);
	data = own_event(self, kind);
	/* the echo shows what is forwarded; the backend sends the original */
	lattice_event_data_set_body(data, lattice_timeline_item_get_body(item), lattice_timeline_item_get_formatted_body(item));
	if (lattice_timeline_item_get_media_mxc(item) != NULL)
	{
		lattice_event_data_set_media(data, lattice_timeline_item_get_media_mxc(item),
		                             lattice_timeline_item_get_media_mimetype(item),
		                             lattice_timeline_item_get_media_size(item),
		                             lattice_timeline_item_get_media_width(item),
		                             lattice_timeline_item_get_media_height(item),
		                             lattice_timeline_item_get_media_blurhash(item));
		lattice_event_data_set_media_filename(data, lattice_timeline_item_get_media_filename(item));
	}
	if (kind == LATTICE_TIMELINE_ITEM_KIND_LOCATION && lattice_timeline_item_get_location(item) != NULL)
	{
		g_autofree gchar *geo = lattice_location_dup_geo_uri(lattice_timeline_item_get_location(item));

		lattice_event_data_set_geo_uri(data, geo);
	}
	lattice_event_data_set_forward(data, from_room_id, lattice_timeline_item_get_event_id(item));
	return queue_message(self, data, NULL, error);
}

/**
 * lattice_chat_controller_can_reply:
 * @self: a #LatticeChatController
 * @item: (nullable): a timeline row
 *
 * Whether the row is a message that can be replied or reacted to: on the
 * server (it has an event id), not a divider, state event, deleted or
 * undecryptable message.
 *
 * Returns: %TRUE if Reply and React apply
 */
gboolean
lattice_chat_controller_can_reply(
	LatticeChatController *self,
	LatticeTimelineItem   *item
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	if (item == NULL || lattice_timeline_item_is_virtual(item) ||
	    lattice_timeline_item_get_event_id(item) == NULL)
		return FALSE;
	return is_message_kind(lattice_timeline_item_get_kind(item));
}

/**
 * lattice_chat_controller_can_edit:
 * @self: a #LatticeChatController
 * @item: (nullable): a timeline row
 *
 * Whether the row is an own text message (text, emote, notice) on the
 * server, which may be edited.
 *
 * Returns: %TRUE if Edit applies
 */
gboolean
lattice_chat_controller_can_edit(
	LatticeChatController *self,
	LatticeTimelineItem   *item
){
	LatticeTimelineItemKind kind;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	if (item == NULL || !lattice_timeline_item_get_is_own(item) ||
	    lattice_timeline_item_get_event_id(item) == NULL ||
	    lattice_timeline_item_get_send_state(item) != LATTICE_SEND_STATE_SENT)
		return FALSE;
	kind = lattice_timeline_item_get_kind(item);
	return kind == LATTICE_TIMELINE_ITEM_KIND_TEXT || kind == LATTICE_TIMELINE_ITEM_KIND_EMOTE ||
	       kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE;
}

/**
 * lattice_chat_controller_can_redact:
 * @self: a #LatticeChatController
 * @item: (nullable): a timeline row
 *
 * Whether the row is an own message on the server that may be deleted.
 *
 * Returns: %TRUE if Delete applies
 */
gboolean
lattice_chat_controller_can_redact(
	LatticeChatController *self,
	LatticeTimelineItem   *item
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	return item != NULL && lattice_timeline_item_get_is_own(item) &&
	       lattice_chat_controller_can_reply(self, item);
}

/**
 * lattice_chat_controller_get_last_editable:
 * @self: a #LatticeChatController
 *
 * Returns: (transfer none) (nullable): the newest own message that
 *   lattice_chat_controller_can_edit() allows
 */
LatticeTimelineItem *
lattice_chat_controller_get_last_editable(
	LatticeChatController *self
){
	GListModel *list;
	guint n;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	list = G_LIST_MODEL(self->timeline);
	for (n = g_list_model_get_n_items(list); n > 0; n--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, n - 1);

		if (lattice_chat_controller_can_edit(self, item))
			return item; /* the model holds its own reference */
	}
	return NULL;
}

/**
 * lattice_chat_controller_get_last_failed:
 * @self: a #LatticeChatController
 *
 * Returns: (transfer none) (nullable): the newest message in state
 *   %LATTICE_SEND_STATE_FAILED
 */
LatticeTimelineItem *
lattice_chat_controller_get_last_failed(
	LatticeChatController *self
){
	GListModel *list;
	guint n;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	list = G_LIST_MODEL(self->timeline);
	for (n = g_list_model_get_n_items(list); n > 0; n--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, n - 1);

		if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED)
			return item; /* the model holds its own reference */
	}
	return NULL;
}

/**
 * lattice_chat_controller_update_completion:
 * @self: a #LatticeChatController
 * @completion: the composer's completion
 *
 * Offers exactly the commands this controller runs: the built-ins, then
 * every command a loaded plugin registered.
 */
void
lattice_chat_controller_update_completion(
	LatticeChatController     *self,
	LatticeComposerCompletion *completion
){
	g_autoptr(GPtrArray) names = NULL;
	g_autoptr(GPtrArray) descriptions = NULL;
	g_auto(GStrv) plugin_commands = NULL;
	guint i;

	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	g_return_if_fail(LATTICE_IS_COMPOSER_COMPLETION(completion));

	names = g_ptr_array_new();
	descriptions = g_ptr_array_new();
	for (i = 0; i < G_N_ELEMENTS(builtins); i++)
	{
		g_ptr_array_add(names, (gpointer)builtins[i].name);
		g_ptr_array_add(descriptions, (gpointer)builtins[i].description);
	}
	if (self->plugins != NULL)
	{
		plugin_commands = lattice_plugin_manager_list_commands(self->plugins);
		for (i = 0; plugin_commands[i] != NULL; i++)
		{
			const gchar *description;

			if (lookup_builtin(plugin_commands[i]) != BUILTIN_NONE)
				continue;
			description = lattice_plugin_manager_get_command_description(self->plugins, plugin_commands[i]);
			g_ptr_array_add(names, plugin_commands[i]);
			/* a NULL here would end the array early */
			g_ptr_array_add(descriptions, (gpointer)(description != NULL ? description : ""));
		}
	}
	g_ptr_array_add(names, NULL);
	g_ptr_array_add(descriptions, NULL);
	lattice_composer_completion_set_commands(completion, (const gchar * const *)names->pdata,
	                                         (const gchar * const *)descriptions->pdata);
	lattice_composer_completion_set_custom_emoji(completion, self->custom_emoji);
}

/**
 * lattice_chat_controller_complete:
 * @self: a #LatticeChatController
 * @completion: the composer's completion
 * @text: the composer text
 * @cursor: the cursor, in characters; -1 for the end
 * @max_results: most candidates to return; 0 for
 *   %LATTICE_COMPLETION_MAX_RESULTS
 *
 * What a composer offers while the user types:
 * lattice_composer_completion_complete(), for a command with the commands
 * there are now.  Plugins load after the first room was opened, and are
 * turned on and off later: a list read when the room opened would miss
 * theirs.
 *
 * Returns: (transfer full): a #GListModel of #LatticeCompletionItem,
 *   empty when there is no trigger
 */
GListModel *
lattice_chat_controller_complete(
	LatticeChatController     *self,
	LatticeComposerCompletion *completion,
	const gchar               *text,
	gint                       cursor,
	guint                      max_results
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	g_return_val_if_fail(LATTICE_IS_COMPOSER_COMPLETION(completion), NULL);
	g_return_val_if_fail(text != NULL, NULL);

	if (*text == '/')
		lattice_chat_controller_update_completion(self, completion);
	/* asked for with the command's name: read by the time an '@' follows */
	if (self->people_func != NULL && self->people_data != NULL &&
	    (g_str_has_prefix(text, "/invite") || g_str_has_prefix(text, "/dm")))
		lattice_composer_completion_set_people(completion, self->people_func(self->people_data));
	return lattice_composer_completion_complete(completion, text, cursor, max_results);
}

/**
 * lattice_chat_controller_set_custom_emoji:
 * @self: a #LatticeChatController
 * @packs: (nullable): a #GListModel of #LatticeStickerPack: the emote
 *   packs usable in this room (the account's, the room's and the rooms
 *   enabled everywhere), kept up to date by its owner
 *
 * The custom emoji this composer completes and sends inline: a
 * `:shortcode:` naming one of them goes out as an
 * `<img data-mx-emoticon>` in the formatted body.  The account (or the
 * demo) sets this when it attaches the controller.
 */
void
lattice_chat_controller_set_custom_emoji(
	LatticeChatController *self,
	GListModel            *packs
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	g_return_if_fail(packs == NULL || G_IS_LIST_MODEL(packs));
	g_set_object(&self->custom_emoji, packs);
}

/**
 * lattice_chat_controller_set_members:
 * @self: a #LatticeChatController
 * @members: (nullable): a #GListModel of #LatticeMember: the room's
 *   members, kept up to date by its owner
 *
 * The names pills use: a `@user:server` typed (or completed) in the
 * composer goes out as a matrix.to link with the member's display name
 * and in `m.mentions`.  The app sets this when it makes the controller.
 */
void
lattice_chat_controller_set_members(
	LatticeChatController *self,
	GListModel            *members
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	g_return_if_fail(members == NULL || G_IS_LIST_MODEL(members));
	g_set_object(&self->members, members);
}

/**
 * lattice_chat_controller_get_custom_emoji:
 * @self: a #LatticeChatController
 *
 * Returns: (transfer none) (nullable): the #LatticeStickerPack list set
 *   with lattice_chat_controller_set_custom_emoji()
 */
GListModel *
lattice_chat_controller_get_custom_emoji(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	return self->custom_emoji;
}

/**
 * lattice_chat_controller_set_upload_limit:
 * @self: a #LatticeChatController
 * @limit: the homeserver's upload limit in bytes (`m.upload.size`), 0
 *   when unknown
 *
 * Attachments and stickers larger than @limit are refused with
 * %LATTICE_ERROR_TOO_LARGE before anything is queued or uploaded.
 */
void
lattice_chat_controller_set_upload_limit(
	LatticeChatController *self,
	guint64                limit
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	self->upload_limit = limit;
}

/**
 * lattice_chat_controller_get_upload_limit:
 * @self: a #LatticeChatController
 *
 * Returns: the upload limit in bytes, 0 when unknown
 */
guint64
lattice_chat_controller_get_upload_limit(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), 0);
	return self->upload_limit;
}

/* ── the draft ───────────────────────────────────────────────────────── */

/**
 * lattice_chat_controller_get_draft:
 * @self: a #LatticeChatController
 * @drafts: the drafts (lattice_app_get_drafts())
 *
 * What this controller's account wrote in its room and did not send.
 * Drafts are the room's: a thread has none.
 *
 * Returns: (transfer none) (nullable): the draft, or %NULL
 */
const gchar *
lattice_chat_controller_get_draft(
	LatticeChatController *self,
	LatticeDraftStore     *drafts
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	if (self->thread_root != NULL)
		return NULL;
	return lattice_draft_store_get(drafts, lattice_timeline_model_get_own_user_id(self->timeline), self->room_id);
}

/**
 * lattice_chat_controller_keep_draft:
 * @self: a #LatticeChatController
 * @drafts: the drafts (lattice_app_get_drafts())
 * @text: (nullable): what is written; %NULL or empty for nothing
 * @error: return location for a #GError
 *
 * Keeps @text as the draft of this controller's account in its room, in
 * memory; lattice_draft_store_save_in_background() writes it.  While the
 * drafts are still being read, an empty composer does not say that there
 * is no draft, and changes nothing.  Nor does a thread's, which has none.
 *
 * Returns: %FALSE with %LATTICE_ERROR_INVALID when the text cannot be kept
 *   (over #LatticeDraftStore:max-bytes)
 */
gboolean
lattice_chat_controller_keep_draft(
	LatticeChatController  *self,
	LatticeDraftStore      *drafts,
	const gchar            *text,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	if (self->thread_root != NULL)
		return TRUE;
	if ((text == NULL || *text == '\0') && !lattice_draft_store_get_loaded(drafts))
		return TRUE;
	return lattice_draft_store_set(drafts, lattice_timeline_model_get_own_user_id(self->timeline), self->room_id, text,
	                               error);
}

/* ── the unverified-session gate ─────────────────────────────────────── */

/**
 * lattice_chat_controller_set_unverified:
 * @self: a #LatticeChatController
 * @key: (nullable): an opaque string naming the room's unverified sessions
 *   (it changes when the set changes), or %NULL when there are none or the
 *   user turned the warning off
 * @description: (nullable): one line of plain text naming them
 *
 * What the sync bridge (or the demo account) knows about the room's
 * sessions.  While @key is set and differs from the set the user accepted,
 * sends fail with %LATTICE_ERROR_NEEDS_CONFIRMATION.
 */
void
lattice_chat_controller_set_unverified(
	LatticeChatController *self,
	const gchar           *key,
	const gchar           *description
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	if (g_strcmp0(self->unverified_key, key) == 0 && g_strcmp0(self->unverified_text, description) == 0)
		return;
	g_free(self->unverified_key);
	self->unverified_key = g_strdup(key);
	g_free(self->unverified_text);
	self->unverified_text = g_strdup(description);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_UNVERIFIED]);
}

/**
 * lattice_chat_controller_get_unverified:
 * @self: a #LatticeChatController
 *
 * Returns: (nullable): while sending needs confirmation, one line naming
 *   the unverified sessions; %NULL otherwise
 */
const gchar *
lattice_chat_controller_get_unverified(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	if (self->unverified_key == NULL || g_strcmp0(self->unverified_key, self->accepted_key) == 0)
		return NULL;
	return self->unverified_text != NULL ? self->unverified_text : "This room has sessions you have not verified";
}

/**
 * lattice_chat_controller_get_unverified_key:
 * @self: a #LatticeChatController
 *
 * What a question about the room's unverified sessions is about: keep it
 * with the question, and give it to
 * lattice_chat_controller_accept_unverified_seen() with the answer.
 *
 * Returns: (nullable): while sending needs confirmation, the opaque string
 *   naming the unverified sessions; %NULL otherwise
 */
const gchar *
lattice_chat_controller_get_unverified_key(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	return lattice_chat_controller_get_unverified(self) != NULL ? self->unverified_key : NULL;
}

/**
 * lattice_chat_controller_accept_unverified_seen:
 * @self: a #LatticeChatController
 * @key: (nullable): lattice_chat_controller_get_unverified_key() from when
 *   the user was asked
 *
 * The user chose "send anyway" for the sessions the question named.  They
 * are accepted as lattice_chat_controller_accept_unverified() does, but
 * only while they are the room's unverified sessions: when another one came
 * in while the question was open, nothing is accepted, and sending again
 * is refused with the new list.  The room is looked at anew first
 * (::check-trust).
 *
 * Returns: %FALSE when the sessions are others now
 */
gboolean
lattice_chat_controller_accept_unverified_seen(
	LatticeChatController *self,
	const gchar           *key
){
	const gchar *now;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_signal_emit(self, signals[SIGNAL_CHECK_TRUST], 0);
	now = lattice_chat_controller_get_unverified_key(self);
	if (now == NULL)
		return TRUE;
	if (g_strcmp0(now, key) != 0)
		return FALSE;
	lattice_chat_controller_accept_unverified(self);
	return TRUE;
}

/**
 * lattice_chat_controller_accept_unverified:
 * @self: a #LatticeChatController
 *
 * The room's current unverified sessions are accepted, here at once and,
 * through ::unverified-accepted, by the sync bridge for the account (they
 * do not ask again after a restart).  A session that appears later asks
 * again.  Send the message again afterwards.
 *
 * This accepts whatever is there now, also a session that joined after the
 * user was asked: the answer to a question goes to
 * lattice_chat_controller_accept_unverified_seen().
 */
void
lattice_chat_controller_accept_unverified(
	LatticeChatController *self
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	if (self->unverified_key == NULL || g_strcmp0(self->unverified_key, self->accepted_key) == 0)
		return;
	g_free(self->accepted_key);
	self->accepted_key = g_strdup(self->unverified_key);
	g_signal_emit(self, signals[SIGNAL_UNVERIFIED_ACCEPTED], 0, self->accepted_key);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_UNVERIFIED]);
}

/**
 * lattice_chat_controller_get_thread_root:
 * @self: a #LatticeChatController
 *
 * Returns: (transfer none) (nullable): the thread this controller writes
 *   into, or %NULL for the main timeline
 */
const gchar *
lattice_chat_controller_get_thread_root(
	LatticeChatController *self
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), NULL);
	return self->thread_root;
}

/**
 * lattice_chat_controller_set_thread_root:
 * @self: a #LatticeChatController
 * @root_id: (nullable): a thread root event id, or %NULL
 *
 * Makes every message this controller sends a reply in the thread of
 * @root_id (lattice_app_get_thread_controller() sets it).  A reply
 * target set with lattice_chat_controller_set_reply_to() becomes an
 * explicit rich reply inside the thread.
 */
void
lattice_chat_controller_set_thread_root(
	LatticeChatController *self,
	const gchar           *root_id
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	if (g_strcmp0(self->thread_root, root_id) == 0)
		return;
	g_free(self->thread_root);
	self->thread_root = g_strdup(root_id);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_THREAD_ROOT]);
}

/*
 * lattice_chat_controller_set_command_hook_internal:
 *
 * Who runs /group, /ungroup and /groups for this room: the app, which
 * knows the room list and the account (lattice-app-groups.c).  The hook
 * gets the command's name and argument and answers as a built-in does
 * (TRUE with optional feedback, or FALSE with an error).
 */
void
lattice_chat_controller_set_command_hook_internal(
	LatticeChatController  *self,
	LatticeChatCommandHook  hook,
	gpointer                data,
	GDestroyNotify          destroy
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	if (self->command_hook_destroy != NULL)
		self->command_hook_destroy(self->command_hook_data);
	self->command_hook = hook;
	self->command_hook_data = data;
	self->command_hook_destroy = destroy;
}

/*
 * lattice_chat_controller_set_people_func_internal:
 *
 * Where the people /invite and /dm offer come from.  @data is a #GObject,
 * held weakly: a frontend may keep a controller longer than the app.
 */
void
lattice_chat_controller_set_people_func_internal(
	LatticeChatController *self,
	LatticeChatPeopleFunc  func,
	gpointer               data
){
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(self));
	g_return_if_fail(data == NULL || G_IS_OBJECT(data));
	self->people_func = func;
	g_set_weak_pointer(&self->people_data, data);
}
