/* lattice-game-private.h - the engine interface behind LatticeGame
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Internal to liblattice.  LatticeGame (lattice-game.c) keeps the
 * action log of one game and replays it through an engine: chess
 * (lattice-game-chess.c), Battleship (lattice-game-battleship.c) and the
 * card games (lattice-game-cards.c over the deck protocol in
 * lattice-game-deck.c).  An engine is a table of functions over its own
 * state; the state is rebuilt from the log whenever the log changes
 * anywhere but its end, so an engine never keeps anything in it that is
 * not derived from the log.  What a client must not lose on a replay (a
 * Battleship board, the SRA keys of a deal) lives in the game's
 * "secrets", and what is expensive to derive (an opened card) in its
 * compute cache.
 */

#ifndef LATTICE_GAME_PRIVATE_H
#define LATTICE_GAME_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-game-private.h is internal to liblattice."
#endif

#include "lattice.h"

#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* Longest strings taken from an action (user ids, names, elements). */
#define LATTICE_GAME_MAX_STRING (512)

/*
 * LatticeGameApply:
 * @LATTICE_GAME_APPLY_ACCEPT: the action changed the state
 * @LATTICE_GAME_APPLY_REJECT: the action is not valid here; ignored
 * @LATTICE_GAME_APPLY_WAIT: the action needs a value still being
 *   computed (an opened card); the replay pauses on it and resumes when
 *   the computation ends.  The engine must not have changed its state.
 */
typedef enum
{
	LATTICE_GAME_APPLY_ACCEPT,
	LATTICE_GAME_APPLY_REJECT,
	LATTICE_GAME_APPLY_WAIT
} LatticeGameApply;

typedef struct
{
	gpointer          (*state_new)   (LatticeGame *game);
	void              (*state_free)  (gpointer state);
	/* every player joined: the game starts */
	void              (*begin)       (LatticeGame *game, gpointer state);
	/* one action of @seat (core actions are handled before this) */
	LatticeGameApply  (*apply)       (LatticeGame *game, gpointer state, guint seat,
	                                  const gchar *action, JsonObject *content);
	/* after a replay settles: send what this client owes (an answer, a
	 * key, a shuffle); runs from an idle, may start computations */
	void              (*duties)      (LatticeGame *game, gpointer state);
	gint              (*turn)        (LatticeGame *game, gpointer state);
	gchar *           (*status_text) (LatticeGame *game, gpointer state);
	gboolean          (*busy)        (LatticeGame *game, gpointer state);
	/* automatic steps that follow from the state alone (a bust, the
	 * dealer's draws); run before each action and after the last one.
	 * Deterministic: it may only use values every client derives the
	 * same way (opened cards).  Optional. */
	void              (*settle)      (LatticeGame *game, gpointer state);
	/* this client's secrets as JSON and back, so that the lattice daemon
	 * and its clients play with the same ones.  Optional. */
	JsonObject *      (*secrets_dup) (gpointer secrets);
	gpointer          (*secrets_read)(JsonObject *object);
	void              (*secrets_free)(gpointer secrets);
} LatticeGameEngine;

G_GNUC_INTERNAL const LatticeGameEngine *lattice_game_chess_engine(void);
G_GNUC_INTERNAL const LatticeGameEngine *lattice_game_battleship_engine(void);
G_GNUC_INTERNAL const LatticeGameEngine *lattice_game_blackjack_engine(void);
G_GNUC_INTERNAL const LatticeGameEngine *lattice_game_poker_engine(void);

/* the engine state, for the public per-game accessors (NULL when @kind
 * is not the game's kind) */
G_GNUC_INTERNAL gpointer
lattice_game_get_state_internal(
	LatticeGame     *self,
	LatticeGameKind  kind
);

/* secrets: survive replays, freed with the game */
G_GNUC_INTERNAL gpointer
lattice_game_get_secrets_internal(
	LatticeGame *self
);

G_GNUC_INTERNAL void
lattice_game_set_secrets_internal(
	LatticeGame    *self,
	gpointer        secrets,
	GDestroyNotify  free_func
);

/* ends the game (during a replay; deterministic) */
G_GNUC_INTERNAL void
lattice_game_finish_internal(
	LatticeGame       *self,
	LatticeGameStatus  status,
	const gchar       *result
);

/* @seat for a sentence: "you" for this client's player, else the name a
 * source set (lattice_game_set_player_name()) or the user id's localpart */
G_GNUC_INTERNAL gchar *
lattice_game_seat_name_internal(
	LatticeGame *self,
	guint        seat
);

/* "you win" or "Alice wins" */
G_GNUC_INTERNAL gchar *
lattice_game_wins_internal(
	LatticeGame *self,
	guint        seat
);

/* @text with its first letter upper-cased (a sentence that starts with
 * a name); takes @text */
G_GNUC_INTERNAL gchar *
lattice_game_sentence_internal(
	gchar *text
);

/*
 * lattice_game_emit_action_internal:
 *
 * Sends an action of this client: adds "action", the reference to the
 * start event and @body as the fallback text, then emits ::send.
 * @content is taken.  Refused (FALSE) when this client has no seat.
 */
G_GNUC_INTERNAL gboolean
lattice_game_emit_action_internal(
	LatticeGame *self,
	const gchar *action,
	JsonObject  *content,
	const gchar *body,
	GError     **error
);

/*
 * lattice_game_claim_duty_internal:
 *
 * TRUE the first time @name is claimed since the last accepted action,
 * so a duty is sent once per state and sent again only when the state
 * moved on (its earlier send was overtaken and will be rejected).
 */
G_GNUC_INTERNAL gboolean
lattice_game_claim_duty_internal(
	LatticeGame *self,
	const gchar *name
);

/* ── one player, several sessions ────────────────────────────────────── */

/* The most a session's name in an action may be. */
#define LATTICE_GAME_MAX_SESSION (64)

/*
 * lattice_game_dup_session_internal:
 *
 * The name actions carry ("session") for the session @device_id of
 * @user_id: a digest, the same for every game and every run.  NULL without
 * a device.
 */
gchar *
lattice_game_dup_session_internal(
	const gchar *user_id,
	const gchar *device_id
);

/*
 * lattice_game_set_session_internal:
 *
 * The session this game runs in (lattice_game_dup_session_internal()).
 * What it sends says so, and it does the deck's duties only where the
 * player plays: another session of the user has the game too, but not the
 * keys.  Never set: this is the player's only one.
 */
void
lattice_game_set_session_internal(
	LatticeGame *self,
	const gchar *session
);

/* How long another session is waited for before this one shuffles in its
 * place (LATTICE_GAME_TAKEOVER_MS unless set). */
void
lattice_game_set_takeover_internal(
	LatticeGame *self,
	guint        ms
);

/* Whether what @session did, was done here (or nobody can tell). */
G_GNUC_INTERNAL gboolean
lattice_game_is_session_internal(
	LatticeGame *self,
	const gchar *session
);

/*
 * lattice_game_plays_here_internal:
 *
 * Whether this session does what its player owes next: the player's last
 * own act (a join, a bet, a fold) came from here, or that session has done
 * nothing for a while; the duties are looked at again then.
 */
G_GNUC_INTERNAL gboolean
lattice_game_plays_here_internal(
	LatticeGame *self
);

/* ── the daemon and its clients ──────────────────────────────────────── */

/* The game was fed, or changed: @from is the place in the order of
 * feeding of what is new, @secrets whether they are other ones now. */
typedef void (*LatticeGameObserver) (LatticeGame *game, guint from, gboolean secrets, gpointer user_data);

G_GNUC_INTERNAL void
lattice_game_set_observer_internal(
	LatticeGame         *self,
	LatticeGameObserver  observer,
	gpointer             user_data
);

/* Somebody else (the daemon) answers for this game's player: no duties. */
G_GNUC_INTERNAL void
lattice_game_set_passive_internal(
	LatticeGame *self
);

/* The start, what was fed since @from and, with @secrets, those. */
G_GNUC_INTERNAL JsonObject *
lattice_game_to_json_internal(
	LatticeGame *self,
	guint        from,
	gboolean     secrets
);

G_GNUC_INTERNAL LatticeGame *
lattice_game_new_from_json_internal(
	JsonObject  *object,
	const gchar *own_user_id
);

G_GNUC_INTERNAL void
lattice_game_apply_json_internal(
	LatticeGame *self,
	JsonObject  *object
);

/* Sends @json, an action a client of the daemon made, as this game's
 * player.  @secrets: what the client made for it, or NULL. */
G_GNUC_INTERNAL gboolean
lattice_game_send_for_internal(
	LatticeGame  *self,
	const gchar  *json,
	JsonObject   *secrets,
	GError      **error
);

G_GNUC_INTERNAL JsonObject *
lattice_game_dup_secrets_internal(
	LatticeGame *self
);

/* ── Computations off the main loop ──────────────────────────────────── */

typedef gpointer (*LatticeGameWork) (gpointer data, GError **error);
typedef void     (*LatticeGameDone) (LatticeGame *game, gpointer result, const GError *error, gpointer user_data);

/*
 * lattice_game_compute_internal:
 *
 * Runs @work(@data) on a worker thread.  With @key set and @done NULL
 * the result goes into the compute cache under @key (freed with
 * @result_free) and the replay resumes; a key already cached or running
 * is not started twice.  With @done set it is called on the main loop
 * instead, and the result is freed after it.  @data is freed with
 * @data_free once the work ends; it must not point at main-loop objects.
 */
G_GNUC_INTERNAL void
lattice_game_compute_internal(
	LatticeGame     *self,
	const gchar     *key,
	LatticeGameWork  work,
	gpointer         data,
	GDestroyNotify   data_free,
	GDestroyNotify   result_free,
	LatticeGameDone  done,
	gpointer         user_data
);

/* the cached result of @key: TRUE when computed (@out_result may be NULL
 * for a failed computation, with @out_failed set) */
G_GNUC_INTERNAL gboolean
lattice_game_cache_lookup_internal(
	LatticeGame *self,
	const gchar *key,
	gpointer    *out_result,
	gboolean    *out_failed
);

/* ── JSON helpers for untrusted content ──────────────────────────────── */

G_GNUC_INTERNAL const gchar *
lattice_game_json_string(
	JsonObject  *content,
	const gchar *member,
	gsize        max_len
);

G_GNUC_INTERNAL gboolean
lattice_game_json_uint(
	JsonObject  *content,
	const gchar *member,
	guint        max,
	guint       *out_value
);

/* parses untrusted JSON text into an object, size-capped; NULL if not one */
G_GNUC_INTERNAL JsonObject *
lattice_game_json_parse(
	const gchar *text
);

/* the JSON text of @object (transfer full) */
G_GNUC_INTERNAL gchar *
lattice_game_json_print(
	JsonObject *object
);

G_GNUC_INTERNAL JsonArray *
lattice_game_json_array(
	JsonObject  *content,
	const gchar *member,
	guint        max_len
);

G_END_DECLS

#endif /* LATTICE_GAME_PRIVATE_H */
