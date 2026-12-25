/* lattice-lrg-info.c - the room's panel at the window's right edge
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What GTK's room info pane is: who and what the room is, Favourite, the
 * ways to its people, threads, pins, files and settings, and the user's
 * widgets for it.  All of it is the library's LatticeRoomSidebar; this file
 * draws it and does what is clicked.  It is about the room of the focused
 * pane and follows the focus.
 *
 * A window without the space for it shows none, and the room's page
 * (lattice-lrg-room.c) instead when it is asked for.
 *
 * As on the dashboard only widgets that were drawn are told that they are
 * seen: under the lock, or scrolled away, none asks a server for anything.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <raylib.h>
#include <stdlib.h>
#include <string.h>

#define PAD         (16.0f)
#define BAR         (46.0f)
#define AVATAR      (84.0f)
#define ROW         (34.0f)
#define CARD        (150.0f)
#define CARD_HEAD   (34.0f)
#define TOPIC_LINES (6)
#define TOPIC_CHARS (1000)

enum
{
	HIT_CLOSE,
	HIT_WHO,
	HIT_TOPIC,
	HIT_FAVOURITE,
	HIT_ENTRY,
	HIT_ADD,
	HIT_CARD,
	HIT_SETTINGS,
	HIT_ROW
};

struct _LatticeLrgInfo
{
	LatticeLrgBackend  *self;        /* not counted */
	LatticeLrgView     *view;        /* the shell's */
	LatticeRoomSidebar *room;        /* NULL while it is not shown */
	GListModel         *rooms;       /* the account's that it is of */
	LrgTextLayout      *topic;       /* laid out once, for topic_width */
	gchar              *topic_text;
	gfloat              topic_width;
	LrgPaintFont       *topic_face;  /* the layout has it; not counted */
	gboolean            wanted;      /* the user opened it */
	gboolean            fits;        /* the last layout had space for it */
	gboolean            painted;     /* since the widgets were last told */
	GHashTable         *shown;       /* widgets that are told they are seen */
	GHashTable         *drawn;       /* the ones the last frame had */
	gfloat              scroll;
	gfloat              content;
};

/* ── the widgets that are seen ────────────────────────────────────────── */

static void
settle(
	LatticeLrgInfo *info
){
	GHashTableIter iter;
	gpointer widget;

	g_hash_table_iter_init(&iter, info->shown);
	while (g_hash_table_iter_next(&iter, &widget, NULL))
		if (!g_hash_table_contains(info->drawn, widget))
		{
			g_signal_handlers_disconnect_by_data(widget, info);
			/* a page of it goes on, and says so itself when it closes */
			if (!lattice_lrg_widget_has_page(info->self, widget))
				lattice_widget_instance_set_visible(widget, FALSE);
			g_hash_table_iter_remove(&iter);
		}
	g_hash_table_iter_init(&iter, info->drawn);
	while (g_hash_table_iter_next(&iter, &widget, NULL))
		if (g_hash_table_add(info->shown, g_object_ref(widget)))
		{
			g_signal_connect_swapped(widget, "changed", G_CALLBACK(lattice_lrg_info_wake), info);
			lattice_widget_instance_set_visible(widget, TRUE);
		}
	g_hash_table_remove_all(info->drawn);
}

/* Something it shows is another now. */
void
lattice_lrg_info_wake(
	LatticeLrgInfo *info
){
	lattice_lrg_wake(info->self);
}

/* Whether anybody can see it. */
static gboolean
on_screen(
	LatticeLrgInfo *info
){
	LatticeLrgBackend *self = info->self;

	return info->room != NULL && info->fits && !lattice_lrg_is_locked(self) && !self->hidden &&
	       !(self->has_window && (IsWindowHidden() || IsWindowMinimized()));
}

/* After a frame, when the lock closes and when the window goes. */
void
lattice_lrg_info_settle(
	LatticeLrgBackend *self
){
	LatticeLrgInfo *info = self->info;

	if (info == NULL)
		return;
	if (!on_screen(info))
		g_hash_table_remove_all(info->drawn);
	else if (!info->painted)
		return;
	info->painted = FALSE;
	settle(info);
}

/* A page that showed @widget closed, and told it that nobody looks. */
void
lattice_lrg_info_forget(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget
){
	LatticeLrgInfo *info = self->info;

	if (info == NULL || !g_hash_table_contains(info->shown, widget))
		return;
	g_signal_handlers_disconnect_by_data(widget, info);
	g_hash_table_remove(info->shown, widget);
	lattice_lrg_wake(self);
}

/* ── which room ───────────────────────────────────────────────────────── */

static void
drop_room(
	LatticeLrgInfo *info
){
	GListModel *entries;
	guint i;

	if (info->room == NULL)
		return;
	entries = lattice_room_sidebar_get_entries(info->room);
	for (i = 0; i < g_list_model_get_n_items(entries); i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);

		g_signal_handlers_disconnect_by_data(entry, info);
	}
	g_signal_handlers_disconnect_by_data(lattice_room_sidebar_get_widgets(info->room), info);
	g_signal_handlers_disconnect_by_data(info->room, info);
	g_clear_object(&info->room);
	g_clear_object(&info->rooms);
	g_clear_object(&info->topic);
}

/*
 * lattice_lrg_info_follow:
 *
 * It is about the room of the focused pane, or there is none.  Looked at in
 * every frame; a change places the panels again.
 */
void
lattice_lrg_info_follow(
	LatticeLrgBackend *self
){
	LatticeLrgInfo *info = self->info;
	const gchar *room_id = self->pane->room_id;
	GListModel *entries;
	guint i;

	if (info == NULL)
		return;
	if (!info->wanted || lattice_lrg_is_locked(self))
		room_id = NULL;
	/* the same room of another account is another one */
	if (g_strcmp0(info->room != NULL ? lattice_room_sidebar_get_room_id(info->room) : NULL, room_id) == 0 &&
	    (info->room == NULL || info->rooms == G_LIST_MODEL(self->rooms)))
		return;
	drop_room(info);
	info->scroll = 0.0f;
	if (room_id != NULL)
	{
		info->room = lattice_room_sidebar_new(self->app, room_id);
		info->rooms = g_object_ref(G_LIST_MODEL(self->rooms));
		g_signal_connect_swapped(info->room, "changed", G_CALLBACK(lattice_lrg_info_wake), info);
		g_signal_connect_swapped(lattice_room_sidebar_get_widgets(info->room), "items-changed", G_CALLBACK(lattice_lrg_info_wake), info);
		entries = lattice_room_sidebar_get_entries(info->room);
		for (i = 0; i < g_list_model_get_n_items(entries); i++)
		{
			g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);

			g_signal_connect_swapped(entry, "notify", G_CALLBACK(lattice_lrg_info_wake), info);
		}
	}
	lattice_lrg_shell_relayout(self);
}

/* What it would take of @width. */
static gfloat
width_of(
	LatticeLrgBackend *self,
	gfloat             width
){
	g_autofree gchar *layout = lattice_config_get_string(self->config, "ui.tile_layout");

	return lattice_lrg_info_width(layout, self->panes->len, width, self->look_gap);
}

/*
 * lattice_lrg_info_place:
 * @width: what the panes and it have together
 *
 * Returns: what it takes of that, 0 when it is not shown
 */
gfloat
lattice_lrg_info_place(
	LatticeLrgBackend *self,
	gfloat             width
){
	LatticeLrgInfo *info = self->info;
	gfloat wide;

	if (info == NULL)
		return 0.0f;
	wide = width_of(self, width);
	info->fits = wide > 0.0f;
	return info->room != NULL ? wide : 0.0f;
}

/*
 * lattice_lrg_info_set_shown:
 *
 * Shows it for the focused pane's room, or not.  Where there is no space for
 * it the room's page is shown instead.
 */
void
lattice_lrg_info_set_shown(
	LatticeLrgBackend *self,
	gboolean           shown
){
	LatticeLrgInfo *info = self->info;

	if (info == NULL)
		return;
	if (shown && self->pane->room_id == NULL)
	{
		lattice_lrg_set_status(self, "Open a room first");
		return;
	}
	if (shown && !lattice_lrg_info_is_shown(self) &&
	    (self->width < LATTICE_LRG_NARROW || width_of(self, lrg_widget_get_width(LRG_WIDGET(self->tiles))) <= 0.0f))
	{
		lattice_lrg_open_room_page(self, NULL, "about");
		return;
	}
	info->wanted = shown;
	lattice_lrg_info_follow(self);
	lattice_lrg_wake(self);
}

/* M-x room-info. */
void
lattice_lrg_info_toggle(
	LatticeLrgBackend *self
){
	lattice_lrg_info_set_shown(self, !lattice_lrg_info_is_shown(self));
}

gboolean
lattice_lrg_info_is_shown(
	LatticeLrgBackend *self
){
	return self->info != NULL && self->info->room != NULL && self->info->fits;
}

gboolean
lattice_lrg_info_shows(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	return lattice_lrg_info_is_shown(self) && g_strcmp0(lattice_room_sidebar_get_room_id(self->info->room), room_id) == 0;
}

/* ── drawing ──────────────────────────────────────────────────────────── */

static LrgIcon
icon_of(
	LatticeRoomSidebarEntryKind kind
){
	switch (kind)
	{
	case LATTICE_ROOM_SIDEBAR_ENTRY_INVITE:
		return LRG_ICON_PLUS;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE:
		return LRG_ICON_USER;
	case LATTICE_ROOM_SIDEBAR_ENTRY_THREADS:
		return LRG_ICON_MENU;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PINNED:
		return LRG_ICON_EYE;
	case LATTICE_ROOM_SIDEBAR_ENTRY_FILES:
		return LRG_ICON_FILE;
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS:
		return LRG_ICON_FOLDER;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH:
		return LRG_ICON_SEARCH;
	case LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK:
		return LRG_ICON_UPLOAD;
	case LATTICE_ROOM_SIDEBAR_ENTRY_POLLS:
		return LRG_ICON_CHECK;
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT:
		return LRG_ICON_DOWNLOAD;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS:
		return LRG_ICON_GEAR;
	case LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE:
		return LRG_ICON_ARROW_RIGHT;
	default:
		return LRG_ICON_CHEVRON_RIGHT;
	}
}

/* A line of text in the middle. */
static void
paint_middle(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	const gchar       *text,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             size,
	LrgFace            face,
	const GrlColor    *color
){
	gfloat w = MIN(width, lattice_lrg_label_width(self, text, size, face));

	lattice_lrg_paint_label(self, list, text, x + roundf((width - w) * 0.5f), y, w + 1.0f, size, face, color);
}

/* What the room is, in small signs that go on in the next line; returns
 * where they end. */
static gfloat
paint_facts(
	LatticeLrgInfo *info,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = info->self;
	const gchar *facts[3];
	GrlColor bg = lattice_lrg_color(self->palette.text, 0.08);
	gfloat widths[3];
	guint i;

	facts[0] = lattice_room_sidebar_get_encryption_label(info->room);
	facts[1] = lattice_room_sidebar_get_join_label(info->room);
	facts[2] = lattice_room_sidebar_get_history_label(info->room);
	for (i = 0; i < G_N_ELEMENTS(facts); i++)
		widths[i] = facts[i] != NULL && *facts[i] != '\0'
		            ? MIN(width, lattice_lrg_label_width(self, facts[i], 11.5f, LRG_FACE_REGULAR) + 20.0f) : 0.0f;
	for (i = 0; i < G_N_ELEMENTS(facts);)
	{
		gfloat line = widths[i];
		gfloat at;
		guint end = i + 1;

		while (end < G_N_ELEMENTS(facts) && line + (widths[end] > 0.0f ? 6.0f + widths[end] : 0.0f) <= width)
		{
			line += widths[end] > 0.0f ? 6.0f + widths[end] : 0.0f;
			end++;
		}
		at = x + roundf((width - line) * 0.5f);
		for (; i < end; i++)
		{
			GrlColor c = lattice_lrg_color(i == 0 && lattice_room_sidebar_get_encrypted(info->room) ? self->palette.success
			                               : self->palette.dim, 1.0);

			if (widths[i] <= 0.0f)
				continue;
			lrg_paint_list_rect(list, at, y, widths[i], 22.0f, 11.0f, &bg);
			lattice_lrg_paint_label(self, list, facts[i], at + 10.0f, y + 4.0f, widths[i] - 19.0f, 11.5f, LRG_FACE_REGULAR, &c);
			at += widths[i] + 6.0f;
		}
		if (line > 0.0f)
			y += 28.0f;
	}
	return y;
}

/* The topic is whatever somebody wrote: its beginning, laid out once. */
static LrgTextLayout *
topic_layout(
	LatticeLrgInfo *info,
	const gchar    *topic,
	gfloat          width
){
	LatticeLrgBackend *self = info->self;
	g_autofree gchar *start = NULL;

	if (info->topic != NULL && info->topic_width == width && info->topic_face == self->faces[LRG_FACE_REGULAR] &&
	    strcmp(info->topic_text, topic) == 0)
		return info->topic;
	g_clear_object(&info->topic);
	g_free(info->topic_text);
	info->topic_text = g_strdup(topic);
	info->topic_width = width;
	info->topic_face = self->faces[LRG_FACE_REGULAR];
	start = g_utf8_strlen(topic, -1) > TOPIC_CHARS ? g_utf8_substring(topic, 0, TOPIC_CHARS) : g_strdup(topic);
	info->topic = lrg_text_layout_new(start);
	lrg_text_layout_set_fonts(info->topic, self->faces[LRG_FACE_REGULAR], self->faces[LRG_FACE_BOLD], NULL, self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(info->topic, 13.0f);
	lrg_text_layout_set_width(info->topic, width);
	lrg_text_layout_set_max_lines(info->topic, TOPIC_LINES);
	return info->topic;
}

static gfloat
paint_topic(
	LatticeLrgInfo *info,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = info->self;
	const gchar *topic = lattice_room_sidebar_get_topic(info->room);
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	LrgTextLayout *layout;
	gfloat w = 0.0f;
	gfloat h = 0.0f;

	if (topic == NULL || *topic == '\0')
	{
		if (!lattice_room_sidebar_get_can_set_topic(info->room))
			return y;
		topic = "Add a topic";
	}
	layout = topic_layout(info, topic, width);
	lrg_text_layout_get_size(layout, &w, &h);
	if (lattice_lrg_view_hit(info->view, x - 6.0f, y - 2.0f, width + 12.0f, h + 6.0f, HIT_TOPIC, NULL))
		lattice_lrg_paint_selection(self, list, x - 6.0f, y - 2.0f, width + 12.0f, h + 6.0f, 0.4);
	/* a short one stands in the middle */
	lrg_text_layout_paint(layout, list, w < width && h < 24.0f ? x + roundf((width - w) * 0.5f) : x, y, &dim);
	return y + h + 12.0f;
}

static void
paint_row(
	LatticeLrgInfo *info,
	LrgPaintList   *list,
	LrgIcon         icon,
	const gchar    *label,
	gboolean        enabled,
	gboolean        danger,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gint            id,
	const gchar    *data
){
	LatticeLrgBackend *self = info->self;
	const LatticeLrgPalette *p = &self->palette;
	GrlColor fg = lattice_lrg_color(danger ? p->error : p->text, enabled ? 1.0 : 0.4);
	GrlColor sign = lattice_lrg_color(danger ? p->error : p->dim, enabled ? 1.0 : 0.4);

	if (enabled && lattice_lrg_view_hit(info->view, x - 8.0f, y, width + 16.0f, ROW - 2.0f, id, data))
		lattice_lrg_paint_selection(self, list, x - 8.0f, y, width + 16.0f, ROW - 2.0f, 0.5);
	lrg_paint_list_icon(list, icon, x, y + 8.0f, 16.0f, 1.7f, &sign);
	lattice_lrg_paint_label(self, list, label, x + 28.0f, y + 7.0f, width - 80.0f, 14.0f, LRG_FACE_REGULAR, &fg);
}

static gfloat
paint_entries(
	LatticeLrgInfo *info,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = info->self;
	const LatticeLrgPalette *p = &self->palette;
	GListModel *entries = lattice_room_sidebar_get_entries(info->room);
	gboolean on = lattice_room_sidebar_get_favourite(info->room);
	GrlColor line = lattice_lrg_color(p->highlight, 0.18);
	GrlColor track = lattice_lrg_color(on ? p->accent : p->dim, on ? 0.9 : 0.35);
	GrlColor knob = lattice_lrg_color(on ? p->on_accent : p->text, 1.0);
	guint section = 0;
	guint i;

	paint_row(info, list, on ? LRG_ICON_STAR : LRG_ICON_STAR_OUTLINE, "Favourite", TRUE, FALSE, x, y, width, HIT_FAVOURITE, NULL);
	lrg_paint_list_rect(list, x + width - 34.0f, y + 7.0f, 34.0f, 18.0f, 9.0f, &track);
	lrg_paint_list_circle(list, x + width - (on ? 9.0f : 25.0f), y + 16.0f, 6.5f, &knob);
	y += ROW;
	for (i = 0; i < g_list_model_get_n_items(entries); i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);
		g_autofree gchar *data = g_strdup_printf("%d", (gint)lattice_room_sidebar_entry_get_kind(entry));
		gint count = lattice_room_sidebar_entry_get_count(entry);

		if (lattice_room_sidebar_entry_get_section(entry) != section)
		{
			section = lattice_room_sidebar_entry_get_section(entry);
			lrg_paint_list_rect(list, x, y + 5.0f, width, 1.0f, 0.0f, &line);
			y += 12.0f;
		}
		paint_row(info, list, icon_of(lattice_room_sidebar_entry_get_kind(entry)), lattice_room_sidebar_entry_get_label(entry),
		          lattice_room_sidebar_entry_get_sensitive(entry), lattice_room_sidebar_entry_get_destructive(entry), x, y, width,
		          HIT_ENTRY, data);
		if (count >= 0)
		{
			g_autofree gchar *number = g_strdup_printf("%d", count);
			GrlColor c = lattice_lrg_color(count > 0 ? p->highlight : p->dim, 1.0);
			gfloat w = lattice_lrg_label_width(self, number, 13.0f, LRG_FACE_BOLD);

			lattice_lrg_paint_label(self, list, number, x + width - w, y + 8.0f, w + 1.0f, 13.0f, LRG_FACE_BOLD, &c);
		}
		y += ROW;
	}
	return y;
}

/* One of the user's widgets for the room. */
static void
paint_card(
	LatticeLrgInfo        *info,
	LrgPaintList          *list,
	LatticeWidgetInstance *widget,
	gfloat                 x,
	gfloat                 y,
	gfloat                 width,
	gfloat                 height
){
	LatticeLrgBackend *self = info->self;
	const LatticeLrgPalette *p = &self->palette;
	const gchar *id = lattice_widget_instance_get_id(widget);
	GrlColor bg = lattice_lrg_color(p->text, 0.05);
	GrlColor line = lattice_lrg_color(p->dim, 0.25);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor sign = lattice_lrg_color(p->dim, 1.0);

	lrg_paint_list_rect(list, x, y, width, height, 12.0f, &bg);
	lrg_paint_list_border(list, x, y, width, height, 12.0f, 1.0f, &line);
	(void)lattice_lrg_view_hit(info->view, x, y, width - 40.0f, CARD_HEAD, HIT_CARD, id);
	if (lattice_lrg_view_hit(info->view, x + width - 36.0f, y + 4.0f, 28.0f, 26.0f, HIT_SETTINGS, id))
		lattice_lrg_paint_selection(self, list, x + width - 36.0f, y + 4.0f, 28.0f, 26.0f, 0.5);
	lrg_paint_list_icon(list, LRG_ICON_MENU, x + width - 30.0f, y + 9.0f, 16.0f, 1.7f, &sign);
	lattice_lrg_paint_label(self, list, lattice_widget_instance_get_title(widget), x + 12.0f, y + 10.0f, width - 56.0f, 13.5f,
	                        LRG_FACE_BOLD, &fg);
	lattice_lrg_paint_widget(info->view, list, widget, x + 12.0f, y + CARD_HEAD + 4.0f, width - 24.0f, height - CARD_HEAD - 14.0f,
	                         HIT_ROW);
}

static void
info_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgInfo *info = view->data;
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	GListModel *widgets;
	const gchar *alias;
	gfloat top = y + BAR;
	gfloat room = height - BAR - 8.0f;
	gfloat left = x + PAD;
	gfloat inner = width - PAD * 2.0f;
	gfloat at;
	guint i;

	if (info == NULL)
		return;
	info->painted = TRUE;
	lattice_lrg_paint_panel(self, list, x, y, width, height);
	if (info->room == NULL || room < 40.0f)
		return;
	lattice_lrg_paint_label(self, list, "Room info", left, y + 14.0f, inner - 40.0f, 15.0f, LRG_FACE_BOLD, &fg);
	lattice_lrg_paint_button(view, list, LRG_ICON_CROSS, NULL, x + width - PAD - 26.0f, y + 8.0f, 32.0f, 32.0f, FALSE, HIT_CLOSE);
	lattice_lrg_view_tip(view, "Close the room info");

	info->scroll = CLAMP(info->scroll, 0.0f, MAX(0.0f, info->content - room));
	lrg_paint_list_push_clip(list, x, top, width, room);
	view->clip_top = top;
	view->clip_bottom = top + room;
	at = top - info->scroll + 6.0f;
	lattice_lrg_paint_avatar(self, list, lattice_room_sidebar_get_room_id(info->room), lattice_room_sidebar_get_name(info->room),
	                         lattice_room_sidebar_get_avatar_mxc(info->room), x + roundf((width - AVATAR) * 0.5f), at, AVATAR);
	(void)lattice_lrg_view_hit(view, x + (width - AVATAR) * 0.5f, at, AVATAR, AVATAR, HIT_WHO, NULL);
	at += AVATAR + 12.0f;
	paint_middle(self, list, lattice_room_sidebar_get_name(info->room), left, at, inner, 19.0f, LRG_FACE_BOLD, &fg);
	at += 28.0f;
	alias = lattice_room_sidebar_get_alias(info->room);
	if (alias != NULL && *alias != '\0')
	{
		paint_middle(self, list, alias, left, at, inner, 12.0f, LRG_FACE_REGULAR, &dim);
		at += 22.0f;
	}
	at = paint_facts(info, list, left, at + 2.0f, inner);
	at = paint_topic(info, list, left, at + 4.0f, inner);
	at = paint_entries(info, list, left, at + 2.0f, inner);

	/* the user's widgets, for this room or every one */
	at += 14.0f;
	lattice_lrg_paint_label(self, list, "Widgets", left, at + 7.0f, inner - 40.0f, 14.0f, LRG_FACE_BOLD, &fg);
	lattice_lrg_paint_button(view, list, LRG_ICON_PLUS, NULL, x + width - PAD - 28.0f, at, 32.0f, 32.0f, FALSE, HIT_ADD);
	at += 40.0f;
	widgets = lattice_room_sidebar_get_widgets(info->room);
	for (i = 0; i < g_list_model_get_n_items(widgets); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(widgets, i);
		guint rows = 1;
		gfloat h;

		lattice_widget_instance_get_geometry(widget, NULL, NULL, NULL, &rows);
		h = CARD * (gfloat)CLAMP(rows, 1u, 4u);
		if (at + h > top && at < top + room)
		{
			g_hash_table_add(info->drawn, g_object_ref(widget));
			paint_card(info, list, widget, left, at, inner, h);
		}
		at += h + 12.0f;
	}
	info->content = at + info->scroll - top;
	view->clip_top = view->clip_bottom = 0.0f;
	lrg_paint_list_pop_clip(list);
	if (info->content > room)
	{
		GrlColor bar = lattice_lrg_color(p->dim, 0.45);
		gfloat h = MAX(24.0f, room * room / info->content);

		lrg_paint_list_rect(list, x + width - 7.0f, top + (room - h) * info->scroll / (info->content - room), 3.0f, h, 1.5f, &bar);
	}
}

/* ── what it does ─────────────────────────────────────────────────────── */

static void
on_left(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error) && self->app != NULL)
		lattice_lrg_set_status(self, error->message);
}

/* The room that was asked about, of the account it was asked for. */
static void
on_leave(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	g_autoptr(LatticeRoom) room = user_data;

	if (yes)
		lattice_room_leave_async(room, NULL, on_left, g_object_ref(self));
}

static void
run_entry(
	LatticeLrgInfo              *info,
	LatticeRoomSidebarEntryKind  kind
){
	LatticeLrgBackend *self = info->self;
	/* what is opened may take the panel, and its room's id, away */
	g_autofree gchar *room_id = g_strdup(lattice_room_sidebar_get_room_id(info->room));

	switch (kind)
	{
	case LATTICE_ROOM_SIDEBAR_ENTRY_INVITE:
		lattice_lrg_open_room_page(self, room_id, "invite");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE:
		lattice_lrg_open_room_page(self, room_id, "people");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS:
		lattice_lrg_open_room_page(self, room_id, "settings");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_THREADS:
		(void)lattice_commands_run(self->commands, "threads");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PINNED:
		(void)lattice_commands_run(self->commands, "pinned-messages");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH:
		(void)lattice_commands_run(self->commands, "search-room");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK:
		(void)lattice_commands_run(self->commands, "copy-room-link");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_FILES:
	case LATTICE_ROOM_SIDEBAR_ENTRY_POLLS:
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS:
		lattice_lrg_open_room_list(self, room_id, kind);
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT:
		lattice_lrg_open_export(self, room_id, NULL);
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE:
	{
		LatticeRoom *room = lattice_app_get_room(self->app, room_id);
		g_autofree gchar *title = g_strdup_printf("Leave %s?", lattice_room_sidebar_get_name(info->room));

		if (room != NULL)
			lattice_lrg_ask_text(self, title, "You will need an invitation to come back to a private room.", "Leave", on_leave,
			                     g_object_ref(room), g_object_unref);
		break;
	}
	default:
		break;
	}
}

static LatticeWidgetInstance *
find_widget(
	LatticeLrgInfo *info,
	const gchar    *id
){
	GListModel *widgets = lattice_room_sidebar_get_widgets(info->room);
	guint i;

	for (i = 0; id != NULL && i < g_list_model_get_n_items(widgets); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(widgets, i);

		if (strcmp(lattice_widget_instance_get_id(widget), id) == 0)
			return g_steal_pointer(&widget);
	}
	return NULL;
}

static gboolean
info_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgInfo *info = view->data;
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit;
	g_autofree gchar *data = NULL;
	g_autofree gchar *room_id = NULL;
	g_autoptr(LatticeWidgetInstance) widget = NULL;
	g_autoptr(GError) error = NULL;

	if (info == NULL || info->room == NULL)
		return FALSE;
	if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_SCROLL)
	{
		info->scroll -= lrg_ui_event_get_scroll_y(event) * 60.0f;
		lattice_lrg_wake(self);
		return TRUE;
	}
	hit = lattice_lrg_view_clicked(view, event);
	if (hit == NULL)
		return lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN;
	data = g_strdup(hit->data);
	room_id = g_strdup(lattice_room_sidebar_get_room_id(info->room));
	switch (hit->id)
	{
	case HIT_CLOSE:
		lattice_lrg_info_set_shown(self, FALSE);
		break;
	case HIT_WHO:
		lattice_lrg_open_room_page(self, room_id, "about");
		break;
	case HIT_TOPIC:
		lattice_lrg_open_room_page(self, room_id, "settings");
		break;
	case HIT_FAVOURITE:
		if (!lattice_room_sidebar_set_favourite(info->room, !lattice_room_sidebar_get_favourite(info->room), &error))
			lattice_lrg_set_status(self, error->message);
		break;
	case HIT_ENTRY:
		run_entry(info, (LatticeRoomSidebarEntryKind)atoi(data));
		break;
	case HIT_ADD:
		lattice_lrg_open_widget_add(self, room_id);
		break;
	case HIT_CARD:
		if ((widget = find_widget(info, data)) != NULL)
			lattice_lrg_open_widget(self, widget);
		break;
	case HIT_SETTINGS:
		if ((widget = find_widget(info, data)) != NULL)
			lattice_lrg_open_widget_settings(self, widget, room_id);
		break;
	case HIT_ROW:
	{
		gchar *space = data != NULL ? strrchr(data, ' ') : NULL;

		if (space == NULL)
			break;
		*space = '\0';
		if ((widget = find_widget(info, data)) != NULL)
			lattice_lrg_widget_do(self, widget, lattice_lrg_widget_action_at(widget, (guint)atoi(space + 1)));
		break;
	}
	default:
		break;
	}
	lattice_lrg_wake(self);
	return TRUE;
}

static const LatticeLrgViewFuncs info_funcs = { NULL, NULL, info_paint, NULL, NULL, info_event };

/* The panel, empty until it is asked for. */
void
lattice_lrg_info_build(
	LatticeLrgBackend *self
){
	LatticeLrgInfo *info = g_new0(LatticeLrgInfo, 1);

	info->self = self;
	info->shown = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
	info->drawn = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
	info->view = lattice_lrg_view_new(self, &info_funcs, info, NULL);
	lrg_widget_set_visible(LRG_WIDGET(info->view), FALSE);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(info->view));
	g_object_unref(info->view);
	self->info = info;
	self->info_view = info->view;
}

/* The window closes.  The view stays the shell's and draws nothing more. */
void
lattice_lrg_info_clear(
	LatticeLrgBackend *self
){
	LatticeLrgInfo *info = g_steal_pointer(&self->info);

	if (info == NULL)
		return;
	g_hash_table_remove_all(info->drawn);
	settle(info);
	drop_room(info);
	if (self->info_view != NULL)
	{
		lrg_widget_set_visible(LRG_WIDGET(self->info_view), FALSE);
		self->info_view->data = NULL;
	}
	self->info_view = NULL;
	g_hash_table_unref(info->shown);
	g_hash_table_unref(info->drawn);
	g_clear_object(&info->topic);
	g_free(info->topic_text);
	g_free(info);
}
