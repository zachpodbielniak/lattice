/* lattice-tui-notifications.c - the notification rules overlay (N / Alt+N)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Draws liblattice's LatticeNotificationSettings (the account's push
 * rules on its homeserver, or the demo's copy in memory):
 *
 *   [x] Mentions        Your name, your user name, explicit mentions ...
 *   [x] Direct messages ...
 *   ...
 *   This room: Mentions and keywords          (Enter cycles the level)
 *   Keywords
 *       lattice                               (d removes)
 *   +   Add a keyword                         (Enter types one)
 *
 * Enter or Space toggles a switch, cycles the open room's level or starts
 * typing a keyword; the library validates the keyword and sends the
 * request.  The overlay redraws on LatticeNotificationSettings::changed,
 * so it shows what the server holds.  `/notify all|mentions|mute|default`
 * in the composer sets the room's level too (the library's command).
 */

#include "lattice-tui-private.h"

#include <string.h>

/* Rows before the keyword list: the switches and, with a room open, its level. */
#define ROWS_TOGGLES (LATTICE_NOTIFICATION_N_TOGGLES)

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

static LatticeNotificationSettings *
settings_of(
	LatticeTuiBackend *self
){
	return lattice_app_get_notification_settings(self->app);
}

static void
set_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->ov_status);
	self->ov_status = g_strdup(text);
	lattice_tui_queue_redraw(self);
}

static void
on_changed(
	LatticeNotificationSettings *settings,
	gpointer                     user_data
){
	(void)settings;
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

/* An edit finished: the server's refusal goes to the status line. */
static void
on_edit_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;

	self = LATTICE_TUI_BACKEND(user_data);
	if (!lattice_notification_settings_finish(LATTICE_NOTIFICATION_SETTINGS(source), result, &error))
		set_status(self, error->message);
	else
		set_status(self, lattice_notification_settings_get_server_default(LATTICE_NOTIFICATION_SETTINGS(source))
		                 ? "Sent; shown once the server confirms"
		                 : "Saved");
	g_object_unref(self);
}

/*
 * lattice_tui_notifications_open:
 *
 * Shows the overlay, following the settings' ::changed while the
 * backend lives (connected once per settings object).
 */
void
lattice_tui_notifications_open(
	LatticeTuiBackend *self
){
	LatticeNotificationSettings *settings;

	settings = settings_of(self);
	if (settings != NULL && g_object_get_data(G_OBJECT(settings), "lattice-tui-follows") == NULL)
	{
		g_signal_connect_object(settings, "changed", G_CALLBACK(on_changed), self, 0);
		g_object_set_data(G_OBJECT(settings), "lattice-tui-follows", GINT_TO_POINTER(1));
	}
	lattice_tui_overlay_open(self, TUI_OVERLAY_NOTIFICATIONS);
}

/* How many rows the overlay lists (switches, room level, keywords, add). */
static gint
row_count(
	LatticeTuiBackend *self,
	gchar            **keywords
){
	return ROWS_TOGGLES + (self->room_id != NULL ? 1 : 0) + (gint)g_strv_length(keywords) + 1;
}

/* ── drawing ─────────────────────────────────────────────────────────── */

void
lattice_tui_notifications_draw(
	LatticeTuiBackend *self
){
	LatticeNotificationSettings *settings;
	g_auto(GStrv) keywords = NULL;
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	gint index;
	gint n;
	gint i;

	w = 96;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Notifications");
	settings = settings_of(self);
	if (settings == NULL)
	{
		lattice_tui_draw_text(y + 3, x + 2, w - 4, "Sign in first.", A_NORMAL, PAIR_POPUP_DIM);
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "Esc close", A_NORMAL, PAIR_POPUP_DIM);
		return;
	}
	keywords = lattice_notification_settings_get_keywords(settings);
	n = row_count(self, keywords);
	self->ov_sel = CLAMP(self->ov_sel, 0, n - 1);
	lattice_tui_draw_text(y + 2, x + 2, w - 4,
	                      lattice_app_get_demo(self->app)
	                      ? "Rules of the demo account (kept in memory)"
	                      : "Push rules on your homeserver: every session of this account follows them",
	                      A_NORMAL, PAIR_POPUP_DIM);
	row = y + 4;
	index = 0;

	/* the switches */
	for (i = 0; i < ROWS_TOGGLES; i++, index++, row++)
	{
		gboolean sel = (index == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;
		gboolean on = lattice_notification_settings_get_enabled(settings, (LatticeNotificationToggle)i);

		lattice_tui_fill(row, x + 1, 1, w - 2, pair);
		lattice_tui_draw_text(row, x + 2, 4, on ? "[x]" : "[ ]", A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
		lattice_tui_draw_text(row, x + 6, 18, lattice_notification_toggle_get_label((LatticeNotificationToggle)i),
		                      sel ? A_BOLD : A_NORMAL, pair);
		lattice_tui_draw_text(row, x + 25, w - 27,
		                      lattice_notification_toggle_get_description((LatticeNotificationToggle)i), A_NORMAL,
		                      sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
	}

	/* the open room's level */
	if (self->room_id != NULL)
	{
		gboolean sel = (index == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;
		LatticeRoomNotificationLevel level = lattice_notification_settings_get_room_level(settings, self->room_id);

		row++;
		lattice_tui_fill(row, x + 1, 1, w - 2, pair);
		lattice_tui_draw_text(row, x + 6, 18, "This room", sel ? A_BOLD : A_NORMAL, pair);
		lattice_tui_draw_text(row, x + 25, w - 27, lattice_room_notification_level_get_label(level), A_BOLD,
		                      sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
		index++;
		row++;
	}

	/* the keywords, then the row that adds one */
	row++;
	lattice_tui_draw_text(row++, x + 2, w - 4, "Keywords", A_BOLD | A_UNDERLINE, PAIR_POPUP);
	for (i = 0; keywords[i] != NULL && row < y + h - 4; i++, index++, row++)
	{
		gboolean sel = (index == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;

		lattice_tui_fill(row, x + 1, 1, w - 2, pair);
		lattice_tui_draw_text(row, x + 6, w - 8, keywords[i], sel ? A_BOLD : A_NORMAL, pair);
	}
	if (row < y + h - 3)
	{
		gboolean sel = (index == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;

		lattice_tui_fill(row, x + 1, 1, w - 2, pair);
		lattice_tui_draw_text(row, x + 2, 4, "+", A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
		lattice_tui_draw_text(row, x + 6, w - 8, "Add a keyword", sel ? A_BOLD : A_NORMAL, pair);
	}

	/* the editor or feedback, then the keys */
	if (self->ov_editing)
	{
		g_autofree gchar *text = g_strdup_printf("%s_", self->ov_edit->str);

		lattice_tui_draw_text(y + h - 3, x + 2, 9, "Keyword:", A_BOLD, PAIR_POPUP);
		lattice_tui_fill(y + h - 3, x + 11, 1, w - 13, PAIR_COMPOSER);
		lattice_tui_draw_text(y + h - 3, x + 12, w - 15, text, A_NORMAL, PAIR_COMPOSER);
	}
	else if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      "j/k move \xc2\xb7 Enter toggle, cycle or add \xc2\xb7 d remove keyword \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/* ── keys ────────────────────────────────────────────────────────────── */

static void
edit_key(
	LatticeTuiBackend           *self,
	LatticeNotificationSettings *settings,
	wint_t                       ch,
	gboolean                     function_key
){
	g_autoptr(GError) error = NULL;

	if (!function_key && ch == 27)
	{
		self->ov_editing = FALSE;
		g_string_truncate(self->ov_edit, 0);
		return;
	}
	if (!is_enter(ch, function_key))
	{
		lattice_tui_field_key(self->ov_edit, ch, function_key, LATTICE_NOTIFICATION_KEYWORD_MAX);
		return;
	}
	self->ov_editing = FALSE;
	/* the library's check first: a refusal never reaches the server */
	if (!lattice_notification_settings_check_keyword(self->ov_edit->str, NULL, &error))
		set_status(self, error->message);
	else
	{
		set_status(self, "Adding\xe2\x80\xa6");
		lattice_notification_settings_add_keyword_async(settings, self->ov_edit->str, NULL, on_edit_done,
		                                                g_object_ref(self));
	}
	g_string_truncate(self->ov_edit, 0);
}

gboolean
lattice_tui_notifications_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	LatticeNotificationSettings *settings;
	g_auto(GStrv) keywords = NULL;
	gint first_keyword;
	gint n;

	settings = settings_of(self);
	if (self->ov_editing && settings != NULL)
	{
		edit_key(self, settings, ch, function_key);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (!function_key && (ch == 27 || ch == 'q'))
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	if (settings == NULL)
		return TRUE;
	keywords = lattice_notification_settings_get_keywords(settings);
	n = row_count(self, keywords);
	first_keyword = ROWS_TOGGLES + (self->room_id != NULL ? 1 : 0);
	if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_sel = MIN(self->ov_sel + 1, n - 1);
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (!function_key && ch == 'd' && self->ov_sel >= first_keyword && self->ov_sel < n - 1)
	{
		set_status(self, "Removing\xe2\x80\xa6");
		lattice_notification_settings_remove_keyword_async(settings, keywords[self->ov_sel - first_keyword], NULL,
		                                                   on_edit_done, g_object_ref(self));
	}
	else if (is_enter(ch, function_key) || (!function_key && ch == ' '))
	{
		g_clear_pointer(&self->ov_status, g_free);
		if (self->ov_sel < ROWS_TOGGLES)
		{
			LatticeNotificationToggle toggle = (LatticeNotificationToggle)self->ov_sel;

			lattice_notification_settings_set_enabled_async(
				settings, toggle, !lattice_notification_settings_get_enabled(settings, toggle), NULL, on_edit_done,
				g_object_ref(self));
		}
		else if (self->room_id != NULL && self->ov_sel == ROWS_TOGGLES)
		{
			LatticeRoomNotificationLevel level;

			level = lattice_notification_settings_get_room_level(settings, self->room_id);
			level = (LatticeRoomNotificationLevel)(((guint)level + 1) % (LATTICE_ROOM_NOTIFICATION_MUTE + 1));
			lattice_notification_settings_set_room_level_async(settings, self->room_id, level, NULL, on_edit_done,
			                                                   g_object_ref(self));
		}
		else if (self->ov_sel == n - 1)
		{
			g_string_truncate(self->ov_edit, 0);
			self->ov_editing = TRUE;
		}
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
