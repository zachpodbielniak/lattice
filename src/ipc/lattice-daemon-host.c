/* lattice-daemon-host.c - what the library does, for clients without it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A frontend that links liblattice has the games' engines, the dashboard,
 * the plugins and the options itself, and the daemon only carries what
 * they say.  One that speaks the protocol alone (cmacs, a script) has
 * none of it.  For those the daemon runs its own and describes them:
 *
 *   play.*     a game as it stands, what the user may do, and doing it
 *   board.*    the dashboard and its widgets, a room's widgets
 *   folders.*  smart folders
 *   plugins.*  the plugins, what they may do, their settings, commands
 *   picker.*   a plugin's media picker (a GIF search)
 *   config.*   the options, by the schema
 *   account.probe  which ways of signing in a homeserver offers
 *   text.*     a QR code made or read, a message as Markdown or org
 *
 * The games are the daemon's own: it does a player's duties (answering a
 * shot, shuffling, handing out a card's key) for every client, and the
 * copies of the clients with the library are passive.
 *
 * What a user has to be asked (a capability's consent, an option that
 * weakens a protection) is refused with NEEDS_CONFIRMATION and the
 * question, and done when the client says it was answered ("confirmed").
 */

#include "lattice.h"
#include "ipc/lattice-daemon-private.h"
#include "ipc/lattice-ipc-private.h"
#include "game/lattice-game-private.h"
#include "account/lattice-account-private.h"

#include <math.h>
#include <string.h>

#define MAX_GAMES (64)
#define SEA_CELLS (LATTICE_BATTLESHIP_SIZE * LATTICE_BATTLESHIP_SIZE)

/* What one client asked to be told of. */
struct _LatticeHost
{
	LatticePeer *peer;       /* borrowed: it has us */
	GHashTable  *games;      /* "account\nroom\nevent" -> Play */
	GHashTable  *widgets;    /* LatticeWidgetInstance -> itself, shown */
	GHashTable  *pickers;    /* picker id -> LatticeMediaPicker */
	LatticeDashboardBoard *active;   /* the followed one, ref */
	gchar       *room;       /* whose widgets it shows, or NULL */
	guint        idle;       /* tells of what changed, once per turn */
	gboolean     board;      /* wants the dashboard */
	gboolean     folders;
	gboolean     plugins;
	gboolean     board_new;
	gboolean     room_new;
	gboolean     folders_new;
	gboolean     plugins_new;
	GHashTable  *widgets_new;
	gboolean     followed;   /* the app's signals are connected */
};

typedef struct
{
	LatticeHost *host;
	LatticeGame *game;       /* ref */
	gchar       *account;
	gchar       *room;
	gchar       *key;
	guint        idle;
} Play;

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
	else
		lattice_ipc_call_fail(call, error != NULL ? error : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                                                                        "it did not work"));
}

static LatticeApp *
app_of(
	LatticeHost *self
){
	return lattice_daemon_get_app_internal(self->peer->daemon);
}

static JsonArray *
strings(
	gchar **list
){
	JsonArray *array = json_array_new();
	guint i;

	for (i = 0; list != NULL && list[i] != NULL; i++)
		json_array_add_string_element(array, list[i]);
	return array;
}

/* ── games ───────────────────────────────────────────────────────────── */

static JsonObject *
describe_card(
	gint card
){
	JsonObject *o = json_object_new();

	if (card >= 0)
	{
		g_autofree gchar *name = lattice_card_name(card);

		lattice_ipc_set_string(o, "name", name);
		json_object_set_boolean_member(o, "red", lattice_card_is_red(card));
	}
	return o;
}

static void
describe_chess(
	LatticeGame *game,
	JsonObject  *object
){
	LatticeChessPosition *position = lattice_game_chess_get_position(game);
	g_auto(GStrv) moves = lattice_game_chess_dup_moves(game);
	g_auto(GStrv) legal = NULL;
	g_autofree gchar *fen = NULL;

	json_object_set_array_member(object, "moves", strings(moves));
	if (position == NULL)
		return;
	fen = lattice_chess_position_to_fen(position);
	lattice_ipc_set_string(object, "fen", fen);
	lattice_ipc_set_string(object, "last_move", lattice_chess_position_get_last_move(position));
	json_object_set_boolean_member(object, "check", lattice_chess_position_in_check(position));
	if (lattice_game_is_own_turn(game))
	{
		legal = lattice_chess_position_list_moves(position);
		json_object_set_array_member(object, "legal", strings(legal));
	}
}

static void
describe_battleship(
	LatticeGame *game,
	JsonObject  *object
){
	JsonArray *seas = json_array_new();
	JsonArray *left = json_array_new();
	GEnumClass *cells = g_type_class_ref(LATTICE_TYPE_BATTLESHIP_CELL);
	guint seat;
	guint cell;

	json_object_set_boolean_member(object, "needs_layout", lattice_game_battleship_needs_layout(game));
	for (seat = 0; seat < 2; seat++)
	{
		JsonArray *sea = json_array_new();

		for (cell = 0; cell < SEA_CELLS; cell++)
		{
			GEnumValue *value = g_enum_get_value(cells, (gint)lattice_game_battleship_get_cell(game, seat, cell));

			json_array_add_string_element(sea, value != NULL ? value->value_nick : "empty");
		}
		json_array_add_array_element(seas, sea);
		json_array_add_int_element(left, lattice_game_battleship_get_ships_left(game, seat));
	}
	g_type_class_unref(cells);
	json_object_set_array_member(object, "seas", seas);
	json_object_set_array_member(object, "ships_left", left);
}

static void
describe_cards(
	LatticeGame *game,
	JsonObject  *object
){
	JsonArray *table = json_array_new();
	JsonArray *seats = json_array_new();
	guint i;
	guint c;

	for (i = 0; i < lattice_game_cards_get_n_table_cards(game); i++)
		json_array_add_object_element(table, describe_card(lattice_game_cards_get_table_card(game, i)));
	for (i = 0; i < lattice_game_get_n_players(game); i++)
	{
		JsonObject *o = json_object_new();
		JsonArray *cards = json_array_new();
		g_autofree gchar *note = lattice_game_cards_dup_seat_note(game, i);

		for (c = 0; c < lattice_game_cards_get_n_cards(game, i); c++)
			json_array_add_object_element(cards, describe_card(lattice_game_cards_get_card(game, i, c)));
		json_object_set_int_member(o, "chips", lattice_game_cards_get_chips(game, i));
		json_object_set_int_member(o, "bet", lattice_game_cards_get_bet(game, i));
		json_object_set_array_member(o, "cards", cards);
		lattice_ipc_set_string(o, "note", note);
		/* the last deal, checked again with every key shown */
		json_object_set_int_member(o, "audit", lattice_game_cards_get_audit(game, i));
		json_array_add_object_element(seats, o);
	}
	json_object_set_int_member(object, "hand", lattice_game_cards_get_hand_number(game));
	json_object_set_array_member(object, "table", table);
	json_object_set_array_member(object, "seats", seats);
	json_object_set_int_member(object, "pot", lattice_game_cards_get_pot(game));
	json_object_set_int_member(object, "to_call", lattice_game_cards_get_to_call(game));
	json_object_set_int_member(object, "min_raise", lattice_game_cards_get_min_raise(game));
	json_object_set_int_member(object, "button", lattice_game_cards_get_button(game));
	lattice_ipc_set_enum(object, "actions", LATTICE_TYPE_CARD_ACTION, (gint)lattice_game_cards_get_actions(game));
}

static JsonObject *
describe_game(
	LatticeGame *game
){
	JsonObject *object = json_object_new();
	JsonArray *players = json_array_new();
	g_autofree gchar *status = lattice_game_dup_status_text(game);
	g_autofree gchar *result = lattice_game_dup_result(game);
	LatticeGameKind kind = lattice_game_get_kind(game);
	guint i;

	lattice_ipc_set_string(object, "event_id", lattice_game_get_event_id(game));
	json_object_set_string_member(object, "game", lattice_game_kind_to_string(kind));
	json_object_set_string_member(object, "title", lattice_game_kind_get_title(kind));
	lattice_ipc_set_enum(object, "state", LATTICE_TYPE_GAME_STATUS, (gint)lattice_game_get_status(game));
	lattice_ipc_set_string(object, "status", status);
	lattice_ipc_set_string(object, "result", result);
	json_object_set_int_member(object, "seat", lattice_game_get_own_seat(game));
	json_object_set_int_member(object, "turn", lattice_game_get_turn(game));
	json_object_set_boolean_member(object, "own_turn", lattice_game_is_own_turn(game));
	json_object_set_boolean_member(object, "busy", lattice_game_get_busy(game) || lattice_game_is_computing(game));
	for (i = 0; i < lattice_game_get_n_players(game); i++)
	{
		JsonObject *o = json_object_new();
		g_autofree gchar *name = lattice_game_seat_name_internal(game, i);

		lattice_ipc_set_string(o, "user_id", lattice_game_get_player(game, i));
		lattice_ipc_set_string(o, "name", name);
		json_object_set_boolean_member(o, "joined", lattice_game_get_joined(game, i));
		json_array_add_object_element(players, o);
	}
	json_object_set_array_member(object, "players", players);
	if (kind == LATTICE_GAME_KIND_CHESS)
		describe_chess(game, object);
	else if (kind == LATTICE_GAME_KIND_BATTLESHIP)
		describe_battleship(game, object);
	else
		describe_cards(game, object);
	return object;
}

static void
play_free(
	gpointer data
){
	Play *play = data;

	g_clear_handle_id(&play->idle, g_source_remove);
	g_signal_handlers_disconnect_by_data(play->game, play);
	g_object_unref(play->game);
	g_free(play->account);
	g_free(play->room);
	g_free(play->key);
	g_free(play);
}

static gboolean
on_play_idle(
	gpointer user_data
){
	Play *play = user_data;
	JsonObject *params = json_object_new();

	play->idle = 0;
	lattice_ipc_set_string(params, "account", play->account);
	lattice_ipc_set_string(params, "room", play->room);
	json_object_set_object_member(params, "game", describe_game(play->game));
	lattice_ipc_link_notify(play->host->peer->link, "play.changed", params);
	return G_SOURCE_REMOVE;
}

static void
on_game_changed(
	LatticeGame *game,
	gpointer     user_data
){
	Play *play = user_data;

	(void)game;
	if (play->idle == 0)
		play->idle = g_idle_add_full(G_PRIORITY_DEFAULT, on_play_idle, play, NULL);
}

/* A chess move is text ("e2e4", "e7e8q"), a shot a cell, a raise a
 * number. */
static gboolean
act_in_game(
	LatticeGame  *game,
	const gchar  *action,
	JsonObject   *params,
	GError      **error
){
	const gchar *text = lattice_ipc_get_string(params, "text");
	gint64 number = lattice_ipc_get_int(params, "number", 0);
	LatticeGameKind kind = lattice_game_get_kind(game);

	if (g_strcmp0(action, "join") == 0)
		return lattice_game_join(game, error);
	if (g_strcmp0(action, "decline") == 0)
		return lattice_game_decline(game, error);
	if (g_strcmp0(action, "resign") == 0)
		return lattice_game_resign(game, error);
	if (kind == LATTICE_GAME_KIND_CHESS && g_strcmp0(action, "move") == 0 && text != NULL)
		return lattice_game_chess_move(game, text, error);
	if (kind == LATTICE_GAME_KIND_BATTLESHIP && g_strcmp0(action, "place") == 0 && text != NULL)
		return lattice_game_battleship_place(game, text, error);
	if (kind == LATTICE_GAME_KIND_BATTLESHIP && g_strcmp0(action, "fire") == 0 && number >= 0 &&
	    number < SEA_CELLS)
		return lattice_game_battleship_fire(game, (guint)number, error);
	if (kind == LATTICE_GAME_KIND_BLACKJACK || kind == LATTICE_GAME_KIND_POKER)
	{
		GFlagsClass *actions = g_type_class_ref(LATTICE_TYPE_CARD_ACTION);
		GFlagsValue *value = action != NULL ? g_flags_get_value_by_nick(actions, action) : NULL;
		LatticeCardAction flag = value != NULL ? (LatticeCardAction)value->value : LATTICE_CARD_ACTION_NONE;

		g_type_class_unref(actions);
		/* only one, and one the engine offers now */
		if (flag != LATTICE_CARD_ACTION_NONE && (lattice_game_cards_get_actions(game) & flag) != 0)
			return lattice_game_cards_act(game, flag, (guint)CLAMP(number, 0, G_MAXINT), error);
	}
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "that is not possible in this game now");
	return FALSE;
}

static void
run_play(
	LatticeHost    *self,
	LatticeWatch   *watch,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeAccount *account = lattice_watch_get_account(watch);
	const gchar *room = lattice_ipc_get_string(params, "room");
	const gchar *event_id = lattice_ipc_get_string(params, "event_id");
	LatticeTimelineModel *timeline;
	LatticeGame *game;
	g_autofree gchar *key = NULL;
	GError *error = NULL;

	if (strcmp(method, "play.layout") == 0)
	{
		g_autofree gchar *layout = lattice_battleship_layout_random(&error);
		JsonObject *object;
		JsonArray *cells;
		guint i;

		if (layout == NULL)
		{
			answer(call, FALSE, error);
			return;
		}
		object = json_object_new();
		cells = json_array_new();
		for (i = 0; i < SEA_CELLS; i++)
			json_array_add_int_element(cells, lattice_battleship_layout_ship_at(layout, i));
		json_object_set_string_member(object, "layout", layout);
		json_object_set_array_member(object, "ships", cells);
		lattice_ipc_call_return(call, object);
		return;
	}
	timeline = room != NULL ? lattice_account_get_timeline(account, room) : NULL;
	game = timeline != NULL && event_id != NULL ? lattice_timeline_model_lookup_game(timeline, event_id) : NULL;
	if (game == NULL)
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no such game");
		return;
	}
	key = g_strdup_printf("%s\n%s\n%s", lattice_account_get_user_id(account), room, event_id);
	if (strcmp(method, "play.close") == 0)
	{
		g_hash_table_remove(self->games, key);
		lattice_ipc_call_return(call, NULL);
		return;
	}
	if (strcmp(method, "play.open") == 0)
	{
		if (!g_hash_table_contains(self->games, key))
		{
			Play *play;

			if (g_hash_table_size(self->games) >= MAX_GAMES)
			{
				refuse(call, LATTICE_ERROR_DENIED, "too many games at once");
				return;
			}
			play = g_new0(Play, 1);
			play->host = self;
			play->game = g_object_ref(game);
			play->account = g_strdup(lattice_account_get_user_id(account));
			play->room = g_strdup(room);
			play->key = g_steal_pointer(&key);
			g_signal_connect(game, "changed", G_CALLBACK(on_game_changed), play);
			g_hash_table_replace(self->games, play->key, play);
		}
		lattice_ipc_call_return(call, describe_game(game));
		return;
	}
	if (strcmp(method, "play.act") == 0)
	{
		gboolean ok = act_in_game(game, lattice_ipc_get_string(params, "action"), params, &error);

		answer(call, ok, error);
		return;
	}
	refuse(call, LATTICE_ERROR_INVALID, "no such method");
}

/* ── widgets ─────────────────────────────────────────────────────────── */

static JsonObject *
describe_action(
	LatticeWidgetAction *action
){
	JsonObject *o;
	g_autofree gchar *text = NULL;

	if (action == NULL)
		return NULL;
	o = json_object_new();
	text = lattice_widget_action_describe(action);
	lattice_ipc_set_enum(o, "kind", LATTICE_TYPE_WIDGET_ACTION_KIND, (gint)lattice_widget_action_get_kind(action));
	lattice_ipc_set_string(o, "room", lattice_widget_action_get_room_id(action));
	lattice_ipc_set_string(o, "event_id", lattice_widget_action_get_event_id(action));
	lattice_ipc_set_string(o, "uri", lattice_widget_action_get_uri(action));
	lattice_ipc_set_string(o, "command", lattice_widget_action_get_command(action));
	lattice_ipc_set_string(o, "id", lattice_widget_action_get_id(action));
	lattice_ipc_set_string(o, "payload", lattice_widget_action_get_payload(action));
	json_object_set_boolean_member(o, "confirm", lattice_widget_action_needs_confirmation(action));
	lattice_ipc_set_string(o, "text", text);
	return o;
}

static void
set_action(
	JsonObject          *o,
	LatticeWidgetAction *action
){
	JsonObject *described = describe_action(action);

	if (described != NULL)
		json_object_set_object_member(o, "action", described);
}

static JsonObject *
describe_data(
	LatticeWidgetData *data
){
	JsonObject *o = json_object_new();
	JsonArray *list;
	guint i;
	guint j;

	lattice_ipc_set_string(o, "kind", lattice_widget_data_kind_to_string(lattice_widget_data_get_kind(data)));
	lattice_ipc_set_string(o, "text", lattice_widget_data_get_text(data));
	lattice_ipc_set_string(o, "footer", lattice_widget_data_get_footer(data));
	lattice_ipc_set_string(o, "label", lattice_widget_data_get_stat_label(data));
	lattice_ipc_set_string(o, "delta", lattice_widget_data_get_stat_delta(data));
	json_object_set_int_member(o, "trend", lattice_widget_data_get_stat_trend(data));
	lattice_ipc_set_string(o, "chart_kind", lattice_widget_data_get_chart_kind(data));
	if (isfinite(lattice_widget_data_get_fraction(data)))
		json_object_set_double_member(o, "fraction", lattice_widget_data_get_fraction(data));
	list = json_array_new();
	for (i = 0; i < lattice_widget_data_get_n_items(data); i++)
	{
		LatticeWidgetItem *item = lattice_widget_data_get_item(data, i);
		JsonObject *e = json_object_new();

		lattice_ipc_set_string(e, "title", lattice_widget_item_get_title(item));
		lattice_ipc_set_string(e, "subtitle", lattice_widget_item_get_subtitle(item));
		lattice_ipc_set_string(e, "badge", lattice_widget_item_get_badge(item));
		lattice_ipc_set_string(e, "value", lattice_widget_item_get_value(item));
		json_object_set_int_member(e, "time", lattice_widget_item_get_time(item));
		set_action(e, lattice_widget_item_get_action(item));
		json_array_add_object_element(list, e);
	}
	json_object_set_array_member(o, "items", list);
	list = json_array_new();
	for (i = 0; i < lattice_widget_data_get_n_columns(data); i++)
		json_array_add_string_element(list, lattice_widget_data_get_column(data, i));
	json_object_set_array_member(o, "columns", list);
	list = json_array_new();
	for (i = 0; i < lattice_widget_data_get_n_rows(data); i++)
	{
		JsonObject *e = json_object_new();
		JsonArray *cells = json_array_new();

		for (j = 0; j < lattice_widget_data_get_n_columns(data); j++)
		{
			const gchar *cell = lattice_widget_data_get_cell(data, i, j);

			json_array_add_string_element(cells, cell != NULL ? cell : "");
		}
		json_object_set_array_member(e, "cells", cells);
		set_action(e, lattice_widget_data_get_row_action(data, i));
		json_array_add_object_element(list, e);
	}
	json_object_set_array_member(o, "rows", list);
	list = json_array_new();
	for (i = 0; i < lattice_widget_data_get_n_labels(data); i++)
		json_array_add_string_element(list, lattice_widget_data_get_label(data, i));
	json_object_set_array_member(o, "labels", list);
	list = json_array_new();
	for (i = 0; i < lattice_widget_data_get_n_series(data); i++)
	{
		JsonObject *e = json_object_new();
		JsonArray *values = json_array_new();

		for (j = 0; j < lattice_widget_data_get_n_labels(data); j++)
		{
			gdouble value = lattice_widget_data_get_value(data, i, j);

			if (isfinite(value))
				json_array_add_double_element(values, value);
			else
				json_array_add_null_element(values);
		}
		lattice_ipc_set_string(e, "name", lattice_widget_data_get_series_name(data, i));
		json_object_set_array_member(e, "values", values);
		json_array_add_object_element(list, e);
	}
	json_object_set_array_member(o, "series", list);
	return o;
}

static JsonObject *
describe_widget(
	LatticeWidgetInstance *widget
){
	JsonObject *o = json_object_new();
	JsonObject *settings = json_object_new();
	g_autoptr(GHashTable) config = lattice_widget_instance_dup_config(widget);
	LatticeWidgetData *data = lattice_widget_instance_get_data(widget);
	GHashTableIter it;
	gpointer key;
	gpointer value;
	guint column;
	guint row;
	guint width;
	guint height;

	lattice_ipc_set_string(o, "id", lattice_widget_instance_get_id(widget));
	lattice_ipc_set_string(o, "type", lattice_widget_instance_get_type_id(widget));
	lattice_ipc_set_string(o, "room", lattice_widget_instance_get_room_id(widget));
	lattice_ipc_set_string(o, "title", lattice_widget_instance_get_title(widget));
	lattice_ipc_set_string(o, "custom_title", lattice_widget_instance_get_custom_title(widget));
	lattice_ipc_set_enum(o, "state", LATTICE_TYPE_WIDGET_STATE, (gint)lattice_widget_instance_get_state(widget));
	lattice_ipc_set_string(o, "error", lattice_widget_instance_get_error(widget));
	json_object_set_int_member(o, "updated", lattice_widget_instance_get_updated(widget));
	json_object_set_int_member(o, "refresh", lattice_widget_instance_get_refresh(widget));
	lattice_widget_instance_get_geometry(widget, &column, &row, &width, &height);
	json_object_set_int_member(o, "column", column);
	json_object_set_int_member(o, "row", row);
	json_object_set_int_member(o, "width", width);
	json_object_set_int_member(o, "height", height);
	if (config != NULL)
	{
		g_hash_table_iter_init(&it, config);
		while (g_hash_table_iter_next(&it, &key, &value))
			json_object_set_string_member(settings, key, value != NULL ? value : "");
	}
	json_object_set_object_member(o, "config", settings);
	if (data != NULL)
		json_object_set_object_member(o, "data", describe_data(data));
	return o;
}

static JsonObject *
describe_type(
	LatticeWidgetType *type
){
	JsonObject *o = json_object_new();
	JsonArray *fields = json_array_new();
	guint i;

	lattice_ipc_set_string(o, "id", lattice_widget_type_get_id(type));
	lattice_ipc_set_string(o, "name", lattice_widget_type_get_name(type));
	lattice_ipc_set_string(o, "description", lattice_widget_type_get_description(type));
	lattice_ipc_set_enum(o, "contexts", LATTICE_TYPE_WIDGET_CONTEXT, (gint)lattice_widget_type_get_contexts(type));
	for (i = 0; i < lattice_widget_type_get_n_fields(type); i++)
	{
		LatticeWidgetField *field = lattice_widget_type_get_field(type, i);
		JsonObject *f = json_object_new();

		lattice_ipc_set_string(f, "key", lattice_widget_field_get_key(field));
		lattice_ipc_set_enum(f, "type", LATTICE_TYPE_WIDGET_FIELD_TYPE, (gint)lattice_widget_field_get_field_type(field));
		lattice_ipc_set_string(f, "label", lattice_widget_field_get_label(field));
		lattice_ipc_set_string(f, "description", lattice_widget_field_get_description(field));
		lattice_ipc_set_string(f, "default", lattice_widget_field_get_default(field));
		lattice_ipc_set_strv(f, "choices", lattice_widget_field_get_choices(field));
		json_array_add_object_element(fields, f);
	}
	json_object_set_array_member(o, "fields", fields);
	return o;
}

static gboolean host_idle(gpointer user_data);

static void
host_soon(
	LatticeHost *self
){
	if (self->idle == 0)
		self->idle = g_idle_add_full(G_PRIORITY_DEFAULT, host_idle, self, NULL);
}

static void
on_widget_changed(
	LatticeWidgetInstance *widget,
	gpointer               user_data
){
	LatticeHost *self = user_data;

	g_hash_table_add(self->widgets_new, g_object_ref(widget));
	host_soon(self);
}

static void
drop_widget(
	LatticeHost           *self,
	LatticeWidgetInstance *widget
){
	g_signal_handlers_disconnect_by_func(widget, on_widget_changed, self);
	g_hash_table_remove(self->widgets_new, widget);
	/* on another client's page it still counts */
	if (!lattice_daemon_is_shown_internal(self->peer->daemon, self, widget))
		lattice_widget_instance_set_visible(widget, FALSE);
}

/* Follows exactly the widgets of @list (and those already followed that
 * are of a room, unless @rooms).  A widget nobody shows does not run. */
static void
show_widgets(
	LatticeHost *self,
	GListModel  *list,
	gboolean     of_rooms
){
	g_autoptr(GHashTable) wanted = g_hash_table_new(NULL, NULL);
	GHashTableIter it;
	gpointer key;
	guint i;

	for (i = 0; list != NULL && i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(list, i);

		g_hash_table_add(wanted, widget);
		if (g_hash_table_contains(self->widgets, widget))
			continue;
		g_hash_table_add(self->widgets, g_object_ref(widget));
		g_signal_connect(widget, "changed", G_CALLBACK(on_widget_changed), self);
		lattice_widget_instance_set_visible(widget, TRUE);
	}
	g_hash_table_iter_init(&it, self->widgets);
	while (g_hash_table_iter_next(&it, &key, NULL))
	{
		if (g_hash_table_contains(wanted, key) ||
		    (lattice_widget_instance_get_room_id(key) != NULL) != of_rooms)
			continue;
		drop_widget(self, key);
		g_hash_table_iter_remove(&it);
	}
}

gboolean
lattice_daemon_host_follows_plugins(
	LatticeHost *self
){
	return self->plugins && !self->peer->locked;
}

gboolean
lattice_daemon_host_shows(
	LatticeHost           *self,
	LatticeWidgetInstance *widget
){
	return g_hash_table_contains(self->widgets, widget);
}

static JsonArray *
describe_widgets(
	GListModel *list
){
	JsonArray *array = json_array_new();
	guint i;

	for (i = 0; list != NULL && i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(list, i);

		json_array_add_object_element(array, describe_widget(widget));
	}
	return array;
}

static void
on_dashboard_changed(
	gpointer source,
	gpointer user_data
){
	LatticeHost *self = user_data;

	(void)source;
	self->board_new = TRUE;
	host_soon(self);
}

/* The dashboard says when another board is the active one; what is on a
 * board, the board itself says. */
static void
follow_board(
	LatticeHost           *self,
	LatticeDashboardBoard *board
){
	if (self->active == board)
		return;
	if (self->active != NULL)
		g_signal_handlers_disconnect_by_func(self->active, on_dashboard_changed, self);
	g_set_object(&self->active, board);
	if (board != NULL)
		g_signal_connect(board, "changed", G_CALLBACK(on_dashboard_changed), self);
}

static JsonObject *
describe_room_widgets(
	LatticeHost *self
){
	GListModel *list = self->room != NULL
		? lattice_dashboard_get_room_widgets(lattice_app_get_dashboard(app_of(self)), self->room) : NULL;
	JsonObject *o = json_object_new();

	show_widgets(self, list, TRUE);
	lattice_ipc_set_string(o, "room", self->room);
	json_object_set_array_member(o, "widgets", describe_widgets(list));
	return o;
}

static void
on_room_widgets_changed(
	LatticeDashboard *dashboard,
	const gchar      *room_id,
	gpointer          user_data
){
	LatticeHost *self = user_data;

	(void)dashboard;
	if (self->room == NULL || (room_id != NULL && strcmp(room_id, self->room) != 0))
		return;
	self->room_new = TRUE;
	host_soon(self);
}

static JsonObject *
describe_board(
	LatticeHost *self
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(app_of(self));
	LatticeDashboardBoard *active = lattice_dashboard_get_active(dashboard);
	GListModel *boards = lattice_dashboard_get_boards(dashboard);
	JsonObject *o = json_object_new();
	JsonArray *names = json_array_new();
	guint i;

	for (i = 0; i < g_list_model_get_n_items(boards); i++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(boards, i);
		JsonObject *b = json_object_new();

		lattice_ipc_set_string(b, "id", lattice_dashboard_board_get_id(board));
		lattice_ipc_set_string(b, "name", lattice_dashboard_board_get_name(board));
		json_array_add_object_element(names, b);
	}
	json_object_set_array_member(o, "boards", names);
	json_object_set_boolean_member(o, "synced", lattice_dashboard_get_synced(dashboard));
	follow_board(self, active);
	if (active != NULL)
	{
		GListModel *widgets = lattice_dashboard_board_get_widgets(active);

		show_widgets(self, widgets, FALSE);
		lattice_ipc_set_string(o, "active", lattice_dashboard_board_get_id(active));
		json_object_set_int_member(o, "columns", lattice_dashboard_board_get_columns(active));
		json_object_set_array_member(o, "widgets", describe_widgets(widgets));
	}
	return o;
}

/* The settings in @params as a widget takes them, or NULL. */
static GHashTable *
config_of(
	JsonObject *params
){
	JsonObject *object = lattice_ipc_get_object(params, "config");
	GHashTable *config;
	GList *members;
	GList *l;

	if (object == NULL)
		return NULL;
	config = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	members = json_object_get_members(object);
	for (l = members; l != NULL; l = l->next)
	{
		const gchar *value = lattice_ipc_get_string(object, l->data);

		if (value != NULL)
			g_hash_table_replace(config, g_strdup(l->data), g_strdup(value));
	}
	g_list_free(members);
	return config;
}

/* The widget @params names, on the active board or in its room. */
static LatticeWidgetInstance *
find_widget(
	LatticeDashboard *dashboard,
	JsonObject       *params
){
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *room = lattice_ipc_get_string(params, "room");
	GListModel *list = room != NULL ? lattice_dashboard_get_room_widgets(dashboard, room)
		: lattice_dashboard_get_active(dashboard) != NULL
		? lattice_dashboard_board_get_widgets(lattice_dashboard_get_active(dashboard)) : NULL;
	guint i;

	for (i = 0; id != NULL && list != NULL && i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(list, i);

		/* the board has a reference of its own */
		if (g_strcmp0(lattice_widget_instance_get_id(widget), id) == 0)
			return widget;
	}
	return NULL;
}

static gboolean
change_widget(
	LatticeWidgetInstance  *widget,
	JsonObject             *params,
	GError                **error
){
	g_autoptr(GHashTable) config = config_of(params);

	if (config != NULL && !lattice_widget_instance_set_config(widget, config, error))
		return FALSE;
	if (json_object_has_member(params, "title") &&
	    !lattice_widget_instance_set_title(widget, lattice_ipc_get_string(params, "title"), error))
		return FALSE;
	return !json_object_has_member(params, "refresh") ||
	       lattice_widget_instance_set_refresh(widget, (guint)CLAMP(lattice_ipc_get_int(params, "refresh", 0), 0,
	                                                                G_MAXINT), error);
}

static void
run_board(
	LatticeHost    *self,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(app_of(self));
	LatticeDashboardBoard *board = lattice_dashboard_get_active(dashboard);
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *name = lattice_ipc_get_string(params, "name");
	const gchar *room = lattice_ipc_get_string(params, "room");
	const gchar *type = lattice_ipc_get_string(params, "type");
	LatticeWidgetInstance *widget;
	GError *error = NULL;
	gboolean ok = TRUE;

	if (strcmp(method, "board.open") == 0)
	{
		self->board = TRUE;
		lattice_ipc_call_return(call, describe_board(self));
		return;
	}
	if (strcmp(method, "board.close") == 0)
	{
		self->board = FALSE;
		follow_board(self, NULL);
		show_widgets(self, NULL, FALSE);
		lattice_ipc_call_return(call, NULL);
		return;
	}
	if (strcmp(method, "board.room") == 0)
	{
		g_free(self->room);
		self->room = g_strdup(room);
		lattice_ipc_call_return(call, describe_room_widgets(self));
		return;
	}
	if (strcmp(method, "board.types") == 0)
	{
		GPtrArray *types = lattice_widget_registry_list_types(lattice_dashboard_get_registry(dashboard),
		                                                      room != NULL ? LATTICE_WIDGET_CONTEXT_ROOM
		                                                                   : LATTICE_WIDGET_CONTEXT_DASHBOARD);
		JsonObject *o = json_object_new();
		JsonArray *list = json_array_new();
		guint i;

		for (i = 0; i < types->len; i++)
			json_array_add_object_element(list, describe_type(types->pdata[i]));
		g_ptr_array_unref(types);
		json_object_set_array_member(o, "types", list);
		lattice_ipc_call_return(call, o);
		return;
	}
	if (strcmp(method, "board.select") == 0)
		ok = lattice_dashboard_set_active(dashboard, id);
	else if (strcmp(method, "board.new") == 0)
		ok = lattice_dashboard_add_board(dashboard, name, &error) != NULL;
	else if (strcmp(method, "board.remove") == 0)
		ok = lattice_dashboard_remove_board(dashboard, id, &error);
	else if (strcmp(method, "board.rename") == 0)
	{
		LatticeDashboardBoard *which = lattice_dashboard_lookup_board(dashboard, id);

		ok = which != NULL && lattice_dashboard_board_rename(which, name, &error);
	}
	else if (strcmp(method, "board.reset") == 0)
		lattice_dashboard_reset(dashboard);
	else if (strcmp(method, "board.pin") == 0)
		ok = lattice_dashboard_pin_query(dashboard, lattice_ipc_get_string(params, "query"), name, &error) != NULL;
	else if (strcmp(method, "board.add") == 0)
	{
		g_autoptr(GHashTable) config = config_of(params);

		if (type == NULL || (room == NULL && board == NULL))
		{
			refuse(call, LATTICE_ERROR_INVALID, "which widget, and where?");
			return;
		}
		ok = (room != NULL
		      ? lattice_dashboard_add_room_widget(dashboard, room, lattice_ipc_get_bool(params, "every_room"), type,
		                                          config, &error)
		      : lattice_dashboard_add_widget(dashboard, board, type, config, &error)) != NULL;
	}
	else
	{
		widget = find_widget(dashboard, params);
		if (widget == NULL)
		{
			refuse(call, LATTICE_ERROR_NOT_FOUND, "no such widget");
			return;
		}
		if (strcmp(method, "board.drop") == 0)
			ok = room != NULL ? lattice_dashboard_remove_room_widget(dashboard, room, id)
			                  : lattice_dashboard_board_remove(board, id);
		else if (strcmp(method, "board.refresh") == 0)
			lattice_widget_instance_refresh(widget);
		else if (strcmp(method, "board.change") == 0)
			ok = change_widget(widget, params, &error);
		else if (strcmp(method, "board.move") == 0 && board != NULL)
			ok = lattice_dashboard_board_move(board, id, (guint)CLAMP(lattice_ipc_get_int(params, "column", 0), 0, 64),
			                                  (guint)CLAMP(lattice_ipc_get_int(params, "row", 0), 0, 4096));
		else if (strcmp(method, "board.resize") == 0 && board != NULL)
			ok = lattice_dashboard_board_resize(board, id, (guint)CLAMP(lattice_ipc_get_int(params, "width", 1), 1, 64),
			                                    (guint)CLAMP(lattice_ipc_get_int(params, "height", 1), 1, 64));
		else if (strcmp(method, "board.act") == 0)
		{
			/* what is not the plugin's the client does itself */
			g_autoptr(LatticeWidgetAction) action =
				lattice_widget_action_new_plugin(lattice_ipc_get_string(params, "action"),
				                                 lattice_ipc_get_string(params, "payload"), &error);

			ok = action != NULL && lattice_widget_instance_activate(widget, action, &error);
		}
		else
		{
			refuse(call, LATTICE_ERROR_INVALID, "no such method");
			return;
		}
	}
	answer(call, ok, error);
}

/* ── smart folders ───────────────────────────────────────────────────── */

static JsonObject *
describe_folders(
	LatticeHost *self
){
	LatticeSmartFolders *folders = lattice_app_get_smart_folders(app_of(self));
	GListModel *list = folders != NULL ? lattice_smart_folders_get_folders(folders) : NULL;
	JsonObject *o = json_object_new();
	JsonArray *array = json_array_new();
	guint i;

	for (i = 0; list != NULL && i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeSmartFolder) folder = g_list_model_get_item(list, i);
		JsonObject *f = json_object_new();

		lattice_ipc_set_string(f, "id", lattice_smart_folder_get_id(folder));
		lattice_ipc_set_string(f, "name", lattice_smart_folder_get_name(folder));
		lattice_ipc_set_string(f, "query", lattice_smart_folder_get_query(folder));
		lattice_ipc_set_string(f, "icon", lattice_smart_folder_get_icon(folder));
		json_object_set_boolean_member(f, "watch", lattice_smart_folder_get_watch(folder));
		json_object_set_boolean_member(f, "quiet", lattice_smart_folder_get_quiet(folder));
		json_object_set_int_member(f, "unread", lattice_smart_folder_get_unread(folder));
		json_array_add_object_element(array, f);
	}
	json_object_set_array_member(o, "folders", array);
	return o;
}

static void
run_folders(
	LatticeHost    *self,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeSmartFolders *folders = lattice_app_get_smart_folders(app_of(self));
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *name = lattice_ipc_get_string(params, "name");
	const gchar *query = lattice_ipc_get_string(params, "query");
	GError *error = NULL;
	gboolean ok = FALSE;

	if (folders == NULL)
	{
		refuse(call, LATTICE_ERROR_FAILED, "not signed in");
		return;
	}
	if (strcmp(method, "folders.open") == 0)
	{
		self->folders = TRUE;
		lattice_ipc_call_return(call, describe_folders(self));
		return;
	}
	if (strcmp(method, "folders.add") == 0)
		ok = lattice_smart_folders_add(folders, name, query, &error) != NULL;
	else if (id == NULL || lattice_smart_folders_lookup(folders, id) == NULL)
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no such smart folder");
		return;
	}
	else if (strcmp(method, "folders.change") == 0)
		ok = (name == NULL || lattice_smart_folders_rename(folders, id, name, &error)) &&
		     (query == NULL || lattice_smart_folders_update(folders, id, query, &error));
	else if (strcmp(method, "folders.watch") == 0)
		ok = lattice_smart_folders_set_watch(folders, id, lattice_ipc_get_bool(params, "enabled"),
		                                     lattice_ipc_get_bool(params, "quiet"), &error);
	else if (strcmp(method, "folders.remove") == 0)
		ok = lattice_smart_folders_remove(folders, id);
	else if (strcmp(method, "folders.seen") == 0)
	{
		lattice_smart_folders_mark_seen(folders, id);
		ok = TRUE;
	}
	answer(call, ok, error);
}

/* ── plugins ─────────────────────────────────────────────────────────── */

static JsonObject *
describe_plugin(
	LatticePluginManager *manager,
	LatticePlugin        *plugin
){
	const gchar *id = lattice_plugin_get_id(plugin);
	JsonObject *o = json_object_new();
	JsonArray *list = json_array_new();
	g_auto(GStrv) capabilities = lattice_plugin_get_requested_capabilities(plugin);
	g_auto(GStrv) commands = lattice_plugin_get_commands(plugin);
	g_auto(GStrv) unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);
	g_auto(GStrv) keys = lattice_plugin_get_setting_keys(plugin);
	guint i;

	lattice_ipc_set_string(o, "id", id);
	lattice_ipc_set_string(o, "name", lattice_plugin_get_name(plugin));
	lattice_ipc_set_string(o, "version", lattice_plugin_get_version(plugin));
	lattice_ipc_set_string(o, "description", lattice_plugin_get_description(plugin));
	lattice_ipc_set_enum(o, "state", LATTICE_TYPE_PLUGIN_STATE, (gint)lattice_plugin_get_state(plugin));
	lattice_ipc_set_string(o, "reason", lattice_plugin_get_state_reason(plugin));
	json_object_set_boolean_member(o, "enabled", lattice_plugin_manager_is_enabled(manager, id));
	json_object_set_array_member(o, "commands", strings(commands));
	json_object_set_array_member(o, "unapproved", strings(unapproved));
	for (i = 0; capabilities != NULL && capabilities[i] != NULL; i++)
	{
		JsonObject *c = json_object_new();
		g_auto(GStrv) scope = lattice_plugin_get_capability_scope(plugin, capabilities[i]);

		json_object_set_string_member(c, "name", capabilities[i]);
		lattice_ipc_set_string(c, "description", lattice_plugin_capability_describe(capabilities[i]));
		json_object_set_boolean_member(c, "granted", lattice_plugin_manager_is_granted(manager, id, capabilities[i]));
		json_object_set_array_member(c, "scope", strings(scope));
		json_array_add_object_element(list, c);
	}
	json_object_set_array_member(o, "capabilities", list);
	list = json_array_new();
	for (i = 0; keys != NULL && keys[i] != NULL; i++)
	{
		JsonObject *s = json_object_new();
		LatticePluginSettingType type = lattice_plugin_get_setting_type(plugin, keys[i]);
		g_auto(GStrv) choices = lattice_plugin_get_setting_choices(plugin, keys[i]);

		json_object_set_string_member(s, "key", keys[i]);
		lattice_ipc_set_enum(s, "type", LATTICE_TYPE_PLUGIN_SETTING_TYPE, (gint)type);
		lattice_ipc_set_string(s, "label", lattice_plugin_get_setting_label(plugin, keys[i]));
		lattice_ipc_set_string(s, "description", lattice_plugin_get_setting_description(plugin, keys[i]));
		json_object_set_array_member(s, "choices", strings(choices));
		/* a secret is written, never shown */
		if (type != LATTICE_PLUGIN_SETTING_SECRET)
			lattice_ipc_set_string(s, "value", lattice_plugin_get_setting(plugin, keys[i]));
		json_array_add_object_element(list, s);
	}
	json_object_set_array_member(o, "settings", list);
	return o;
}

static JsonObject *
describe_plugins(
	LatticeHost *self
){
	LatticePluginManager *manager = lattice_app_get_plugins(app_of(self));
	GListModel *plugins = lattice_plugin_manager_get_plugins(manager);
	g_auto(GStrv) commands = lattice_plugin_manager_list_commands(manager);
	g_auto(GStrv) warnings = lattice_plugin_manager_get_warnings(manager);
	JsonObject *o = json_object_new();
	JsonArray *list = json_array_new();
	guint i;

	for (i = 0; i < g_list_model_get_n_items(plugins); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(plugins, i);

		json_array_add_object_element(list, describe_plugin(manager, plugin));
	}
	json_object_set_array_member(o, "plugins", list);
	list = json_array_new();
	for (i = 0; commands != NULL && commands[i] != NULL; i++)
	{
		JsonObject *c = json_object_new();

		json_object_set_string_member(c, "name", commands[i]);
		lattice_ipc_set_string(c, "description", lattice_plugin_manager_get_command_description(manager, commands[i]));
		json_array_add_object_element(list, c);
	}
	json_object_set_array_member(o, "commands", list);
	json_object_set_array_member(o, "warnings", strings(warnings));
	return o;
}

static void
on_secret_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	gboolean ok = lattice_plugin_manager_set_secret_finish(LATTICE_PLUGIN_MANAGER(source), result, &error);

	answer(user_data, ok, error);
}

static void
on_plugins_reloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	gboolean ok = lattice_plugin_manager_load_all_finish(LATTICE_PLUGIN_MANAGER(source), result, &error);

	/* another reload came meanwhile and does what this one was asked for */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_clear_error(&error);
		ok = TRUE;
	}
	answer(user_data, ok, error);
}

static void
run_plugins(
	LatticeHost    *self,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticePluginManager *manager = lattice_app_get_plugins(app_of(self));
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *capability = lattice_ipc_get_string(params, "capability");
	const gchar *key = lattice_ipc_get_string(params, "key");
	const gchar *value = lattice_ipc_get_string(params, "value");
	gboolean confirmed = lattice_ipc_get_bool(params, "confirmed");
	LatticePlugin *plugin;
	GError *error = NULL;
	gboolean ok = FALSE;

	if (strcmp(method, "plugins.open") == 0)
	{
		self->plugins = TRUE;
		lattice_ipc_call_return(call, describe_plugins(self));
		return;
	}
	if (strcmp(method, "plugins.reload") == 0)
	{
		/* read and compiled on a worker; not ended with the client, which
		 * would leave every client without plugins */
		lattice_plugin_manager_load_all_async(manager, NULL, on_plugins_reloaded, call);
		return;
	}
	plugin = id != NULL ? lattice_plugin_manager_lookup(manager, id) : NULL;
	if (plugin == NULL)
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no such plugin");
		return;
	}
	if (strcmp(method, "plugins.grant") == 0 && capability != NULL)
	{
		gboolean on = lattice_ipc_get_bool(params, "on");

		/* giving is consent: the user has to have read what for */
		if (on && !confirmed && !lattice_plugin_manager_is_granted(manager, id, capability))
		{
			g_auto(GStrv) scope = lattice_plugin_get_capability_scope(plugin, capability);
			g_autofree gchar *where = scope != NULL && scope[0] != NULL ? g_strjoinv(", ", scope) : NULL;
			const gchar *what = lattice_plugin_capability_describe(capability);

			lattice_ipc_call_fail(call, g_error_new(LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
			                                        "Allow \"%s\" to %s? %s%s%s%s", lattice_plugin_get_name(plugin),
			                                        capability, what != NULL ? what : "", where != NULL ? " (" : "",
			                                        where != NULL ? where : "", where != NULL ? ")" : ""));
			return;
		}
		ok = lattice_plugin_manager_set_granted(manager, id, capability, on, &error);
	}
	else if (strcmp(method, "plugins.enable") == 0)
		ok = lattice_plugin_manager_set_enabled(manager, id, lattice_ipc_get_bool(params, "on"), &error);
	else if (strcmp(method, "plugins.approve") == 0)
	{
		if (!confirmed)
		{
			g_auto(GStrv) more = lattice_plugin_manager_get_unapproved(manager, plugin);
			g_autofree gchar *what = more != NULL ? g_strjoinv(", ", more) : g_strdup("nothing");

			lattice_ipc_call_fail(call, g_error_new(LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
			                                        "\"%s\" now asks for more than you approved: %s",
			                                        lattice_plugin_get_name(plugin), what));
			return;
		}
		ok = lattice_plugin_manager_approve(manager, plugin, &error);
	}
	else if (strcmp(method, "plugins.set") == 0 && key != NULL && lattice_plugin_has_setting(plugin, key))
	{
		if (lattice_plugin_get_setting_type(plugin, key) == LATTICE_PLUGIN_SETTING_SECRET)
		{
			lattice_plugin_manager_set_secret_async(manager, id, key, value, lattice_ipc_call_get_cancellable(call),
			                                        on_secret_set, call);
			return;
		}
		ok = lattice_plugin_manager_set_setting(manager, id, key, value, &error);
	}
	else
	{
		refuse(call, LATTICE_ERROR_INVALID, "no such method");
		return;
	}
	if (ok)
		lattice_config_save_in_background(lattice_app_get_config(app_of(self)));
	answer(call, ok, error);
}

/* ── a plugin's media picker ─────────────────────────────────────────── */

static JsonObject *
describe_picker(
	LatticeMediaPicker *picker
){
	JsonObject *o = json_object_new();
	JsonArray *groups = json_array_new();
	g_auto(GStrv) names = lattice_media_picker_dup_groups(picker);
	guint i;
	guint j;

	lattice_ipc_set_string(o, "id", lattice_media_picker_get_id(picker));
	lattice_ipc_set_string(o, "room", lattice_media_picker_get_room_id(picker));
	lattice_ipc_set_string(o, "title", lattice_media_picker_get_title(picker));
	json_object_set_boolean_member(o, "closed", lattice_media_picker_get_closed(picker));
	for (i = 0; names != NULL && names[i] != NULL; i++)
	{
		JsonObject *g = json_object_new();
		JsonArray *items = json_array_new();
		GListModel *list = lattice_media_picker_get_items(picker, names[i]);

		for (j = 0; list != NULL && j < g_list_model_get_n_items(list); j++)
		{
			g_autoptr(LatticeMediaPickerItem) item = g_list_model_get_item(list, j);
			JsonObject *e = json_object_new();

			lattice_ipc_set_string(e, "title", lattice_media_picker_item_get_title(item));
			json_object_set_int_member(e, "width", lattice_media_picker_item_get_width(item));
			json_object_set_int_member(e, "height", lattice_media_picker_item_get_height(item));
			if (lattice_media_picker_item_get_is_card(item))
			{
				const gchar * const *actions = lattice_media_picker_item_get_actions(item);
				JsonArray *names_now = json_array_new();
				guint k;

				/* something to act on (picker.act), not a picture to send */
				json_object_set_boolean_member(e, "card", TRUE);
				lattice_ipc_set_string(e, "note", lattice_media_picker_item_get_note(item));
				lattice_ipc_set_string(e, "detail", lattice_media_picker_item_get_detail(item));
				json_object_set_boolean_member(e, "preview", lattice_media_picker_item_get_has_preview(item));
				json_object_set_boolean_member(e, "busy", lattice_media_picker_item_get_busy(item));
				for (k = 0; actions != NULL && actions[k] != NULL; k++)
					json_array_add_string_element(names_now, actions[k]);
				json_object_set_array_member(e, "actions", names_now);
			}
			json_array_add_object_element(items, e);
		}
		json_object_set_string_member(g, "name", names[i]);
		lattice_ipc_set_string(g, "status", lattice_media_picker_get_group_status(picker, names[i]));
		json_object_set_boolean_member(g, "loading", lattice_media_picker_get_group_loading(picker, names[i]));
		json_object_set_boolean_member(g, "more", lattice_media_picker_get_group_has_more(picker, names[i]));
		json_object_set_array_member(g, "items", items);
		json_array_add_object_element(groups, g);
	}
	json_object_set_array_member(o, "groups", groups);
	return o;
}

/* The picker as it stands, to this client. */
static void
tell_picker(
	LatticeHost        *self,
	LatticeMediaPicker *picker
){
	JsonObject *params = json_object_new();

	json_object_set_object_member(params, "picker", describe_picker(picker));
	lattice_ipc_link_notify(self->peer->link, "picker.changed", params);
}

/* LatticeMediaPicker::group-changed: pictures came, or a tab is done */
static void
on_picker_group(
	LatticeMediaPicker *picker,
	const gchar        *group,
	gpointer            user_data
){
	(void)group;
	tell_picker(user_data, picker);
}

/* LatticeMediaPicker::closed: a picture was sent, or the plugin opened
 * another or went away.  Said once more ("closed": true), then forgotten. */
static void
on_picker_closed(
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	LatticeHost *self = user_data;

	tell_picker(self, picker);
	g_signal_handlers_disconnect_by_data(picker, self);
	g_hash_table_remove(self->pickers, lattice_media_picker_get_id(picker));
}

/* The app's: a command somebody typed opened it.  It goes to the clients
 * without the library that follow the plugins; those with it have their
 * own plugins, and their own pickers. */
static void
on_media_picker(
	LatticeApp         *app,
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	LatticeHost *self = user_data;

	(void)app;
	if (!self->plugins || self->peer->locked)
		return;
	g_hash_table_replace(self->pickers, g_strdup(lattice_media_picker_get_id(picker)), g_object_ref(picker));
	g_signal_connect(picker, "group-changed", G_CALLBACK(on_picker_group), self);
	g_signal_connect(picker, "closed", G_CALLBACK(on_picker_closed), self);
	tell_picker(self, picker);
}

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree gchar *mimetype = NULL;
	GError *error = NULL;
	g_autoptr(GBytes) bytes = lattice_media_picker_load_preview_finish(LATTICE_MEDIA_PICKER(source), result, &mimetype,
	                                                                   &error);
	JsonObject *object;
	g_autofree gchar *text = NULL;
	gsize size;
	const guchar *data;

	if (bytes == NULL)
	{
		answer(user_data, FALSE, error);
		return;
	}
	data = g_bytes_get_data(bytes, &size);
	text = g_base64_encode(data, size);
	object = json_object_new();
	lattice_ipc_set_string(object, "mimetype", mimetype);
	json_object_set_string_member(object, "data", text);
	lattice_ipc_call_return(user_data, object);
}

static void
on_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	gboolean ok = lattice_media_picker_choose_finish(LATTICE_MEDIA_PICKER(source), result, &error);

	answer(user_data, ok, error);
}

static void
run_picker(
	LatticeHost    *self,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *group = lattice_ipc_get_string(params, "group");
	LatticeMediaPicker *picker = id != NULL ? g_hash_table_lookup(self->pickers, id) : NULL;
	LatticeMediaPickerItem *item;
	GError *error = NULL;

	if (picker == NULL)
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "this picker is closed");
		return;
	}
	if (strcmp(method, "picker.close") == 0)
	{
		g_signal_handlers_disconnect_by_data(picker, self);
		lattice_media_picker_close(picker);
		g_hash_table_remove(self->pickers, id);
		lattice_ipc_call_return(call, NULL);
		return;
	}
	if (strcmp(method, "picker.more") == 0)
	{
		gboolean ok = lattice_media_picker_load_more(picker, group, &error);

		answer(call, ok, error);
		return;
	}
	item = lattice_media_picker_lookup(picker, group, (guint)CLAMP(lattice_ipc_get_int(params, "position", 0), 0,
	                                                               G_MAXINT));
	if (item == NULL)
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no such picture");
	else if (strcmp(method, "picker.preview") == 0)
		lattice_media_picker_load_preview_async(picker, item, lattice_ipc_call_get_cancellable(call), on_preview, call);
	else if (strcmp(method, "picker.choose") == 0)
		lattice_media_picker_choose_async(picker, item, NULL, on_chosen, call);
	else if (strcmp(method, "picker.act") == 0)
	{
		const gchar * const *actions = lattice_media_picker_item_get_actions(item);
		const gchar *name = lattice_ipc_get_string(params, "name");
		guint i;

		/* by name: the card may have changed since the client drew it */
		for (i = 0; name != NULL && actions != NULL && actions[i] != NULL && strcmp(actions[i], name) != 0; i++)
			;
		if (name == NULL || actions == NULL || actions[i] == NULL)
			refuse(call, LATTICE_ERROR_INVALID, "this cannot be done with it");
		else
		{
			gboolean ok = lattice_media_picker_act(picker, item, i, &error);

			answer(call, ok, error);
		}
	}
	else
		refuse(call, LATTICE_ERROR_INVALID, "no such method");
}

/* ── the options ─────────────────────────────────────────────────────── */

static JsonObject *
describe_option(
	LatticeConfig             *config,
	const LatticeConfigOption *option
){
	JsonObject *o = json_object_new();
	g_autofree gchar *title = lattice_config_option_get_title(option);
	g_auto(GStrv) choices = lattice_config_option_get_choices(option);

	json_object_set_string_member(o, "key", option->key);
	lattice_ipc_set_enum(o, "type", LATTICE_TYPE_CONFIG_TYPE, (gint)option->type);
	lattice_ipc_set_enum(o, "flags", LATTICE_TYPE_CONFIG_FLAGS, (gint)option->flags);
	lattice_ipc_set_string(o, "title", title);
	lattice_ipc_set_string(o, "doc", option->doc);
	json_object_set_array_member(o, "choices", strings(choices));
	json_object_set_boolean_member(o, "set", lattice_config_is_set(config, option->key));
	switch (option->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		json_object_set_boolean_member(o, "value", lattice_config_get_boolean(config, option->key));
		break;
	case LATTICE_CONFIG_TYPE_INT:
		json_object_set_int_member(o, "value", lattice_config_get_int(config, option->key));
		json_object_set_int_member(o, "min", option->min);
		json_object_set_int_member(o, "max", option->max);
		break;
	case LATTICE_CONFIG_TYPE_STRING_LIST:
	{
		g_auto(GStrv) list = lattice_config_get_string_list(config, option->key);

		json_object_set_array_member(o, "value", strings(list));
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING:
	case LATTICE_CONFIG_TYPE_ENUM:
	{
		g_autofree gchar *text = lattice_config_get_string(config, option->key);

		lattice_ipc_set_string(o, "value", text != NULL ? text : "");
		break;
	}
	case LATTICE_CONFIG_TYPE_SECTION:
	default:
		break;
	}
	return o;
}

static void
run_config(
	LatticeHost    *self,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeConfig *config = lattice_app_get_config(app_of(self));
	const gchar *key = lattice_ipc_get_string(params, "key");
	const LatticeConfigOption *option;
	const gchar *text;
	GError *error = NULL;
	gboolean ok = FALSE;
	guint i;

	if (strcmp(method, "config.list") == 0)
	{
		JsonObject *o = json_object_new();
		JsonArray *list = json_array_new();

		for (i = 0; i < lattice_config_schema_get_n_options(); i++)
		{
			option = lattice_config_schema_get_option(i);
			if (lattice_config_option_is_for_this_system(option))
				json_array_add_object_element(list, describe_option(config, option));
		}
		json_object_set_array_member(o, "options", list);
		lattice_ipc_set_string(o, "path", lattice_config_get_save_path(config));
		lattice_ipc_call_return(call, o);
		return;
	}
	option = key != NULL ? lattice_config_schema_lookup(key) : NULL;
	if (strcmp(method, "config.set") != 0 || option == NULL || option->type == LATTICE_CONFIG_TYPE_SECTION)
	{
		refuse(call, LATTICE_ERROR_NOT_FOUND, "no such option");
		return;
	}
	/* as text, whatever its type: what the schema checks */
	text = lattice_ipc_get_string(params, "value");
	if (option->type != LATTICE_CONFIG_TYPE_STRING_LIST && !lattice_config_option_validate(option, text != NULL ? text : "",
	                                                                                     &error))
	{
		answer(call, FALSE, error);
		return;
	}
	/* where messages go to a model: its own questions, one after the
	 * other, each agreed to by itself ("agreed": how many were) */
	{
		g_autoptr(LatticeAiConfirmation) ai = lattice_ai_confirmation_for_change(config, key, text);
		guint agreed = (guint)CLAMP(lattice_ipc_get_int(params, "agreed", 0), 0, 16);

		if (ai != NULL && agreed < lattice_ai_confirmation_get_n_steps(ai))
		{
			lattice_ipc_call_fail(call, g_error_new(LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION, "%s %s",
			                                        lattice_ai_confirmation_get_heading(ai, agreed),
			                                        lattice_ai_confirmation_get_body(ai, agreed)));
			return;
		}
		if (ai != NULL)
			lattice_ai_confirmation_accept(ai, config);
	}
	if (!lattice_ipc_get_bool(params, "confirmed"))
	{
		g_auto(GStrv) list = lattice_ipc_get_strv(params, "values");
		g_autofree gchar *joined = list != NULL ? g_strjoinv(",", list) : NULL;

		if (lattice_config_needs_confirmation(config, key, joined != NULL ? joined : text))
		{
			lattice_ipc_call_fail(call, g_error_new(LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
			                                        "This lowers a protection. %s", option->doc != NULL ? option->doc : ""));
			return;
		}
	}
	switch (option->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		ok = lattice_config_set_boolean(config, key, g_strcmp0(text, "true") == 0, &error);
		break;
	case LATTICE_CONFIG_TYPE_INT:
		ok = lattice_config_set_int(config, key, g_ascii_strtoll(text != NULL ? text : "", NULL, 10), &error);
		break;
	case LATTICE_CONFIG_TYPE_STRING_LIST:
	{
		static const gchar *const none[] = { NULL };
		g_auto(GStrv) list = lattice_ipc_get_strv(params, "values");

		ok = lattice_config_set_string_list(config, key, list != NULL ? (const gchar * const *)list : none, &error);
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING:
	case LATTICE_CONFIG_TYPE_ENUM:
	case LATTICE_CONFIG_TYPE_SECTION:
	default:
		ok = lattice_config_set_string(config, key, text != NULL ? text : "", &error);
		break;
	}
	/* the other clients read the file again when it changed */
	if (ok)
		lattice_config_save_in_background(config);
	answer(call, ok, error);
}

/* ── a homeserver's ways of signing in ───────────────────────────────── */

static void
on_probed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	g_autoptr(LatticeHomeserver) server = lattice_account_manager_probe_finish(LATTICE_ACCOUNT_MANAGER(source), result,
	                                                                           &error);
	JsonObject *o;
	JsonArray *list;
	GListModel *providers;
	guint i;

	if (server == NULL)
	{
		answer(user_data, FALSE, error);
		return;
	}
	o = json_object_new();
	list = json_array_new();
	providers = lattice_homeserver_get_identity_providers(server);
	lattice_ipc_set_string(o, "url", lattice_homeserver_get_base_url(server));
	lattice_ipc_set_string(o, "name", lattice_homeserver_get_server_name(server));
	json_object_set_boolean_member(o, "password", lattice_homeserver_supports_password(server));
	json_object_set_boolean_member(o, "sso", lattice_homeserver_supports_sso(server));
	json_object_set_boolean_member(o, "oidc", lattice_homeserver_supports_oidc(server));
	json_object_set_boolean_member(o, "qr", lattice_homeserver_supports_qr_login(server));
	for (i = 0; providers != NULL && i < g_list_model_get_n_items(providers); i++)
	{
		g_autoptr(LatticeIdentityProvider) provider = g_list_model_get_item(providers, i);
		JsonObject *p = json_object_new();

		lattice_ipc_set_string(p, "id", lattice_identity_provider_get_id(provider));
		lattice_ipc_set_string(p, "name", lattice_identity_provider_get_name(provider));
		json_array_add_object_element(list, p);
	}
	json_object_set_array_member(o, "providers", list);
	lattice_ipc_call_return(user_data, o);
}

/* ── texts ───────────────────────────────────────────────────────────── */

static void
on_scanned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	g_autoptr(GBytes) payload = lattice_qr_decode_finish(result, &error);
	g_autofree gchar *text = NULL;
	JsonObject *object;
	gconstpointer data;
	gsize size;

	(void)source;
	if (payload == NULL)
	{
		answer(user_data, FALSE, error);
		return;
	}
	data = g_bytes_get_data(payload, &size);
	text = g_base64_encode(data, size);
	object = json_object_new();
	json_object_set_string_member(object, "payload", text);
	lattice_ipc_call_return(user_data, object);
}

static void
run_text(
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *text = lattice_ipc_get_string(params, "text");
	const gchar *binary = lattice_ipc_get_string(params, "payload");
	JsonObject *object;
	GError *error = NULL;

	if (strcmp(method, "text.qr") == 0 && (text != NULL || binary != NULL))
	{
		/* a verification's code is bytes, not text */
		gsize length = 0;
		guchar *bytes = binary != NULL ? g_base64_decode(binary, &length) : NULL;
		g_autoptr(GBytes) payload = binary != NULL ? g_bytes_new_take(bytes, length) : g_bytes_new(text, strlen(text));
		guint width = 0;
		g_autoptr(GBytes) modules = lattice_qr_encode(payload, &width, &error);
		g_autofree gchar *encoded = NULL;
		gconstpointer data;
		gsize size;

		if (modules == NULL)
		{
			answer(call, FALSE, error);
			return;
		}
		data = g_bytes_get_data(modules, &size);
		encoded = g_base64_encode(data, size);
		object = json_object_new();
		json_object_set_string_member(object, "modules", encoded);
		json_object_set_int_member(object, "width", width);
		lattice_ipc_call_return(call, object);
	}
	/* a picture in memory: a camera's never has to touch the disk */
	else if (strcmp(method, "text.scan") == 0 && lattice_ipc_get_string(params, "data") != NULL)
	{
		gsize size = 0;
		guchar *data = g_base64_decode(lattice_ipc_get_string(params, "data"), &size);
		g_autoptr(GBytes) image = g_bytes_new_take(data, size);

		lattice_qr_decode_image_async(image, lattice_ipc_call_get_cancellable(call), on_scanned, call);
	}
	else if (strcmp(method, "text.copy") == 0)
	{
		g_autofree gchar *copy =
			lattice_message_copy_text(text, lattice_ipc_get_string(params, "html"),
			                          (LatticeCopyFormat)lattice_ipc_get_enum(params, "format",
			                                                                  LATTICE_TYPE_COPY_FORMAT,
			                                                                  LATTICE_COPY_FORMAT_PLAIN));

		object = json_object_new();
		lattice_ipc_set_string(object, "text", copy);
		lattice_ipc_call_return(call, object);
	}
	else
		refuse(call, LATTICE_ERROR_INVALID, "no such method");
}

/* ── one client's ────────────────────────────────────────────────────── */

static gboolean
host_idle(
	gpointer user_data
){
	LatticeHost *self = user_data;
	LatticeIpcLink *link = self->peer->link;
	GHashTableIter it;
	gpointer key;

	self->idle = 0;
	if (self->board_new && self->board)
		lattice_ipc_link_notify(link, "board.changed", describe_board(self));
	if (self->room_new && self->room != NULL)
		lattice_ipc_link_notify(link, "board.room_changed", describe_room_widgets(self));
	if (self->folders_new && self->folders)
		lattice_ipc_link_notify(link, "folders.changed", describe_folders(self));
	if (self->plugins_new && self->plugins)
		lattice_ipc_link_notify(link, "plugins.changed", describe_plugins(self));
	g_hash_table_iter_init(&it, self->widgets_new);
	while (g_hash_table_iter_next(&it, &key, NULL))
	{
		JsonObject *params = json_object_new();

		json_object_set_object_member(params, "widget", describe_widget(key));
		lattice_ipc_link_notify(link, "widget.changed", params);
	}
	g_hash_table_remove_all(self->widgets_new);
	self->board_new = self->room_new = self->folders_new = self->plugins_new = FALSE;
	return G_SOURCE_REMOVE;
}

static void
on_folders_changed(
	gpointer source,
	gpointer user_data
){
	LatticeHost *self = user_data;

	(void)source;
	self->folders_new = TRUE;
	host_soon(self);
}

static void
on_plugins_changed(
	gpointer source,
	gpointer user_data
){
	LatticeHost *self = user_data;

	(void)source;
	self->plugins_new = TRUE;
	host_soon(self);
}

/* What a plugin's command answered with "show": text for a window. */
static void
on_plugin_show(
	LatticeApp  *app,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *text,
	gpointer     user_data
){
	LatticeHost *self = user_data;
	JsonObject *params;

	(void)app;
	if (!self->plugins || self->peer->locked)
		return;
	params = json_object_new();
	lattice_ipc_set_string(params, "id", plugin_id);
	lattice_ipc_set_string(params, "title", title);
	lattice_ipc_set_string(params, "text", text);
	lattice_ipc_link_notify(self->peer->link, "plugins.show", params);
}

LatticeHost *
lattice_daemon_host_new(
	LatticePeer *peer
){
	LatticeHost *self = g_new0(LatticeHost, 1);

	self->peer = peer;
	self->games = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, play_free);
	self->widgets = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
	self->widgets_new = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
	self->pickers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	return self;
}

/* The first time a client asks for anything here: a client with the
 * library never does, and costs nothing. */
static void
follow(
	LatticeHost *self
){
	LatticeApp *app = app_of(self);

	if (self->followed)
		return;
	self->followed = TRUE;
	g_signal_connect(lattice_app_get_dashboard(app), "changed", G_CALLBACK(on_dashboard_changed), self);
	g_signal_connect(lattice_app_get_dashboard(app), "room-widgets-changed", G_CALLBACK(on_room_widgets_changed), self);
	if (lattice_app_get_smart_folders(app) != NULL)
		g_signal_connect(lattice_app_get_smart_folders(app), "changed", G_CALLBACK(on_folders_changed), self);
	g_signal_connect(lattice_app_get_plugins(app), "loaded", G_CALLBACK(on_plugins_changed), self);
	g_signal_connect(app, "plugin-media-picker", G_CALLBACK(on_media_picker), self);
	g_signal_connect(app, "plugin-show", G_CALLBACK(on_plugin_show), self);
}

void
lattice_daemon_host_free(
	LatticeHost *self
){
	GHashTableIter it;
	gpointer value;

	g_clear_handle_id(&self->idle, g_source_remove);
	if (self->followed)
	{
		LatticeApp *app = app_of(self);

		g_signal_handlers_disconnect_by_data(lattice_app_get_dashboard(app), self);
		if (lattice_app_get_smart_folders(app) != NULL)
			g_signal_handlers_disconnect_by_data(lattice_app_get_smart_folders(app), self);
		g_signal_handlers_disconnect_by_data(lattice_app_get_plugins(app), self);
		g_signal_handlers_disconnect_by_data(app, self);
	}
	g_hash_table_iter_init(&it, self->widgets);
	while (g_hash_table_iter_next(&it, &value, NULL))
		drop_widget(self, value);
	g_hash_table_iter_init(&it, self->pickers);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		g_signal_handlers_disconnect_by_data(value, self);
		lattice_media_picker_close(value);
	}
	follow_board(self, NULL);
	g_free(self->room);
	g_hash_table_unref(self->games);
	g_hash_table_unref(self->widgets);
	g_hash_table_unref(self->widgets_new);
	g_hash_table_unref(self->pickers);
	g_free(self);
}

/* ── the methods ─────────────────────────────────────────────────────── */

void
lattice_daemon_host_run(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *method = lattice_ipc_call_get_method(call);
	LatticeHost *self = peer->host;

	if (peer->locked && !g_str_has_suffix(method, ".close"))
	{
		refuse(call, LATTICE_ERROR_DENIED, "lattice is locked");
		return;
	}
	if (strcmp(method, "account.probe") == 0)
	{
		lattice_account_manager_probe_async(lattice_app_get_accounts(app_of(self)),
		                                    lattice_ipc_get_string(params, "homeserver"),
		                                    lattice_ipc_call_get_cancellable(call), on_probed, call);
		return;
	}
	if (g_str_has_prefix(method, "text."))
	{
		run_text(method, call, params);
		return;
	}
	follow(self);
	if (g_str_has_prefix(method, "play."))
		run_play(self, watch, method, call, params);
	else if (g_str_has_prefix(method, "board."))
		run_board(self, method, call, params);
	else if (g_str_has_prefix(method, "folders."))
		run_folders(self, method, call, params);
	else if (g_str_has_prefix(method, "plugins."))
		run_plugins(self, method, call, params);
	else if (g_str_has_prefix(method, "picker."))
		run_picker(self, method, call, params);
	else
		run_config(self, method, call, params);
}
