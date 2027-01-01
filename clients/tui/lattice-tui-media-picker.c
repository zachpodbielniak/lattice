/* lattice-tui-media-picker.c - a plugin's media picker (/gif-search) in the terminal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeApp::plugin-media-picker opens an overlay: the groups (a
 * provider each) as tabs on one line, the selected group's pictures as
 * a list (title and size; a terminal shows no animation, and the titles
 * are already one clean line), its status line, and the keys: Tab and
 * Shift+Tab change group, j/k or the arrows move, Enter sends the
 * selected picture (lattice_media_picker_choose_async(): fetched,
 * checked and sent by the library), m asks for more, Esc closes.  The
 * picker closing (sent, or the plugin opened another) closes the overlay.
 *
 * A plugin's cards (films to ask for) are rows with their note.  Enter
 * opens one: its description and its actions, each a number key or the
 * arrows and Enter (lattice_media_picker_act()); Esc goes back.
 */

#include "lattice-tui-private.h"

#include <string.h>

/* the current group's name (NULL before any) */
static const gchar *
current_group(
	LatticeTuiBackend *self,
	gchar            **groups
){
	guint n = g_strv_length(groups);

	if (n == 0)
		return NULL;
	self->picker_tab = MIN(self->picker_tab, n - 1);
	return groups[self->picker_tab];
}

/* the open card closes: back to the list */
static void
card_close(
	LatticeTuiBackend *self
){
	g_clear_object(&self->picker_card);
	self->picker_action = 0;
}

static void
on_group_changed(
	LatticeMediaPicker *picker,
	const gchar        *group,
	gpointer            user_data
){
	(void)picker;
	(void)group;
	lattice_tui_queue_redraw(user_data);
}

/* the picker closed by itself: the overlay goes too */
static void
on_closed(
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	LatticeTuiBackend *self = user_data;

	if (self->media_picker != picker)
		return;
	g_signal_handlers_disconnect_by_data(picker, self);
	card_close(self);
	g_clear_object(&self->media_picker);
	if (self->overlay == TUI_OVERLAY_MEDIA_PICKER)
		lattice_tui_overlay_close(self);
}

/**
 * lattice_tui_media_picker_open:
 * @self: the backend
 * @picker: a picker a plugin opened
 *
 * Shows @picker (replacing one shown before, which closes).
 */
void
lattice_tui_media_picker_open(
	LatticeTuiBackend  *self,
	LatticeMediaPicker *picker
){
	if (self->media_picker != NULL)
	{
		LatticeMediaPicker *old = g_steal_pointer(&self->media_picker);

		g_signal_handlers_disconnect_by_data(old, self);
		lattice_media_picker_close(old);
		g_object_unref(old);
	}
	card_close(self);
	self->media_picker = g_object_ref(picker);
	self->picker_tab = 0;
	self->ov_sel = 0;
	g_signal_connect(picker, "group-changed", G_CALLBACK(on_group_changed), self);
	g_signal_connect(picker, "closed", G_CALLBACK(on_closed), self);
	lattice_tui_overlay_open(self, TUI_OVERLAY_MEDIA_PICKER);
	lattice_tui_queue_redraw(self);
}

/* the open card, in the box at @y, @x: title, note, description, actions */
static void
card_draw(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               h,
	gint               w
){
	LatticeMediaPickerItem *item = self->picker_card;
	const gchar * const *actions = lattice_media_picker_item_get_actions(item);
	const gchar *note = lattice_media_picker_item_get_busy(item) ? "Asking\xe2\x80\xa6" : lattice_media_picker_item_get_note(item);
	const gchar *detail = lattice_media_picker_item_get_detail(item);
	guint n = actions != NULL ? g_strv_length((gchar **)actions) : 0;
	gint row = y + 4;
	gint bottom = y + h - 4 - (gint)n;
	guint i;

	lattice_tui_draw_text(y + 2, x + 2, w - 4, lattice_media_picker_item_get_title(item), A_BOLD, PAIR_POPUP);
	if (note != NULL)
		lattice_tui_draw_text(y + 3, x + 2, w - 4, note, A_ITALIC, PAIR_POPUP_DIM);
	if (detail != NULL)
	{
		g_autoptr(GPtrArray) rows = lattice_tui_wrap_rows(detail, w - 4);

		for (i = 0, row = y + 5; i < rows->len && row < bottom; i++, row++)
			lattice_tui_draw_text(row, x + 2, w - 4, g_ptr_array_index(rows, i), A_NORMAL, PAIR_POPUP);
	}
	self->picker_action = CLAMP(self->picker_action, 0, MAX((gint)n - 1, 0));
	for (i = 0, row++; i < n && row < y + h - 2; i++, row++)
	{
		g_autofree gchar *line = g_strdup_printf(" %u  %s", i + 1, actions[i]);
		gshort pair = ((gint)i == self->picker_action) ? PAIR_POPUP_SEL : PAIR_POPUP;

		lattice_tui_fill(row, x + 1, 1, w - 2, pair);
		lattice_tui_draw_text(row, x + 2, w - 4, line, A_NORMAL, pair);
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      n > 0 ? "\xe2\x86\x91/\xe2\x86\x93 move \xc2\xb7 Enter or its number: do it \xc2\xb7 Esc back" : "Esc back",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

void
lattice_tui_media_picker_draw(
	LatticeTuiBackend *self
){
	g_auto(GStrv) groups = NULL;
	GListModel *items = NULL;
	const gchar *group;
	const gchar *status;
	guint n = 0;
	gint y;
	gint x;
	gint h;
	gint w;
	gint col;
	gint row;
	gint top;
	gboolean cards = FALSE;
	guint i;

	if (self->media_picker == NULL)
		return;
	w = MIN(100, self->cols - 2);
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, lattice_media_picker_get_title(self->media_picker));
	if (self->picker_card != NULL)
	{
		card_draw(self, y, x, h, w);
		return;
	}
	groups = lattice_media_picker_dup_groups(self->media_picker);
	group = current_group(self, groups);

	/* the tabs */
	col = x + 2;
	for (i = 0; groups[i] != NULL && col < x + w - 4; i++)
	{
		g_autofree gchar *tab = g_strdup_printf(" %s ", groups[i]);
		gboolean sel = (i == self->picker_tab);
		gint tw = lattice_tui_text_width(tab);

		lattice_tui_draw_text(y + 2, col, MIN(tw, x + w - 3 - col), tab, sel ? A_BOLD | A_REVERSE : A_NORMAL,
		                      sel ? PAIR_ACCENT : PAIR_POPUP_DIM);
		col += tw + 1;
	}
	if (group == NULL)
	{
		lattice_tui_draw_text(y + 4, x + 2, w - 4, "Searching\xe2\x80\xa6", A_NORMAL, PAIR_POPUP_DIM);
		return;
	}

	/* the status line: searching, an error, no results */
	status = lattice_media_picker_get_group_loading(self->media_picker, group)
	         ? "Searching\xe2\x80\xa6" : lattice_media_picker_get_group_status(self->media_picker, group);
	if (status != NULL)
		lattice_tui_draw_text(y + 3, x + 2, w - 4, status, A_ITALIC, PAIR_POPUP_DIM);

	/* the pictures, the selection kept in view */
	items = lattice_media_picker_get_items(self->media_picker, group);
	n = items != NULL ? g_list_model_get_n_items(items) : 0;
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX((gint)n - 1, 0));
	top = MAX(0, self->ov_sel - (h - 9) + 1);
	row = y + 5;
	for (i = (guint)top; i < n && row < y + h - 3; i++, row++)
	{
		g_autoptr(LatticeMediaPickerItem) item = g_list_model_get_item(items, i);
		const gchar *title = lattice_media_picker_item_get_title(item);
		const gchar *note = lattice_media_picker_item_get_busy(item) ? "Asking\xe2\x80\xa6"
		                    : lattice_media_picker_item_get_note(item);
		g_autofree gchar *size = NULL;
		gboolean sel = ((gint)i == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;

		if (lattice_media_picker_item_get_width(item) > 0)
			size = g_strdup_printf("%u\xc3\x97%u", lattice_media_picker_item_get_width(item),
			                       lattice_media_picker_item_get_height(item));
		lattice_tui_fill(row, x + 1, 1, w - 2, pair);
		if (lattice_media_picker_item_get_is_card(item))
		{
			/* the note on the right, in a third of the line at most */
			gint nw = note != NULL ? MIN(lattice_tui_text_width(note), w / 3) : 0;

			lattice_tui_draw_text(row, x + 2, w - 6 - nw, title, A_NORMAL, pair);
			if (note != NULL)
				lattice_tui_draw_text(row, x + w - 2 - nw, nw, note, A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
			cards = TRUE;
			continue;
		}
		lattice_tui_draw_text(row, x + 2, w - 16, (title != NULL && *title != '\0') ? title : "(untitled)",
		                      A_NORMAL, pair);
		if (size != NULL)
			lattice_tui_draw_text(row, x + w - 13, 11, size, A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
	}
	if (cards)
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
		                      lattice_media_picker_get_group_has_more(self->media_picker, group)
		                      ? "Tab next list \xc2\xb7 \xe2\x86\x91/\xe2\x86\x93 move \xc2\xb7 Enter open \xc2\xb7 m more \xc2\xb7 Esc close"
		                      : "Tab next list \xc2\xb7 \xe2\x86\x91/\xe2\x86\x93 move \xc2\xb7 Enter open \xc2\xb7 Esc close",
		                      A_NORMAL, PAIR_POPUP_DIM);
	else
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
		                      lattice_media_picker_get_group_has_more(self->media_picker, group)
		                      ? "Tab provider \xc2\xb7 \xe2\x86\x91/\xe2\x86\x93 move \xc2\xb7 Enter send \xc2\xb7 m more \xc2\xb7 Esc close"
		                      : "Tab provider \xc2\xb7 \xe2\x86\x91/\xe2\x86\x93 move \xc2\xb7 Enter send \xc2\xb7 Esc close",
		                      A_NORMAL, PAIR_POPUP_DIM);
}

/* The picture being sent, kept for "send anyway". */
typedef struct
{
	LatticeTuiBackend      *self;     /* ref while sending, else NULL */
	LatticeMediaPicker     *picker;   /* ref */
	LatticeMediaPickerItem *item;     /* ref */
} Choice;

static void
choice_free(
	gpointer data
){
	Choice *choice = data;

	g_clear_object(&choice->self);
	g_object_unref(choice->picker);
	g_object_unref(choice->item);
	g_free(choice);
}

static void on_chosen(GObject *source, GAsyncResult *result, gpointer user_data);

static void
choose(
	LatticeTuiBackend      *self,
	LatticeMediaPicker     *picker,
	LatticeMediaPickerItem *item
){
	Choice *choice = g_new0(Choice, 1);

	choice->self = g_object_ref(self);
	choice->picker = g_object_ref(picker);
	choice->item = g_object_ref(item);
	lattice_tui_set_status(self, "Sending\xe2\x80\xa6");
	lattice_media_picker_choose_async(picker, item, NULL, on_chosen, choice);
}

/* "Send anyway" (TuiSendAgain): the same picture; the library fetches,
 * checks and sends it to the picker's own room. */
static void
choose_again(
	LatticeTuiBackend     *self,
	LatticeChatController *controller,
	gpointer               data
){
	Choice *choice = data;

	(void)controller;
	choose(self, choice->picker, choice->item);
}

static void
on_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Choice *choice = user_data;
	g_autoptr(LatticeTuiBackend) self = g_steal_pointer(&choice->self);
	g_autoptr(GError) error = NULL;

	if (lattice_media_picker_choose_finish(LATTICE_MEDIA_PICKER(source), result, &error))
		lattice_tui_set_status(self, "Sent.");
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) && self->app != NULL &&
	         self->room_id != NULL && g_strcmp0(self->room_id, lattice_media_picker_get_room_id(choice->picker)) == 0)
	{
		/* the question takes the picker's place; the picture goes to the
		 * room, also from a thread */
		lattice_tui_overlay_dismiss(self, TUI_OVERLAY_MEDIA_PICKER);
		lattice_tui_send_confirm_ask(self, lattice_app_get_chat_controller(self->app, self->room_id), error->message,
		                             TRUE, choose_again, choice, choice_free);
		return;
	}
	else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_autofree gchar *text = g_strdup_printf("Could not send it: %s", error->message);

		lattice_tui_set_status(self, text);
	}
	choice_free(choice);
}

/* the card's action @i; the card shows how it goes */
static void
card_act(
	LatticeTuiBackend *self,
	guint              i
){
	g_autoptr(GError) error = NULL;

	if (!lattice_media_picker_act(self->media_picker, self->picker_card, i, &error))
		lattice_tui_set_status(self, error->message);
}

/* a key while a card is open; every one is used */
static void
card_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	const gchar * const *actions = lattice_media_picker_item_get_actions(self->picker_card);
	gint n = actions != NULL ? (gint)g_strv_length((gchar **)actions) : 0;

	if (!function_key && ch == 27)
		card_close(self);
	else if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->picker_action = MIN(self->picker_action + 1, MAX(n - 1, 0));
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->picker_action = MAX(self->picker_action - 1, 0);
	else if (!function_key && ch >= '1' && ch < (wint_t)('1' + n))
		card_act(self, (guint)(ch - '1'));
	else if (((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'))) && n > 0)
		card_act(self, (guint)CLAMP(self->picker_action, 0, n - 1));
	lattice_tui_queue_redraw(self);
}

gboolean
lattice_tui_media_picker_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_auto(GStrv) groups = NULL;
	g_autoptr(GError) error = NULL;
	GListModel *items;
	const gchar *group;
	guint n;

	if (self->media_picker == NULL)
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	if (self->picker_card != NULL)
	{
		card_key(self, ch, function_key);
		return TRUE;
	}
	if (!function_key && ch == 27)
	{
		LatticeMediaPicker *picker = g_steal_pointer(&self->media_picker);

		g_signal_handlers_disconnect_by_data(picker, self);
		lattice_media_picker_close(picker);
		g_object_unref(picker);
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	groups = lattice_media_picker_dup_groups(self->media_picker);
	n = g_strv_length(groups);
	group = current_group(self, groups);
	items = group != NULL ? lattice_media_picker_get_items(self->media_picker, group) : NULL;
	if (!function_key && ch == '\t' && n > 0)
	{
		self->picker_tab = (self->picker_tab + 1) % n;
		self->ov_sel = 0;
	}
	else if (function_key && ch == KEY_BTAB && n > 0)
	{
		self->picker_tab = (self->picker_tab + n - 1) % n;
		self->ov_sel = 0;
	}
	else if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_sel++;
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (!function_key && ch == 'm' && group != NULL)
	{
		if (!lattice_media_picker_load_more(self->media_picker, group, &error))
			lattice_tui_set_status(self, error->message);
	}
	else if (((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'))) && items != NULL &&
	         g_list_model_get_n_items(items) > 0)
	{
		LatticeMediaPickerItem *item = lattice_media_picker_lookup(self->media_picker, group, (guint)self->ov_sel);

		if (item != NULL && lattice_media_picker_item_get_is_card(item))
		{
			card_close(self);
			self->picker_card = g_object_ref(item);
		}
		else if (item != NULL)
			choose(self, self->media_picker, item);
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
