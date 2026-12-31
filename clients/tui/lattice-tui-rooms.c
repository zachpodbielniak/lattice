/* lattice-tui-rooms.c - the room list pane
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Draws LatticeRoomListModel, two lines a room:
 *
 *   ▌Lattice Dev        18:03
 *   ▌You: Pushing the s…  (2)
 *
 * bold names while unread, mention counts in the error colour, "invite"
 * for invitations.  The blank line before the first room of a group names
 * the group ("Favourites", "People", the user's own; the library's
 * lattice_room_list_model_get_section()), so headers cost no rows.  A
 * collapsed group has no rooms in the list: it is named on the same line
 * before the next shown group, "▸ People 2 · Work", or, after the last
 * room, on the line under it (/groups collapse|expand name).  The model orders and filters (the "/" filter calls
 * lattice_room_list_model_set_filter_text()); this file only scrolls the
 * selection into view.
 */

#include "lattice-tui-private.h"

#define ROOM_ROWS (2)

/*
 * group_line:
 *
 * " ▸ People 2 · ▸ Rooms 5 · Work": the collapsed groups after @after (a
 * shown group, NULL from the start) up to @upto (the next shown group,
 * last; NULL to the end).  NULL when there is nothing to say.
 */
static gchar *
group_line(
	LatticeTuiBackend *self,
	const gchar       *after,
	const gchar       *upto
){
	g_autoptr(GListModel) present = lattice_room_list_model_list_present_groups(self->rooms);
	GString *out = g_string_new(NULL);
	gboolean on = (after == NULL);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(present); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(present, i);
		const gchar *id = lattice_room_group_get_id(group);
		guint n = 0;

		if (!on)
		{
			on = g_strcmp0(id, after) == 0;
			continue;
		}
		if (g_strcmp0(id, upto) == 0)
			break;
		if (!lattice_room_list_model_get_group_folded(self->rooms, id))
			continue;
		lattice_room_list_model_get_group_summary(self->rooms, id, &n, NULL, NULL);
		g_string_append_printf(out, "%s\xe2\x96\xb8 %s %u", out->len > 0 ? " \xc2\xb7 " : " ",
		                       lattice_room_group_get_name(group), n);
	}
	if (upto != NULL)
	{
		g_autofree gchar *name = lattice_room_group_name_for_id(upto);

		g_string_append_printf(out, "%s%s", out->len > 0 ? " \xc2\xb7 " : " ", name);
	}
	if (out->len == 0)
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}

static void
draw_room(
	LatticeTuiBackend   *self,
	LatticeRoomListItem *room,
	gint                 y,
	gint                 width,
	gboolean             selected
){
	LatticeRoomFlags flags;
	guint unread;
	guint highlight;
	gshort base;
	gshort dim;
	attr_t name_attr;
	g_autofree gchar *when = NULL;
	g_autofree gchar *badge = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *preview = NULL;
	const gchar *last;
	gint when_w;
	gint badge_w;
	gshort badge_pair;
	const gchar *ai = NULL;
	gint ai_w;

	flags = lattice_room_list_item_get_flags(room);
	unread = lattice_room_list_item_get_unread_count(room);
	highlight = lattice_room_list_item_get_highlight_count(room);
	base = selected ? PAIR_SIDEBAR_SEL : PAIR_SIDEBAR;
	dim = selected ? PAIR_SIDEBAR_SEL_DIM : PAIR_SIDEBAR_DIM;
	lattice_tui_fill(y, 0, ROOM_ROWS, width, base);
	if (selected)
	{
		lattice_tui_draw_text(y, 0, 1, "\xe2\x96\x8c", A_BOLD, PAIR_SIDEBAR_ACCENT);
		lattice_tui_draw_text(y + 1, 0, 1, "\xe2\x96\x8c", A_BOLD, PAIR_SIDEBAR_ACCENT);
	}

	/* line 1: name, then the activity time on the right */
	when = lattice_text_activity_label(lattice_room_list_item_get_last_activity(room), 0, self->time_format);
	when_w = lattice_tui_text_width(when);
	name_attr = (lattice_room_list_item_get_unread(room) || (flags & LATTICE_ROOM_FLAGS_INVITE) != 0) ? A_BOLD : A_NORMAL;
	name = lattice_tui_ellipsize(lattice_room_list_item_get_name(room), width - 3 - when_w - 1);
	lattice_tui_draw_text(y, 2, width - 3, name, name_attr, base);
	/* a direct chat's other person: ● online, ◌ away */
	if (lattice_room_list_item_get_presence(room) == LATTICE_PRESENCE_ONLINE)
		lattice_tui_draw_text(y, 1, 1, "\xe2\x97\x8f", A_BOLD, PAIR_SIDEBAR_ACCENT);
	else if (lattice_room_list_item_get_presence(room) == LATTICE_PRESENCE_UNAVAILABLE)
		lattice_tui_draw_text(y, 1, 1, "\xe2\x97\x8c", A_NORMAL, dim);
	if ((flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0 && lattice_tui_text_width(name) + 4 < width - when_w - 2)
		/* green: everybody in it is verified */
		lattice_tui_draw_text(y, 2 + lattice_tui_text_width(name) + 1, 2, "\xe2\x80\xa2", A_NORMAL,
		                      lattice_room_flags_get_trust(flags) != LATTICE_TRUST_LEVEL_VERIFIED ? dim
		                      : selected ? PAIR_SIDEBAR_SEL_OK : PAIR_SIDEBAR_OK);
	lattice_tui_draw_text(y, width - when_w - 1, when_w, when, A_NORMAL, dim);

	/* line 2: preview, then the badge */
	if ((flags & LATTICE_ROOM_FLAGS_INVITE) != 0)
	{
		badge = g_strdup(" invite ");
		badge_pair = PAIR_BADGE;
	}
	else if (highlight > 0)
	{
		badge = highlight > 99 ? g_strdup(" @99+ ") : g_strdup_printf(" @%u ", highlight);
		badge_pair = PAIR_BADGE_HIGHLIGHT;
	}
	else if (unread > 0)
	{
		badge = unread > 99 ? g_strdup(" 99+ ") : g_strdup_printf(" %u ", unread);
		badge_pair = PAIR_BADGE;
	}
	else if (lattice_room_list_item_get_unread(room))
	{
		/* unread, but nothing that notifies */
		badge = g_strdup("\xe2\x97\x8f");
		badge_pair = selected ? PAIR_SIDEBAR_SEL : PAIR_SIDEBAR_ACCENT;
	}
	else
		badge_pair = PAIR_BADGE;
	badge_w = (badge != NULL) ? lattice_tui_text_width(badge) : 0;
	/* AI triage's guess, left of the badge, until the room is read */
	{
		const gchar *mark = lattice_room_list_item_get_ai_mark(room);

		if (mark != NULL && strstr(mark, "spam") != NULL)
			ai = "spam? ";
		else if (mark != NULL && strstr(mark, "reply") != NULL)
			ai = "reply? ";
	}
	ai_w = (ai != NULL && width > 30) ? lattice_tui_text_width(ai) : 0;
	last = lattice_room_list_item_get_last_message(room);
	if (last == NULL)
		last = lattice_room_list_item_get_topic(room);
	preview = lattice_tui_ellipsize(last != NULL ? last : "", width - 3 - badge_w - ai_w - 1);
	lattice_tui_draw_text(y + 1, 2, width - 3, preview, A_NORMAL, name_attr == A_BOLD ? base : dim);
	if (ai_w > 0)
		lattice_tui_draw_text(y + 1, width - badge_w - ai_w - 1, ai_w, ai, A_BOLD,
		                      strstr(ai, "spam") != NULL ? PAIR_WARNING : dim);
	if (badge != NULL)
		lattice_tui_draw_text(y + 1, width - badge_w - 1, badge_w, badge, A_BOLD, badge_pair);
}

/*
 * lattice_tui_rooms_draw:
 *
 * The pane: a title, the filter line, then as many rooms as fit with the
 * selection kept in view.
 */
void
lattice_tui_rooms_draw(
	LatticeTuiBackend *self,
	gint               width,
	gint               height
){
	GListModel *list;
	guint n;
	gint visible;
	gint i;
	gint y;
	g_autofree gchar *filter_line = NULL;
	g_autofree gchar *title = NULL;

	lattice_tui_fill(0, 0, height, width, PAIR_SIDEBAR);
	{
		/* the space filter, if any, names the space */
		const gchar *space = lattice_room_list_model_get_space(self->rooms);
		LatticeRoomListItem *item = (space != NULL) ? lattice_room_list_model_lookup(self->rooms, space) : NULL;

		title = (item != NULL) ? g_strdup_printf(" lattice \xc2\xb7 %s", lattice_room_list_item_get_name(item))
		                       : g_strdup(" lattice");
	}
	lattice_tui_draw_text(0, 0, lattice_app_get_demo(self->app) ? width - 7 : width, title, A_BOLD, PAIR_SIDEBAR);
	if (lattice_app_get_demo(self->app))
		lattice_tui_draw_text(0, width - 6, 5, "demo", A_NORMAL, PAIR_SIDEBAR_DIM);

	/* the filter line */
	if (self->mode == TUI_MODE_FILTER)
		filter_line = g_strdup_printf(" / %s\xe2\x96\x8f", self->filter->str);
	else if (self->filter->len > 0)
		filter_line = g_strdup_printf(" / %s", self->filter->str);
	else
		filter_line = g_strdup(self->vi ? " / filter rooms" : " M-/ filter rooms");
	lattice_tui_draw_text(1, 0, width, filter_line, self->mode == TUI_MODE_FILTER ? A_BOLD : A_NORMAL,
	                      self->filter->len > 0 || self->mode == TUI_MODE_FILTER ? PAIR_SIDEBAR_ACCENT
	                                                                              : PAIR_SIDEBAR_DIM);

	self->room_rows_y = 3;
	list = G_LIST_MODEL(self->rooms);
	n = g_list_model_get_n_items(list);
	if (n == 0)
	{
		g_autofree gchar *folded = group_line(self, NULL, NULL);

		/* every group with rooms is collapsed: say which */
		if (folded != NULL)
		{
			lattice_tui_draw_text(3, 0, width, folded, A_BOLD, PAIR_SIDEBAR_DIM);
			return;
		}
		lattice_tui_draw_text(3, 1, width - 2,
		                      lattice_room_list_model_get_n_rooms(self->rooms) > 0 ? "No match" : "No rooms yet",
		                      A_NORMAL, PAIR_SIDEBAR_DIM);
		if (lattice_room_list_model_get_n_rooms(self->rooms) == 0)
			lattice_tui_draw_text(4, 1, width - 2, "Try: lattice --demo", A_NORMAL, PAIR_SIDEBAR_DIM);
		return;
	}

	/* keep the selection on screen */
	visible = MAX(1, (height - self->room_rows_y) / (ROOM_ROWS + 1));
	self->room_sel = CLAMP(self->room_sel, 0, (gint)n - 1);
	if (self->room_sel < self->room_top)
		self->room_top = self->room_sel;
	if (self->room_sel >= self->room_top + visible)
		self->room_top = self->room_sel - visible + 1;
	self->room_top = CLAMP(self->room_top, 0, MAX(0, (gint)n - visible));

	y = self->room_rows_y;
	for (i = self->room_top; i < (gint)n && y + ROOM_ROWS <= height; i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(list, (guint)i);
		guint start = 0;
		const gchar *group = lattice_room_list_model_get_section(self->rooms, (guint)i, &start, NULL);

		/* a group starts here: its name on the blank line above, after the
		 * collapsed groups between it and the group above */
		if (group != NULL && start == (guint)i)
		{
			const gchar *above = NULL;
			g_autofree gchar *line = NULL;

			if (i > 0)
			{
				g_autoptr(LatticeRoomListItem) prev = g_list_model_get_item(list, (guint)i - 1);

				above = lattice_room_list_model_get_group_id(self->rooms, lattice_room_list_item_get_room_id(prev));
			}
			line = group_line(self, above, group);
			lattice_tui_draw_text(y - 1, 0, width, line, A_BOLD, PAIR_SIDEBAR_DIM);
		}
		draw_room(self, room, y, width, i == self->room_sel);
		y += ROOM_ROWS + 1;
		/* after the last room: the collapsed groups that follow it */
		if (i == (gint)n - 1 && y - 1 < height)
		{
			g_autofree gchar *line = group_line(self, group, NULL);

			if (line != NULL)
				lattice_tui_draw_text(y - 1, 0, width, line, A_BOLD, PAIR_SIDEBAR_DIM);
		}
	}
}

/*
 * lattice_tui_rooms_move:
 *
 * j/k, arrows, Alt+n/p: the next or previous room, opened at once.
 */
void
lattice_tui_rooms_move(
	LatticeTuiBackend *self,
	gint               delta
){
	guint n;

	n = g_list_model_get_n_items(G_LIST_MODEL(self->rooms));
	if (n == 0)
		return;
	self->room_sel = CLAMP(self->room_sel + delta, 0, (gint)n - 1);
	/* moving onto a smart folder does not open it (Enter does) */
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(self->rooms), (guint)self->room_sel);

		if (lattice_room_list_item_get_smart_folder_id(room) != NULL)
		{
			lattice_tui_queue_redraw(self);
			return;
		}
	}
	lattice_tui_rooms_open_selected(self);
}

void
lattice_tui_rooms_open_selected(
	LatticeTuiBackend *self
){
	g_autoptr(LatticeRoomListItem) room = NULL;
	guint n;

	n = g_list_model_get_n_items(G_LIST_MODEL(self->rooms));
	if (n == 0)
		return;
	self->room_sel = CLAMP(self->room_sel, 0, (gint)n - 1);
	room = g_list_model_get_item(G_LIST_MODEL(self->rooms), (guint)self->room_sel);
	/* a smart folder opens in the query pane (the library marks it seen) */
	if (lattice_room_list_item_get_smart_folder_id(room) != NULL)
	{
		if (self->commands != NULL)
			lattice_commands_open_smart_folder(self->commands, lattice_room_list_item_get_smart_folder_id(room));
		return;
	}
	lattice_tui_open_room(self, lattice_room_list_item_get_room_id(room));
}

/*
 * lattice_tui_rooms_click:
 *
 * A mouse click at screen row @y in the pane: opens the room drawn there.
 *
 * Returns: %TRUE if a room was hit
 */
gboolean
lattice_tui_rooms_click(
	LatticeTuiBackend *self,
	gint               y
){
	gint index;
	guint n;

	if (y < self->room_rows_y)
		return FALSE;
	index = self->room_top + (y - self->room_rows_y) / (ROOM_ROWS + 1);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->rooms));
	if (index < 0 || index >= (gint)n)
		return FALSE;
	self->room_sel = index;
	lattice_tui_rooms_open_selected(self);
	return TRUE;
}

/*
 * lattice_tui_rooms_first_openable:
 *
 * The position of the first room that is no invitation (invitations sort
 * first, and opening one at start-up is no welcome), else 0.
 */
gint
lattice_tui_rooms_first_openable(
	LatticeTuiBackend *self
){
	GListModel *list = G_LIST_MODEL(self->rooms);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(list, i);

		/* not an invitation, nor a smart folder (no room behind it) */
		if (!(lattice_room_list_item_get_flags(room) & (LATTICE_ROOM_FLAGS_INVITE | LATTICE_ROOM_FLAGS_SMART_FOLDER)))
			return (gint)i;
	}
	return 0;
}
