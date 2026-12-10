/* lattice-gtk-plugins.c - the plugin consent UI (Preferences > Plugins)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only.  Plugins are opt-in: every installed plugin is an
 * expander whose switch turns it on, and turning it on is consent.  The
 * dialog lists everything the plugin asks for (each capability's
 * description from lattice_plugin_capability_describe() and, for files
 * and network, the exact folders and sites from
 * lattice_plugin_get_capability_scope()), and nothing is written before
 * "Turn on".  Then lattice_plugin_manager_approve() turns it on and
 * grants exactly that; turning it off (lattice_plugin_manager_set_enabled())
 * also takes every grant back.  Inside, a switch per capability takes one
 * back (or, with the same question, gives it again).  A plugin that is on
 * but now asks for more than was approved says so and offers "Review".
 * The frontend saves the configuration and reloads the plugins at once.
 */

#include "lattice-gtk-private.h"

/* ── consent ─────────────────────────────────────────────────────────── */

/*
 * consent_text:
 *
 * What @plugin may do once allowed @capabilities (all it requests when
 * NULL), one paragraph per capability, the folders and sites listed.
 */
static gchar *
consent_text(
	LatticePlugin       *plugin,
	const gchar * const *capabilities
){
	g_auto(GStrv) requested = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	const gchar * const *list;
	guint i;

	if (capabilities == NULL)
	{
		requested = lattice_plugin_get_requested_capabilities(plugin);
		list = (const gchar * const *)requested;
	}
	else
		list = capabilities;
	if (lattice_plugin_get_description(plugin) != NULL && *lattice_plugin_get_description(plugin) != '\0')
		g_string_append_printf(text, "%s\n\n", lattice_plugin_get_description(plugin));
	if (list == NULL || list[0] == NULL)
	{
		g_string_append(text, "It asks for nothing: it can only run its own code, sandboxed.");
		return g_string_free(g_steal_pointer(&text), FALSE);
	}
	g_string_append(text, "It will be able to:\n");
	for (i = 0; list[i] != NULL; i++)
	{
		g_auto(GStrv) scope = lattice_plugin_get_capability_scope(plugin, list[i]);
		guint j;

		g_string_append_printf(text, "\n\xe2\x80\xa2 %s", lattice_plugin_capability_describe(list[i]));
		for (j = 0; scope != NULL && scope[j] != NULL; j++)
			g_string_append_printf(text, "\n      %s", scope[j]);
	}
	g_string_append(text, "\n\nNothing else: anything it tries outside this is refused.");
	return g_string_free(g_steal_pointer(&text), FALSE);
}

/* The page, rebuilt after every change (states and grants moved). */
typedef struct
{
	LatticeGtkBackend *self;
	GtkWidget         *group;   /* weak */
	GPtrArray         *rows;    /* the rows added to the group */
} Page;

static void populate(Page *page);

/* reference counted: the group, a pending redraw and an open question
 * each hold one, so none outlives the others' use of it */
static void
page_clear(
	gpointer data
){
	Page *page = data;

	if (page->group != NULL)
		g_object_remove_weak_pointer(G_OBJECT(page->group), (gpointer *)&page->group);
	g_ptr_array_unref(page->rows);
}

static void
page_unref(
	gpointer data
){
	g_rc_box_release_full(data, page_clear);
}

static gboolean
repopulate_idle(
	gpointer user_data
){
	Page *page = user_data;

	if (page->group != NULL)
		populate(page);
	return G_SOURCE_REMOVE;
}

static void
repopulate_later(
	Page *page
){
	g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, repopulate_idle, g_rc_box_acquire(page), page_unref);
}

/* Saves, loads the plugins again with the change, and redraws the page
 * (from an idle: never inside the handler of a row it removes). */
static void
commit(
	Page        *page,
	const gchar *done
){
	LatticeApp *app = page->self->app;

	lattice_gtk_save_config(page->self, done);
	/* read and compiled off the main loop; ::loaded redraws the page */
	lattice_plugin_manager_load_all_async(lattice_app_get_plugins(app), NULL, NULL, NULL);
	populate(page);
}

/* One question: what is asked, and what happens on yes. */
typedef enum
{
	ASK_TURN_ON,      /* turn on and grant everything */
	ASK_GRANT         /* grant one capability of a plugin that is on */
} AskKind;

typedef struct
{
	Page    *page;
	AskKind  kind;
	gchar   *plugin;
	gchar   *capability;
	gboolean save_anyway;  /* a setting changed: saved even when refused */
} Ask;

static void
ask_free(
	Ask *ask
){
	page_unref(ask->page);
	g_free(ask->plugin);
	g_free(ask->capability);
	g_free(ask);
}

static void
on_consent(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Ask *ask = user_data;
	LatticePluginManager *manager = lattice_app_get_plugins(ask->page->self->app);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, ask->plugin);
	g_autoptr(GError) error = NULL;
	gboolean ok;

	if (g_strcmp0(response, "allow") != 0 || plugin == NULL)
	{
		/* a new site in a setting is kept, not reached until allowed;
		 * otherwise the switch goes back to how it was */
		if (ask->save_anyway)
			commit(ask->page, "Saved; the plugin cannot reach that site until you allow it");
		else
			repopulate_later(ask->page);
		ask_free(ask);
		return;
	}
	if (ask->kind == ASK_TURN_ON)
		ok = lattice_plugin_manager_approve(manager, plugin, &error);
	else
		ok = lattice_plugin_manager_set_granted(manager, ask->plugin, ask->capability, TRUE, &error);
	if (!ok)
	{
		lattice_gtk_toast(ask->page->self, error->message);
		repopulate_later(ask->page);
	}
	else
		commit(ask->page, ask->kind == ASK_TURN_ON ? "Plugin turned on" : "Allowed");
	ask_free(ask);
}

/* Asks before anything is granted; @capability NULL: turning it on. */
static void
ask_consent_full(
	Page          *page,
	LatticePlugin *plugin,
	const gchar   *capability,
	GtkWidget     *parent,
	gboolean       save_anyway
);

static void
ask_consent(
	Page          *page,
	LatticePlugin *plugin,
	const gchar   *capability,
	GtkWidget     *parent
){
	ask_consent_full(page, plugin, capability, parent, FALSE);
}

static void
ask_consent_full(
	Page          *page,
	LatticePlugin *plugin,
	const gchar   *capability,
	GtkWidget     *parent,
	gboolean       save_anyway
){
	const gchar *one[2] = { capability, NULL };
	g_autofree gchar *heading = NULL;
	g_autofree gchar *body = NULL;
	AdwDialog *dialog;
	Ask *ask;

	ask = g_new0(Ask, 1);
	ask->page = g_rc_box_acquire(page);
	ask->kind = capability == NULL ? ASK_TURN_ON : ASK_GRANT;
	ask->plugin = g_strdup(lattice_plugin_get_id(plugin));
	ask->capability = g_strdup(capability);
	ask->save_anyway = save_anyway;
	heading = capability == NULL
	          ? g_strdup_printf("Turn on \xe2\x80\x9c%s\xe2\x80\x9d?", lattice_plugin_get_name(plugin))
	          : g_strdup_printf("Allow \xe2\x80\x9c%s\xe2\x80\x9d to do this?", lattice_plugin_get_name(plugin));
	body = consent_text(plugin, capability == NULL ? NULL : one);
	dialog = adw_alert_dialog_new(heading, body);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "allow",
	                               capability == NULL ? "Turn on and allow" : "Allow", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "allow", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect(dialog, "response", G_CALLBACK(on_consent), ask);
	adw_dialog_present(dialog, parent);
}

/* ── the rows ────────────────────────────────────────────────────────── */

/* What one row acts on. */
typedef struct
{
	Page  *page;
	gchar *plugin;
	gchar *capability;   /* NULL: the plugin's on/off switch */
	gchar *setting;      /* a setting's row: its key */
} RowData;

static void
row_data_free(
	gpointer data
){
	RowData *d = data;

	g_free(d->plugin);
	g_free(d->capability);
	g_free(d->setting);
	g_free(d);
}

/*
 * apply_setting:
 *
 * A setting's new value (NULL: back to the default): checked and kept,
 * then saved and the plugins reloaded.  A site the plugin is on and may
 * not reach yet is asked about first, like any new permission.
 */
static void
apply_setting(
	RowData     *d,
	const gchar *value,
	GtkWidget   *widget
){
	LatticePluginManager *manager = lattice_app_get_plugins(d->page->self->app);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, d->plugin);
	g_autoptr(GError) error = NULL;

	if (plugin == NULL)
		return;
	if (g_strcmp0(lattice_plugin_get_setting(plugin, d->setting), value) == 0)
		return;
	if (!lattice_plugin_manager_set_setting(manager, d->plugin, d->setting, value, &error))
	{
		lattice_gtk_toast(d->page->self, error->message);
		repopulate_later(d->page);
		return;
	}
	if (lattice_plugin_get_setting_is_origin(plugin, d->setting) &&
	    lattice_plugin_manager_is_enabled(manager, d->plugin) &&
	    !lattice_plugin_manager_is_granted(manager, d->plugin, "network"))
	{
		ask_consent_full(d->page, plugin, "network", widget, TRUE);
		return;
	}
	commit(d->page, "Saved");
}

/* a text box: applied with its apply button (or Enter) */
static void
on_setting_applied(
	AdwEntryRow *row,
	gpointer     user_data
){
	const gchar *text = gtk_editable_get_text(GTK_EDITABLE(row));

	apply_setting(user_data, (text == NULL || *text == '\0') ? NULL : text, GTK_WIDGET(row));
}

/* a drop-down: the choice picked */
static void
on_setting_selected(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	RowData *d = user_data;
	GtkStringObject *item = adw_combo_row_get_selected_item(ADW_COMBO_ROW(object));

	(void)pspec;
	if (item != NULL)
		apply_setting(d, gtk_string_object_get_string(item), GTK_WIDGET(object));
}

/* a switch: on or off */
static void
on_setting_switched(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	apply_setting(user_data, adw_switch_row_get_active(ADW_SWITCH_ROW(object)) ? "true" : "false",
	              GTK_WIDGET(object));
}

/* a token kept (or forgotten): saved, the plugins loaded again */
static void
on_secret_kept(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Page *page = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_plugin_manager_set_secret_finish(LATTICE_PLUGIN_MANAGER(source), result, &error))
		lattice_gtk_toast(page->self, error->message);
	else if (page->group != NULL)
		commit(page, "Saved (the token is in the secret store, not the configuration)");
	page_unref(page);
}

/* a token box: applied, kept in the secret store (empty: forgotten); the
 * box is emptied at once, the value never stays in a widget */
static void
on_secret_applied(
	AdwEntryRow *row,
	gpointer     user_data
){
	RowData *d = user_data;
	LatticePluginManager *manager = lattice_app_get_plugins(d->page->self->app);
	g_autofree gchar *text = g_strdup(gtk_editable_get_text(GTK_EDITABLE(row)));

	gtk_editable_set_text(GTK_EDITABLE(row), "");
	lattice_plugin_manager_set_secret_async(manager, d->plugin, d->setting, *text != '\0' ? text : NULL, NULL,
	                                        on_secret_kept, g_rc_box_acquire(d->page));
	explicit_bzero(text, strlen(text));
}

/* One setting as the widget its type asks for. */
static GtkWidget *
setting_row(
	Page          *page,
	LatticePlugin *plugin,
	const gchar   *key
){
	const gchar *label = lattice_plugin_get_setting_label(plugin, key);
	const gchar *about = lattice_plugin_get_setting_description(plugin, key);
	const gchar *value = lattice_plugin_get_setting(plugin, key);
	RowData *d;
	GtkWidget *row;

	d = g_new0(RowData, 1);
	d->page = page;
	d->plugin = g_strdup(lattice_plugin_get_id(plugin));
	d->setting = g_strdup(key);
	switch (lattice_plugin_get_setting_type(plugin, key))
	{
	case LATTICE_PLUGIN_SETTING_SECRET:
	{
		/* never shown: only whether one is saved */
		gboolean saved = g_strcmp0(value, LATTICE_PLUGIN_SECRET_SAVED) == 0;
		g_autofree gchar *title = g_strdup_printf("%s (%s)", label,
		                                          saved ? "saved; type a new one to replace it, or apply empty to forget"
		                                                : "not set");

		row = adw_password_entry_row_new();
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
		adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
		gtk_widget_add_css_class(row, "lattice-plugin-secret");
		if (about != NULL)
			gtk_widget_set_tooltip_text(row, about);
		g_signal_connect(row, "apply", G_CALLBACK(on_secret_applied), d);
		break;
	}
	case LATTICE_PLUGIN_SETTING_TOGGLE:
		row = adw_switch_row_new();
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), label);
		if (about != NULL)
			adw_action_row_set_subtitle(ADW_ACTION_ROW(row), about);
		adw_switch_row_set_active(ADW_SWITCH_ROW(row), g_strcmp0(value, "true") == 0);
		g_signal_connect(row, "notify::active", G_CALLBACK(on_setting_switched), d);
		break;
	case LATTICE_PLUGIN_SETTING_CHOICE:
	{
		g_auto(GStrv) choices = lattice_plugin_get_setting_choices(plugin, key);
		g_autoptr(GtkStringList) list = gtk_string_list_new((const gchar * const *)choices);
		guint i;

		row = adw_combo_row_new();
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), label);
		if (about != NULL)
			adw_action_row_set_subtitle(ADW_ACTION_ROW(row), about);
		adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(list));
		for (i = 0; choices != NULL && choices[i] != NULL; i++)
			if (g_strcmp0(choices[i], value) == 0)
				adw_combo_row_set_selected(ADW_COMBO_ROW(row), i);
		g_signal_connect(row, "notify::selected", G_CALLBACK(on_setting_selected), d);
		break;
	}
	case LATTICE_PLUGIN_SETTING_TEXT:
	default:
	{
		const gchar *example = lattice_plugin_get_setting_placeholder(plugin, key);
		g_autofree gchar *title = example != NULL && (value == NULL || *value == '\0')
		                          ? g_strdup_printf("%s (for example %s)", label, example) : g_strdup(label);

		row = adw_entry_row_new();
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
		adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
		gtk_editable_set_text(GTK_EDITABLE(row), value != NULL ? value : "");
		if (about != NULL)
			gtk_widget_set_tooltip_text(row, about);
		g_signal_connect(row, "apply", G_CALLBACK(on_setting_applied), d);
		break;
	}
	}
	g_object_set_data_full(G_OBJECT(row), "lattice-setting", d, row_data_free);
	return row;
}

/* The expander's switch: on asks first; off takes everything back. */
static void
on_enable_toggled(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	RowData *d = user_data;
	LatticePluginManager *manager = lattice_app_get_plugins(d->page->self->app);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, d->plugin);
	g_autoptr(GError) error = NULL;

	if (plugin == NULL)
		return;
	if (adw_expander_row_get_enable_expansion(ADW_EXPANDER_ROW(object)))
	{
		ask_consent(d->page, plugin, NULL, GTK_WIDGET(object));
		return;
	}
	if (!lattice_plugin_manager_set_enabled(manager, d->plugin, FALSE, &error))
	{
		lattice_gtk_toast(d->page->self, error->message);
		return;
	}
	commit(d->page, "Plugin turned off; its permissions were taken back");
}

/* A capability's switch: on asks first (as turning on does); off takes
 * it back at once. */
static void
on_grant_toggled(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	RowData *d = user_data;
	LatticePluginManager *manager = lattice_app_get_plugins(d->page->self->app);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, d->plugin);
	g_autoptr(GError) error = NULL;

	if (plugin == NULL)
		return;
	if (adw_switch_row_get_active(ADW_SWITCH_ROW(object)))
	{
		ask_consent(d->page, plugin, d->capability, GTK_WIDGET(object));
		return;
	}
	if (!lattice_plugin_manager_set_granted(manager, d->plugin, d->capability, FALSE, &error))
	{
		lattice_gtk_toast(d->page->self, error->message);
		return;
	}
	commit(d->page, "Taken back");
}

static void
on_review_clicked(
	GtkButton *button,
	gpointer   user_data
){
	RowData *d = user_data;
	LatticePlugin *plugin = lattice_plugin_manager_lookup(lattice_app_get_plugins(d->page->self->app), d->plugin);

	if (plugin != NULL)
		ask_consent(d->page, plugin, NULL, GTK_WIDGET(button));
}

static void
on_reload_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Page *page = user_data;

	commit(page, "Plugins reloaded");
}

/* "On", "Off", "Failed: …": the plugin's state for its row. */
static gchar *
state_line(
	LatticePluginManager *manager,
	LatticePlugin        *plugin,
	gboolean              unapproved
){
	const gchar *reason = lattice_plugin_get_state_reason(plugin);

	if (!lattice_plugin_manager_is_enabled(manager, lattice_plugin_get_id(plugin)))
		return g_strdup("Off");
	if (unapproved)
		return g_strdup("On \xc2\xb7 asks for access you have not approved");
	switch (lattice_plugin_get_state(plugin))
	{
	case LATTICE_PLUGIN_STATE_LOADED:
		return g_strdup("On");
	case LATTICE_PLUGIN_STATE_FAILED:
		return g_strdup_printf("Failed: %s", reason != NULL ? reason : "unknown");
	case LATTICE_PLUGIN_STATE_DISABLED:
	case LATTICE_PLUGIN_STATE_UNLOADED:
	default:
		return g_strdup("On (not loaded yet)");
	}
}

static void
add_row(
	Page      *page,
	GtkWidget *row
){
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(page->group), row);
	g_ptr_array_add(page->rows, row);
}

/* One plugin: an expander whose switch turns it on. */
static GtkWidget *
plugin_row(
	Page          *page,
	LatticePlugin *plugin
){
	LatticePluginManager *manager = lattice_app_get_plugins(page->self->app);
	g_auto(GStrv) requested = lattice_plugin_get_requested_capabilities(plugin);
	g_auto(GStrv) unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);
	gboolean enabled = lattice_plugin_manager_is_enabled(manager, lattice_plugin_get_id(plugin));
	gboolean waiting = enabled && unapproved != NULL && unapproved[0] != NULL;
	g_autofree gchar *state = state_line(manager, plugin, waiting);
	g_autofree gchar *subtitle = NULL;
	GtkWidget *expander;
	RowData *d;
	guint j;

	expander = adw_expander_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(expander), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(expander), lattice_plugin_get_name(plugin));
	subtitle = g_strdup_printf("%s \xc2\xb7 %s \xc2\xb7 %s", lattice_plugin_get_id(plugin),
	                           lattice_plugin_get_runtime(plugin), state);
	adw_expander_row_set_subtitle(ADW_EXPANDER_ROW(expander), subtitle);
	adw_expander_row_set_show_enable_switch(ADW_EXPANDER_ROW(expander), TRUE);
	adw_expander_row_set_enable_expansion(ADW_EXPANDER_ROW(expander), enabled);
	d = g_new0(RowData, 1);
	d->page = page;
	d->plugin = g_strdup(lattice_plugin_get_id(plugin));
	g_object_set_data_full(G_OBJECT(expander), "lattice-plugin", d, row_data_free);
	g_signal_connect(expander, "notify::enable-expansion", G_CALLBACK(on_enable_toggled), d);

	/* what it is */
	if (lattice_plugin_get_description(plugin) != NULL && *lattice_plugin_get_description(plugin) != '\0')
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), lattice_plugin_get_description(plugin));
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), lattice_plugin_get_version(plugin));
		adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), row);
	}
	if (waiting)
	{
		GtkWidget *row = adw_action_row_new();
		GtkWidget *review = gtk_button_new_with_label("Review");
		RowData *rd = g_new0(RowData, 1);

		rd->page = page;
		rd->plugin = g_strdup(lattice_plugin_get_id(plugin));
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "It now asks for more than you approved");
		gtk_widget_set_valign(review, GTK_ALIGN_CENTER);
		gtk_widget_add_css_class(review, "suggested-action");
		g_object_set_data_full(G_OBJECT(review), "lattice-plugin", rd, row_data_free);
		g_signal_connect(review, "clicked", G_CALLBACK(on_review_clicked), rd);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), review);
		adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), row);
		adw_expander_row_set_expanded(ADW_EXPANDER_ROW(expander), TRUE);
	}

	/* what it may do: one switch each, the folders and sites shown */
	for (j = 0; requested != NULL && requested[j] != NULL; j++)
	{
		g_auto(GStrv) scope = lattice_plugin_get_capability_scope(plugin, requested[j]);
		g_autofree gchar *line = NULL;
		GtkWidget *row = adw_switch_row_new();
		RowData *rd = g_new0(RowData, 1);

		rd->page = page;
		rd->plugin = g_strdup(lattice_plugin_get_id(plugin));
		rd->capability = g_strdup(requested[j]);
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), lattice_plugin_capability_describe(requested[j]));
		line = scope != NULL && scope[0] != NULL ? g_strjoinv("\n", scope) : g_strdup(requested[j]);
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), line);
		adw_switch_row_set_active(ADW_SWITCH_ROW(row),
		                          lattice_plugin_manager_is_granted(manager, rd->plugin, rd->capability));
		g_object_set_data_full(G_OBJECT(row), "lattice-grant", rd, row_data_free);
		g_signal_connect(row, "notify::active", G_CALLBACK(on_grant_toggled), rd);
		adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), row);
	}
	if (requested == NULL || requested[0] == NULL)
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Asks for nothing");
		adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), row);
	}

	/* its settings: a text box, a drop-down or a switch each */
	{
		g_auto(GStrv) keys = lattice_plugin_get_setting_keys(plugin);

		for (j = 0; keys != NULL && keys[j] != NULL; j++)
			adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), setting_row(page, plugin, keys[j]));
	}
	return expander;
}

/* (Re)fills the group from the plugins as they are now. */
static void
populate(
	Page *page
){
	LatticePluginManager *manager = lattice_app_get_plugins(page->self->app);
	GListModel *plugins = lattice_plugin_manager_get_plugins(manager);
	guint i;

	for (i = 0; i < page->rows->len; i++)
		adw_preferences_group_remove(ADW_PREFERENCES_GROUP(page->group), g_ptr_array_index(page->rows, i));
	g_ptr_array_set_size(page->rows, 0);
	if (!lattice_plugin_manager_is_loaded(manager))
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Loading plugins\xe2\x80\xa6");
		add_row(page, row);
		return;
	}
	if (plugins == NULL || g_list_model_get_n_items(plugins) == 0)
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "No plugins installed");
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Put your own plugins in ~/.config/lattice/plugins, or run make install-plugins");
		add_row(page, row);
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(plugins); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(plugins, i);

		add_row(page, plugin_row(page, plugin));
	}
}

/* a load finished: redraw (the handler goes with the group) */
static void
on_plugins_loaded(
	LatticePluginManager *manager,
	gpointer              user_data
){
	Page *page = g_object_get_data(G_OBJECT(user_data), "lattice-plugins-page");

	(void)manager;
	if (page != NULL)
		repopulate_later(page);
}

/*
 * lattice_gtk_plugins_group_new:
 *
 * The "Plugins" group: one expander per installed plugin (its switch
 * turns it on, after the consent dialog), a switch per capability inside,
 * and "Reload plugins".
 */
GtkWidget *
lattice_gtk_plugins_group_new(
	LatticeGtkBackend *self
){
	GtkWidget *reload;
	Page *page;

	page = g_rc_box_new0(Page);
	page->self = self;
	page->rows = g_ptr_array_new();
	page->group = adw_preferences_group_new();
	g_object_add_weak_pointer(G_OBJECT(page->group), (gpointer *)&page->group);
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(page->group), "Installed plugins");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(page->group),
	                                      "Plugins are off until you turn them on and accept what they ask for. "
	                                      "They run sandboxed: anything they were not allowed is refused.");
	reload = gtk_button_new_with_label("Reload plugins");
	gtk_widget_add_css_class(reload, "flat");
	gtk_widget_set_valign(reload, GTK_ALIGN_CENTER);
	g_signal_connect(reload, "clicked", G_CALLBACK(on_reload_clicked), page);
	adw_preferences_group_set_header_suffix(ADW_PREFERENCES_GROUP(page->group), reload);
	/* the page lives as long as the group */
	g_object_set_data_full(G_OBJECT(page->group), "lattice-plugins-page", page, page_unref);
	g_signal_connect_object(lattice_app_get_plugins(self->app), "loaded", G_CALLBACK(on_plugins_loaded),
	                        page->group, 0);
	populate(page);
	return page->group;
}
