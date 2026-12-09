/* lattice-tui-stickers.c - /sticker in the terminal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * `/sticker NAME` sends the best match of the room's packs (local ones
 * and the account's from the server, searched by the library); `/sticker`
 * alone opens the picker: every sticker as a text preview (its
 * :shortcode:, its description and its pack), typing filters through the
 * library's search, j/k or the arrows move, Enter sends.  Custom emoji need nothing here: the
 * library completes `:shortcode:` and sends the image, and inbound emoji
 * are drawn as their shortcode (lattice-tui-timeline.c).
 */

#include "lattice-tui-private.h"

#include <string.h>

/* The most shortcodes the status line lists. */
#define STICKER_LIST_MAX (12)

typedef struct
{
	LatticeTuiBackend *self;  /* ref */
	gchar             *text;
} LaterStatus;

static gboolean
status_later(
	gpointer data
){
	LaterStatus *later;

	later = data;
	lattice_tui_set_status(later->self, later->text);
	g_object_unref(later->self);
	g_free(later->text);
	g_free(later);
	return G_SOURCE_REMOVE;
}

/*
 * say:
 *
 * The status line after the composer has finished with the command (it
 * sets the command's own feedback, none, once the controller returns).
 */
static void
say(
	LatticeTuiBackend *self,
	const gchar       *text
){
	LaterStatus *later;

	later = g_new0(LaterStatus, 1);
	later->self = g_object_ref(self);
	later->text = g_strdup(text);
	g_idle_add(status_later, later);
}

/* ── the picker ──────────────────────────────────────────────────────── */

#define PICKER_MAX (500)

/* The stickers the filter finds, in the library's order. */
static GListModel *
picker_found(
	LatticeTuiBackend *self
){
	g_autoptr(GListModel) packs = NULL;

	packs = lattice_app_get_sticker_packs(self->app, self->room_id, LATTICE_STICKER_USAGE_STICKER);
	return lattice_sticker_packs_search(packs, self->ov_edit->str, LATTICE_STICKER_USAGE_STICKER, PICKER_MAX);
}

static gboolean
open_picker_later(
	gpointer data
){
	LatticeTuiBackend *self = data;

	g_string_truncate(self->ov_edit, 0);
	lattice_tui_overlay_open(self, TUI_OVERLAY_STICKERS);
	self->ov_sel = 0;
	lattice_tui_queue_redraw(self);
	return G_SOURCE_REMOVE;
}

void
lattice_tui_stickers_draw(
	LatticeTuiBackend *self
){
	g_autoptr(GListModel) found = picker_found(self);
	g_autofree gchar *filter = g_strdup_printf("Filter: %s_", self->ov_edit->str);
	guint n = g_list_model_get_n_items(found);
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	gint top;
	guint i;

	w = 90;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Stickers");
	lattice_tui_fill(y + 2, x + 2, 1, w - 4, PAIR_COMPOSER);
	lattice_tui_draw_text(y + 2, x + 3, w - 6, filter, A_NORMAL, PAIR_COMPOSER);
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX((gint)n - 1, 0));
	if (n == 0)
		lattice_tui_draw_text(y + 4, x + 2, w - 4, "No sticker matches (import a pack, or enable a room's)", A_NORMAL,
		                      PAIR_POPUP_DIM);
	/* keep the selection in view */
	top = MAX(0, self->ov_sel - (h - 8) + 1);
	row = y + 4;
	for (i = (guint)top; i < n && row < y + h - 3; i++, row++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(found, i);
		g_autofree gchar *code = g_strdup_printf(":%s:", lattice_sticker_get_shortcode(sticker));
		const gchar *body = lattice_sticker_get_body(sticker);
		const gchar *pack = lattice_sticker_get_pack_id(sticker);
		gboolean sel = ((gint)i == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;

		lattice_tui_fill(row, x + 1, 1, w - 2, pair);
		lattice_tui_draw_text(row, x + 2, 26, code, A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
		lattice_tui_draw_text(row, x + 29, w - 52, body != NULL ? body : "", A_NORMAL, pair);
		lattice_tui_draw_text(row, x + w - 22, 20, pack != NULL ? pack : "", A_NORMAL,
		                      sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "type to filter \xc2\xb7 \xe2\x86\x91/\xe2\x86\x93 move \xc2\xb7 Enter send \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

gboolean
lattice_tui_stickers_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GListModel) found = NULL;
	g_autoptr(GError) error = NULL;
	guint n;

	if (!function_key && ch == 27)
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	found = picker_found(self);
	n = g_list_model_get_n_items(found);
	if (function_key && ch == KEY_DOWN)
		self->ov_sel = MIN(self->ov_sel + 1, MAX((gint)n - 1, 0));
	else if (function_key && ch == KEY_UP)
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if ((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n')))
	{
		if (n > 0 && self->controller != NULL)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(found, (guint)self->ov_sel);

			if (!lattice_chat_controller_send_sticker(self->controller, sticker, &error))
				lattice_tui_set_status(self, error->message);
			lattice_tui_overlay_close(self);
			return TRUE;
		}
	}
	else
	{
		/* typing filters; the selection starts over */
		lattice_tui_field_key(self->ov_edit, ch, function_key, 64);
		self->ov_sel = 0;
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}

void
lattice_tui_sticker_command(
	LatticeTuiBackend *self,
	const gchar       *argument
){
	g_autoptr(GListModel) packs = NULL;
	g_autoptr(GListModel) found = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;
	guint n;

	name = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	packs = lattice_app_get_sticker_packs(self->app, self->room_id, LATTICE_STICKER_USAGE_STICKER);
	found = lattice_sticker_packs_search(packs, name, LATTICE_STICKER_USAGE_STICKER,
	                                     (*name == '\0') ? STICKER_LIST_MAX + 1 : 1);
	n = g_list_model_get_n_items(found);
	if (n == 0)
	{
		g_autofree gchar *text = !lattice_sticker_store_is_loaded(lattice_app_get_stickers(self->app))
		                         ? g_strdup("/sticker: the sticker packs are still loading; try again in a moment")
		                         : (*name == '\0')
		                         ? g_strdup("/sticker: no sticker packs (import one, or enable a room's)")
		                         : g_strdup_printf("/sticker: nothing called %s", name);

		say(self, text);
		return;
	}
	if (*name == '\0')
	{
		/* the picker (after the composer is done with the command) */
		g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, open_picker_later, g_object_ref(self), g_object_unref);
		return;
	}
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(found, 0);

		if (self->controller == NULL)
			return;
		if (!lattice_chat_controller_send_sticker(self->controller, sticker, &error))
		{
			g_autofree gchar *text = g_strdup_printf("/sticker: %s", error->message);

			say(self, text);
		}
	}
}
