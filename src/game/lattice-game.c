/* lattice-game.c - games played over Matrix events
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A game is a start event (LATTICE_GAME_EVENT_START: the kind, the
 * seats, who invited) plus the actions that refer to it
 * (LATTICE_GAME_EVENT_ACTION, an m.reference relation).  The homeserver
 * relays both without understanding them, so every client is its own
 * referee: LatticeGame keeps the actions ordered by (origin_server_ts,
 * event id) and replays them through the kind's engine, accepting what
 * is valid in the state reached so far and ignoring the rest.  That
 * order is in the events themselves, so every client reaches the same
 * state, whenever it decrypted or paginated each event; an event that
 * sorts before ones already applied replays the game from the start.
 *
 * There is no sequence number: an action is valid or not in the state
 * it lands in (only the side to move may move, a key is accepted once,
 * a shot needs a free turn).  Two clients that act at once are ordered
 * by the server; the loser's action no longer fits and is ignored, and
 * a duty (something this client owes, sent without the user) is sent
 * again when the state moved on (lattice_game_claim_duty_internal()).
 *
 * Core actions, before any engine sees them:
 *   join      an invited seat accepts; the game starts once every seat
 *             joined (the inviter, seat 0, joined by starting it)
 *   decline   an invited seat refuses before the start: cancelled
 *
 * Content is untrusted: every member is type- and size-checked
 * (lattice_game_json_*()), the log is capped at LATTICE_GAME_MAX_ACTIONS
 * and anything malformed is ignored, never fatal.
 */

#include "lattice.h"
#include "game/lattice-game-private.h"
#include "matrix-glib.h"

#include <string.h>

typedef struct
{
	gchar      *event_id;
	gchar      *sender;
	JsonObject *content;
	gint64      ts;
} LogEntry;

typedef struct
{
	gpointer       result;    /* NULL when the work failed */
	GDestroyNotify result_free;
	gboolean       failed;
} CacheEntry;

struct _LatticeGame
{
	GObject                  parent_instance;

	LatticeGameKind          kind;
	gchar                   *event_id;
	gchar                  **players;
	guint                    n_players;
	gint                     own_seat;
	gchar                   *own_user_id;
	gchar                   *names[LATTICE_GAME_MAX_PLAYERS];

	/* derived by the replay */
	gboolean                 joined[LATTICE_GAME_MAX_PLAYERS];
	LatticeGameStatus        status;
	gchar                   *result;
	guint                    accepted;
	const LatticeGameEngine *engine;
	gpointer                 state;

	/* the log, in timeline order, and how far it has been replayed */
	GPtrArray               *log;        /* LogEntry */
	GHashTable              *log_ids;    /* event id -> TRUE */
	guint                    applied;
	gboolean                 waiting;

	/* kept across replays */
	gpointer                 secrets;
	GDestroyNotify           secrets_free;
	GHashTable              *cache;      /* key -> CacheEntry */
	GHashTable              *computing;  /* key -> TRUE */
	GHashTable              *duty_claims;    /* names claimed at duty_claims_at */
	guint                    duty_claims_at;
	guint                    duty_version;

	guint                    duties_idle;
	guint                    n_running;

	/* the user's sessions (lattice_game_set_session_internal()) */
	gchar                   *session;        /* this one, or NULL */
	gchar                   *seat_session;   /* where the player last acted; derived by the replay */
	guint                    takeover_ms;
	guint                    takeover_timer;
	guint                    takeover_at;    /* the duty_version waited in */
	gboolean                 takeover_due;   /* and it was long enough */

	/* the daemon and its clients */
	gchar                   *start;          /* the start event's content */
	GPtrArray               *fed;            /* LogEntry (the log's), as they came */
	gboolean                 passive;        /* the daemon does the duties */
	LatticeGameObserver      observer;
	gpointer                 observer_data;
	gchar                   *secrets_told;   /* what the observer knows of them */
};

G_DEFINE_FINAL_TYPE(LatticeGame, lattice_game, G_TYPE_OBJECT)

/* a session that is there shuffles within seconds */
#define LATTICE_GAME_TAKEOVER_MS (30 * 1000)

static void tell_observer(LatticeGame *self, guint from);

G_DEFINE_ENUM_TYPE(LatticeGameKind, lattice_game_kind,
	G_DEFINE_ENUM_VALUE(LATTICE_GAME_KIND_CHESS, "chess"),
	G_DEFINE_ENUM_VALUE(LATTICE_GAME_KIND_BATTLESHIP, "battleship"),
	G_DEFINE_ENUM_VALUE(LATTICE_GAME_KIND_BLACKJACK, "blackjack"),
	G_DEFINE_ENUM_VALUE(LATTICE_GAME_KIND_POKER, "poker"))

G_DEFINE_ENUM_TYPE(LatticeGameStatus, lattice_game_status,
	G_DEFINE_ENUM_VALUE(LATTICE_GAME_STATUS_WAITING, "waiting"),
	G_DEFINE_ENUM_VALUE(LATTICE_GAME_STATUS_PLAYING, "playing"),
	G_DEFINE_ENUM_VALUE(LATTICE_GAME_STATUS_FINISHED, "finished"),
	G_DEFINE_ENUM_VALUE(LATTICE_GAME_STATUS_CANCELLED, "cancelled"))

G_DEFINE_ENUM_TYPE(LatticeBattleshipCell, lattice_battleship_cell,
	G_DEFINE_ENUM_VALUE(LATTICE_BATTLESHIP_CELL_EMPTY, "empty"),
	G_DEFINE_ENUM_VALUE(LATTICE_BATTLESHIP_CELL_SHIP, "ship"),
	G_DEFINE_ENUM_VALUE(LATTICE_BATTLESHIP_CELL_MISS, "miss"),
	G_DEFINE_ENUM_VALUE(LATTICE_BATTLESHIP_CELL_HIT, "hit"),
	G_DEFINE_ENUM_VALUE(LATTICE_BATTLESHIP_CELL_SUNK, "sunk"),
	G_DEFINE_ENUM_VALUE(LATTICE_BATTLESHIP_CELL_PENDING, "pending"))

G_DEFINE_FLAGS_TYPE(LatticeCardAction, lattice_card_action,
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_NONE, "none"),
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_FOLD, "fold"),
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_CHECK, "check"),
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_CALL, "call"),
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_RAISE, "raise"),
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_ALL_IN, "all-in"),
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_HIT, "hit"),
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_STAND, "stand"),
	G_DEFINE_ENUM_VALUE(LATTICE_CARD_ACTION_DOUBLE, "double"))

enum
{
	SIGNAL_CHANGED,
	SIGNAL_SEND,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void replay(LatticeGame *self, gboolean from_scratch);

/* ── Kinds ───────────────────────────────────────────────────────────── */

/**
 * lattice_game_kind_to_string:
 * @kind: a #LatticeGameKind
 *
 * Returns: the kind's name on the wire ("chess", "battleship",
 *   "blackjack", "poker")
 */
const gchar *
lattice_game_kind_to_string(
	LatticeGameKind kind
){
	switch (kind)
	{
	case LATTICE_GAME_KIND_BATTLESHIP: return "battleship";
	case LATTICE_GAME_KIND_BLACKJACK:  return "blackjack";
	case LATTICE_GAME_KIND_POKER:      return "poker";
	case LATTICE_GAME_KIND_CHESS:
	default:                           return "chess";
	}
}

/**
 * lattice_game_kind_from_string:
 * @name: (nullable): a wire name
 * @out_kind: (out): the kind
 *
 * Returns: whether @name is a game this build plays
 */
gboolean
lattice_game_kind_from_string(
	const gchar     *name,
	LatticeGameKind *out_kind
){
	static const LatticeGameKind kinds[] = {
		LATTICE_GAME_KIND_CHESS, LATTICE_GAME_KIND_BATTLESHIP,
		LATTICE_GAME_KIND_BLACKJACK, LATTICE_GAME_KIND_POKER
	};
	guint i;

	g_return_val_if_fail(out_kind != NULL, FALSE);

	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
		if (g_strcmp0(name, lattice_game_kind_to_string(kinds[i])) == 0)
		{
			*out_kind = kinds[i];
			return TRUE;
		}
	return FALSE;
}

/**
 * lattice_game_kind_get_title:
 * @kind: a #LatticeGameKind
 *
 * Returns: the game's name for people ("Chess", "Texas hold'em")
 */
const gchar *
lattice_game_kind_get_title(
	LatticeGameKind kind
){
	switch (kind)
	{
	case LATTICE_GAME_KIND_BATTLESHIP: return "Battleship";
	case LATTICE_GAME_KIND_BLACKJACK:  return "Blackjack";
	case LATTICE_GAME_KIND_POKER:      return "Texas hold'em";
	case LATTICE_GAME_KIND_CHESS:
	default:                           return "Chess";
	}
}

/**
 * lattice_game_kind_get_min_players:
 * @kind: a #LatticeGameKind
 *
 * Returns: the fewest seats a game of @kind has
 */
guint
lattice_game_kind_get_min_players(
	LatticeGameKind kind
){
	return kind == LATTICE_GAME_KIND_BLACKJACK ? 1 : 2;
}

/**
 * lattice_game_kind_get_max_players:
 * @kind: a #LatticeGameKind
 *
 * Returns: the most seats a game of @kind has
 */
guint
lattice_game_kind_get_max_players(
	LatticeGameKind kind
){
	switch (kind)
	{
	case LATTICE_GAME_KIND_BLACKJACK:
	case LATTICE_GAME_KIND_POKER:
		return LATTICE_GAME_MAX_PLAYERS;
	case LATTICE_GAME_KIND_CHESS:
	case LATTICE_GAME_KIND_BATTLESHIP:
	default:
		return 2;
	}
}

/*
 * valid_user_id:
 *
 * A plausible Matrix user id: "@", a colon, at most 255 bytes, no
 * control characters or spaces.  matrix-glib validated the senders; this
 * guards the player list, which is content.
 */
static gboolean
valid_user_id(
	const gchar *id
){
	const gchar *c;
	gsize len;

	if (id == NULL || id[0] != '@')
		return FALSE;
	len = strnlen(id, 256);
	if (len < 4 || len > 255 || strchr(id, ':') == NULL || !g_utf8_validate(id, (gssize)len, NULL))
		return FALSE;
	for (c = id; *c != '\0'; c++)
		if ((guchar)*c < 0x21 || *c == 0x7f)
			return FALSE;
	return TRUE;
}

/*
 * check_players:
 *
 * Seat count within the kind's bounds, every id plausible, no seat
 * twice.
 */
static gboolean
check_players(
	LatticeGameKind      kind,
	const gchar * const *players,
	guint                n,
	GError             **error
){
	guint i;
	guint j;

	if (n < lattice_game_kind_get_min_players(kind) || n > lattice_game_kind_get_max_players(kind))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "%s needs %u to %u players", lattice_game_kind_get_title(kind),
		            lattice_game_kind_get_min_players(kind), lattice_game_kind_get_max_players(kind));
		return FALSE;
	}
	for (i = 0; i < n; i++)
	{
		if (!valid_user_id(players[i]))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a valid player");
			return FALSE;
		}
		for (j = 0; j < i; j++)
			if (g_strcmp0(players[i], players[j]) == 0)
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "A player is listed twice");
				return FALSE;
			}
	}
	return TRUE;
}

/**
 * lattice_game_build_start:
 * @kind: the game
 * @players: (array zero-terminated=1): the seats in order; the first is
 *   the inviter (the sender of the start event)
 * @error: return location for a #GError, or %NULL
 *
 * The content of a LATTICE_GAME_EVENT_START event, with a fallback
 * body for clients without games.  Fails with %LATTICE_ERROR_INVALID
 * for a seat count outside the game's bounds or a bad player list.
 *
 * Returns: (transfer full) (nullable): the content as JSON text
 */
gchar *
lattice_game_build_start(
	LatticeGameKind      kind,
	const gchar * const *players,
	GError             **error
){
	JsonObject *content;
	JsonArray *seats;
	g_autofree gchar *body = NULL;
	gchar *text;
	guint n;
	guint i;

	g_return_val_if_fail(players != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	n = g_strv_length((gchar **)players);
	if (!check_players(kind, players, n, error))
		return NULL;

	seats = json_array_new();
	for (i = 0; i < n; i++)
		json_array_add_string_element(seats, players[i]);
	body = g_strdup_printf("Started a game of %s. Play it in lattice.", lattice_game_kind_get_title(kind));

	content = json_object_new();
	json_object_set_string_member(content, "body", body);
	json_object_set_string_member(content, "game", lattice_game_kind_to_string(kind));
	json_object_set_int_member(content, "version", LATTICE_GAME_PROTOCOL_VERSION);
	json_object_set_array_member(content, "players", seats);
	text = lattice_game_json_print(content);
	json_object_unref(content);
	return text;
}

/* ── JSON helpers ────────────────────────────────────────────────────── */

/*
 * lattice_game_json_string:
 *
 * The string member @member of untrusted @content: present, a string,
 * valid UTF-8, at most @max_len bytes.  NULL otherwise.
 */
const gchar *
lattice_game_json_string(
	JsonObject  *content,
	const gchar *member,
	gsize        max_len
){
	JsonNode *node;
	const gchar *value;

	if (content == NULL || !json_object_has_member(content, member))
		return NULL;
	node = json_object_get_member(content, member);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	value = json_node_get_string(node);
	if (value == NULL || strnlen(value, max_len + 1) > max_len || !g_utf8_validate(value, -1, NULL))
		return NULL;
	return value;
}

/*
 * lattice_game_json_uint:
 *
 * The integer member @member of untrusted @content, 0 to @max.
 */
gboolean
lattice_game_json_uint(
	JsonObject  *content,
	const gchar *member,
	guint        max,
	guint       *out_value
){
	JsonNode *node;
	gint64 v;

	*out_value = 0;
	if (content == NULL || !json_object_has_member(content, member))
		return FALSE;
	node = json_object_get_member(content, member);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_INT64)
		return FALSE;
	v = json_node_get_int(node);
	if (v < 0 || v > (gint64)max)
		return FALSE;
	*out_value = (guint)v;
	return TRUE;
}

/*
 * lattice_game_json_parse:
 *
 * Untrusted JSON text into an object: at most LATTICE_GAME_MAX_CONTENT
 * bytes, an object at the top, else NULL.
 */
JsonObject *
lattice_game_json_parse(
	const gchar *text
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;

	if (text == NULL || strnlen(text, LATTICE_GAME_MAX_CONTENT + 1) > LATTICE_GAME_MAX_CONTENT)
		return NULL;
	parser = json_parser_new_immutable();
	if (!json_parser_load_from_data(parser, text, -1, NULL))
		return NULL;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return NULL;
	return json_object_ref(json_node_get_object(root));
}

gchar *
lattice_game_json_print(
	JsonObject *object
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);

	json_node_set_object(node, object);
	return json_to_string(node, FALSE);
}

/*
 * lattice_game_json_array:
 *
 * The array member @member of untrusted @content with at most @max_len
 * elements, or NULL.
 */
JsonArray *
lattice_game_json_array(
	JsonObject  *content,
	const gchar *member,
	guint        max_len
){
	JsonNode *node;
	JsonArray *array;

	if (content == NULL || !json_object_has_member(content, member))
		return NULL;
	node = json_object_get_member(content, member);
	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return NULL;
	array = json_node_get_array(node);
	if (array == NULL || json_array_get_length(array) > max_len)
		return NULL;
	return array;
}

/* ── Object ──────────────────────────────────────────────────────────── */

static void
log_entry_free(
	gpointer data
){
	LogEntry *entry;

	entry = data;
	g_free(entry->event_id);
	g_free(entry->sender);
	if (entry->content != NULL)
		json_object_unref(entry->content);
	g_free(entry);
}

static void
cache_entry_free(
	gpointer data
){
	CacheEntry *entry;

	entry = data;
	if (entry->result != NULL && entry->result_free != NULL)
		entry->result_free(entry->result);
	g_free(entry);
}

static void
lattice_game_dispose(
	GObject *object
){
	LatticeGame *self;

	self = LATTICE_GAME(object);
	g_clear_handle_id(&self->duties_idle, g_source_remove);
	g_clear_handle_id(&self->takeover_timer, g_source_remove);
	G_OBJECT_CLASS(lattice_game_parent_class)->dispose(object);
}

static void
lattice_game_finalize(
	GObject *object
){
	LatticeGame *self;

	self = LATTICE_GAME(object);
	g_free(self->start);
	g_ptr_array_unref(self->fed);
	if (self->secrets_told != NULL)
		matrix_secure_free_string(self->secrets_told);
	if (self->state != NULL && self->engine != NULL)
		self->engine->state_free(self->state);
	if (self->secrets != NULL && self->secrets_free != NULL)
		self->secrets_free(self->secrets);
	g_ptr_array_unref(self->log);
	g_hash_table_unref(self->log_ids);
	g_hash_table_unref(self->cache);
	g_hash_table_unref(self->computing);
	g_strfreev(self->players);
	{
		guint i;

		for (i = 0; i < LATTICE_GAME_MAX_PLAYERS; i++)
			g_free(self->names[i]);
	}
	g_free(self->event_id);
	g_free(self->own_user_id);
	g_free(self->session);
	g_free(self->seat_session);
	g_free(self->result);
	g_hash_table_unref(self->duty_claims);
	G_OBJECT_CLASS(lattice_game_parent_class)->finalize(object);
}

static void
lattice_game_class_init(
	LatticeGameClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_game_dispose;
	object_class->finalize = lattice_game_finalize;

	/**
	 * LatticeGame::changed:
	 * @game: the game
	 *
	 * Something about the game changed: redraw it.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                       0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/**
	 * LatticeGame::send:
	 * @game: the game
	 * @content: the content of a LATTICE_GAME_EVENT_ACTION event, as JSON
	 *   text
	 *
	 * This client has an action to send to the room (a move the user
	 * made, or a duty such as answering a shot).  The source that made
	 * the game (the sync bridge) sends it; the action counts once it
	 * comes back in the timeline.
	 */
	signals[SIGNAL_SEND] = g_signal_new("send", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                    0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
lattice_game_init(
	LatticeGame *self
){
	self->fed = g_ptr_array_new();
	self->log = g_ptr_array_new_with_free_func(log_entry_free);
	self->log_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, cache_entry_free);
	self->computing = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->duty_claims = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->own_seat = -1;
	self->takeover_ms = LATTICE_GAME_TAKEOVER_MS;
}

static const LatticeGameEngine *
engine_for(
	LatticeGameKind kind
){
	switch (kind)
	{
	case LATTICE_GAME_KIND_BATTLESHIP: return lattice_game_battleship_engine();
	case LATTICE_GAME_KIND_BLACKJACK:  return lattice_game_blackjack_engine();
	case LATTICE_GAME_KIND_POKER:      return lattice_game_poker_engine();
	case LATTICE_GAME_KIND_CHESS:
	default:                           return lattice_game_chess_engine();
	}
}

/**
 * lattice_game_new_from_start:
 * @event_id: the start event's id
 * @sender: who sent it
 * @content_json: its content, as JSON text
 * @own_user_id: (nullable): the user this client plays as
 * @error: return location for a #GError, or %NULL
 *
 * Reads a start event (for sources: the sync bridge, the demo, tests).
 * The content must name a known game and protocol version, and list
 * the seats with the sender first.  Anything else fails with
 * %LATTICE_ERROR_INVALID (an unknown game or a newer protocol with
 * %LATTICE_ERROR_NOT_SUPPORTED).
 *
 * Returns: (transfer full) (nullable): the game, or %NULL on error
 */
LatticeGame *
lattice_game_new_from_start(
	const gchar *event_id,
	const gchar *sender,
	const gchar *content_json,
	const gchar *own_user_id,
	GError     **error
){
	g_autoptr(JsonObject) content = NULL;
	g_autoptr(LatticeGame) self = NULL;
	g_autoptr(GPtrArray) players = NULL;
	LatticeGameKind kind;
	JsonArray *seats;
	guint version;
	guint i;
	guint n;

	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	content = lattice_game_json_parse(content_json);
	if (event_id == NULL || sender == NULL || content == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Incomplete game start");
		return NULL;
	}
	if (!lattice_game_kind_from_string(lattice_game_json_string(content, "game", 32), &kind))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "Unknown game");
		return NULL;
	}
	if (!lattice_game_json_uint(content, "version", G_MAXINT, &version) || version == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Game start has no version");
		return NULL;
	}
	if (version > LATTICE_GAME_PROTOCOL_VERSION)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "The game needs a newer lattice");
		return NULL;
	}

	seats = lattice_game_json_array(content, "players", LATTICE_GAME_MAX_PLAYERS);
	if (seats == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Game start has no players");
		return NULL;
	}
	n = json_array_get_length(seats);
	players = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < n; i++)
	{
		JsonNode *node;

		node = json_array_get_element(seats, i);
		if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a valid player");
			return NULL;
		}
		g_ptr_array_add(players, g_strdup(json_node_get_string(node)));
	}
	g_ptr_array_add(players, NULL);
	if (!check_players(kind, (const gchar * const *)players->pdata, n, error))
		return NULL;
	if (g_strcmp0(g_ptr_array_index(players, 0), sender) != 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "A game must be started by its first player");
		return NULL;
	}

	self = g_object_new(LATTICE_TYPE_GAME, NULL);
	self->kind = kind;
	self->engine = engine_for(kind);
	self->event_id = g_strdup(event_id);
	self->start = g_strdup(content_json);
	self->n_players = n;
	self->players = (gchar **)g_ptr_array_free(g_steal_pointer(&players), FALSE);
	self->own_user_id = g_strdup(own_user_id);
	for (i = 0; i < n; i++)
		if (g_strcmp0(self->players[i], own_user_id) == 0)
			self->own_seat = (gint)i;
	replay(self, TRUE);
	return g_steal_pointer(&self);
}

/* ── Replay ──────────────────────────────────────────────────────────── */

static gint
seat_of(
	LatticeGame *self,
	const gchar *user_id
){
	guint i;

	for (i = 0; i < self->n_players; i++)
		if (g_strcmp0(self->players[i], user_id) == 0)
			return (gint)i;
	return -1;
}

/*
 * reset:
 *
 * Back to the start event: only the inviter has joined.
 */
static void
reset(
	LatticeGame *self
){
	guint i;

	if (self->state != NULL)
		self->engine->state_free(self->state);
	self->state = self->engine->state_new(self);
	for (i = 0; i < LATTICE_GAME_MAX_PLAYERS; i++)
		self->joined[i] = (i == 0);
	self->status = LATTICE_GAME_STATUS_WAITING;
	g_clear_pointer(&self->result, g_free);
	self->accepted = 0;
	self->applied = 0;
	self->waiting = FALSE;
	g_clear_pointer(&self->seat_session, g_free);
	if (self->own_seat == 0)
	{
		g_autoptr(JsonObject) start = lattice_game_json_parse(self->start);

		/* starting it was the inviter's join */
		self->seat_session = g_strdup(lattice_game_json_string(start, "session", LATTICE_GAME_MAX_SESSION));
	}

	/* a one-seat game (solo blackjack) starts at once */
	if (self->n_players == 1)
	{
		self->status = LATTICE_GAME_STATUS_PLAYING;
		self->engine->begin(self, self->state);
	}
}

/*
 * apply_one:
 *
 * One logged action against the current state: the core actions, then
 * the engine.
 */
static LatticeGameApply
apply_one(
	LatticeGame *self,
	LogEntry    *entry
){
	const gchar *action;
	gint seat;
	guint i;
	gboolean all;

	if (self->accepted >= LATTICE_GAME_MAX_ACTIONS)
		return LATTICE_GAME_APPLY_REJECT;
	seat = seat_of(self, entry->sender);
	if (seat < 0)
		return LATTICE_GAME_APPLY_REJECT;
	action = lattice_game_json_string(entry->content, "action", 32);
	if (action == NULL)
		return LATTICE_GAME_APPLY_REJECT;

	if (g_strcmp0(action, "join") == 0)
	{
		if (self->status != LATTICE_GAME_STATUS_WAITING || self->joined[seat])
			return LATTICE_GAME_APPLY_REJECT;
		self->joined[seat] = TRUE;
		all = TRUE;
		for (i = 0; i < self->n_players; i++)
			all = all && self->joined[i];
		if (all)
		{
			self->status = LATTICE_GAME_STATUS_PLAYING;
			self->engine->begin(self, self->state);
		}
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (g_strcmp0(action, "decline") == 0)
	{
		g_autofree gchar *who = NULL;
		g_autofree gchar *text = NULL;

		if (self->status != LATTICE_GAME_STATUS_WAITING || seat == 0)
			return LATTICE_GAME_APPLY_REJECT;
		who = lattice_game_seat_name_internal(self, (guint)seat);
		text = lattice_game_sentence_internal(g_strdup_printf("%s declined", who));
		lattice_game_finish_internal(self, LATTICE_GAME_STATUS_CANCELLED, text);
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (self->status != LATTICE_GAME_STATUS_PLAYING && self->status != LATTICE_GAME_STATUS_FINISHED)
		return LATTICE_GAME_APPLY_REJECT;
	return self->engine->apply(self, self->state, (guint)seat, action, entry->content);
}

/*
 * note_session:
 *
 * Follows the player from one session to another: where they last did
 * something themselves.  A duty is done by a session, not by the player.
 */
static void
note_session(
	LatticeGame *self,
	LogEntry    *entry
){
	static const gchar *const duties[] = { "shuffle", "lock", "keys", "audit", "void", "answer", "reveal", NULL };
	const gchar *action = lattice_game_json_string(entry->content, "action", 32);

	if (self->own_seat < 0 || seat_of(self, entry->sender) != self->own_seat || g_strv_contains(duties, action))
		return;
	g_free(self->seat_session);
	self->seat_session = g_strdup(lattice_game_json_string(entry->content, "session", LATTICE_GAME_MAX_SESSION));
}

static gboolean
run_duties(
	gpointer user_data
){
	LatticeGame *self;

	self = LATTICE_GAME(user_data);
	self->duties_idle = 0;
	if (self->own_seat >= 0 && !self->passive && self->engine->duties != NULL
	    && (self->status == LATTICE_GAME_STATUS_PLAYING || self->status == LATTICE_GAME_STATUS_FINISHED))
		self->engine->duties(self, self->state);
	return G_SOURCE_REMOVE;
}

/*
 * replay:
 *
 * Applies the log from where it stopped (or from the start), pausing on
 * an action that waits for a computation, then tells the frontends and
 * schedules this client's duties.
 */
static void
replay(
	LatticeGame *self,
	gboolean     from_scratch
){
	if (from_scratch)
		reset(self);
	self->waiting = FALSE;
	while (self->applied < self->log->len)
	{
		LatticeGameApply r;

		r = apply_one(self, g_ptr_array_index(self->log, self->applied));
		if (r == LATTICE_GAME_APPLY_WAIT)
		{
			self->waiting = TRUE;
			break;
		}
		if (r == LATTICE_GAME_APPLY_ACCEPT)
		{
			self->accepted++;
			self->duty_version++;
			note_session(self, g_ptr_array_index(self->log, self->applied));
		}
		self->applied++;
	}
	/* automatic steps after the last action (they would run before the
	 * next one anyway, so running them now changes no outcome) */
	if (!self->waiting && self->engine->settle != NULL
	    && self->status == LATTICE_GAME_STATUS_PLAYING)
		self->engine->settle(self, self->state);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	tell_observer(self, self->fed->len);
	if (self->duties_idle == 0 && self->own_seat >= 0)
		self->duties_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, run_duties, self, NULL);
}

/* (ts, event id): the one order every client derives the same way */
static gint
log_compare(
	const LogEntry *a,
	gint64          ts,
	const gchar    *event_id
){
	if (a->ts != ts)
		return a->ts < ts ? -1 : 1;
	return strcmp(a->event_id, event_id);
}

/**
 * lattice_game_feed:
 * @self: a #LatticeGame
 * @event_id: the action event's id
 * @sender: who sent it
 * @content_json: its content, as JSON text
 * @origin_server_ts: the event's origin_server_ts
 * @error: return location for a #GError, or %NULL
 *
 * Adds an action event (for sources), in any order: actions are
 * ordered by @origin_server_ts, then event id.  An event fed twice is
 * ignored.  Whether the action is valid is decided by the replay, not
 * here; this fails only for an incomplete event or a full log
 * (%LATTICE_ERROR_TOO_LARGE).
 *
 * Returns: %TRUE when the event was added to the log
 */
gboolean
lattice_game_feed(
	LatticeGame *self,
	const gchar *event_id,
	const gchar *sender,
	const gchar *content_json,
	gint64       origin_server_ts,
	GError     **error
){
	JsonObject *content;
	LogEntry *entry;
	guint at;

	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	if (event_id == NULL || sender == NULL || content_json == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Incomplete game action");
		return FALSE;
	}
	if (g_hash_table_contains(self->log_ids, event_id))
		return FALSE;
	if (self->log->len >= LATTICE_GAME_MAX_ACTIONS)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "The game has too many actions");
		return FALSE;
	}
	/* malformed content still takes its place (and is ignored by the
	 * replay), so a bad event cannot be fed again as a new one */
	content = lattice_game_json_parse(content_json);
	if (content == NULL)
		content = json_object_new();

	entry = g_new0(LogEntry, 1);
	entry->event_id = g_strdup(event_id);
	entry->sender = g_strdup(sender);
	entry->content = content;
	entry->ts = origin_server_ts;
	g_hash_table_add(self->log_ids, g_strdup(event_id));

	/* where it sorts: usually last, so look from the end */
	at = self->log->len;
	while (at > 0 && log_compare(g_ptr_array_index(self->log, at - 1), entry->ts, entry->event_id) > 0)
		at--;
	g_ptr_array_insert(self->log, (gint)at, entry);
	g_ptr_array_add(self->fed, entry);

	/* before what was already applied: history changed, replay it all */
	if (at < self->applied)
		replay(self, TRUE);
	else if (!self->waiting)
		replay(self, FALSE);
	tell_observer(self, self->fed->len - 1);
	return TRUE;
}

/* ── Engine support ──────────────────────────────────────────────────── */

gpointer
lattice_game_get_state_internal(
	LatticeGame     *self,
	LatticeGameKind  kind
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), NULL);

	/* blackjack and poker share the cards accessors; each engine checks */
	if (self->kind != kind)
		return NULL;
	return self->state;
}

gpointer
lattice_game_get_secrets_internal(
	LatticeGame *self
){
	return self->secrets;
}

void
lattice_game_set_secrets_internal(
	LatticeGame    *self,
	gpointer        secrets,
	GDestroyNotify  free_func
){
	if (self->secrets != NULL && self->secrets_free != NULL)
		self->secrets_free(self->secrets);
	self->secrets = secrets;
	self->secrets_free = free_func;
}

void
lattice_game_finish_internal(
	LatticeGame       *self,
	LatticeGameStatus  status,
	const gchar       *result
){
	self->status = status;
	g_free(self->result);
	self->result = g_strdup(result);
}

gchar *
lattice_game_seat_name_internal(
	LatticeGame *self,
	guint        seat
){
	const gchar *id;
	const gchar *colon;

	if (seat >= self->n_players)
		return g_strdup("?");
	if ((gint)seat == self->own_seat)
		return g_strdup("you");
	if (self->names[seat] != NULL)
		return g_strdup(self->names[seat]);
	id = self->players[seat];
	colon = strchr(id, ':');
	return g_strndup(id + 1, colon != NULL ? (gsize)(colon - id - 1) : strlen(id + 1));
}

gchar *
lattice_game_wins_internal(
	LatticeGame *self,
	guint        seat
){
	g_autofree gchar *who = lattice_game_seat_name_internal(self, seat);

	return g_strdup_printf("%s %s", who, (gint)seat == self->own_seat ? "win" : "wins");
}

gchar *
lattice_game_sentence_internal(
	gchar *text
){
	if (text != NULL && g_ascii_islower(text[0]))
		text[0] = g_ascii_toupper(text[0]);
	return text;
}

gboolean
lattice_game_emit_action_internal(
	LatticeGame *self,
	const gchar *action,
	JsonObject  *content,
	const gchar *body,
	GError     **error
){
	JsonObject *relates;
	gchar *text;

	if (self->own_seat < 0)
	{
		json_object_unref(content);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "You are not playing in this game");
		return FALSE;
	}
	json_object_set_string_member(content, "action", action);
	json_object_set_string_member(content, "body", body != NULL ? body : "Made a move in a game.");
	if (self->session != NULL)
		json_object_set_string_member(content, "session", self->session);
	relates = json_object_new();
	json_object_set_string_member(relates, "rel_type", "m.reference");
	json_object_set_string_member(relates, "event_id", self->event_id);
	json_object_set_object_member(content, "m.relates_to", relates);
	text = lattice_game_json_print(content);
	json_object_unref(content);
	g_signal_emit(self, signals[SIGNAL_SEND], 0, text);
	g_free(text);
	return TRUE;
}

gboolean
lattice_game_claim_duty_internal(
	LatticeGame *self,
	const gchar *name
){
	/* claims hold until an action is accepted: then every duty is
	 * looked at afresh */
	if (self->duty_claims_at != self->duty_version)
	{
		g_hash_table_remove_all(self->duty_claims);
		self->duty_claims_at = self->duty_version;
	}
	if (g_hash_table_contains(self->duty_claims, name))
		return FALSE;
	g_hash_table_add(self->duty_claims, g_strdup(name));
	return TRUE;
}

/* ── One player, several sessions ────────────────────────────────────── */

gchar *
lattice_game_dup_session_internal(
	const gchar *user_id,
	const gchar *device_id
){
	g_autofree gchar *text = NULL;
	gchar *digest;

	if (user_id == NULL || device_id == NULL || *device_id == '\0')
		return NULL;
	text = g_strdup_printf("org.lattice.game.session\n%s\n%s", user_id, device_id);
	digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);
	digest[16] = '\0';
	return digest;
}

void
lattice_game_set_session_internal(
	LatticeGame *self,
	const gchar *session
){
	g_free(self->session);
	self->session = g_strdup(session);
}

void
lattice_game_set_takeover_internal(
	LatticeGame *self,
	guint        ms
){
	self->takeover_ms = ms;
}

gboolean
lattice_game_is_session_internal(
	LatticeGame *self,
	const gchar *session
){
	/* an older lattice does not say */
	return self->session == NULL || session == NULL || strcmp(self->session, session) == 0;
}

static gboolean
on_takeover(
	gpointer user_data
){
	LatticeGame *self = user_data;

	self->takeover_timer = 0;
	self->takeover_due = TRUE;
	if (self->duties_idle == 0)
		self->duties_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, run_duties, self, NULL);
	return G_SOURCE_REMOVE;
}

gboolean
lattice_game_plays_here_internal(
	LatticeGame *self
){
	if (lattice_game_is_session_internal(self, self->seat_session))
		return TRUE;
	if (self->takeover_at != self->duty_version || (self->takeover_timer == 0 && !self->takeover_due))
	{
		g_clear_handle_id(&self->takeover_timer, g_source_remove);
		self->takeover_at = self->duty_version;
		self->takeover_due = FALSE;
		self->takeover_timer = g_timeout_add(self->takeover_ms, on_takeover, self);
	}
	return self->takeover_due;
}

/* ── Computations ────────────────────────────────────────────────────── */

typedef struct
{
	gchar           *key;
	LatticeGameWork  work;
	gpointer         data;
	GDestroyNotify   data_free;
	GDestroyNotify   result_free;
	LatticeGameDone  done;
	gpointer         user_data;
} Job;

static void
job_free(
	gpointer p
){
	Job *job;

	job = p;
	if (job->data != NULL && job->data_free != NULL)
		job->data_free(job->data);
	g_free(job->key);
	g_free(job);
}

/* Worker thread: runs the job's function; touches nothing else. */
static void
job_thread(
	GTask        *task,
	gpointer      source_object,
	gpointer      task_data,
	GCancellable *cancellable
){
	Job *job;
	GError *error;
	gpointer result;

	job = task_data;
	error = NULL;
	result = job->work(job->data, &error);
	if (result == NULL)
	{
		if (error == NULL)
			error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "Computation failed");
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, result, job->result_free);
}

/* Main loop: file the result (cache) or hand it to the done callback. */
static void
job_finished(
	GObject      *source,
	GAsyncResult *res,
	gpointer      user_data
){
	LatticeGame *self;
	GTask *task;
	Job *job;
	g_autoptr(GError) error = NULL;
	gpointer result;

	self = LATTICE_GAME(source);
	task = G_TASK(res);
	job = g_task_get_task_data(task);
	result = g_task_propagate_pointer(task, &error);
	self->n_running--;

	if (job->done != NULL)
	{
		job->done(self, result, error, job->user_data);
		if (result != NULL && job->result_free != NULL)
			job->result_free(result);
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
		tell_observer(self, self->fed->len);
		return;
	}

	{
		CacheEntry *entry;

		entry = g_new0(CacheEntry, 1);
		entry->result = result;
		entry->result_free = job->result_free;
		entry->failed = (result == NULL);
		g_hash_table_replace(self->cache, g_strdup(job->key), entry);
		g_hash_table_remove(self->computing, job->key);
	}
	/* the replay may have been waiting for exactly this, and automatic
	 * steps may follow from the new value */
	replay(self, FALSE);
}

void
lattice_game_compute_internal(
	LatticeGame     *self,
	const gchar     *key,
	LatticeGameWork  work,
	gpointer         data,
	GDestroyNotify   data_free,
	GDestroyNotify   result_free,
	LatticeGameDone  done,
	gpointer         user_data
){
	g_autoptr(GTask) task = NULL;
	Job *job;

	if (done == NULL && key != NULL
	    && (g_hash_table_contains(self->cache, key) || g_hash_table_contains(self->computing, key)))
	{
		if (data != NULL && data_free != NULL)
			data_free(data);
		return;
	}
	job = g_new0(Job, 1);
	job->key = g_strdup(key);
	job->work = work;
	job->data = data;
	job->data_free = data_free;
	job->result_free = result_free;
	job->done = done;
	job->user_data = user_data;
	if (done == NULL && key != NULL)
		g_hash_table_add(self->computing, g_strdup(key));
	self->n_running++;

	task = g_task_new(self, NULL, job_finished, NULL);
	g_task_set_task_data(task, job, job_free);
	g_task_run_in_thread(task, job_thread);
}

gboolean
lattice_game_cache_lookup_internal(
	LatticeGame *self,
	const gchar *key,
	gpointer    *out_result,
	gboolean    *out_failed
){
	CacheEntry *entry;

	entry = g_hash_table_lookup(self->cache, key);
	if (entry == NULL)
		return FALSE;
	if (out_result != NULL)
		*out_result = entry->result;
	if (out_failed != NULL)
		*out_failed = entry->failed;
	return TRUE;
}

/* ── Accessors ───────────────────────────────────────────────────────── */

/**
 * lattice_game_get_event_id:
 * @self: a #LatticeGame
 *
 * Returns: the start event's id: the game's identity
 */
const gchar *
lattice_game_get_event_id(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), NULL);

	return self->event_id;
}

/**
 * lattice_game_get_kind:
 * @self: a #LatticeGame
 *
 * Returns: which game this is
 */
LatticeGameKind
lattice_game_get_kind(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), LATTICE_GAME_KIND_CHESS);

	return self->kind;
}

/**
 * lattice_game_get_status:
 * @self: a #LatticeGame
 *
 * Returns: where the game stands
 */
LatticeGameStatus
lattice_game_get_status(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), LATTICE_GAME_STATUS_CANCELLED);

	return self->status;
}

/**
 * lattice_game_get_n_players:
 * @self: a #LatticeGame
 *
 * Returns: the number of seats
 */
guint
lattice_game_get_n_players(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	return self->n_players;
}

/**
 * lattice_game_get_player:
 * @self: a #LatticeGame
 * @seat: a seat
 *
 * Returns: (nullable): the user id in @seat
 */
const gchar *
lattice_game_get_player(
	LatticeGame *self,
	guint        seat
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), NULL);

	return seat < self->n_players ? self->players[seat] : NULL;
}

/**
 * lattice_game_set_player_name:
 * @self: a #LatticeGame
 * @seat: a seat
 * @name: (nullable): how to call its player in status lines and results
 *   (a room member's display name); %NULL for the user id's localpart
 *
 * For sources (the sync bridge, the demo): the game knows only user
 * ids.  The name is cut to one line of at most 64 characters; this
 * client's own seat is always "you".
 */
void
lattice_game_set_player_name(
	LatticeGame *self,
	guint        seat,
	const gchar *name
){
	gchar *clean;
	gchar *nl;

	g_return_if_fail(LATTICE_IS_GAME(self));

	if (seat >= self->n_players)
		return;
	g_clear_pointer(&self->names[seat], g_free);
	if (name == NULL || *name == '\0')
		return;
	clean = g_utf8_make_valid(name, -1);
	nl = strpbrk(clean, "\r\n");
	if (nl != NULL)
		*nl = '\0';
	if (g_utf8_strlen(clean, -1) > 64)
		*g_utf8_offset_to_pointer(clean, 64) = '\0';
	self->names[seat] = clean;
}

/**
 * lattice_game_get_joined:
 * @self: a #LatticeGame
 * @seat: a seat
 *
 * Returns: whether the player in @seat has joined
 */
gboolean
lattice_game_get_joined(
	LatticeGame *self,
	guint        seat
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);

	return seat < self->n_players && self->joined[seat];
}

/**
 * lattice_game_get_own_seat:
 * @self: a #LatticeGame
 *
 * Returns: the seat this client plays in, or -1 for a spectator
 */
gint
lattice_game_get_own_seat(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), -1);

	return self->own_seat;
}

/**
 * lattice_game_get_turn:
 * @self: a #LatticeGame
 *
 * Returns: the seat whose move it is, or -1 when nobody in particular
 *   (waiting for joins, everybody betting, over)
 */
gint
lattice_game_get_turn(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), -1);

	if (self->status != LATTICE_GAME_STATUS_PLAYING)
		return -1;
	return self->engine->turn(self, self->state);
}

/**
 * lattice_game_is_own_turn:
 * @self: a #LatticeGame
 *
 * Returns: whether this client's player is to move
 */
gboolean
lattice_game_is_own_turn(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);

	return self->own_seat >= 0 && lattice_game_get_turn(self) == self->own_seat;
}

/**
 * lattice_game_get_busy:
 * @self: a #LatticeGame
 *
 * Returns: whether the game is waiting on the protocol rather than a
 *   person (shuffling, dealing, answers in flight)
 */
gboolean
lattice_game_get_busy(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);

	if (self->waiting || self->n_running > 0)
		return TRUE;
	if (self->status != LATTICE_GAME_STATUS_PLAYING || self->engine->busy == NULL)
		return FALSE;
	return self->engine->busy(self, self->state);
}

/**
 * lattice_game_is_computing:
 * @self: a #LatticeGame
 *
 * Returns: whether card work (a shuffle, an opening, an audit) is
 *   running on a worker thread for this game right now
 */
gboolean
lattice_game_is_computing(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);

	return self->n_running > 0;
}

/**
 * lattice_game_get_n_actions:
 * @self: a #LatticeGame
 *
 * Returns: how many actions have been accepted so far
 */
guint
lattice_game_get_n_actions(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	return self->accepted;
}

/**
 * lattice_game_dup_status_text:
 * @self: a #LatticeGame
 *
 * One line for the game's row: who is invited, whose move it is, or how
 * it ended.
 *
 * Returns: (transfer full): the line
 */
gchar *
lattice_game_dup_status_text(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), NULL);

	switch (self->status)
	{
	case LATTICE_GAME_STATUS_WAITING:
	{
		GString *out;
		guint i;
		gboolean first;

		out = g_string_new("Waiting for ");
		first = TRUE;
		for (i = 0; i < self->n_players; i++)
		{
			g_autofree gchar *who = NULL;

			if (self->joined[i])
				continue;
			who = lattice_game_seat_name_internal(self, i);
			g_string_append_printf(out, "%s%s", first ? "" : ", ", who);
			first = FALSE;
		}
		g_string_append(out, " to join");
		return g_string_free(out, FALSE);
	}
	case LATTICE_GAME_STATUS_FINISHED:
	case LATTICE_GAME_STATUS_CANCELLED:
		return g_strdup(self->result != NULL ? self->result : "Game over");
	case LATTICE_GAME_STATUS_PLAYING:
	default:
		return self->engine->status_text(self, self->state);
	}
}

/**
 * lattice_game_dup_result:
 * @self: a #LatticeGame
 *
 * Returns: (transfer full) (nullable): how the game ended, or %NULL
 *   while it runs
 */
gchar *
lattice_game_dup_result(
	LatticeGame *self
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), NULL);

	return g_strdup(self->result);
}

/* ── Core actions ────────────────────────────────────────────────────── */

/**
 * lattice_game_join:
 * @self: a #LatticeGame
 * @error: return location for a #GError, or %NULL
 *
 * Accepts the invitation.  Fails with %LATTICE_ERROR_DENIED for a
 * spectator and %LATTICE_ERROR_INVALID when there is nothing to join.
 *
 * Returns: %TRUE when the join was sent
 */
gboolean
lattice_game_join(
	LatticeGame *self,
	GError     **error
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	if (self->own_seat < 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "You are not invited to this game");
		return FALSE;
	}
	if (self->status != LATTICE_GAME_STATUS_WAITING || self->joined[self->own_seat])
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Nothing to join");
		return FALSE;
	}
	return lattice_game_emit_action_internal(self, "join", json_object_new(), "Joined the game.", error);
}

/**
 * lattice_game_decline:
 * @self: a #LatticeGame
 * @error: return location for a #GError, or %NULL
 *
 * Turns the invitation down, which cancels the game.  Only an invited
 * player who has not joined can decline.
 *
 * Returns: %TRUE when the refusal was sent
 */
gboolean
lattice_game_decline(
	LatticeGame *self,
	GError     **error
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	if (self->own_seat <= 0 || self->status != LATTICE_GAME_STATUS_WAITING)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Nothing to decline");
		return FALSE;
	}
	return lattice_game_emit_action_internal(self, "decline", json_object_new(), "Declined the game.", error);
}

/**
 * lattice_game_resign:
 * @self: a #LatticeGame
 * @error: return location for a #GError, or %NULL
 *
 * Gives up: in a two-player game the other side wins; at a card table
 * the player leaves and forfeits their chips.  Only a seated player in
 * a running game can resign.
 *
 * Returns: %TRUE when the resignation was sent
 */
gboolean
lattice_game_resign(
	LatticeGame *self,
	GError     **error
){
	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	if (self->own_seat < 0 || self->status != LATTICE_GAME_STATUS_PLAYING)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Nothing to resign");
		return FALSE;
	}
	return lattice_game_emit_action_internal(self, "resign", json_object_new(), "Resigned.", error);
}

/* ── The daemon and its clients ──────────────────────────────────────── */

JsonObject *
lattice_game_dup_secrets_internal(
	LatticeGame *self
){
	if (self->secrets == NULL || self->engine->secrets_dup == NULL)
		return NULL;
	return self->engine->secrets_dup(self->secrets);
}

/* Tells the observer of what was fed from @from on and of other secrets. */
static void
tell_observer(
	LatticeGame *self,
	guint        from
){
	g_autoptr(JsonObject) secrets = NULL;
	gboolean other = FALSE;

	if (self->observer == NULL)
		return;
	secrets = lattice_game_dup_secrets_internal(self);
	if (secrets != NULL)
	{
		gchar *text = lattice_game_json_print(secrets);

		other = g_strcmp0(text, self->secrets_told) != 0;
		if (self->secrets_told != NULL)
			matrix_secure_free_string(self->secrets_told);
		self->secrets_told = text;
	}
	if (other || from < self->fed->len)
		self->observer(self, from, other, self->observer_data);
}

void
lattice_game_set_observer_internal(
	LatticeGame         *self,
	LatticeGameObserver  observer,
	gpointer             user_data
){
	self->observer = observer;
	self->observer_data = user_data;
}

void
lattice_game_set_passive_internal(
	LatticeGame *self
){
	self->passive = TRUE;
}

JsonObject *
lattice_game_to_json_internal(
	LatticeGame *self,
	guint        from,
	gboolean     secrets
){
	JsonObject *object = json_object_new();
	JsonArray *names = json_array_new();
	JsonArray *log = json_array_new();
	JsonObject *own = secrets ? lattice_game_dup_secrets_internal(self) : NULL;
	guint i;

	json_object_set_string_member(object, "event_id", self->event_id);
	json_object_set_string_member(object, "sender", self->players[0]);
	json_object_set_string_member(object, "start", self->start);
	for (i = 0; i < self->n_players; i++)
		json_array_add_string_element(names, self->names[i] != NULL ? self->names[i] : "");
	json_object_set_array_member(object, "names", names);
	for (i = from; i < self->fed->len; i++)
	{
		LogEntry *entry = self->fed->pdata[i];
		JsonObject *o = json_object_new();

		json_object_set_string_member(o, "event_id", entry->event_id);
		json_object_set_string_member(o, "sender", entry->sender);
		json_object_set_int_member(o, "ts", entry->ts);
		json_object_set_object_member(o, "content", json_object_ref(entry->content));
		json_array_add_object_element(log, o);
	}
	json_object_set_array_member(object, "log", log);
	if (own != NULL)
		json_object_set_object_member(object, "secrets", own);
	return object;
}

static void
take_secrets(
	LatticeGame *self,
	JsonObject  *object
){
	gpointer secrets;

	if (object == NULL || self->engine->secrets_read == NULL)
		return;
	secrets = self->engine->secrets_read(object);
	if (secrets != NULL)
		lattice_game_set_secrets_internal(self, secrets, self->engine->secrets_free);
}

static JsonObject *
object_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	return node != NULL && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

void
lattice_game_apply_json_internal(
	LatticeGame *self,
	JsonObject  *object
){
	JsonNode *node = json_object_get_member(object, "log");
	JsonArray *log = node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
	JsonArray *names;
	guint i;

	node = json_object_get_member(object, "names");
	names = node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
	for (i = 0; names != NULL && i < json_array_get_length(names); i++)
	{
		JsonNode *name = json_array_get_element(names, i);

		if (JSON_NODE_HOLDS_VALUE(name) && json_node_get_value_type(name) == G_TYPE_STRING)
			lattice_game_set_player_name(self, i, json_node_get_string(name));
	}
	/* before the actions: those may need them */
	take_secrets(self, object_member(object, "secrets"));
	for (i = 0; log != NULL && i < json_array_get_length(log); i++)
	{
		JsonNode *element = json_array_get_element(log, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(element) ? json_node_get_object(element) : NULL;
		JsonObject *content = o != NULL ? object_member(o, "content") : NULL;
		g_autofree gchar *text = content != NULL ? lattice_game_json_print(content) : NULL;
		JsonNode *ts = o != NULL ? json_object_get_member(o, "ts") : NULL;

		if (text != NULL)
			lattice_game_feed(self, lattice_game_json_string(o, "event_id", LATTICE_GAME_MAX_STRING),
			                  lattice_game_json_string(o, "sender", LATTICE_GAME_MAX_STRING), text,
			                  ts != NULL && JSON_NODE_HOLDS_VALUE(ts) ? json_node_get_int(ts) : 0, NULL);
	}
	if (log == NULL || json_array_get_length(log) == 0)
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

LatticeGame *
lattice_game_new_from_json_internal(
	JsonObject  *object,
	const gchar *own_user_id
){
	JsonNode *start = json_object_get_member(object, "start");
	LatticeGame *self;

	if (start == NULL || !JSON_NODE_HOLDS_VALUE(start))
		return NULL;
	self = lattice_game_new_from_start(lattice_game_json_string(object, "event_id", LATTICE_GAME_MAX_STRING),
	                                   lattice_game_json_string(object, "sender", LATTICE_GAME_MAX_STRING),
	                                   json_node_get_string(start), own_user_id, NULL);
	if (self == NULL)
		return NULL;
	self->passive = TRUE;
	lattice_game_apply_json_internal(self, object);
	return self;
}

gboolean
lattice_game_send_for_internal(
	LatticeGame  *self,
	const gchar  *json,
	JsonObject   *secrets,
	GError      **error
){
	g_autoptr(JsonObject) content = lattice_game_json_parse(json);
	JsonObject *relates = content != NULL ? object_member(content, "m.relates_to") : NULL;

	if (self->own_seat < 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "You are not playing in this game");
		return FALSE;
	}
	if (relates == NULL || g_strcmp0(lattice_game_json_string(relates, "event_id", LATTICE_GAME_MAX_STRING),
	                                 self->event_id) != 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not an action of this game");
		return FALSE;
	}
	/* a fleet is placed by the user; the keys of a deal are made here */
	if (self->kind == LATTICE_GAME_KIND_BATTLESHIP)
		take_secrets(self, secrets);
	if (self->session != NULL)
	{
		g_autofree gchar *named = NULL;

		/* the client is this session's */
		json_object_set_string_member(content, "session", self->session);
		named = lattice_game_json_print(content);
		g_signal_emit(self, signals[SIGNAL_SEND], 0, named);
	}
	else
		g_signal_emit(self, signals[SIGNAL_SEND], 0, json);
	tell_observer(self, self->fed->len);
	return TRUE;
}
