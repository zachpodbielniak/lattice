/* lattice-tui-plugins.c - the plugin consent overlay (/plugins)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every installed plugin with its state, and under it each capability its
 * manifest requests with a [x] when plugins.grants grants it:
 *
 *   Hello (Lua)  hello-lua · lua · Loaded
 *     [x] commands       Add /commands to the composer
 *   Shout  shout · lua · Loaded
 *     [ ] read_messages  Read the messages you receive and send (decrypted)
 *
 * Enter or Space on a capability: granting asks y/n first (consent, with
 * what it lets the plugin do), taking back does not.  The library edits
 * plugins.grants (other entries kept) and the frontend saves; r reloads
 * the plugins so the change applies.
 */

#include "lattice-tui-private.h"

#include <string.h>

typedef struct
{
	gchar *plugin;      /* NULL for a header row */
	gchar *capability;
	gchar *text;        /* the header's line */
} Row;

static void
row_free(
	gpointer data
){
	Row *row = data;

	g_free(row->plugin);
	g_free(row->capability);
	g_free(row->text);
	g_free(row);
}

/* Header and capability rows, in plugin order. */
static GPtrArray *
build_rows(
	LatticeTuiBackend *self
){
	GPtrArray *rows = g_ptr_array_new_with_free_func(row_free);
	GListModel *plugins = lattice_plugin_manager_get_plugins(lattice_app_get_plugins(self->app));
	guint i;

	for (i = 0; plugins != NULL && i < g_list_model_get_n_items(plugins); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(plugins, i);
		g_auto(GStrv) requested = lattice_plugin_get_requested_capabilities(plugin);
		Row *head = g_new0(Row, 1);
		const gchar *state;
		guint j;

		switch (lattice_plugin_get_state(plugin))
		{
		case LATTICE_PLUGIN_STATE_LOADED: state = "loaded"; break;
		case LATTICE_PLUGIN_STATE_FAILED: state = "failed"; break;
		case LATTICE_PLUGIN_STATE_DISABLED: state = "disabled"; break;
		case LATTICE_PLUGIN_STATE_UNLOADED:
		default: state = "not loaded"; break;
		}
		head->text = g_strdup_printf("%s  %s \xc2\xb7 %s \xc2\xb7 %s",
		                             lattice_plugin_get_name(plugin) != NULL ? lattice_plugin_get_name(plugin)
		                                                                     : lattice_plugin_get_id(plugin),
		                             lattice_plugin_get_id(plugin), lattice_plugin_get_runtime(plugin), state);
		g_ptr_array_add(rows, head);
		for (j = 0; requested != NULL && requested[j] != NULL; j++)
		{
			Row *cap = g_new0(Row, 1);

			cap->plugin = g_strdup(lattice_plugin_get_id(plugin));
			cap->capability = g_strdup(requested[j]);
			g_ptr_array_add(rows, cap);
		}
	}
	return rows;
}

void
lattice_tui_plugins_open(
	LatticeTuiBackend *self
){
	lattice_tui_overlay_open(self, TUI_OVERLAY_PLUGINS);
	self->ov_sel = 1;
}

void
lattice_tui_plugins_draw(
	LatticeTuiBackend *self
){
	g_autoptr(GPtrArray) rows = build_rows(self);
	LatticePluginManager *manager = lattice_app_get_plugins(self->app);
	gint y;
	gint x;
	gint h;
	gint w;
	gint line;
	guint i;

	w = 100;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Plugins");
	lattice_tui_draw_text(y + 2, x + 2, w - 4, "Plugins run sandboxed and get only what you allow here.",
	                      A_NORMAL, PAIR_POPUP_DIM);
	if (rows->len == 0)
		lattice_tui_draw_text(y + 4, x + 2, w - 4, "No plugins installed (~/.local/share/lattice/plugins).",
		                      A_NORMAL, PAIR_POPUP);
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX((gint)rows->len - 1, 0));
	line = y + 4;
	for (i = 0; i < rows->len && line < y + h - 3; i++, line++)
	{
		Row *row = rows->pdata[i];
		gboolean sel = ((gint)i == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;

		if (row->plugin == NULL)
		{
			lattice_tui_draw_text(line, x + 2, w - 4, row->text, A_BOLD, PAIR_POPUP);
			continue;
		}
		lattice_tui_fill(line, x + 1, 1, w - 2, pair);
		lattice_tui_draw_text(line, x + 4, 4,
		                      lattice_plugin_manager_is_granted(manager, row->plugin, row->capability) ? "[x]" : "[ ]",
		                      A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
		lattice_tui_draw_text(line, x + 8, 16, row->capability, sel ? A_BOLD : A_NORMAL, pair);
		lattice_tui_draw_text(line, x + 25, w - 27, lattice_plugin_capability_describe(row->capability), A_NORMAL,
		                      sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
	}
	if (self->ov_confirm != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_confirm, A_BOLD, PAIR_WARNING);
	else if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      "j/k move \xc2\xb7 Enter grant or take back \xc2\xb7 r reload plugins \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

static void
set_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->ov_status);
	self->ov_status = g_strdup(text);
}

/* Writes the grant and saves the config. */
static void
apply(
	LatticeTuiBackend *self,
	const gchar       *plugin,
	const gchar       *capability,
	gboolean           granted
){
	g_autoptr(GError) error = NULL;

	if (!lattice_plugin_manager_set_granted(lattice_app_get_plugins(self->app), plugin, capability, granted, &error) ||
	    !lattice_config_save(lattice_app_get_config(self->app), &error))
		set_status(self, error->message);
	else
		set_status(self, granted ? "Granted; r reloads the plugins" : "Taken back; r reloads the plugins");
}

gboolean
lattice_tui_plugins_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GPtrArray) rows = build_rows(self);
	Row *row;
	gboolean enter = (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n' || ch == ' '));

	/* a pending consent question: y grants, anything else does not */
	if (self->ov_confirm != NULL)
	{
		row = (self->ov_sel >= 0 && (guint)self->ov_sel < rows->len) ? rows->pdata[self->ov_sel] : NULL;
		if (!function_key && (ch == 'y' || ch == 'Y') && row != NULL && row->plugin != NULL)
			apply(self, row->plugin, row->capability, TRUE);
		g_clear_pointer(&self->ov_confirm, g_free);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (!function_key && (ch == 27 || ch == 'q'))
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_sel = MIN(self->ov_sel + 1, MAX((gint)rows->len - 1, 0));
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (!function_key && ch == 'r')
	{
		lattice_plugin_manager_reload(lattice_app_get_plugins(self->app));
		set_status(self, "Plugins reloaded");
	}
	else if (enter && self->ov_sel >= 0 && (guint)self->ov_sel < rows->len &&
	         (row = rows->pdata[self->ov_sel])->plugin != NULL)
	{
		if (lattice_plugin_manager_is_granted(lattice_app_get_plugins(self->app), row->plugin, row->capability))
			apply(self, row->plugin, row->capability, FALSE);
		else
			self->ov_confirm = g_strdup_printf("Allow %s to %s? %s (y/n)", row->plugin, row->capability,
			                                   lattice_plugin_capability_describe(row->capability));
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
