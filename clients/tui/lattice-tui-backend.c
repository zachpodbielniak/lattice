/* lattice-tui-backend.c - the terminal (ncursesw) frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only, like the GTK backend: it draws what LatticeApp holds
 * and calls liblattice to act.  Colours come from the same LatticeTheme
 * the GTK backend uses, read as RGB: on a terminal that can redefine
 * colours they are installed exactly, elsewhere they are mapped to the
 * nearest entry of the xterm 256-colour cube.
 *
 * Layout:
 *
 *   ┌ rooms (ui.tui.room_list_width) ┐ header: room — topic   encrypted
 *   │ lattice                  demo  │ transcript …
 *   │ / filter rooms                 │
 *   │ ▌Lattice Dev          18:03    │
 *   │ ▌You: Pushing the s…   2       │ ↳ reply / ✎ edit banner
 *   │                                │ ❯ composer
 *   status: account │ sync │ room │ theme │ MODE │ ? help
 *
 * The loop is a GMainLoop (the demo's pretend server and future sync run
 * on it) with stdin as a source; input is read with get_wch() so UTF-8
 * arrives as characters.  Model changes queue one redraw on idle.
 *
 * Keys follow ui.tui.keymap (vi: normal and insert modes; emacs: always
 * typing) and are listed by "?" (lattice_tui_help_lines below).
 */

#include "lattice-tui-private.h"

#include <glib-unix.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../clients.h"

/* First colour slot we redefine, above the 16 the user's terminal owns. */
#define COLOR_BASE (16)
#define COLOR_SLOTS (40)

G_DEFINE_FINAL_TYPE(LatticeTuiBackend, lattice_tui_backend, LATTICE_TYPE_BACKEND)

/* ── colours ─────────────────────────────────────────────────────────── */

/*
 * nearest_256:
 *
 * Maps an RGB colour to the closest xterm-256 cube or grey-ramp index.
 */
static gshort
nearest_256(
	guint8 r,
	guint8 g,
	guint8 b
){
	static const guint8 steps[6] = { 0, 95, 135, 175, 215, 255 };
	gint ri;
	gint gi;
	gint bi;
	gint grey;
	gint grey_level;
	glong cube_d;
	glong grey_d;

	ri = (r < 48) ? 0 : (r < 115) ? 1 : (r - 35) / 40;
	gi = (g < 48) ? 0 : (g < 115) ? 1 : (g - 35) / 40;
	bi = (b < 48) ? 0 : (b < 115) ? 1 : (b - 35) / 40;
	cube_d = (glong)(r - steps[ri]) * (r - steps[ri]) + (glong)(g - steps[gi]) * (g - steps[gi]) +
	         (glong)(b - steps[bi]) * (b - steps[bi]);
	grey = (r + g + b) / 3;
	grey_level = (grey > 238) ? 23 : (grey < 8) ? 0 : (grey - 8) / 10;
	grey = 8 + grey_level * 10;
	grey_d = (glong)(r - grey) * (r - grey) + (glong)(g - grey) * (g - grey) + (glong)(b - grey) * (b - grey);
	if (grey_d < cube_d)
		return (gshort)(232 + grey_level);
	return (gshort)(16 + 36 * ri + 6 * gi + bi);
}

/*
 * install_rgb:
 *
 * A curses colour number for an RGB colour: installed exactly in @slot
 * when the terminal can redefine colours, else the nearest of 256.
 */
static gshort
install_rgb(
	guint8 r,
	guint8 g,
	guint8 b,
	gshort slot
){
	if (can_change_color() && COLORS >= COLOR_BASE + COLOR_SLOTS)
	{
		init_color(slot, (gshort)(r * 1000 / 255), (gshort)(g * 1000 / 255), (gshort)(b * 1000 / 255));
		return slot;
	}
	if (COLORS >= 256)
		return nearest_256(r, g, b);
	return -1;
}

static gshort
theme_color(
	LatticeTheme *theme,
	const gchar  *name,
	gshort        slot
){
	guint8 r;
	guint8 g;
	guint8 b;

	if (!lattice_theme_get_rgb(theme, name, &r, &g, &b))
		return -1;
	return install_rgb(r, g, b, slot);
}

/* The average of two theme colours, for the extra sender hues. */
static gshort
theme_mix(
	LatticeTheme *theme,
	const gchar  *a,
	const gchar  *b,
	gshort        slot
){
	guint8 r1, g1, b1, r2, g2, b2;

	if (!lattice_theme_get_rgb(theme, a, &r1, &g1, &b1) || !lattice_theme_get_rgb(theme, b, &r2, &g2, &b2))
		return -1;
	return install_rgb((guint8)((r1 + r2) / 2), (guint8)((g1 + g2) / 2), (guint8)((b1 + b2) / 2), slot);
}

static void
apply_theme(
	LatticeTuiBackend *self
){
	LatticeTheme *t;
	gshort view_bg, view_fg, side_bg, head_bg, accent, dim, success, warning, error, card, link,
	       mention_bg, accent_bg, accent_fg, destructive, popover;
	gshort hues[LATTICE_TEXT_SENDER_HUES];
	guint i;

	if (!has_colors())
		return;
	t = lattice_app_get_theme(self->app);
	view_bg = theme_color(t, "view_bg_color", COLOR_BASE + 0);
	view_fg = theme_color(t, "view_fg_color", COLOR_BASE + 1);
	side_bg = theme_color(t, "sidebar_bg_color", COLOR_BASE + 2);
	head_bg = theme_color(t, "headerbar_bg_color", COLOR_BASE + 3);
	accent = theme_color(t, "accent_color", COLOR_BASE + 4);
	dim = theme_color(t, "lattice_dim_fg", COLOR_BASE + 5);
	success = theme_color(t, "success_color", COLOR_BASE + 6);
	warning = theme_color(t, "warning_color", COLOR_BASE + 7);
	card = theme_color(t, "card_bg_color", COLOR_BASE + 8);
	error = theme_color(t, "error_color", COLOR_BASE + 9);
	link = theme_color(t, "lattice_link", COLOR_BASE + 10);
	mention_bg = theme_color(t, "lattice_mention_bg", COLOR_BASE + 11);
	accent_bg = theme_color(t, "accent_bg_color", COLOR_BASE + 12);
	accent_fg = theme_color(t, "accent_fg_color", COLOR_BASE + 13);
	destructive = theme_color(t, "destructive_bg_color", COLOR_BASE + 14);
	popover = theme_color(t, "popover_bg_color", COLOR_BASE + 15);

	/* the same eight sender colours the GTK stylesheet derives */
	hues[0] = accent;
	hues[1] = success;
	hues[2] = warning;
	hues[3] = error;
	hues[4] = link;
	hues[5] = theme_mix(t, "accent_color", "success_color", COLOR_BASE + 16);
	hues[6] = theme_mix(t, "warning_color", "error_color", COLOR_BASE + 17);
	hues[7] = theme_mix(t, "lattice_link", "warning_color", COLOR_BASE + 18);

	init_pair(PAIR_VIEW, view_fg, view_bg);
	init_pair(PAIR_SIDEBAR, view_fg, side_bg);
	init_pair(PAIR_HEADER, view_fg, head_bg);
	init_pair(PAIR_ACCENT, accent, view_bg);
	init_pair(PAIR_DIM, dim, view_bg);
	init_pair(PAIR_STATUS, view_fg, head_bg);
	init_pair(PAIR_SUCCESS, success, head_bg);
	init_pair(PAIR_WARNING, warning, view_bg);
	init_pair(PAIR_COMPOSER, view_fg, card);
	init_pair(PAIR_ERROR, error, view_bg);
	init_pair(PAIR_LINK, link, view_bg);
	init_pair(PAIR_CODE, accent, card);
	init_pair(PAIR_MENTION, view_fg, mention_bg);
	init_pair(PAIR_SIDEBAR_DIM, dim, side_bg);
	init_pair(PAIR_SIDEBAR_SEL, view_fg, card);
	init_pair(PAIR_SIDEBAR_SEL_DIM, dim, card);
	init_pair(PAIR_BADGE, accent_fg, accent_bg);
	init_pair(PAIR_BADGE_HIGHLIGHT, accent_fg, destructive);
	init_pair(PAIR_SIDEBAR_ACCENT, accent, side_bg);
	init_pair(PAIR_POPUP, view_fg, popover);
	init_pair(PAIR_POPUP_SEL, accent_fg, accent_bg);
	init_pair(PAIR_POPUP_DIM, dim, popover);
	for (i = 0; i < LATTICE_TEXT_SENDER_HUES; i++)
		init_pair((gshort)(PAIR_HUE_0 + (gint)i), hues[i], view_bg);
}

/* ── redraws and status ──────────────────────────────────────────────── */

static void draw(LatticeTuiBackend *self);

static gboolean
redraw_idle(
	gpointer user_data
){
	LatticeTuiBackend *self;

	self = LATTICE_TUI_BACKEND(user_data);
	self->redraw_id = 0;
	draw(self);
	return G_SOURCE_REMOVE;
}

void
lattice_tui_queue_redraw(
	LatticeTuiBackend *self
){
	if (self->redraw_id == 0)
		self->redraw_id = g_idle_add(redraw_idle, self);
}

/* A transient status message (an error, a command's output); NULL clears. */
void
lattice_tui_set_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->status);
	self->status = g_strdup(text);
	lattice_tui_queue_redraw(self);
}

/* ── rooms ───────────────────────────────────────────────────────────── */

static void
on_timeline_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeTuiBackend *self;
	guint n;

	self = LATTICE_TUI_BACKEND(user_data);
	n = g_list_model_get_n_items(model);
	/* rows at the live end: following, or counted for "↓ N new" */
	if (added > removed && position + added == n)
	{
		g_autoptr(LatticeTimelineItem) last = g_list_model_get_item(model, n - 1);

		if (lattice_follow_items_added(self->follow, added - removed, lattice_timeline_item_get_is_own(last)))
			self->scroll = 0;
	}
	lattice_tui_queue_redraw(self);
}

/* Keeps the selection on the open room when the list reorders. */
static void
on_rooms_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeTuiBackend *self;
	guint i;

	(void)position;
	(void)removed;
	(void)added;
	self = LATTICE_TUI_BACKEND(user_data);
	for (i = 0; self->room_id != NULL && i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(model, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(room), self->room_id) == 0)
			self->room_sel = (gint)i;
	}
	lattice_tui_queue_redraw(self);
}

/*
 * lattice_tui_open_room:
 *
 * Shows @room_id: its timeline, controller and draft.  The previous
 * room's draft is saved first.
 */
void
lattice_tui_open_room(
	LatticeTuiBackend *self,
	const gchar       *room_id
){
	LatticeTimelineModel *timeline;
	LatticeConfig *config;
	g_autofree gchar *format = NULL;

	if (g_strcmp0(room_id, self->room_id) == 0)
		return;
	lattice_tui_composer_save_draft(self);
	if (self->timeline != NULL && self->timeline_changed_id != 0)
		g_signal_handler_disconnect(self->timeline, self->timeline_changed_id);
	self->timeline_changed_id = 0;
	g_clear_object(&self->timeline);
	g_clear_object(&self->controller);
	g_clear_pointer(&self->room_id, g_free);
	g_clear_object(&self->completion_items);

	timeline = lattice_app_get_timeline(self->app, room_id);
	if (timeline == NULL)
	{
		lattice_tui_queue_redraw(self);
		return;
	}
	config = lattice_app_get_config(self->app);
	format = lattice_config_get_string(config, "ui.time_format");
	self->time_format = lattice_time_format_from_string(format);
	self->show_receipts = lattice_config_get_boolean(config, "ui.show_read_receipts");

	self->room_id = g_strdup(room_id);
	self->timeline = g_object_ref(timeline);
	self->controller = g_object_ref(lattice_app_get_chat_controller(self->app, room_id));
	self->timeline_changed_id = g_signal_connect_after(timeline, "items-changed",
	                                                   G_CALLBACK(on_timeline_changed), self);
	g_clear_object(&self->follow);
	self->follow = lattice_follow_new();
	lattice_follow_set_threshold(self->follow, 0.5);
	self->scroll = 0;

	lattice_chat_controller_update_completion(self->controller, self->completion);
	lattice_composer_completion_set_members(self->completion, lattice_app_get_members(self->app, room_id));
	lattice_composer_completion_set_rooms(self->completion, G_LIST_MODEL(self->rooms));
	lattice_composer_completion_set_emoji_enabled(self->completion,
	                                              lattice_config_get_boolean(config, "composer.emoji_completion"));
	lattice_tui_composer_load_draft(self);
	lattice_tui_queue_redraw(self);
}

/* ── help ────────────────────────────────────────────────────────────── */

static const gchar *const help_vi[] = {
	"Normal mode",
	"  j / k, Down / Up    next / previous room",
	"  i, a, Enter         write a message (insert mode)",
	"  /                   filter rooms (Enter opens, Esc clears)",
	"  PgUp / PgDn, ^U ^D  scroll the timeline; G or End: newest",
	"  e                   edit your last message",
	"  r                   reply to the newest message",
	"  R                   retry the last message that failed",
	"  Esc                 cancel reply or edit",
	"  t                   next theme (saved)",
	"  ?                   this help;  q quit",
	"Insert mode (Esc returns to normal)",
	"  Enter send, Alt+Enter new line, Tab complete",
	"  Left Right Home End Backspace Del ^W ^U ^K",
	"  Up / Down: history (Up on an empty line edits)",
	NULL
};

static const gchar *const help_emacs[] = {
	"Keys (emacs keymap: always typing)",
	"  Enter send, Alt+Enter new line, Tab complete",
	"  ^A ^E ^B ^F ^D ^K ^U ^W, Home End Backspace Del",
	"  Up / Down, ^P / ^N   history (Up on an empty line edits)",
	"  Alt+n / Alt+p        next / previous room",
	"  Alt+/                filter rooms (Enter opens, Esc clears)",
	"  PgUp / PgDn          scroll the timeline; Alt+> newest",
	"  Alt+r reply   Alt+R retry failed   Alt+t next theme",
	"  Esc                  cancel reply or edit",
	"  F1 this help;  ^C quit",
	NULL
};

static void
draw_help(
	LatticeTuiBackend *self
){
	const gchar *const *text;
	gint lines;
	gint w;
	gint h;
	gint y;
	gint x;
	gint i;

	text = self->vi ? help_vi : help_emacs;
	for (lines = 0; text[lines] != NULL; lines++)
		;
	w = MIN(self->cols - 4, 68);
	h = lines + 4;
	y = MAX(0, (self->rows - h) / 2);
	x = MAX(0, (self->cols - w) / 2);
	lattice_tui_fill(y, x, h, w, PAIR_POPUP);
	lattice_tui_draw_text(y + 1, x + 2, w - 4, "lattice \xe2\x80\x94 keys", A_BOLD, PAIR_POPUP);
	for (i = 0; i < lines; i++)
		lattice_tui_draw_text(y + 2 + i, x + 2, w - 4, text[i], text[i][0] == ' ' ? A_NORMAL : A_BOLD, PAIR_POPUP);
	lattice_tui_draw_text(y + h - 1, x + 2, w - 4, "any key closes", A_NORMAL, PAIR_POPUP_DIM);
}

/* ── drawing ─────────────────────────────────────────────────────────── */

static void
draw(
	LatticeTuiBackend *self
){
	LatticeConfig *config;
	LatticeTheme *theme;
	gint side_w;
	gint main_x;
	gint main_w;
	gint composer_h;
	gint cursor_col;
	gint row;
	g_autofree gchar *account = NULL;
	g_autofree gchar *left = NULL;
	g_autofree gchar *right = NULL;
	cchar_t bar;
	LatticeRoomListItem *room;

	getmaxyx(stdscr, self->rows, self->cols);
	lattice_tui_images_clear(self);
	config = lattice_app_get_config(self->app);
	theme = lattice_app_get_theme(self->app);
	side_w = (gint)lattice_config_get_int(config, "ui.tui.room_list_width");
	if (side_w > self->cols / 2)
		side_w = self->cols / 2;
	main_x = side_w + 1;
	main_w = self->cols - main_x;

	erase();
	lattice_tui_fill(0, 0, self->rows, self->cols, PAIR_VIEW);

	/* rooms, and a real U+2502 rule (ACS lines print as "x" in some multiplexers) */
	lattice_tui_rooms_draw(self, side_w, self->rows - 1);
	setcchar(&bar, L"\x2502", A_NORMAL, PAIR_DIM, NULL);
	for (row = 0; row < self->rows - 1; row++)
		mvadd_wch(row, side_w, &bar);

	/* the conversation and the composer */
	composer_h = lattice_tui_composer_height(self);
	lattice_tui_timeline_draw(self, 0, main_x, main_w, self->rows - 1 - composer_h - 1);
	lattice_tui_fill(self->rows - 1 - composer_h - 1, main_x, 1, main_w, PAIR_VIEW);
	cursor_col = lattice_tui_composer_draw(self, self->rows - 1 - composer_h, main_x + 1, main_w - 2);
	lattice_tui_completion_draw(self, self->rows - 2 - composer_h, main_x + 1, main_w - 2);

	/* the status line */
	account = lattice_app_get_account_label(self->app);
	room = (self->room_id != NULL) ? lattice_room_list_model_lookup(self->rooms, self->room_id) : NULL;
	left = g_strdup_printf(" %s \xe2\x94\x82 %s \xe2\x94\x82 %s \xe2\x94\x82 %s",
	                       account != NULL ? account : "not signed in",
	                       lattice_sync_state_get_label(lattice_app_get_sync_state(self->app)),
	                       room != NULL ? lattice_room_list_item_get_name(room) : "no room",
	                       lattice_theme_get_label(theme));
	if (self->status != NULL)
		right = g_strdup_printf("%s ", self->status);
	else
		right = g_strdup_printf("%s%s \xc2\xb7 %s ", self->vi ? (self->mode == TUI_MODE_NORMAL ? "NORMAL" :
		                                                         self->mode == TUI_MODE_FILTER ? "FILTER"
		                                                                                       : "INSERT")
		                                                      : "EMACS",
		                        self->gfx != TUI_GFX_NONE ? " \xc2\xb7 images" : "",
		                        self->vi ? "? help" : "F1 help");
	lattice_tui_fill(self->rows - 1, 0, 1, self->cols, PAIR_STATUS);
	lattice_tui_draw_text(self->rows - 1, 0, self->cols, left, A_NORMAL, PAIR_STATUS);
	{
		gint rw = lattice_tui_text_width(right);
		gint lw = lattice_tui_text_width(left);

		if (lw + rw + 1 < self->cols)
			lattice_tui_draw_text(self->rows - 1, self->cols - rw, rw, right,
			                      self->status != NULL ? A_BOLD : A_NORMAL, PAIR_STATUS);
	}

	if (self->help)
		draw_help(self);

	/* the cursor sits in the composer while typing, else hides */
	if (self->mode == TUI_MODE_INSERT && cursor_col >= 0 && !self->help)
	{
		curs_set(1);
		move(self->rows - 1 - 1, cursor_col);
	}
	else
		curs_set(0);
	refresh();
	lattice_tui_images_flush(self);
}

/*
 * next_theme:
 *
 * Cycles to the next theme through liblattice, which validates it, stores
 * `ui.theme` and saves the config preserving its comments.
 */
static void
next_theme(
	LatticeTuiBackend *self
){
	g_autoptr(GListModel) themes = NULL;
	g_autoptr(LatticeTheme) chosen = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	const gchar *current;
	guint n;
	guint i;
	guint next;

	themes = lattice_app_list_themes(self->app);
	n = g_list_model_get_n_items(themes);
	current = lattice_theme_get_nick(lattice_app_get_theme(self->app));
	next = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(themes, i);

		if (g_strcmp0(lattice_theme_get_nick(t), current) == 0)
			next = (i + 1) % n;
	}
	chosen = g_list_model_get_item(themes, next);
	if (lattice_app_set_theme(self->app, lattice_theme_get_nick(chosen), &error))
		message = g_strdup_printf("theme: %s (saved)", lattice_theme_get_label(chosen));
	else
		message = g_strdup(error->message);
	lattice_tui_set_status(self, message);
	apply_theme(self);
}

/* ── actions shared by both keymaps ──────────────────────────────────── */

static void
retry_failed(
	LatticeTuiBackend *self
){
	LatticeTimelineItem *failed;
	g_autoptr(GError) error = NULL;

	if (self->controller == NULL)
		return;
	failed = lattice_chat_controller_get_last_failed(self->controller);
	if (failed == NULL)
	{
		lattice_tui_set_status(self, "nothing to retry");
		return;
	}
	if (!lattice_chat_controller_retry(self->controller, lattice_timeline_item_get_txn_id(failed), &error))
		lattice_tui_set_status(self, error->message);
	else
		lattice_tui_set_status(self, "sending again");
}

/* Reply to the newest message from someone else. */
static void
reply_newest(
	LatticeTuiBackend *self
){
	GListModel *list;
	guint n;

	if (self->controller == NULL)
		return;
	list = G_LIST_MODEL(self->timeline);
	for (n = g_list_model_get_n_items(list); n > 0; n--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, n - 1);

		if (!lattice_timeline_item_get_is_own(item) &&
		    lattice_chat_controller_can_reply(self->controller, item))
		{
			lattice_chat_controller_set_reply_to(self->controller, lattice_timeline_item_get_event_id(item));
			self->mode = TUI_MODE_INSERT;
			return;
		}
	}
}

static void
edit_last(
	LatticeTuiBackend *self
){
	g_autofree gchar *text = NULL;

	if (self->controller != NULL && lattice_chat_controller_start_edit_last(self->controller, &text))
	{
		lattice_tui_composer_set_text(self, text);
		self->mode = TUI_MODE_INSERT;
	}
	else
		lattice_tui_set_status(self, "nothing of yours to edit");
}

/* Escape: close completion, leave reply or edit (an edit's text goes). */
static gboolean
cancel_mode(
	LatticeTuiBackend *self
){
	gboolean editing;

	if (self->controller == NULL)
		return FALSE;
	editing = lattice_chat_controller_get_editing(self->controller) != NULL;
	if (!editing && lattice_chat_controller_get_reply_to(self->controller) == NULL)
		return FALSE;
	lattice_chat_controller_cancel(self->controller);
	if (editing)
		lattice_tui_composer_set_text(self, "");
	return TRUE;
}

/* The room filter: typing edits it live through the model. */
static void
filter_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	if (!function_key && ch == 27)
	{
		g_string_truncate(self->filter, 0);
		self->mode = self->vi ? TUI_MODE_NORMAL : TUI_MODE_INSERT;
	}
	else if (!function_key && (ch == '\r' || ch == '\n'))
	{
		self->room_sel = 0;
		lattice_tui_rooms_open_selected(self);
		self->mode = self->vi ? TUI_MODE_NORMAL : TUI_MODE_INSERT;
	}
	else if ((function_key && ch == KEY_BACKSPACE) || (!function_key && (ch == 127 || ch == 8)))
	{
		const gchar *prev = g_utf8_find_prev_char(self->filter->str, self->filter->str + self->filter->len);

		g_string_truncate(self->filter, prev != NULL ? (gsize)(prev - self->filter->str) : 0);
	}
	else if (!function_key && ch >= 32 && g_unichar_validate((gunichar)ch) && self->filter->len < 128)
		g_string_append_unichar(self->filter, (gunichar)ch);
	lattice_room_list_model_set_filter_text(self->rooms, self->filter->str);
	self->room_sel = 0;
}

/* ── keys ────────────────────────────────────────────────────────────── */

/*
 * handle_key:
 *
 * One key, routed by mode and keymap.  Returns FALSE to quit.
 */
static gboolean
handle_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	gint page;

	page = MAX(1, self->rows - 6);
	if (self->help)
	{
		self->help = FALSE;
		return TRUE;
	}
	if (!function_key && ch == 3) /* Ctrl+C in raw mode */
		return FALSE;
	if (function_key && ch == KEY_RESIZE)
		return TRUE;

	/* everywhere: scrolling and the mouse */
	if (function_key && ch == KEY_PPAGE)
	{
		lattice_tui_timeline_scroll(self, page);
		return TRUE;
	}
	if (function_key && ch == KEY_NPAGE)
	{
		lattice_tui_timeline_scroll(self, -page);
		return TRUE;
	}
	if (function_key && ch == KEY_MOUSE)
	{
		MEVENT ev;

		if (getmouse(&ev) == OK)
		{
			if ((ev.bstate & BUTTON4_PRESSED) != 0)
				lattice_tui_timeline_scroll(self, 3);
			else if ((ev.bstate & BUTTON5_PRESSED) != 0)
				lattice_tui_timeline_scroll(self, -3);
			else if ((ev.bstate & (BUTTON1_CLICKED | BUTTON1_PRESSED)) != 0)
			{
				gint side_w = (gint)lattice_config_get_int(lattice_app_get_config(self->app),
				                                          "ui.tui.room_list_width");

				if (ev.x < MIN(side_w, self->cols / 2))
					lattice_tui_rooms_click(self, ev.y);
				else if (self->vi)
					self->mode = TUI_MODE_INSERT;
			}
		}
		return TRUE;
	}

	if (self->mode == TUI_MODE_FILTER)
	{
		filter_key(self, ch, function_key);
		return TRUE;
	}

	/* emacs: Alt chords are the commands, everything else is typing */
	if (!self->vi)
	{
		if (function_key && ch == KEY_F(1))
		{
			self->help = TRUE;
			return TRUE;
		}
		if (alt)
		{
			switch (ch)
			{
			case 'n': lattice_tui_rooms_move(self, 1); return TRUE;
			case 'p': lattice_tui_rooms_move(self, -1); return TRUE;
			case '/': self->mode = TUI_MODE_FILTER; return TRUE;
			case '>': lattice_tui_timeline_bottom(self); return TRUE;
			case 'r': reply_newest(self); return TRUE;
			case 'R': retry_failed(self); return TRUE;
			case 't': next_theme(self); return TRUE;
			case 'e': edit_last(self); return TRUE;
			default: break;
			}
		}
		if (!function_key && !alt && ch == 27)
		{
			if (!cancel_mode(self))
				lattice_tui_composer_key(self, ch, FALSE, FALSE);
			return TRUE;
		}
		self->mode = TUI_MODE_INSERT;
		lattice_tui_composer_key(self, ch, function_key, alt);
		return TRUE;
	}

	/* vi insert mode */
	if (self->mode == TUI_MODE_INSERT)
	{
		if (!function_key && !alt && ch == 27)
		{
			/* Esc closes completion first, then leaves insert mode */
			if (self->completion_items != NULL)
				lattice_tui_composer_key(self, ch, FALSE, FALSE);
			else
				self->mode = TUI_MODE_NORMAL;
			return TRUE;
		}
		lattice_tui_composer_key(self, ch, function_key, alt);
		return TRUE;
	}

	/* vi normal mode */
	if (function_key)
	{
		switch (ch)
		{
		case KEY_DOWN: lattice_tui_rooms_move(self, 1); break;
		case KEY_UP: lattice_tui_rooms_move(self, -1); break;
		case KEY_END: lattice_tui_timeline_bottom(self); break;
		case KEY_HOME: lattice_tui_timeline_scroll(self, 1 << 20); break;
		case KEY_ENTER: self->mode = TUI_MODE_INSERT; break;
		default: break;
		}
		return TRUE;
	}
	switch (ch)
	{
	case 'q':
		return FALSE;
	case 'j': lattice_tui_rooms_move(self, 1); break;
	case 'k': lattice_tui_rooms_move(self, -1); break;
	case 'i':
	case 'a':
	case '\r':
	case '\n':
		if (self->controller != NULL)
			self->mode = TUI_MODE_INSERT;
		break;
	case '/': self->mode = TUI_MODE_FILTER; break;
	case '?': self->help = TRUE; break;
	case 't': next_theme(self); break;
	case 'G': lattice_tui_timeline_bottom(self); break;
	case 4: lattice_tui_timeline_scroll(self, -page / 2); break;  /* Ctrl+D */
	case 21: lattice_tui_timeline_scroll(self, page / 2); break;  /* Ctrl+U */
	case 'e': edit_last(self); break;
	case 'r': reply_newest(self); break;
	case 'R': retry_failed(self); break;
	case 27: cancel_mode(self); break;
	default: break;
	}
	return TRUE;
}

/*
 * on_stdin:
 *
 * Reads every key waiting.  An Escape followed at once by another key is
 * Alt+that key (terminals send Alt as an ESC prefix).
 */
static gboolean
on_stdin(
	gint         fd,
	GIOCondition condition,
	gpointer     user_data
){
	LatticeTuiBackend *self;
	wint_t ch;
	gint kind;

	(void)fd;
	(void)condition;
	self = LATTICE_TUI_BACKEND(user_data);
	while ((kind = get_wch(&ch)) != ERR)
	{
		gboolean alt = FALSE;

		if (kind == OK && ch == 27)
		{
			wint_t next;
			gint next_kind = get_wch(&next);

			if (next_kind != ERR)
			{
				alt = TRUE;
				ch = next;
				kind = next_kind;
			}
		}
		if (self->status != NULL && !(kind == KEY_CODE_YES && ch == KEY_MOUSE))
			g_clear_pointer(&self->status, g_free);
		if (!handle_key(self, ch, kind == KEY_CODE_YES, alt))
		{
			g_main_loop_quit(self->loop);
			return G_SOURCE_REMOVE;
		}
	}
	draw(self);
	return G_SOURCE_CONTINUE;
}

/* SIGWINCH: the new size from the terminal, then a full redraw. */
static gboolean
on_resize(
	gpointer user_data
){
	LatticeTuiBackend *self;
	struct winsize ws;

	self = LATTICE_TUI_BACKEND(user_data);
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0)
		resizeterm(ws.ws_row, ws.ws_col);
	clearok(curscr, TRUE);
	draw(self);
	return G_SOURCE_CONTINUE;
}

static gboolean
on_quit_signal(
	gpointer user_data
){
	g_main_loop_quit(LATTICE_TUI_BACKEND(user_data)->loop);
	return G_SOURCE_CONTINUE;
}

static void
on_theme_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	apply_theme(LATTICE_TUI_BACKEND(user_data));
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

/* ── LatticeBackend ──────────────────────────────────────────────────── */

static const gchar *
tui_get_name(
	LatticeBackend *backend
){
	(void)backend;
	return "tui";
}

static const gchar *
tui_get_description(
	LatticeBackend *backend
){
	(void)backend;
	return "terminal frontend (ncursesw)";
}

static gboolean
tui_is_available(
	LatticeBackend  *backend,
	GError         **error
){
	const gchar *term;

	(void)backend;
	term = g_getenv("TERM");
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "stdin/stdout is not a terminal");
		return FALSE;
	}
	if (term == NULL || *term == '\0' || strcmp(term, "dumb") == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "TERM is unset or dumb");
		return FALSE;
	}
	return TRUE;
}

static void
tui_image_free(
	gpointer data
){
	TuiImage *image;

	image = data;
	g_free(image->hash);
	g_free(image);
}

static gint
tui_run(
	LatticeBackend  *backend,
	LatticeApp      *app,
	gint             argc,
	gchar          **argv
){
	LatticeTuiBackend *self;
	LatticeConfig *config;
	g_autofree gchar *keymap = NULL;
	g_autofree gchar *images = NULL;
	guint stdin_id;
	guint winch_id;
	guint term_id;
	gulong theme_id;

	(void)argc;
	(void)argv;
	self = LATTICE_TUI_BACKEND(backend);
	self->app = app;
	config = lattice_app_get_config(app);
	keymap = lattice_config_get_string(config, "ui.tui.keymap");
	self->vi = g_strcmp0(keymap, "emacs") != 0;
	self->mode = self->vi ? TUI_MODE_NORMAL : TUI_MODE_INSERT;
	self->mouse = lattice_config_get_boolean(config, "ui.tui.mouse");
	images = lattice_config_get_string(config, "ui.tui.images");

	/* ask the terminal about graphics before curses owns it (bounded wait) */
	self->gfx = lattice_tui_gfx_detect(images);

	lattice_plugin_manager_load_all(lattice_app_get_plugins(app));
	self->rooms = g_object_ref(lattice_app_get_rooms(app));
	self->rooms_changed_id = g_signal_connect_after(self->rooms, "items-changed", G_CALLBACK(on_rooms_changed), self);

	setlocale(LC_ALL, "");
	set_escdelay(25);
	initscr();
	raw();
	noecho();
	nonl();
	keypad(stdscr, TRUE);
	nodelay(stdscr, TRUE);
	curs_set(0);
	if (has_colors())
	{
		start_color();
		use_default_colors();
	}
	if (self->mouse)
		mousemask(BUTTON1_CLICKED | BUTTON1_PRESSED | BUTTON4_PRESSED | BUTTON5_PRESSED, NULL);
	apply_theme(self);
	theme_id = g_signal_connect(app, "notify::theme", G_CALLBACK(on_theme_notify), self);

	/* with an account, open its first room */
	if (g_list_model_get_n_items(G_LIST_MODEL(self->rooms)) > 0)
	{
		self->room_sel = 0;
		lattice_tui_rooms_open_selected(self);
	}
	if (!self->vi)
		self->mode = TUI_MODE_INSERT;

	self->loop = g_main_loop_new(NULL, FALSE);
	stdin_id = g_unix_fd_add(STDIN_FILENO, G_IO_IN, on_stdin, self);
	winch_id = g_unix_signal_add(SIGWINCH, on_resize, self);
	term_id = g_unix_signal_add(SIGTERM, on_quit_signal, self);
	draw(self);
	g_main_loop_run(self->loop);

	g_source_remove(stdin_id);
	g_source_remove(winch_id);
	g_source_remove(term_id);
	if (self->redraw_id != 0)
		g_source_remove(self->redraw_id);
	self->redraw_id = 0;
	lattice_tui_composer_save_draft(self);
	lattice_tui_images_clear(self);
	endwin();

	g_signal_handler_disconnect(app, theme_id);
	g_signal_handler_disconnect(self->rooms, self->rooms_changed_id);
	if (self->timeline != NULL && self->timeline_changed_id != 0)
		g_signal_handler_disconnect(self->timeline, self->timeline_changed_id);
	self->timeline_changed_id = 0;
	g_clear_object(&self->timeline);
	g_clear_object(&self->controller);
	g_clear_object(&self->rooms);
	g_clear_pointer(&self->loop, g_main_loop_unref);
	self->app = NULL;
	return 0;
}

static void
lattice_tui_backend_finalize(
	GObject *object
){
	LatticeTuiBackend *self;

	self = LATTICE_TUI_BACKEND(object);
	g_free(self->status);
	g_free(self->room_id);
	g_free(self->history_saved);
	g_string_free(self->filter, TRUE);
	g_string_free(self->line, TRUE);
	g_ptr_array_unref(self->history);
	g_ptr_array_unref(self->images);
	g_clear_object(&self->follow);
	g_clear_object(&self->completion);
	g_clear_object(&self->completion_items);
	G_OBJECT_CLASS(lattice_tui_backend_parent_class)->finalize(object);
}

static void
lattice_tui_backend_class_init(
	LatticeTuiBackendClass *klass
){
	LatticeBackendClass *backend_class;

	G_OBJECT_CLASS(klass)->finalize = lattice_tui_backend_finalize;
	backend_class = LATTICE_BACKEND_CLASS(klass);
	backend_class->get_name = tui_get_name;
	backend_class->get_description = tui_get_description;
	backend_class->is_available = tui_is_available;
	backend_class->run = tui_run;
}

static void
lattice_tui_backend_init(
	LatticeTuiBackend *self
){
	self->filter = g_string_new(NULL);
	self->line = g_string_new(NULL);
	self->history = g_ptr_array_new_with_free_func(g_free);
	self->history_pos = -1;
	self->images = g_ptr_array_new_with_free_func(tui_image_free);
	self->completion = lattice_composer_completion_new();
	self->follow = lattice_follow_new();
	self->time_format = LATTICE_TIME_FORMAT_24H;
}

/**
 * lattice_tui_backend_new:
 *
 * Returns: (transfer full): the terminal frontend
 */
LatticeBackend *
lattice_tui_backend_new(void)
{
	return g_object_new(LATTICE_TYPE_TUI_BACKEND, NULL);
}
