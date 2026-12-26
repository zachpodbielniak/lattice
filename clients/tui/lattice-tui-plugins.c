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
 *   [off] GitLab issue  glab-issue · lua · off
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
	ROW_SCOPE,       /* a folder or site under a capability: not selectable */
	ROW_SETTING      /* one of the plugin's settings */
} RowKind;

typedef struct
{
	RowKind  kind;
	gchar   *plugin;
	gchar   *capability;   /* ROW_SETTING: "network" for a site setting */
	gchar   *setting;      /* ROW_SETTING: its key */
	gchar   *text;
} Row;

static void
row_free(
	gpointer data
){
	Row *row = data;

	g_free(row->plugin);
	g_free(row->capability);
	g_free(row->setting);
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
		/* its settings: a check box, a choice or a line of text each */
		{
			g_auto(GStrv) keys = lattice_plugin_get_setting_keys(plugin);

			for (j = 0; keys != NULL && keys[j] != NULL; j++)
			{
				Row *set = g_new0(Row, 1);

				set->kind = ROW_SETTING;
				set->plugin = g_strdup(lattice_plugin_get_id(plugin));
				set->setting = g_strdup(keys[j]);
				if (lattice_plugin_get_setting_is_origin(plugin, keys[j]))
					set->capability = g_strdup("network");
				set->text = g_strdup(lattice_plugin_get_setting_label(plugin, keys[j]));
				g_ptr_array_add(rows, set);
			}
		}
	}
	return rows;
}

/* What a setting's line shows after its label. */
static gchar *
setting_value_text(
	LatticePlugin *plugin,
	const gchar   *key
){
	const gchar *value = lattice_plugin_get_setting(plugin, key);
	const gchar *example;

	switch (lattice_plugin_get_setting_type(plugin, key))
	{
	case LATTICE_PLUGIN_SETTING_SECRET:
		/* never shown: only whether one is saved */
		return g_strdup(g_strcmp0(value, LATTICE_PLUGIN_SECRET_SAVED) == 0
		                ? "(saved; Enter types a new one, empty forgets it)" : "(not set; Enter to type it)");
	case LATTICE_PLUGIN_SETTING_TOGGLE:
		return g_strdup(g_strcmp0(value, "true") == 0 ? "[x]" : "[ ]");
	case LATTICE_PLUGIN_SETTING_CHOICE:
		return g_strdup_printf("< %s >", value != NULL ? value : "");
	case LATTICE_PLUGIN_SETTING_TEXT:
	default:
		if (value != NULL && *value != '\0')
			return g_strdup(value);
		example = lattice_plugin_get_setting_placeholder(plugin, key);
		return example != NULL ? g_strdup_printf("(not set; for example %s)", example) : g_strdup("(not set)");
	}
}

/* A setting's new value: kept, then saved and reloaded; a new site the
 * plugin may not reach yet is asked about first.  FALSE: refused. */
static void commit(LatticeTuiBackend *self, gboolean ok, GError *error, const gchar *done);

/* a token kept in (or forgotten from) the secret store */
static void
on_secret_kept(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeTuiBackend) self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_plugin_manager_set_secret_finish(LATTICE_PLUGIN_MANAGER(source), result, &error);

	commit(self, ok, error, "Saved (the token is in the secret store, not the configuration)");
}

static void
apply_setting(
	LatticeTuiBackend *self,
	Row               *row,
	const gchar       *value
);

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

	/* the name is the plugin's own word; the id is what is turned on */
	if (capability == NULL)
		g_string_append_printf(text, "Turn on %s (%s)? It will be able to:", lattice_plugin_get_name(plugin),
		                       lattice_plugin_get_id(plugin));
	else
		g_string_append_printf(text, "Allow %s (%s) to:", lattice_plugin_get_name(plugin),
		                       lattice_plugin_get_id(plugin));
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

/* The question a yes on @row would answer. */
static gchar *
row_question(
	Row           *row,
	LatticePlugin *plugin
){
	return consent_text(plugin, row->kind == ROW_PLUGIN ? NULL
	                            : row->kind == ROW_SETTING ? "network" : row->capability);
}

/* Asks @question (transfer full), from its first line. */
static void
ask(
	LatticeTuiBackend *self,
	gchar             *question
){
	g_free(self->ov_confirm);
	self->ov_confirm = question;
	self->consent_top = 0;
	self->consent_seen = FALSE;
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
	g_autoptr(GPtrArray) question = NULL;
	gint q_rows = 0;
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
		lattice_tui_draw_text(y + 4, x + 2, w - 4, "No plugins installed (put your own in ~/.config/lattice/plugins, or run make install-plugins).",
		                      A_NORMAL, PAIR_POPUP);
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX((gint)rows->len - 1, 0));

	/* the question (several lines) sits above the key line; one longer than
	 * the box scrolls, and "y" waits until its end was on screen */
	if (self->ov_confirm != NULL)
	{
		question = lattice_tui_wrap_rows(self->ov_confirm, MAX(w - 4, 8));
		q_rows = MIN((gint)question->len, MAX(1, h - 8));
		self->consent_top = CLAMP(self->consent_top, 0, (gint)question->len - q_rows);
		if (self->consent_top + q_rows >= (gint)question->len)
			self->consent_seen = TRUE;
	}
	bottom = y + h - 3 - q_rows;
	line = y + 4;
	/* the selection stays in view, with its scopes' first line */
	self->ov_top = CLAMP(self->ov_top, MAX(0, self->ov_sel - MAX(1, bottom - line) + 1), self->ov_sel);
	for (i = (guint)self->ov_top; i < rows->len && line < bottom; i++, line++)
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
		case ROW_SETTING:
		{
			LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, row->plugin);
			g_autofree gchar *value = NULL;
			g_autofree gchar *label = g_strdup_printf("%s:", row->text);
			gboolean editing = sel && self->ov_editing;

			if (plugin == NULL)
				break;
			/* a secret being typed is drawn as dots */
			if (editing && lattice_plugin_get_setting_type(plugin, row->setting) == LATTICE_PLUGIN_SETTING_SECRET)
			{
				GString *dots = g_string_new(NULL);
				glong k;

				for (k = 0; k < g_utf8_strlen(self->ov_edit->str, -1); k++)
					g_string_append(dots, "\xe2\x80\xa2");
				g_string_append_c(dots, '_');
				value = g_string_free(dots, FALSE);
			}
			else
				value = editing ? g_strdup_printf("%s_", self->ov_edit->str) : setting_value_text(plugin, row->setting);
			lattice_tui_fill(line, x + 1, 1, w - 2, pair);
			lattice_tui_draw_text(line, x + 8, 28, label, sel ? A_BOLD : A_NORMAL, pair);
			lattice_tui_draw_text(line, x + 37, w - 39, value, A_NORMAL,
			                      editing ? PAIR_COMPOSER : (sel ? PAIR_POPUP_SEL : PAIR_ACCENT));
			break;
		}
		case ROW_SCOPE:
		default:
			lattice_tui_draw_text(line, x + 14, w - 16, row->text, A_NORMAL, PAIR_POPUP_DIM);
			break;
		}
	}
	for (i = 0; (gint)i < q_rows; i++)
		lattice_tui_draw_text(bottom + (gint)i, x + 2, w - 4,
		                      g_ptr_array_index(question, (guint)self->consent_top + i), A_BOLD, PAIR_WARNING);
	if (question == NULL && self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, self->ov_editing
	                      ? "type the value \xc2\xb7 Enter save \xc2\xb7 Esc cancel"
	                      : question != NULL && !self->consent_seen ? "j or PgDn shows the rest of the question \xc2\xb7 Esc no"
	                      : question != NULL ? "y allow \xc2\xb7 any other key: no"
	                      : "j/k move \xc2\xb7 Enter turn on/off, allow/take back, change a setting \xc2\xb7 "
	                        "d turn off \xc2\xb7 r reload \xc2\xb7 Esc close",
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

static void
apply_setting(
	LatticeTuiBackend *self,
	Row               *row,
	const gchar       *value
){
	LatticePluginManager *manager = manager_of(self);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, row->plugin);
	g_autoptr(GError) error = NULL;

	if (plugin == NULL)
		return;
	if (!lattice_plugin_manager_set_setting(manager, row->plugin, row->setting, value, &error))
	{
		set_status(self, error->message);
		return;
	}
	if (row->capability != NULL && lattice_plugin_manager_is_enabled(manager, row->plugin) &&
	    !lattice_plugin_manager_is_granted(manager, row->plugin, "network"))
	{
		/* y grants it; anything else saves the site, unreached */
		ask(self, consent_text(plugin, "network"));
		return;
	}
	commit(self, TRUE, NULL, "Saved");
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

	/* a setting's text being typed: Enter keeps it, Esc does not */
	if (self->ov_editing)
	{
		if (!function_key && ch == 27)
		{
			self->ov_editing = FALSE;
			set_status(self, "Nothing changed");
		}
		else if ((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n')))
		{
			self->ov_editing = FALSE;
			if (row != NULL && row->kind == ROW_SETTING && plugin != NULL &&
			    lattice_plugin_get_setting_type(plugin, row->setting) == LATTICE_PLUGIN_SETTING_SECRET)
			{
				/* to the secret store; the typed text is wiped from the editor */
				lattice_plugin_manager_set_secret_async(manager_of(self), row->plugin, row->setting,
				                                        self->ov_edit->len > 0 ? self->ov_edit->str : NULL, NULL,
				                                        on_secret_kept, g_object_ref(self));
				explicit_bzero(self->ov_edit->str, self->ov_edit->len);
				g_string_truncate(self->ov_edit, 0);
			}
			else if (row != NULL && row->kind == ROW_SETTING)
				apply_setting(self, row, self->ov_edit->len > 0 ? self->ov_edit->str : NULL);
		}
		else
			lattice_tui_field_key(self->ov_edit, ch, function_key, LATTICE_PLUGIN_SETTING_MAX_BYTES);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}

	/* a pending consent question: y allows, anything else does not */
	if (self->ov_confirm != NULL)
	{
		g_autofree gchar *now = NULL;
		gboolean yes = !function_key && (ch == 'y' || ch == 'Y');

		/* reading it is no answer */
		if ((function_key && (ch == KEY_DOWN || ch == KEY_NPAGE)) || (!function_key && ch == 'j'))
		{
			self->consent_top += ch == KEY_NPAGE ? 5 : 1;
			lattice_tui_queue_redraw(self);
			return TRUE;
		}
		if ((function_key && (ch == KEY_UP || ch == KEY_PPAGE)) || (!function_key && ch == 'k'))
		{
			self->consent_top = MAX(0, self->consent_top - (ch == KEY_PPAGE ? 5 : 1));
			lattice_tui_queue_redraw(self);
			return TRUE;
		}
		if (yes && !self->consent_seen)
			return TRUE;
		/* the plugins were loaded again meanwhile: only what the question
		 * said, of the plugin it named, is allowed */
		if (plugin != NULL && row->kind != ROW_SCOPE)
			now = row_question(row, plugin);
		if (yes && g_strcmp0(now, self->ov_confirm) != 0)
			set_status(self, "The plugin asks for something else now: nothing was allowed, look again");
		else if (yes)
		{
			if (row->kind == ROW_PLUGIN)
				commit(self, lattice_plugin_manager_approve(manager, plugin, &error), error, "Turned on");
			else
				commit(self, lattice_plugin_manager_set_granted(manager, row->plugin,
				                                                row->kind == ROW_SETTING ? "network" : row->capability,
				                                                TRUE, &error),
				       error, "Allowed");
		}
		else if (row != NULL && row->kind == ROW_SETTING)
			/* the new site is kept, but not reached until allowed */
			commit(self, TRUE, NULL, "Saved; the plugin cannot reach that site until you allow it");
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
			ask(self, consent_text(plugin, NULL));
		else
			commit(self, lattice_plugin_manager_set_enabled(manager, row->plugin, FALSE, &error), error,
			       "Turned off; its permissions were taken back");
	}
	else if (enter && plugin != NULL && row->kind == ROW_SETTING)
	{
		const gchar *value = lattice_plugin_get_setting(plugin, row->setting);

		switch (lattice_plugin_get_setting_type(plugin, row->setting))
		{
		case LATTICE_PLUGIN_SETTING_TOGGLE:
			apply_setting(self, row, g_strcmp0(value, "true") == 0 ? "false" : "true");
			break;
		case LATTICE_PLUGIN_SETTING_CHOICE:
		{
			/* the next choice, round */
			g_auto(GStrv) choices = lattice_plugin_get_setting_choices(plugin, row->setting);
			guint n = choices != NULL ? g_strv_length(choices) : 0;
			guint i;

			for (i = 0; i < n && g_strcmp0(choices[i], value) != 0; i++)
				;
			if (n > 0)
				apply_setting(self, row, choices[(i + 1) % n]);
			break;
		}
		case LATTICE_PLUGIN_SETTING_TEXT:
		default:
			g_string_assign(self->ov_edit, value != NULL ? value : "");
			self->ov_editing = TRUE;
			break;
		case LATTICE_PLUGIN_SETTING_SECRET:
			/* typed fresh, never shown */
			g_string_truncate(self->ov_edit, 0);
			self->ov_editing = TRUE;
			break;
		}
	}
	else if (enter && plugin != NULL && row->kind == ROW_CAPABILITY)
	{
		if (lattice_plugin_manager_is_granted(manager, row->plugin, row->capability))
			commit(self, lattice_plugin_manager_set_granted(manager, row->plugin, row->capability, FALSE, &error),
			       error, "Taken back");
		else if (!lattice_plugin_manager_is_enabled(manager, row->plugin))
			set_status(self, "Turn the plugin on first (Enter on its line)");
		else
			ask(self, consent_text(plugin, row->capability));
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
