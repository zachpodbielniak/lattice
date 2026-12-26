/* lattice-bridge-games.c - one room's games, from matrix-glib
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every org.lattice.game.start the room's timeline shows becomes a
 * LatticeGame (lattice-game.c), registered on the room's
 * LatticeTimelineModel so the start row carries it.  Every
 * org.lattice.game.action is routed to its game through its m.reference
 * relation, which matrix-glib keeps in the clear on encrypted events;
 * the action's content is the decrypted one.  Actions seen before their
 * start (back-pagination brings newest first) wait in a small, capped
 * queue.  Once a start is seen, its whole history is fetched with
 * /relations (paged, capped), so a game whose start scrolled in from far
 * back is complete; LatticeGame orders actions by their own timestamps,
 * so arrival order does not matter.
 *
 * Sending: a game's ::send (a move, or a duty such as answering a
 * shot) and the chat controller's ::game (a new game) leave through
 * matrix_room_send_event(), encrypted in an encrypted room like any
 * message.  Failures are reported on the account, one plain line.
 *
 * Nothing here blocks: card work runs on the games' worker threads,
 * history comes asynchronously and is cancelled with the room.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "bridge/lattice-bridge-games-private.h"
#include "bridge/lattice-event-convert-private.h"
#include "game/lattice-game-private.h"

#include <string.h>

/* bounds on what strangers can make us keep */
#define MAX_GAMES          (256)
#define MAX_ORPHAN_STARTS  (64)
#define MAX_ORPHANS        (2000)
#define HISTORY_PAGE       (100)
#define HISTORY_MAX_PAGES  (100)

struct _LatticeBridgeGames
{
	LatticeAccount       *account;    /* not a reference: the account owns the bridge */
	MatrixRoom           *room;       /* ref */
	gchar                *own;
	gchar                *session;    /* this session's name in a game */
	LatticeTimelineModel *main;       /* the room's model, or NULL (not a reference) */
	GHashTable           *games;      /* start event id -> LatticeGame */
	GHashTable           *orphans;    /* start event id -> GPtrArray of MatrixEvent */
	GHashTable           *unreadable; /* start event ids that are not games we play */
	GCancellable         *cancellable;
};

/* Reports a failed send on the account, one clean line. */
static void
report(
	LatticeBridgeGames *self,
	const gchar        *what,
	const GError       *error
){
	g_autofree gchar *line = lattice_convert_clean_line(error != NULL ? error->message : "failed", 160);
	g_autofree gchar *text = g_strdup_printf("%s: %s", what, line);

	if (self->account != NULL)
		lattice_account_report_internal(self->account, text);
}

LatticeBridgeGames *
lattice_bridge_games_new(
	LatticeAccount *account,
	MatrixRoom     *room,
	const gchar    *own_user_id
){
	LatticeBridgeGames *self;
	MatrixClient *client;

	self = g_new0(LatticeBridgeGames, 1);
	self->account = account;
	self->room = g_object_ref(room);
	self->own = g_strdup(own_user_id);
	client = lattice_account_get_client_internal(account);
	self->session = lattice_game_dup_session_internal(own_user_id,
	                                                  client != NULL ? matrix_client_get_device_id(client) : NULL);
	self->games = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->orphans = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->unreadable = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->cancellable = g_cancellable_new();
	return self;
}

void
lattice_bridge_games_free(
	LatticeBridgeGames *self
){
	GHashTableIter it;
	gpointer value;

	if (self == NULL)
		return;
	g_cancellable_cancel(self->cancellable);
	g_object_unref(self->cancellable);
	/* games may outlive us in a frontend's hands: they must not send
	 * through a bridge that is gone */
	g_hash_table_iter_init(&it, self->games);
	while (g_hash_table_iter_next(&it, NULL, &value))
		g_signal_handlers_disconnect_by_data(value, self);
	g_hash_table_unref(self->games);
	g_hash_table_unref(self->orphans);
	g_hash_table_unref(self->unreadable);
	g_object_unref(self->room);
	g_free(self->own);
	g_free(self->session);
	g_free(self);
}

void
lattice_bridge_games_attach_main(
	LatticeBridgeGames   *self,
	LatticeTimelineModel *timeline
){
	GHashTableIter it;
	gpointer value;

	self->main = timeline;
	g_hash_table_iter_init(&it, self->games);
	while (g_hash_table_iter_next(&it, NULL, &value))
		lattice_timeline_model_set_game(timeline, value);
}

/* ── Feeding ─────────────────────────────────────────────────────────── */

/* The game @event (an action) refers to, from its clear relation. */
static const gchar *
action_target(
	MatrixEvent *event,
	MatrixEvent *effective
){
	MatrixRelation *rel;

	rel = matrix_event_get_relation(event);
	if (rel == NULL)
		rel = matrix_event_get_relation(effective);
	if (rel == NULL || matrix_relation_get_relation_type(rel) != MATRIX_RELATION_TYPE_REFERENCE)
		return NULL;
	return matrix_relation_get_event_id(rel);
}

static void
feed_action(
	LatticeGame *game,
	MatrixEvent *event,
	MatrixEvent *effective
){
	JsonObject *content;
	g_autofree gchar *text = NULL;

	content = matrix_event_get_content(effective);
	text = content != NULL ? lattice_game_json_print(content) : g_strdup("{}");
	lattice_game_feed(game, matrix_event_get_event_id(event), matrix_event_get_sender(event), text,
	                  matrix_event_get_origin_server_ts(event), NULL);
}

/* A history event finished decrypting: give it to its game. */
static void
on_history_decrypted(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	MatrixEvent *event;
	MatrixEvent *effective;

	event = MATRIX_EVENT(object);
	effective = lattice_convert_effective_event(event);
	if (MATRIX_IS_ENCRYPTED_EVENT(effective)
	    || g_strcmp0(matrix_event_get_event_type(effective), LATTICE_GAME_EVENT_ACTION) != 0)
		return;
	feed_action(LATTICE_GAME(user_data), event, effective);
}

typedef struct
{
	LatticeBridgeGames *self;
	gchar              *start_id;
	guint               page;
} HistoryJob;

static void load_history(LatticeBridgeGames *self, const gchar *start_id, const gchar *from, guint page);

static void
on_history(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	HistoryJob *job;
	g_autoptr(GListModel) events = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *next = NULL;
	LatticeGame *game;
	guint i;

	job = user_data;
	events = matrix_room_get_relations_finish(MATRIX_ROOM(source), result, &next, &error);
	if (events == NULL)
	{
		/* history is a bonus: the live timeline already feeds the game */
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_debug("game history: %s", error->message);
		goto out;
	}
	game = g_hash_table_lookup(job->self->games, job->start_id);
	if (game == NULL)
		goto out;
	for (i = 0; i < g_list_model_get_n_items(events); i++)
	{
		g_autoptr(MatrixEvent) event = g_list_model_get_item(events, i);
		MatrixEvent *effective;

		if (matrix_event_get_event_id(event) == NULL || matrix_event_is_redacted(event))
			continue;
		effective = lattice_convert_effective_event(event);
		if (MATRIX_IS_ENCRYPTED_EVENT(effective))
		{
			/* fed once matrix-glib has decrypted it */
			g_signal_connect_object(event, "notify::decrypted", G_CALLBACK(on_history_decrypted), game, 0);
			continue;
		}
		if (g_strcmp0(matrix_event_get_event_type(effective), LATTICE_GAME_EVENT_ACTION) == 0)
			feed_action(game, event, effective);
	}
	if (next != NULL && job->page + 1 < HISTORY_MAX_PAGES)
		load_history(job->self, job->start_id, next, job->page + 1);

out:
	g_free(job->start_id);
	g_free(job);
}

static void
load_history(
	LatticeBridgeGames *self,
	const gchar        *start_id,
	const gchar        *from,
	guint               page
){
	HistoryJob *job;

	job = g_new0(HistoryJob, 1);
	job->self = self;
	job->start_id = g_strdup(start_id);
	job->page = page;
	/* no event type filter: in an encrypted room the outer type is
	 * m.room.encrypted; the game checks every content itself */
	matrix_room_get_relations_async(self->room, start_id, "m.reference", NULL, from, HISTORY_PAGE, FALSE,
	                                self->cancellable, on_history, job);
}

static void
on_game_send(
	LatticeGame *game,
	const gchar *json,
	gpointer     user_data
){
	LatticeBridgeGames *self;
	g_autoptr(JsonObject) content = NULL;
	g_autoptr(MatrixEvent) echo = NULL;
	g_autoptr(GError) error = NULL;

	self = user_data;
	content = lattice_game_json_parse(json);
	if (content == NULL)
		return;
	echo = matrix_room_send_event(self->room, LATTICE_GAME_EVENT_ACTION, content, &error);
	if (echo == NULL)
		report(self, "Game move not sent", error);
}

/* The LatticeGame for a start event, made once and registered on the model. */
static void
ensure_game(
	LatticeBridgeGames *self,
	MatrixEvent        *event,
	MatrixEvent        *effective
){
	g_autoptr(LatticeGame) game = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	GPtrArray *waiting;
	JsonObject *content;
	const gchar *event_id;
	guint i;

	event_id = matrix_event_get_event_id(event);
	if (g_hash_table_contains(self->games, event_id) || g_hash_table_contains(self->unreadable, event_id))
		return;
	if (g_hash_table_size(self->games) >= MAX_GAMES)
		return;
	content = matrix_event_get_content(effective);
	text = content != NULL ? lattice_game_json_print(content) : NULL;
	game = lattice_game_new_from_start(event_id, matrix_event_get_sender(event), text, self->own, &error);
	if (game == NULL)
	{
		/* the row says it cannot be played; never log content */
		g_hash_table_add(self->unreadable, g_strdup(event_id));
		g_hash_table_remove(self->orphans, event_id);
		return;
	}
	lattice_game_set_session_internal(game, self->session);
	/* the room's names for the players (cleaned, one line), for the
	 * game's status lines and results */
	for (i = 0; i < lattice_game_get_n_players(game); i++)
	{
		g_autofree gchar *name = lattice_convert_sender_name(self->room, lattice_game_get_player(game, i));

		lattice_game_set_player_name(game, i, name);
	}
	g_signal_connect(game, "send", G_CALLBACK(on_game_send), self);
	g_hash_table_insert(self->games, g_strdup(event_id), g_object_ref(game));

	/* actions that arrived first */
	waiting = g_hash_table_lookup(self->orphans, event_id);
	for (i = 0; waiting != NULL && i < waiting->len; i++)
	{
		MatrixEvent *action = g_ptr_array_index(waiting, i);

		feed_action(game, action, lattice_convert_effective_event(action));
	}
	g_hash_table_remove(self->orphans, event_id);

	if (self->main != NULL)
		lattice_timeline_model_set_game(self->main, game);
	load_history(self, event_id, NULL, 0);
}

void
lattice_bridge_games_feed(
	LatticeBridgeGames *self,
	MatrixEvent        *event
){
	MatrixEvent *effective;
	const gchar *type;
	const gchar *target;
	LatticeGame *game;
	GPtrArray *waiting;

	if (matrix_event_get_event_id(event) == NULL || matrix_event_is_local_echo(event)
	    || matrix_event_is_redacted(event) || matrix_event_is_state(event))
		return;
	effective = lattice_convert_effective_event(event);
	if (MATRIX_IS_ENCRYPTED_EVENT(effective))
		return;   /* fed again once decrypted */
	type = matrix_event_get_event_type(effective);

	if (g_strcmp0(type, LATTICE_GAME_EVENT_START) == 0)
	{
		ensure_game(self, event, effective);
		return;
	}
	if (g_strcmp0(type, LATTICE_GAME_EVENT_ACTION) != 0)
		return;
	target = action_target(event, effective);
	if (target == NULL || g_hash_table_contains(self->unreadable, target))
		return;
	game = g_hash_table_lookup(self->games, target);
	if (game != NULL)
	{
		feed_action(game, event, effective);
		return;
	}

	/* its start is older than anything loaded yet: hold it, capped */
	waiting = g_hash_table_lookup(self->orphans, target);
	if (waiting == NULL)
	{
		if (g_hash_table_size(self->orphans) >= MAX_ORPHAN_STARTS)
			return;
		waiting = g_ptr_array_new_with_free_func(g_object_unref);
		g_hash_table_insert(self->orphans, g_strdup(target), waiting);
	}
	if (waiting->len < MAX_ORPHANS)
		g_ptr_array_add(waiting, g_object_ref(event));
}

/* ── Starting a game ─────────────────────────────────────────────────── */

void
lattice_bridge_games_start(
	LatticeBridgeGames  *self,
	LatticeGameKind      kind,
	const gchar * const *players
){
	g_autoptr(JsonObject) content = NULL;
	g_autoptr(MatrixEvent) echo = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	text = lattice_game_build_start(kind, players, &error);
	content = lattice_game_json_parse(text);
	if (content != NULL && self->session != NULL)
		json_object_set_string_member(content, "session", self->session);
	if (content != NULL)
		echo = matrix_room_send_event(self->room, LATTICE_GAME_EVENT_START, content, &error);
	if (echo == NULL)
		report(self, "Game not started", error);
}
