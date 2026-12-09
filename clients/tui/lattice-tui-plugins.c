/* lattice-tui-plugins.c - the plugin consent overlay (/plugins)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Plugins are opt-in.  Every installed plugin is a line with its switch,
 * and under it each capability its manifest requests, the folders and
 * sites of files and network listed:
 *
 *   [on ] Org capture  org-capture · lua · on
 *         [x] Add /commands to the composer
 *         [x] Use these files and folders on this computer
 *               read and write /home/you/Documents/notes/00_inbox
 *   [off] GitLab issue  gitlab-issue · lua · off
 *
 * Enter on an off plugin shows everything it asks for and turns it on
 * only on y (lattice_plugin_manager_approve(): on, and exactly that
 * granted).  Enter on an on plugin turns it off and takes its grants
 * back; when it now asks for more than was approved, Enter reviews
 * instead (d always turns it off).  Enter on a permission takes it back,
 * or gives it again after a y.  The frontend saves the configuration and
 * reloads the plugins at once.
 */

#include "lattice-tui-private.h"

#include <string.h>

typedef enum
{
	ROW_PLUGIN,
	ROW_CAPABILITY,
	ROW_SCOPE        /* a folder or site under a capability: not selectable */
} RowKind;

typedef struct
{
	RowKind  kind;
	gchar   *plugin;
	gchar   *capability;
	gchar   *text;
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

static LatticePluginManager *
manager_of(
	LatticeTuiBackend *self
){
	return lattice_app_get_plugins(self->app);
}

/* Whether @id is on but asks for something not approved (now). */
static gboolean
waiting(
	LatticePluginManager *manager,
	LatticePlugin        *plugin
){
	g_auto(GStrv) unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);

	return lattice_plugin_manager_is_enabled(manager, lattice_plugin_get_id(plugin)) && unapproved != NULL &&
	       unapproved[0] != NULL;
}

/* Plugin, capability and scope rows, in plugin order. */
static GPtrArray *
build_rows(
	LatticeTuiBackend *self
){
	GPtrArray *rows = g_ptr_array_new_with_free_func(row_free);
	LatticePluginManager *manager = manager_of(self);
	GListModel *plugins = lattice_plugin_manager_get_plugins(manager);
	guint i;

	for (i = 0; plugins != NULL && i < g_list_model_get_n_items(plugins); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(plugins, i);
		g_auto(GStrv) requested = lattice_plugin_get_requested_capabilities(plugin);
		gboolean on = lattice_plugin_manager_is_enabled(manager, lattice_plugin_get_id(plugin));
		Row *head = g_new0(Row, 1);
		const gchar *state;
		guint j;

		if (!on)
			state = "off";
		else if (waiting(manager, plugin))
			state = "on, asks for more than you approved (Enter to review)";
		else if (lattice_plugin_get_state(plugin) == LATTICE_PLUGIN_STATE_FAILED)
			state = "on, failed";
		else
			state = "on";
		head->kind = ROW_PLUGIN;
		head->plugin = g_strdup(lattice_plugin_get_id(plugin));
		head->text = g_strdup_printf("%s  %s \xc2\xb7 %s \xc2\xb7 %s", lattice_plugin_get_name(plugin),
		                             lattice_plugin_get_id(plugin), lattice_plugin_get_runtime(plugin), state);
		g_ptr_array_add(rows, head);
		for (j = 0; requested != NULL && requested[j] != NULL; j++)
		{
			g_auto(GStrv) scope = lattice_plugin_get_capability_scope(plugin, requested[j]);
			Row *cap = g_new0(Row, 1);
			guint k;

			cap->kind = ROW_CAPABILITY;
			cap->plugin = g_strdup(lattice_plugin_get_id(plugin));
			cap->capability = g_strdup(requested[j]);
			cap->text = g_strdup(lattice_plugin_capability_describe(requested[j]));
			g_ptr_array_add(rows, cap);
			for (k = 0; scope != NULL && scope[k] != NULL; k++)
			{
				Row *where = g_new0(Row, 1);

				where->kind = ROW_SCOPE;
				where->text = g_strdup(scope[k]);
				g_ptr_array_add(rows, where);
			}
		}
	}
	return rows;
}

/* The question shown before anything is granted: every line of it. */
static gchar *
consent_text(
	LatticePlugin *plugin,
	const gchar   *capability
){
	g_auto(GStrv) requested = capability == NULL ? lattice_plugin_get_requested_capabilities(plugin)
	                                             : g_strsplit(capability, "\n", 1);
	g_autoptr(GString) text = g_string_new(NULL);
	guint i;

	if (capability == NULL)
		g_string_append_printf(text, "Turn on %s? It will be able to:", lattice_plugin_get_name(plugin));
	else
		g_string_append_printf(text, "Allow %s to:", lattice_plugin_get_name(plugin));
	if (requested == NULL || requested[0] == NULL)
		g_string_append(text, "\n  nothing beyond running its own code, sandboxed");
	for (i = 0; requested != NULL && requested[i] != NULL; i++)
	{
		g_auto(GStrv) scope = lattice_plugin_get_capability_scope(plugin, requested[i]);
		guint j;

		g_string_append_printf(text, "\n  \xe2\x80\xa2 %s", lattice_plugin_capability_describe(requested[i]));
		for (j = 0; scope != NULL && scope[j] != NULL; j++)
			g_string_append_printf(text, "\n      %s", scope[j]);
	}
	g_string_append(text, "\nNothing else. Allow? (y/n)");
	return g_string_free(g_steal_pointer(&text), FALSE);
}

void
lattice_tui_plugins_open(
	LatticeTuiBackend *self
){
	lattice_tui_overlay_open(self, TUI_OVERLAY_PLUGINS);
	self->ov_sel = 0;
}

void
lattice_tui_plugins_draw(
	LatticeTuiBackend *self
){
	g_autoptr(GPtrArray) rows = build_rows(self);
	LatticePluginManager *manager = manager_of(self);
	g_auto(GStrv) question = NULL;
	gint bottom;
	gint y;
	gint x;
	gint h;
	gint w;
	gint line;
	guint i;

	w = 100;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Plugins");
	lattice_tui_draw_text(y + 2, x + 2, w - 4,
	                      "Plugins are off until you turn them on and accept what they ask for; they run sandboxed.",
	                      A_NORMAL, PAIR_POPUP_DIM);
	if (!lattice_plugin_manager_is_loaded(manager_of(self)))
		lattice_tui_draw_text(y + 4, x + 2, w - 4, "Loading plugins\xe2\x80\xa6", A_NORMAL, PAIR_POPUP);
	else if (rows->len == 0)
		lattice_tui_draw_text(y + 4, x + 2, w - 4, "No plugins installed (~/.local/share/lattice/plugins).",
		                      A_NORMAL, PAIR_POPUP);
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX((gint)rows->len - 1, 0));

	/* the question (several lines) sits above the key line */
	question = self->ov_confirm != NULL ? g_strsplit(self->ov_confirm, "\n", -1) : NULL;
	bottom = y + h - 3 - (question != NULL ? (gint)g_strv_length(question) : 0);
	line = y + 4;
	for (i = 0; i < rows->len && line < bottom; i++, line++)
	{
		Row *row = rows->pdata[i];
		gboolean sel = ((gint)i == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;

		switch (row->kind)
		{
		case ROW_PLUGIN:
			lattice_tui_fill(line, x + 1, 1, w - 2, pair);
			lattice_tui_draw_text(line, x + 2, 5,
			                      lattice_plugin_manager_is_enabled(manager, row->plugin) ? "[on ]" : "[off]",
			                      A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
			lattice_tui_draw_text(line, x + 8, w - 10, row->text, A_BOLD, pair);
			break;
		case ROW_CAPABILITY:
			lattice_tui_fill(line, x + 1, 1, w - 2, pair);
			lattice_tui_draw_text(line, x + 8, 4,
			                      lattice_plugin_manager_is_granted(manager, row->plugin, row->capability) ? "[x]"
			                                                                                               : "[ ]",
			                      A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
			lattice_tui_draw_text(line, x + 12, w - 14, row->text, sel ? A_BOLD : A_NORMAL, pair);
			break;
		case ROW_SCOPE:
		default:
			lattice_tui_draw_text(line, x + 14, w - 16, row->text, A_NORMAL, PAIR_POPUP_DIM);
			break;
		}
	}
	for (i = 0; question != NULL && question[i] != NULL; i++)
		lattice_tui_draw_text(bottom + (gint)i, x + 2, w - 4, question[i], A_BOLD, PAIR_WARNING);
	if (question == NULL && self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      "j/k move \xc2\xb7 Enter turn on/off, allow/take back \xc2\xb7 d turn off \xc2\xb7 "
	                      "r reload \xc2\xb7 Esc close",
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

/* Saves and loads the plugins again with the change. */
static void
commit(
	LatticeTuiBackend *self,
	gboolean           ok,
	GError            *error,
	const gchar       *done
){
	if (!ok)
	{
		set_status(self, error != NULL ? error->message : "failed");
		return;
	}
	lattice_tui_save_config(self, NULL);
	/* read and compiled off the main loop; ::loaded redraws */
	lattice_plugin_manager_load_all_async(manager_of(self), NULL, NULL, NULL);
	set_status(self, done);
}

/* The selectable row nearest @sel in @step's direction. */
static gint
move_selection(
	GPtrArray *rows,
	gint       sel,
	gint       step
){
	gint i;

	for (i = sel + step; i >= 0 && i < (gint)rows->len; i += step)
		if (((Row *)rows->pdata[i])->kind != ROW_SCOPE)
			return i;
	return sel;
}

gboolean
lattice_tui_plugins_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GPtrArray) rows = build_rows(self);
	LatticePluginManager *manager = manager_of(self);
	g_autoptr(GError) error = NULL;
	LatticePlugin *plugin;
	Row *row;
	gboolean enter = (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n' || ch == ' '));

	row = (self->ov_sel >= 0 && (guint)self->ov_sel < rows->len) ? rows->pdata[self->ov_sel] : NULL;
	plugin = row != NULL && row->plugin != NULL ? lattice_plugin_manager_lookup(manager, row->plugin) : NULL;

	/* a pending consent question: y allows, anything else does not */
	if (self->ov_confirm != NULL)
	{
		if (!function_key && (ch == 'y' || ch == 'Y') && plugin != NULL)
		{
			if (row->kind == ROW_PLUGIN)
				commit(self, lattice_plugin_manager_approve(manager, plugin, &error), error, "Turned on");
			else
				commit(self, lattice_plugin_manager_set_granted(manager, row->plugin, row->capability, TRUE, &error),
				       error, "Allowed");
		}
		else
			set_status(self, "Nothing changed");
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
		self->ov_sel = move_selection(rows, self->ov_sel, 1);
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = move_selection(rows, self->ov_sel, -1);
	else if (!function_key && ch == 'r')
	{
		lattice_plugin_manager_load_all_async(manager, NULL, NULL, NULL);
		set_status(self, "Reloading plugins\xe2\x80\xa6");
	}
	else if (!function_key && ch == 'd' && plugin != NULL)
		commit(self, lattice_plugin_manager_set_enabled(manager, row->plugin, FALSE, &error), error,
		       "Turned off; its permissions were taken back");
	else if (enter && plugin != NULL && row->kind == ROW_PLUGIN)
	{
		if (!lattice_plugin_manager_is_enabled(manager, row->plugin) || waiting(manager, plugin))
			self->ov_confirm = consent_text(plugin, NULL);
		else
			commit(self, lattice_plugin_manager_set_enabled(manager, row->plugin, FALSE, &error), error,
			       "Turned off; its permissions were taken back");
	}
	else if (enter && plugin != NULL && row->kind == ROW_CAPABILITY)
	{
		if (lattice_plugin_manager_is_granted(manager, row->plugin, row->capability))
			commit(self, lattice_plugin_manager_set_granted(manager, row->plugin, row->capability, FALSE, &error),
			       error, "Taken back");
		else if (!lattice_plugin_manager_is_enabled(manager, row->plugin))
			set_status(self, "Turn the plugin on first (Enter on its line)");
		else
			self->ov_confirm = consent_text(plugin, row->capability);
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
