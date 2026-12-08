/* lattice-gtk-plugins.c - the plugin consent UI (Preferences > Plugins)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only: every plugin with the capabilities its manifest
 * requests, each a switch saying whether plugins.grants grants it.
 * Turning one on is consent: the dialog names the plugin and says what
 * the capability lets it do (lattice_plugin_capability_describe()), and
 * nothing is written before "Allow".  Turning one off needs no question.
 * The library edits plugins.grants (lattice_plugin_manager_set_granted(),
 * other entries kept) and the frontend saves; grants take effect when
 * the plugins load again ("Reload plugins").
 */

#include "lattice-gtk-private.h"

typedef struct
{
	LatticeGtkBackend *self;
	gchar             *plugin;
	gchar             *capability;
	GtkWidget         *row;       /* the switch row, ref */
	gboolean           quiet;     /* reverting: ignore the notify */
} GrantRow;

static void
grant_row_free(
	gpointer data
){
	GrantRow *g = data;

	g_free(g->plugin);
	g_free(g->capability);
	g_free(g);
}

/* Writes the grant and saves; a failure reverts the switch. */
static void
apply_grant(
	GrantRow *g,
	gboolean  granted
){
	g_autoptr(GError) error = NULL;
	LatticeApp *app = g->self->app;

	if (!lattice_plugin_manager_set_granted(lattice_app_get_plugins(app), g->plugin, g->capability, granted, &error) ||
	    !lattice_config_save(lattice_app_get_config(app), &error))
	{
		lattice_gtk_toast(g->self, error->message);
		g->quiet = TRUE;
		adw_switch_row_set_active(ADW_SWITCH_ROW(g->row), !granted);
		g->quiet = FALSE;
		return;
	}
	lattice_gtk_toast(g->self, granted ? "Granted; reload the plugins to apply it"
	                                   : "Taken back; reload the plugins to apply it");
}

static void
on_consent(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	GrantRow *g = user_data;

	if (g_strcmp0(response, "allow") == 0)
	{
		apply_grant(g, TRUE);
		return;
	}
	g->quiet = TRUE;
	adw_switch_row_set_active(ADW_SWITCH_ROW(g->row), FALSE);
	g->quiet = FALSE;
}

static void
on_grant_toggled(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	GrantRow *g = user_data;
	g_autofree gchar *heading = NULL;
	AdwDialog *dialog;

	if (g->quiet)
		return;
	if (!adw_switch_row_get_active(ADW_SWITCH_ROW(object)))
	{
		apply_grant(g, FALSE);
		return;
	}
	/* granting is consent: ask, naming the plugin and what it gets */
	heading = g_strdup_printf("Allow \xe2\x80\x9c%s\xe2\x80\x9d to %s?", g->plugin, g->capability);
	dialog = adw_alert_dialog_new(heading, lattice_plugin_capability_describe(g->capability));
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Don't allow", "allow", "Allow", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "allow", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect(dialog, "response", G_CALLBACK(on_consent), g);
	adw_dialog_present(dialog, g->row);
}

static void
on_reload_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;

	lattice_plugin_manager_reload(lattice_app_get_plugins(self->app));
	lattice_gtk_toast(self, "Plugins reloaded");
}

/* "Loaded", "Failed: …": the plugin's state for its row. */
static gchar *
state_line(
	LatticePlugin *plugin
){
	const gchar *reason = lattice_plugin_get_state_reason(plugin);

	switch (lattice_plugin_get_state(plugin))
	{
	case LATTICE_PLUGIN_STATE_LOADED:
		return g_strdup("Loaded");
	case LATTICE_PLUGIN_STATE_DISABLED:
		return g_strdup("Disabled");
	case LATTICE_PLUGIN_STATE_FAILED:
		return g_strdup_printf("Failed: %s", reason != NULL ? reason : "unknown");
	case LATTICE_PLUGIN_STATE_UNLOADED:
	default:
		return g_strdup("Not loaded");
	}
}

/*
 * lattice_gtk_plugins_group_new:
 *
 * The "Installed plugins" group: one expander per plugin, a switch per
 * requested capability, and "Reload plugins".
 */
GtkWidget *
lattice_gtk_plugins_group_new(
	LatticeGtkBackend *self
){
	GtkWidget *group;
	GtkWidget *reload;
	LatticePluginManager *manager;
	GListModel *plugins;
	guint i;

	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Installed plugins");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "Plugins run sandboxed and get only what you allow here. Changes apply "
	                                      "when the plugins are reloaded.");
	reload = gtk_button_new_with_label("Reload plugins");
	gtk_widget_add_css_class(reload, "flat");
	gtk_widget_set_valign(reload, GTK_ALIGN_CENTER);
	g_signal_connect(reload, "clicked", G_CALLBACK(on_reload_clicked), self);
	adw_preferences_group_set_header_suffix(ADW_PREFERENCES_GROUP(group), reload);

	manager = lattice_app_get_plugins(self->app);
	plugins = lattice_plugin_manager_get_plugins(manager);
	if (plugins == NULL || g_list_model_get_n_items(plugins) == 0)
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "No plugins installed");
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Put plugins in ~/.local/share/lattice/plugins");
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
		return group;
	}
	for (i = 0; i < g_list_model_get_n_items(plugins); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(plugins, i);
		g_auto(GStrv) requested = lattice_plugin_get_requested_capabilities(plugin);
		g_autofree gchar *subtitle = NULL;
		g_autofree gchar *state = state_line(plugin);
		GtkWidget *expander;
		guint j;

		expander = adw_expander_row_new();
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(expander), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(expander), lattice_plugin_get_name(plugin) != NULL
		                                                            ? lattice_plugin_get_name(plugin)
		                                                            : lattice_plugin_get_id(plugin));
		subtitle = g_strdup_printf("%s \xc2\xb7 %s \xc2\xb7 %s", lattice_plugin_get_id(plugin),
		                           lattice_plugin_get_runtime(plugin), state);
		adw_expander_row_set_subtitle(ADW_EXPANDER_ROW(expander), subtitle);
		for (j = 0; requested != NULL && requested[j] != NULL; j++)
		{
			GtkWidget *row = adw_switch_row_new();
			GrantRow *g = g_new0(GrantRow, 1);

			g->self = self;
			g->plugin = g_strdup(lattice_plugin_get_id(plugin));
			g->capability = g_strdup(requested[j]);
			g->row = row;
			adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
			adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), requested[j]);
			adw_action_row_set_subtitle(ADW_ACTION_ROW(row), lattice_plugin_capability_describe(requested[j]));
			adw_switch_row_set_active(ADW_SWITCH_ROW(row),
			                          lattice_plugin_manager_is_granted(manager, g->plugin, g->capability));
			g_object_set_data_full(G_OBJECT(row), "lattice-grant", g, grant_row_free);
			g_signal_connect(row, "notify::active", G_CALLBACK(on_grant_toggled), g);
			adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), row);
		}
		if (requested == NULL || requested[0] == NULL)
		{
			GtkWidget *row = adw_action_row_new();

			adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Requests nothing");
			adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), row);
		}
		/* plugins asking for something not granted are opened, for consent */
		for (j = 0; requested != NULL && requested[j] != NULL; j++)
			if (!lattice_plugin_manager_is_granted(manager, lattice_plugin_get_id(plugin), requested[j]))
			{
				adw_expander_row_set_expanded(ADW_EXPANDER_ROW(expander), TRUE);
				break;
			}
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), expander);
	}
	return group;
}
