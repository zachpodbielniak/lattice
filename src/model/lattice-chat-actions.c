/* lattice-chat-actions.c - polls and locations from the composer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The LatticeChatController calls that are not text: starting, voting in
 * and ending polls (MSC3381), sharing a location (MSC3488) and live
 * location (MSC3489), starting a game (lattice-game.h), and the /poll,
 * /location and /game commands that reach them from both composers.  Everything is validated here, in the
 * library; what passes leaves through the controller's ::poll and
 * ::location signals, which the sync bridge turns into matrix-glib sends
 * and the demo account answers itself.  With no handler (signed out) an
 * action fails with %LATTICE_ERROR_NOT_SUPPORTED.
 *
 *   /poll [--undisclosed] [--multi N] Question? | Answer | Answer ...
 *   /vote N                              vote for answer N of the newest poll
 *                                        (in a multiple-choice poll: toggle it)
 *   /endpoll                             end the newest poll we may end
 *   /location LAT,LON [description]      a pin
 *   /location live MINUTES [description] start sharing (1..1440 min)
 *   /location update LAT,LON             a position of the running share
 *   /location stop                       stop sharing
 *   /game KIND [@user ...]               chess, battleship, blackjack, poker;
 *                                        no one named in a DM: the other person
 */

#include "lattice.h"
#include "model/lattice-chat-actions-private.h"

#include <stdlib.h>
#include <string.h>

/* Shortest live share, in milliseconds. */
#define LIVE_MIN_MS (60 * 1000)

/*
 * emit_poll:
 *
 * Emits ::poll; FALSE with NOT_SUPPORTED when nobody took it.  A new poll is
 * text of the user's and passes the unverified-session gate first; a vote
 * and the end of a poll go like a reaction, without asking.
 */
static gboolean
emit_poll(
	LatticeChatController  *self,
	LatticePollAction       action,
	LatticePoll            *poll,
	const gchar * const    *answer_ids,
	GError                **error
){
	gboolean handled;

	if (action == LATTICE_POLL_ACTION_START && !lattice_chat_controller_check_trust_internal(self, error))
		return FALSE;
	handled = FALSE;
	g_signal_emit_by_name(self, "poll", action, poll, answer_ids, &handled);
	if (!handled)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "Polls need a signed-in account");
		return FALSE;
	}
	return TRUE;
}

/*
 * emit_location:
 *
 * Emits ::location; FALSE with NOT_SUPPORTED when nobody took it.  Every
 * position, and the start of a live share, passes the unverified-session
 * gate first; ending a share is never held up.
 */
static gboolean
emit_location(
	LatticeChatController  *self,
	LatticeLocationAction   action,
	LatticeLocation        *location,
	const gchar            *description,
	gint64                  duration_ms,
	GError                **error
){
	gboolean handled;

	if (action != LATTICE_LOCATION_ACTION_STOP_LIVE && !lattice_chat_controller_check_trust_internal(self, error))
		return FALSE;
	handled = FALSE;
	g_signal_emit_by_name(self, "location", action, location, description, duration_ms, &handled);
	if (!handled)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "Sharing a location needs a signed-in account");
		return FALSE;
	}
	return TRUE;
}

/* The poll whose start is @event_id in this controller's room. */
static LatticePoll *
lookup_poll(
	LatticeChatController  *self,
	const gchar            *event_id,
	GError                **error
){
	LatticePoll *poll;

	poll = lattice_timeline_model_lookup_poll(lattice_chat_controller_get_timeline(self), event_id);
	if (poll == NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "That poll is not loaded");
	return poll;
}

/* ── polls ───────────────────────────────────────────────────────────── */

/**
 * lattice_chat_controller_send_poll:
 * @self: a #LatticeChatController
 * @question: the question
 * @answers: (array zero-terminated=1): 2..20 different answers
 * @kind: whether results show while the poll runs
 * @max_selections: how many answers one vote may name
 * @error: return location for a #GError
 *
 * Starts a poll in the room (lattice_poll_check_new() decides whether it
 * is valid; texts are trimmed).
 *
 * Returns: %TRUE when it went to the account, else %FALSE with
 *   %LATTICE_ERROR_INVALID, %LATTICE_ERROR_NOT_SUPPORTED, or
 *   %LATTICE_ERROR_NEEDS_CONFIRMATION while the room holds unverified
 *   sessions the user has not accepted
 *   (lattice_chat_controller_accept_unverified())
 */
gboolean
lattice_chat_controller_send_poll(
	LatticeChatController  *self,
	const gchar            *question,
	const gchar * const    *answers,
	LatticePollKind         kind,
	guint                   max_selections,
	GError                **error
){
	g_autoptr(LatticePoll) draft = NULL;
	g_autofree gchar *q = NULL;
	guint i;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	if (!lattice_poll_check_new(question, answers, max_selections, error))
		return FALSE;
	q = g_strstrip(g_strdup(question));
	draft = lattice_poll_new(NULL, NULL, q, kind, max_selections);
	for (i = 0; answers[i] != NULL; i++)
	{
		g_autofree gchar *id = g_strdup_printf("%u", i + 1);
		g_autofree gchar *text = g_strstrip(g_strdup(answers[i]));

		lattice_poll_add_answer(draft, id, text);
	}
	return emit_poll(self, LATTICE_POLL_ACTION_START, draft, NULL, error);
}

/**
 * lattice_chat_controller_vote_poll:
 * @self: a #LatticeChatController
 * @poll_event_id: the poll's start event
 * @answer_id: the answer the user clicked
 * @error: return location for a #GError
 *
 * Votes the way a click on @answer_id means
 * (lattice_poll_toggle_selection(): a single-choice poll replaces the
 * vote, a multiple-choice poll toggles the answer).
 *
 * Returns: %TRUE when the vote went to the account; %FALSE with
 *   %LATTICE_ERROR_NOT_FOUND (no such poll), %LATTICE_ERROR_DENIED (it
 *   ended), %LATTICE_ERROR_INVALID or %LATTICE_ERROR_NOT_SUPPORTED
 */
gboolean
lattice_chat_controller_vote_poll(
	LatticeChatController  *self,
	const gchar            *poll_event_id,
	const gchar            *answer_id,
	GError                **error
){
	LatticePoll *poll;
	g_auto(GStrv) selection = NULL;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	poll = lookup_poll(self, poll_event_id, error);
	if (poll == NULL)
		return FALSE;
	selection = lattice_poll_toggle_selection(poll, answer_id, error);
	if (selection == NULL)
		return FALSE;
	return emit_poll(self, LATTICE_POLL_ACTION_VOTE, poll, (const gchar * const *)selection, error);
}

/**
 * lattice_chat_controller_end_poll:
 * @self: a #LatticeChatController
 * @poll_event_id: the poll's start event
 * @error: return location for a #GError
 *
 * Ends the poll.  Only its creator, or someone allowed to remove other
 * people's messages, may (lattice_poll_get_can_end()).
 *
 * Returns: %TRUE when it went to the account; %FALSE with
 *   %LATTICE_ERROR_NOT_FOUND, %LATTICE_ERROR_DENIED or
 *   %LATTICE_ERROR_NOT_SUPPORTED
 */
gboolean
lattice_chat_controller_end_poll(
	LatticeChatController  *self,
	const gchar            *poll_event_id,
	GError                **error
){
	LatticePoll *poll;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	poll = lookup_poll(self, poll_event_id, error);
	if (poll == NULL)
		return FALSE;
	if (!lattice_poll_get_can_end(poll))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    lattice_poll_get_ended(poll) ? "This poll has already ended"
		                                                 : "Only the poll's creator or a moderator can end it");
		return FALSE;
	}
	return emit_poll(self, LATTICE_POLL_ACTION_END, poll, NULL, error);
}

/* Splits "/poll" arguments: options, then "question | answer | ...". */
gboolean
lattice_chat_controller_run_poll_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
){
	LatticePollKind kind;
	guint max;
	const gchar *p;
	g_auto(GStrv) parts = NULL;
	g_autoptr(GPtrArray) answers = NULL;
	guint i;

	kind = LATTICE_POLL_KIND_DISCLOSED;
	max = 1;
	p = args;
	for (;;)
	{
		while (*p == ' ')
			p++;
		if (g_str_has_prefix(p, "--undisclosed"))
		{
			kind = LATTICE_POLL_KIND_UNDISCLOSED;
			p += strlen("--undisclosed");
		}
		else if (g_str_has_prefix(p, "--multi"))
		{
			gchar *end;
			guint64 n;

			p += strlen("--multi");
			while (*p == ' ' || *p == '=')
				p++;
			if (!g_ascii_isdigit(*p))
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
				                    "--multi needs a number of answers");
				return FALSE;
			}
			n = g_ascii_strtoull(p, &end, 10);
			max = (guint)MIN(n, (guint64)LATTICE_POLL_MAX_ANSWERS + 1);
			p = end;
		}
		else
			break;
	}
	if (strchr(p, '|') == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "/poll Question? | Answer | Answer  (--undisclosed, --multi N)");
		return FALSE;
	}
	parts = g_strsplit(p, "|", LATTICE_POLL_MAX_ANSWERS + 2);
	answers = g_ptr_array_new();
	for (i = 1; parts[i] != NULL; i++)
		g_ptr_array_add(answers, parts[i]);
	g_ptr_array_add(answers, NULL);
	if (!lattice_chat_controller_send_poll(self, parts[0], (const gchar * const *)answers->pdata, kind, max, error))
		return FALSE;
	if (feedback != NULL)
		*feedback = g_strdup("Poll sent");
	return TRUE;
}

/*
 * newest_poll:
 *
 * The newest poll row of the room that has its LatticePoll, optionally
 * only one the user may end.
 */
static LatticePoll *
newest_poll(
	LatticeChatController *self,
	gboolean               endable
){
	GListModel *items;
	guint i;

	items = G_LIST_MODEL(lattice_chat_controller_get_timeline(self));
	for (i = g_list_model_get_n_items(items); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(items, i - 1);
		LatticePoll *poll;

		if (lattice_timeline_item_get_kind(item) != LATTICE_TIMELINE_ITEM_KIND_POLL)
			continue;
		poll = lattice_timeline_item_get_poll(item);
		if (poll != NULL && (!endable || lattice_poll_get_can_end(poll)))
			return poll;
	}
	return NULL;
}

/* "/vote N": the Nth answer (1-based) of the newest poll. */
gboolean
lattice_chat_controller_run_vote_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
){
	LatticePoll *poll;
	g_autoptr(LatticePollAnswer) answer = NULL;
	guint64 n;
	gchar *end;

	poll = newest_poll(self, FALSE);
	if (poll == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "There is no poll in this room");
		return FALSE;
	}
	while (*args == ' ')
		args++;
	n = g_ascii_isdigit(*args) ? g_ascii_strtoull(args, &end, 10) : 0;
	if (n == 0 || n > g_list_model_get_n_items(lattice_poll_get_answers(poll)))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/vote N, where N is 1 to %u",
		            g_list_model_get_n_items(lattice_poll_get_answers(poll)));
		return FALSE;
	}
	answer = g_list_model_get_item(lattice_poll_get_answers(poll), (guint)n - 1);
	if (!lattice_chat_controller_vote_poll(self, lattice_poll_get_event_id(poll), lattice_poll_answer_get_id(answer),
	                                       error))
		return FALSE;
	if (feedback != NULL)
		*feedback = g_strdup_printf("Voted: %s", lattice_poll_answer_get_text(answer));
	return TRUE;
}

/* "/endpoll": the newest poll the user may end. */
gboolean
lattice_chat_controller_run_end_poll_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
){
	LatticePoll *poll;

	(void)args;
	poll = newest_poll(self, TRUE);
	if (poll == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "There is no poll here you can end");
		return FALSE;
	}
	if (!lattice_chat_controller_end_poll(self, lattice_poll_get_event_id(poll), error))
		return FALSE;
	if (feedback != NULL)
		*feedback = g_strdup("Poll ended");
	return TRUE;
}

/* ── locations ───────────────────────────────────────────────────────── */

/**
 * lattice_chat_controller_share_location:
 * @self: a #LatticeChatController
 * @location: the place (lattice_location_parse_coordinates() makes one
 *   from what the user typed)
 * @error: return location for a #GError
 *
 * Sends a location message (a pin, with the description as its body).
 * Unverified sessions in the room are asked about as for a message
 * (%LATTICE_ERROR_NEEDS_CONFIRMATION).
 *
 * Returns: %TRUE when it went to the account
 */
gboolean
lattice_chat_controller_share_location(
	LatticeChatController  *self,
	LatticeLocation        *location,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_LOCATION(location), FALSE);
	return emit_location(self, LATTICE_LOCATION_ACTION_SHARE, location, lattice_location_get_description(location), 0,
	                     error);
}

/**
 * lattice_chat_controller_start_live_location:
 * @self: a #LatticeChatController
 * @description: (nullable): what the share says ("On my way")
 * @duration_ms: how long it runs: one minute to 24 hours
 * @location: (nullable): a first position to send at once
 * @error: return location for a #GError
 *
 * Starts sharing the own live location in the room.  lattice has no
 * background positioning: positions are sent with
 * lattice_chat_controller_update_live_location().  Unverified sessions in
 * the room are asked about as for a message
 * (%LATTICE_ERROR_NEEDS_CONFIRMATION), also before each position.
 *
 * Returns: %TRUE when it went to the account
 */
gboolean
lattice_chat_controller_start_live_location(
	LatticeChatController  *self,
	const gchar            *description,
	gint64                  duration_ms,
	LatticeLocation        *location,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	if (duration_ms < LIVE_MIN_MS || duration_ms > LATTICE_LIVE_LOCATION_MAX_MS)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "A live location runs between one minute and 24 hours");
		return FALSE;
	}
	if (description != NULL && (!g_utf8_validate(description, -1, NULL) || strlen(description) > 1024))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "The description is not valid");
		return FALSE;
	}
	return emit_location(self, LATTICE_LOCATION_ACTION_START_LIVE, location, description, duration_ms, error);
}

/**
 * lattice_chat_controller_update_live_location:
 * @self: a #LatticeChatController
 * @location: the current position
 * @error: return location for a #GError
 *
 * Sends a position of the own running live share.
 *
 * Returns: %TRUE when it went to the account (which refuses it when no
 *   share runs)
 */
gboolean
lattice_chat_controller_update_live_location(
	LatticeChatController  *self,
	LatticeLocation        *location,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_LOCATION(location), FALSE);
	return emit_location(self, LATTICE_LOCATION_ACTION_UPDATE_LIVE, location, NULL, 0, error);
}

/**
 * lattice_chat_controller_stop_live_location:
 * @self: a #LatticeChatController
 * @error: return location for a #GError
 *
 * Stops the own live share in the room.
 *
 * Returns: %TRUE when it went to the account
 */
gboolean
lattice_chat_controller_stop_live_location(
	LatticeChatController  *self,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	return emit_location(self, LATTICE_LOCATION_ACTION_STOP_LIVE, NULL, NULL, 0, error);
}

/*
 * split_coordinates:
 *
 * "52.52,13.405 Berlin" / "52.52, 13.405" / "geo:52.5,13.4 x" -> the
 * coordinate text and the rest (the description).
 */
static gboolean
split_coordinates(
	const gchar  *text,
	gchar       **coords,
	gchar       **rest
){
	g_autoptr(GRegex) re = NULL;
	g_autoptr(GMatchInfo) match = NULL;

	re = g_regex_new("^\\s*(geo:\\S+|[-+]?[0-9]+(?:\\.[0-9]+)?\\s*[, ]\\s*[-+]?[0-9]+(?:\\.[0-9]+)?)"
	                 "(?:\\s+(.*))?$", G_REGEX_DOTALL, 0, NULL);
	if (re == NULL || !g_regex_match(re, text, 0, &match))
		return FALSE;
	*coords = g_match_info_fetch(match, 1);
	*rest = g_match_info_fetch(match, 2);
	if (*rest != NULL && **rest == '\0')
		g_clear_pointer(rest, g_free);
	return TRUE;
}

/* "/location ..." (see the file comment). */
gboolean
lattice_chat_controller_run_location_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
){
	g_autofree gchar *coords = NULL;
	g_autofree gchar *rest = NULL;
	g_autoptr(LatticeLocation) location = NULL;
	const gchar *usage;

	usage = "/location LAT,LON [description] | live MINUTES [description] | update LAT,LON | stop";
	while (*args == ' ')
		args++;
	if (*args == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, usage);
		return FALSE;
	}
	if (g_strcmp0(args, "stop") == 0)
	{
		if (!lattice_chat_controller_stop_live_location(self, error))
			return FALSE;
		if (feedback != NULL)
			*feedback = g_strdup("Stopped sharing your live location");
		return TRUE;
	}
	if (g_str_has_prefix(args, "live ") || g_strcmp0(args, "live") == 0)
	{
		const gchar *p;
		gchar *end;
		guint64 minutes;

		p = args + 4;
		while (*p == ' ')
			p++;
		if (!g_ascii_isdigit(*p))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/location live MINUTES [description]");
			return FALSE;
		}
		minutes = g_ascii_strtoull(p, &end, 10);
		while (*end == ' ')
			end++;
		if (!lattice_chat_controller_start_live_location(self, *end != '\0' ? end : NULL,
		                                                 (gint64)MIN(minutes, (guint64)100000) * 60 * 1000, NULL,
		                                                 error))
			return FALSE;
		if (feedback != NULL)
			*feedback = g_strdup_printf("Sharing your live location for %" G_GUINT64_FORMAT " min "
			                            "(send positions with /location update LAT,LON)", minutes);
		return TRUE;
	}
	if (g_str_has_prefix(args, "update"))
	{
		location = lattice_location_parse_coordinates(args + strlen("update"), NULL, error);
		if (location == NULL)
			return FALSE;
		if (!lattice_chat_controller_update_live_location(self, location, error))
			return FALSE;
		if (feedback != NULL)
			*feedback = g_strdup("Position sent");
		return TRUE;
	}
	if (!split_coordinates(args, &coords, &rest))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, usage);
		return FALSE;
	}
	location = lattice_location_parse_coordinates(coords, rest, error);
	if (location == NULL)
		return FALSE;
	if (!lattice_chat_controller_share_location(self, location, error))
		return FALSE;
	if (feedback != NULL)
		*feedback = g_strdup("Location sent");
	return TRUE;
}

/* ── games ───────────────────────────────────────────────────────────── */

/**
 * lattice_chat_controller_start_game:
 * @self: a #LatticeChatController
 * @kind: the game
 * @invitees: (array zero-terminated=1): who to invite; the own user is
 *   the first seat.  Empty in a direct chat invites the other person.
 * @error: return location for a #GError, or %NULL
 *
 * Starts a game in the room.  Too many invitees for @kind, or one that
 * is not a user id, fails with %LATTICE_ERROR_INVALID; without a
 * signed-in account, %LATTICE_ERROR_NOT_SUPPORTED.
 *
 * Returns: %TRUE when the game was sent
 */
gboolean
lattice_chat_controller_start_game(
	LatticeChatController  *self,
	LatticeGameKind         kind,
	const gchar * const    *invitees,
	GError                **error
){
	g_autoptr(GPtrArray) seats = NULL;
	g_autofree gchar *check = NULL;
	gboolean handled;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_CHAT_CONTROLLER(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	n = invitees != NULL ? g_strv_length((gchar **)invitees) : 0;
	if (n + 1 > lattice_game_kind_get_max_players(kind))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s takes at most %u players",
		            lattice_game_kind_get_title(kind), lattice_game_kind_get_max_players(kind));
		return FALSE;
	}
	/* the seats must make a valid start (a stand-in for the own id) */
	if (n > 0)
	{
		seats = g_ptr_array_new();
		g_ptr_array_add(seats, (gpointer)"@you:lattice.invalid");
		for (i = 0; i < n; i++)
			g_ptr_array_add(seats, (gpointer)invitees[i]);
		g_ptr_array_add(seats, NULL);
		check = lattice_game_build_start(kind, (const gchar * const *)seats->pdata, error);
		if (check == NULL)
			return FALSE;
	}

	handled = FALSE;
	{
		static const gchar * const none[] = { NULL };

		g_signal_emit_by_name(self, "game", kind, invitees != NULL ? invitees : none, &handled);
	}
	if (!handled)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "Games need a signed-in account");
		return FALSE;
	}
	return TRUE;
}

/* "/game KIND [@user ...]": the first word is the game, the rest invitees. */
gboolean
lattice_chat_controller_run_game_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
){
	g_auto(GStrv) words = NULL;
	g_autoptr(GPtrArray) invitees = NULL;
	LatticeGameKind kind;
	gboolean have_kind;
	guint i;

	words = g_strsplit_set(args != NULL ? args : "", " \t", -1);
	invitees = g_ptr_array_new();
	have_kind = FALSE;
	kind = LATTICE_GAME_KIND_CHESS;
	for (i = 0; words[i] != NULL; i++)
	{
		if (words[i][0] == '\0')
			continue;
		if (!have_kind)
		{
			if (!lattice_game_kind_from_string(words[i], &kind))
				break;
			have_kind = TRUE;
		}
		else
			g_ptr_array_add(invitees, words[i]);
	}
	if (!have_kind)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "/game chess|battleship|blackjack|poker [@user:server ...]");
		return FALSE;
	}
	g_ptr_array_add(invitees, NULL);
	if (!lattice_chat_controller_start_game(self, kind, (const gchar * const *)invitees->pdata, error))
		return FALSE;
	if (feedback != NULL)
		*feedback = g_strdup_printf("%s started", lattice_game_kind_get_title(kind));
	return TRUE;
}
