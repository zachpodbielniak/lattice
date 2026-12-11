/* lattice-tui-poll.c - polls, locations and live locations in the terminal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only, from liblattice's decisions:
 *
 *   - under a POLL row's question: one line per answer, numbered for
 *     /vote N, with the own vote marked ((•) / [x]), the library's label
 *     (counts and percentages only while results are visible) and a bar
 *     (lattice_poll_format_bar()), then the library's summary and the
 *     commands that apply (/vote N, /endpoll);
 *   - under a LOCATION row: the coordinates and the OpenStreetMap link as
 *     text (a terminal never fetches a map; the user may open the link);
 *   - the line above the composer, when nobody is typing: the room's
 *     running live-location shares (the newest, and how many more), with
 *     "/location stop" for our own.
 *
 * Polls, locations and live shares are sent with /poll, /vote, /endpoll
 * and /location, which liblattice's chat controller runs.
 */

#include "lattice-tui-private.h"

#include <string.h>

/* Cells of a poll bar. */
#define BAR_CELLS (12)

/* Under a POLL, LOCATION or GAME row: its extra lines (nothing for other rows). */
void
lattice_tui_poll_lines(
	LatticeTuiBackend   *self,
	LatticeTimelineItem *item,
	gint                 width,
	gint                 gutter,
	GPtrArray           *out
){
	LatticeTimelineItemKind kind;

	(void)self;
	kind = lattice_timeline_item_get_kind(item);
	if (kind == LATTICE_TIMELINE_ITEM_KIND_POLL)
	{
		LatticePoll *poll = lattice_timeline_item_get_poll(item);
		GListModel *answers;
		g_autofree gchar *summary = NULL;
		gboolean multi;
		guint i;

		if (poll == NULL)
		{
			TuiLine *line = lattice_tui_line_new(gutter);

			lattice_tui_line_add(line, "loading the poll\xe2\x80\xa6", A_NORMAL, PAIR_DIM);
			g_ptr_array_add(out, line);
			return;
		}
		multi = lattice_poll_get_max_selections(poll) > 1;
		answers = lattice_poll_get_answers(poll);
		for (i = 0; i < g_list_model_get_n_items(answers); i++)
		{
			g_autoptr(LatticePollAnswer) answer = g_list_model_get_item(answers, i);
			g_autofree gchar *label = lattice_poll_dup_answer_label(poll, answer);
			g_autofree gchar *num = g_strdup_printf("%2u. ", i + 1);
			g_autofree gchar *cut = NULL;
			TuiLine *line = lattice_tui_line_new(gutter);
			gboolean selected = lattice_poll_answer_get_selected(answer);
			gint room;

			lattice_tui_line_add(line, num, A_NORMAL, PAIR_DIM);
			lattice_tui_line_add(line, selected ? (multi ? "[x] " : "(\xe2\x80\xa2) ") : (multi ? "[ ] " : "( ) "),
			                     selected ? A_BOLD : A_NORMAL, selected ? PAIR_ACCENT : PAIR_DIM);
			if (lattice_poll_get_results_visible(poll))
			{
				g_autofree gchar *bar = lattice_poll_format_bar(lattice_poll_answer_get_percent(answer), BAR_CELLS);

				lattice_tui_line_add(line, bar, A_NORMAL,
				                     lattice_poll_answer_get_winning(answer) ? PAIR_SUCCESS : PAIR_ACCENT);
				lattice_tui_line_add(line, " ", A_NORMAL, PAIR_VIEW);
			}
			room = MAX(8, width - gutter - lattice_tui_line_width(line));
			cut = lattice_tui_ellipsize(label, room);
			lattice_tui_line_add(line, cut, lattice_poll_answer_get_winning(answer) ? A_BOLD : A_NORMAL,
			                     PAIR_VIEW);
			g_ptr_array_add(out, line);
		}
		summary = lattice_poll_dup_summary(poll);
		{
			TuiLine *line = lattice_tui_line_new(gutter);
			g_autoptr(GString) hint = g_string_new(NULL);

			lattice_tui_line_add(line, summary, A_NORMAL, PAIR_DIM);
			if (lattice_poll_can_vote(poll))
				g_string_append(hint, "  \xc2\xb7 /vote N");
			if (lattice_poll_get_can_end(poll))
				g_string_append(hint, "  \xc2\xb7 /endpoll");
			if (hint->len > 0)
				lattice_tui_line_add(line, hint->str, A_NORMAL, PAIR_ACCENT);
			g_ptr_array_add(out, line);
		}
		return;
	}
	if (kind == LATTICE_TIMELINE_ITEM_KIND_GAME)
	{
		/* the terminal shows where a game stands; it is played in GTK */
		LatticeGame *game = lattice_timeline_item_get_game(item);
		g_autofree gchar *status = game != NULL ? lattice_game_dup_status_text(game) : NULL;
		g_autofree gchar *cut = NULL;
		TuiLine *line = lattice_tui_line_new(gutter);

		if (status == NULL)
			return;
		cut = lattice_tui_ellipsize(status, MAX(8, width - gutter));
		lattice_tui_line_add(line, cut, lattice_game_is_own_turn(game) ? A_BOLD : A_NORMAL,
		                     lattice_game_is_own_turn(game) ? PAIR_ACCENT : PAIR_DIM);
		g_ptr_array_add(out, line);
		return;
	}
	if (kind == LATTICE_TIMELINE_ITEM_KIND_LOCATION)
	{
		LatticeLocation *location = lattice_timeline_item_get_location(item);
		TuiLine *line;

		line = lattice_tui_line_new(gutter);
		if (location == NULL)
		{
			lattice_tui_line_add(line, "(this location could not be read)", A_NORMAL, PAIR_DIM);
			g_ptr_array_add(out, line);
			return;
		}
		{
			g_autofree gchar *coords = lattice_location_format_coordinates(location);
			g_autofree gchar *map = lattice_location_dup_map_url(location);
			g_autofree gchar *cut = lattice_tui_ellipsize(map, MAX(8, width - gutter));

			lattice_tui_line_add(line, coords, A_NORMAL, PAIR_DIM);
			g_ptr_array_add(out, line);
			line = lattice_tui_line_new(gutter);
			lattice_tui_line_add(line, cut, A_UNDERLINE, PAIR_LINK);
			g_ptr_array_add(out, line);
		}
	}
}

/* Body prefix of a POLL or LOCATION row ("📊 ", "📍 "), else NULL. */
const gchar *
lattice_tui_poll_prefix(
	LatticeTimelineItem *item
){
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_POLL:
		return "\xf0\x9f\x93\x8a ";
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
		return "\xf0\x9f\x93\x8d ";
	case LATTICE_TIMELINE_ITEM_KIND_GAME:
		return "\xf0\x9f\x8e\xae ";
	default:
		return NULL;
	}
}

static void
on_shares_changed(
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
	lattice_tui_queue_redraw(user_data);
}

/*
 * lattice_tui_live_line:
 *
 * The room's running live-location shares as one line, or NULL.
 */
gchar *
lattice_tui_live_line(
	LatticeTuiBackend *self
){
	GListModel *shares;
	g_autoptr(LatticeLiveLocation) first = NULL;
	g_autofree gchar *line = NULL;
	gboolean own;
	guint live;
	guint i;
	gint64 now;

	if (self->room_id == NULL || self->thread_root != NULL)
		return NULL;
	shares = lattice_app_get_live_locations(self->app, self->room_id);
	if (shares == NULL)
		return NULL;
	if (g_object_get_data(G_OBJECT(shares), "lattice-tui-watched") == NULL)
	{
		/* redraw when shares come and go (once per model) */
		g_signal_connect_object(shares, "items-changed", G_CALLBACK(on_shares_changed), self, 0);
		g_object_set_data(G_OBJECT(shares), "lattice-tui-watched", GINT_TO_POINTER(1));
	}
	now = g_get_real_time() / 1000;
	live = 0;
	own = FALSE;
	for (i = 0; i < g_list_model_get_n_items(shares); i++)
	{
		g_autoptr(LatticeLiveLocation) share = g_list_model_get_item(shares, i);

		if (!lattice_live_location_is_live_at(share, now))
			continue;
		if (lattice_live_location_get_own(share))
			own = TRUE;
		if (first == NULL)
			first = g_object_ref(share);
		live++;
	}
	if (first == NULL)
		return NULL;
	line = lattice_live_location_describe(first, now);
	return g_strdup_printf("\xf0\x9f\x93\x8d %s%s%s", line,
	                       live > 1 ? (live == 2 ? " (+1 more)" : " (+more)") : "",
	                       own ? "  \xc2\xb7 /location stop" : "");
}
