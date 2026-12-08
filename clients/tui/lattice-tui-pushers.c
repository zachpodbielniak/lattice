/* lattice-tui-pushers.c - push gateways (/pushers)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only: the account's pushers as the library lists them
 * (LatticePusher, cleaned), d removes the selected one, a adds one in two
 * steps (the gateway URL, then the push key; the library checks both with
 * matrix-glib's rules before anything is sent).
 */

#include "lattice-tui-private.h"

#include <string.h>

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
on_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	g_autoptr(GError) error = NULL;
	GListModel *list;

	list = lattice_account_get_pushers_finish(LATTICE_ACCOUNT(source), result, &error);
	g_clear_object(&self->pushers);
	self->pushers = list;
	if (list == NULL)
		set_status(self, error->message);
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

static void
reload(
	LatticeTuiBackend *self
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);

	if (account != NULL)
		lattice_account_get_pushers_async(account, NULL, on_listed, g_object_ref(self));
}

static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	g_autoptr(GError) error = NULL;

	if (!lattice_account_pusher_finish(LATTICE_ACCOUNT(source), result, &error))
		set_status(self, error->message);
	else
	{
		set_status(self, "Saved");
		reload(self);
	}
	g_object_unref(self);
}

void
lattice_tui_pushers_open(
	LatticeTuiBackend *self
){
	g_clear_pointer(&self->pusher_url, g_free);
	lattice_tui_overlay_open(self, TUI_OVERLAY_PUSHERS);
	if (lattice_app_get_active_account(self->app) == NULL)
		set_status(self, "Sign in first");
	else
		reload(self);
}

void
lattice_tui_pushers_draw(
	LatticeTuiBackend *self
){
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	guint n;
	guint i;

	w = 100;
	h = MIN(self->rows - 2, 20);
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Push gateways");
	lattice_tui_draw_text(y + 2, x + 2, w - 4,
	                      "Where your homeserver forwards notifications (UnifiedPush or your own gateway).", A_NORMAL,
	                      PAIR_POPUP_DIM);
	n = (self->pushers != NULL) ? g_list_model_get_n_items(self->pushers) : 0;
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX((gint)n - 1, 0));
	row = y + 4;
	if (n == 0)
		lattice_tui_draw_text(row, x + 2, w - 4, self->pushers == NULL ? "Loading\xe2\x80\xa6" : "No push gateways",
		                      A_NORMAL, PAIR_POPUP);
	for (i = 0; i < n && row < y + h - 4; i++, row++)
	{
		g_autoptr(LatticePusher) pusher = g_list_model_get_item(self->pushers, i);
		g_autofree gchar *line = lattice_pusher_describe(pusher);
		gboolean sel = ((gint)i == self->ov_sel);

		lattice_tui_fill(row, x + 1, 1, w - 2, sel ? PAIR_POPUP_SEL : PAIR_POPUP);
		lattice_tui_draw_text(row, x + 2, w - 4, line, sel ? A_BOLD : A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP);
	}
	if (self->ov_editing)
	{
		g_autofree gchar *text = g_strdup_printf("%s_", self->ov_edit->str);
		const gchar *label = (self->pusher_url == NULL) ? "Gateway URL:" : "Push key:";

		lattice_tui_draw_text(y + h - 3, x + 2, 13, label, A_BOLD, PAIR_POPUP);
		lattice_tui_fill(y + h - 3, x + 15, 1, w - 17, PAIR_COMPOSER);
		lattice_tui_draw_text(y + h - 3, x + 16, w - 19, text, A_NORMAL, PAIR_COMPOSER);
	}
	else if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "j/k move \xc2\xb7 a add \xc2\xb7 d remove \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/* The two-step editor: the URL, then the key; then the library checks and sends. */
static void
edit_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GError) error = NULL;
	LatticeAccount *account;

	if (!function_key && ch == 27)
	{
		self->ov_editing = FALSE;
		g_clear_pointer(&self->pusher_url, g_free);
		g_string_truncate(self->ov_edit, 0);
		return;
	}
	if (!((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'))))
	{
		lattice_tui_field_key(self->ov_edit, ch, function_key, 512);
		return;
	}
	if (self->pusher_url == NULL)
	{
		self->pusher_url = g_strdup(self->ov_edit->str);
		g_string_truncate(self->ov_edit, 0);
		return;
	}
	self->ov_editing = FALSE;
	account = lattice_app_get_active_account(self->app);
	if (!lattice_pusher_check(self->pusher_url, self->ov_edit->str, NULL, &error))
		set_status(self, error->message);
	else if (account != NULL)
	{
		set_status(self, "Adding\xe2\x80\xa6");
		lattice_account_add_pusher_async(account, self->pusher_url, self->ov_edit->str, NULL, g_get_host_name(), NULL,
		                                 on_done, g_object_ref(self));
	}
	g_clear_pointer(&self->pusher_url, g_free);
	g_string_truncate(self->ov_edit, 0);
}

gboolean
lattice_tui_pushers_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	guint n = (self->pushers != NULL) ? g_list_model_get_n_items(self->pushers) : 0;

	if (self->ov_editing)
	{
		edit_key(self, ch, function_key);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (!function_key && (ch == 27 || ch == 'q'))
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_sel = MIN(self->ov_sel + 1, MAX((gint)n - 1, 0));
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (!function_key && ch == 'a' && account != NULL)
	{
		g_string_truncate(self->ov_edit, 0);
		g_clear_pointer(&self->pusher_url, g_free);
		self->ov_editing = TRUE;
	}
	else if (!function_key && ch == 'd' && account != NULL && n > 0)
	{
		g_autoptr(LatticePusher) pusher = g_list_model_get_item(self->pushers, (guint)self->ov_sel);

		set_status(self, "Removing\xe2\x80\xa6");
		lattice_account_remove_pusher_async(account, lattice_pusher_get_app_id(pusher),
		                                    lattice_pusher_get_pushkey(pusher), NULL, on_done, g_object_ref(self));
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
