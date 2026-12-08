/* lattice-gtk-prefs.c - the preferences dialog, built from the schema
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every option in liblattice's schema gets a row, so the GTK frontend
 * can change everything the config file can (settings parity):
 *
 *   one page per top-level section (ui, composer, notifications, ...),
 *   one group per section and sub-section (ui.tui), titled and described
 *   from the schema, and per option:
 *
 *     boolean      AdwSwitchRow
 *     int          AdwSpinRow with the schema's range
 *     enum         AdwComboRow of lattice_config_option_get_choices()
 *     string       AdwEntryRow, applied with its apply button
 *     string list  AdwExpanderRow: a row per entry with a remove button,
 *                  and an entry row that adds one
 *
 * `ui.theme` stays a combo of the known themes (lattice_app_set_theme()).
 * Every change goes through lattice_config_set_*() and is saved at once
 * (lattice_config_save()); when lattice_config_needs_confirmation() says
 * the change loosens a security default, an alert asks first and the row
 * returns to the stored value on "Keep protected".  Options that need a
 * restart say so in their subtitle.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* The dialog's state: the backend and a flag that silences row handlers
 * while a row is put back to the stored value. */
typedef struct
{
	LatticeGtkBackend *self;
	gboolean           quiet;
} Prefs;

/* A page per top-level section: its title and icon. */
static const struct
{
	const gchar *key;
	const gchar *title;
	const gchar *icon;
} pages[] = {
	{ "ui", "Interface", "applications-graphics-symbolic" },
	{ "composer", "Composer", "document-edit-symbolic" },
	{ "notifications", "Notifications", "preferences-system-notifications-symbolic" },
	{ "matrix", "Network", "network-server-symbolic" },
	{ "security", "Privacy", "security-high-symbolic" },
	{ "media", "Media", "image-x-generic-symbolic" },
	{ "plugins", "Plugins", "application-x-addon-symbolic" },
	{ "stickers", "Stickers", "face-smile-symbolic" },
	{ "logging", "Logging", "utilities-terminal-symbolic" },
};

static LatticeConfig *
prefs_config(
	Prefs *prefs
){
	return lattice_app_get_config(prefs->self->app);
}

static void
save_or_toast(
	Prefs *prefs
){
	g_autoptr(GError) error = NULL;

	if (!lattice_config_save(prefs_config(prefs), &error))
		lattice_gtk_toast(prefs->self, error->message);
}

/*
 * write_value:
 *
 * Stores @value (text for the option's type; a list is joined with
 * newlines) and saves.  Errors (validation) become toasts.
 */
static gboolean
write_value(
	Prefs                     *prefs,
	const LatticeConfigOption *opt,
	const gchar               *value
){
	LatticeConfig *config;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	config = prefs_config(prefs);
	switch (opt->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		ok = lattice_config_set_boolean(config, opt->key, g_strcmp0(value, "true") == 0, &error);
		break;
	case LATTICE_CONFIG_TYPE_INT:
		ok = lattice_config_set_int(config, opt->key, g_ascii_strtoll(value, NULL, 10), &error);
		break;
	case LATTICE_CONFIG_TYPE_STRING_LIST:
	{
		g_auto(GStrv) list = (*value != '\0') ? g_strsplit(value, "\n", -1) : g_new0(gchar *, 1);

		ok = lattice_config_set_string_list(config, opt->key, (const gchar * const *)list, &error);
		break;
	}
	default:
		ok = lattice_config_set_string(config, opt->key, value, &error);
		break;
	}
	if (!ok)
	{
		lattice_gtk_toast(prefs->self, error->message);
		return FALSE;
	}
	save_or_toast(prefs);
	return TRUE;
}

static void revert_row(Prefs *prefs, GtkWidget *row);

/* The pending change an alert asks about. */
typedef struct
{
	Prefs                     *prefs;
	const LatticeConfigOption *opt;
	gchar                     *value;
	GtkWidget                 *row;
} Pending;

static void
pending_free(
	gpointer data
){
	Pending *p;

	p = data;
	g_free(p->value);
	g_object_unref(p->row);
	g_free(p);
}

static void
on_confirm_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Pending *p;

	p = g_object_get_data(G_OBJECT(dialog), "lattice-pending");
	(void)user_data;
	if (g_strcmp0(response, "confirm") == 0)
	{
		if (!write_value(p->prefs, p->opt, p->value))
			revert_row(p->prefs, p->row);
		return;
	}
	revert_row(p->prefs, p->row);
}

/*
 * request_write:
 *
 * A row changed to @value.  Loosening a SECURITY option asks first (the
 * library decides when); otherwise the value is stored at once.
 */
static void
request_write(
	Prefs                     *prefs,
	GtkWidget                 *row,
	const LatticeConfigOption *opt,
	const gchar               *value
){
	AdwDialog *dialog;
	Pending *p;

	if (prefs->quiet)
		return;
	if (!lattice_config_needs_confirmation(prefs_config(prefs), opt->key, value))
	{
		if (!write_value(prefs, opt, value))
			revert_row(prefs, row);
		return;
	}
	dialog = adw_alert_dialog_new("Lower a privacy protection?", opt->doc);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Keep protected",
	                               "confirm", "Change it", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "confirm", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	p = g_new0(Pending, 1);
	p->prefs = prefs;
	p->opt = opt;
	p->value = g_strdup(value);
	p->row = g_object_ref(row);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-pending", p, pending_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_confirm_response), NULL);
	adw_dialog_present(dialog, row);
}

static const LatticeConfigOption *
row_option(
	GtkWidget *row
){
	return g_object_get_data(G_OBJECT(row), "lattice-option");
}

/* ── string lists ────────────────────────────────────────────────────── */

static void list_fill(Prefs *prefs, GtkWidget *expander);

/* The list value with entry @skip removed (or none, -1) and @extra appended. */
static gchar *
list_text(
	Prefs                     *prefs,
	const LatticeConfigOption *opt,
	gint                       skip,
	const gchar               *extra
){
	g_auto(GStrv) list = lattice_config_get_string_list(prefs_config(prefs), opt->key);
	g_autoptr(GPtrArray) out = g_ptr_array_new();
	gint i;

	for (i = 0; list[i] != NULL; i++)
		if (i != skip)
			g_ptr_array_add(out, list[i]);
	if (extra != NULL)
		g_ptr_array_add(out, (gpointer)extra);
	g_ptr_array_add(out, NULL);
	return g_strjoinv("\n", (gchar **)out->pdata);
}

static void
on_list_remove(
	GtkButton *button,
	gpointer   user_data
){
	Prefs *prefs;
	GtkWidget *expander;
	g_autofree gchar *value = NULL;

	prefs = user_data;
	expander = g_object_get_data(G_OBJECT(button), "lattice-expander");
	value = list_text(prefs, row_option(expander), GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "lattice-index")),
	                  NULL);
	request_write(prefs, expander, row_option(expander), value);
	list_fill(prefs, expander);
}

static void
on_list_add(
	AdwEntryRow *entry,
	gpointer     user_data
){
	Prefs *prefs;
	GtkWidget *expander;
	g_autofree gchar *item = NULL;
	g_autofree gchar *value = NULL;

	prefs = user_data;
	expander = g_object_get_data(G_OBJECT(entry), "lattice-expander");
	item = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(entry))));
	if (*item == '\0' || strchr(item, '\n') != NULL)
		return;
	value = list_text(prefs, row_option(expander), -1, item);
	request_write(prefs, expander, row_option(expander), value);
	list_fill(prefs, expander);
}

/*
 * list_fill:
 *
 * (Re)builds a string list's rows from the stored value: one row per
 * entry (plain text, with a remove button) and the add row last.
 * AdwExpanderRow cannot list its rows, so they are kept on it.
 */
static void
list_fill(
	Prefs     *prefs,
	GtkWidget *expander
){
	GPtrArray *rows;
	const LatticeConfigOption *opt;
	g_auto(GStrv) list = NULL;
	g_autofree gchar *subtitle = NULL;
	GtkWidget *add;
	guint i;

	opt = row_option(expander);
	rows = g_object_get_data(G_OBJECT(expander), "lattice-rows");
	for (i = 0; i < rows->len; i++)
		adw_expander_row_remove(ADW_EXPANDER_ROW(expander), rows->pdata[i]);
	g_ptr_array_set_size(rows, 0);

	list = lattice_config_get_string_list(prefs_config(prefs), opt->key);
	for (i = 0; list[i] != NULL; i++)
	{
		GtkWidget *row;
		GtkWidget *remove;

		row = adw_action_row_new();
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), list[i]);
		remove = gtk_button_new_from_icon_name("list-remove-symbolic");
		gtk_widget_add_css_class(remove, "flat");
		gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
		gtk_widget_set_tooltip_text(remove, "Remove");
		g_object_set_data(G_OBJECT(remove), "lattice-expander", expander);
		g_object_set_data(G_OBJECT(remove), "lattice-index", GINT_TO_POINTER((gint)i));
		g_signal_connect(remove, "clicked", G_CALLBACK(on_list_remove), prefs);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), remove);
		adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), row);
		g_ptr_array_add(rows, row);
	}
	add = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add), "Add\xe2\x80\xa6");
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(add), TRUE);
	g_object_set_data(G_OBJECT(add), "lattice-expander", expander);
	g_signal_connect(add, "apply", G_CALLBACK(on_list_add), prefs);
	g_signal_connect(add, "entry-activated", G_CALLBACK(on_list_add), prefs);
	adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), add);
	g_ptr_array_add(rows, add);

	subtitle = (list[0] == NULL) ? g_strdup("None")
	           : g_strdup_printf("%u entr%s", g_strv_length(list), g_strv_length(list) == 1 ? "y" : "ies");
	adw_expander_row_set_subtitle(ADW_EXPANDER_ROW(expander), subtitle);
}

/* ── rows ────────────────────────────────────────────────────────────── */

static void
on_bool_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	request_write(user_data, GTK_WIDGET(object), row_option(GTK_WIDGET(object)),
	              adw_switch_row_get_active(ADW_SWITCH_ROW(object)) ? "true" : "false");
}

static void
on_int_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	g_autofree gchar *text = NULL;

	(void)pspec;
	text = g_strdup_printf("%" G_GINT64_FORMAT, (gint64)adw_spin_row_get_value(ADW_SPIN_ROW(object)));
	request_write(user_data, GTK_WIDGET(object), row_option(GTK_WIDGET(object)), text);
}

static void
on_enum_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	g_auto(GStrv) choices = NULL;
	guint selected;

	(void)pspec;
	choices = lattice_config_option_get_choices(row_option(GTK_WIDGET(object)));
	selected = adw_combo_row_get_selected(ADW_COMBO_ROW(object));
	if (selected >= g_strv_length(choices))
		return;
	request_write(user_data, GTK_WIDGET(object), row_option(GTK_WIDGET(object)), choices[selected]);
}

static void
on_string_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	request_write(user_data, GTK_WIDGET(row), row_option(GTK_WIDGET(row)), gtk_editable_get_text(GTK_EDITABLE(row)));
}

static void
on_theme_selected(
	AdwComboRow *row,
	GParamSpec  *pspec,
	gpointer     user_data
){
	Prefs *prefs;
	LatticeTheme *theme;
	g_autoptr(GError) error = NULL;

	(void)pspec;
	prefs = user_data;
	if (prefs->quiet)
		return;
	theme = adw_combo_row_get_selected_item(row);
	if (theme != NULL && !lattice_app_set_theme(prefs->self->app, lattice_theme_get_nick(theme), &error))
		lattice_gtk_toast(prefs->self, error->message);
}

/*
 * revert_row:
 *
 * Puts a row back to the stored value without writing anything (after
 * "Keep protected" or a refused value).
 */
static void
revert_row(
	Prefs     *prefs,
	GtkWidget *row
){
	const LatticeConfigOption *opt;
	LatticeConfig *config;

	opt = row_option(row);
	config = prefs_config(prefs);
	prefs->quiet = TRUE;
	switch (opt->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		adw_switch_row_set_active(ADW_SWITCH_ROW(row), lattice_config_get_boolean(config, opt->key));
		break;
	case LATTICE_CONFIG_TYPE_INT:
		adw_spin_row_set_value(ADW_SPIN_ROW(row), (gdouble)lattice_config_get_int(config, opt->key));
		break;
	case LATTICE_CONFIG_TYPE_ENUM:
	{
		g_auto(GStrv) choices = lattice_config_option_get_choices(opt);
		g_autofree gchar *value = lattice_config_get_string(config, opt->key);
		guint i;

		for (i = 0; choices[i] != NULL; i++)
			if (g_strcmp0(choices[i], value) == 0)
				adw_combo_row_set_selected(ADW_COMBO_ROW(row), i);
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING:
	{
		g_autofree gchar *value = lattice_config_get_string(config, opt->key);

		gtk_editable_set_text(GTK_EDITABLE(row), value != NULL ? value : "");
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING_LIST:
		list_fill(prefs, row);
		break;
	default:
		break;
	}
	prefs->quiet = FALSE;
}

/* The subtitle: the doc's first line, plus restart and security notes. */
static gchar *
row_subtitle(
	const LatticeConfigOption *opt
){
	g_autofree gchar *summary = lattice_config_option_get_summary(opt);
	GString *out;

	out = g_string_new(summary);
	if ((opt->flags & LATTICE_CONFIG_FLAG_RESTART) != 0)
		g_string_append(out, " (applies after restart)");
	return g_string_free(out, FALSE);
}

/* The theme picker: the library's theme list, labelled by LatticeTheme:label. */
static GtkWidget *
theme_row(
	Prefs *prefs
){
	AdwComboRow *row;
	g_autoptr(GListModel) themes = NULL;
	LatticeTheme *active;
	guint i;

	themes = lattice_app_list_themes(prefs->self->app);
	active = lattice_app_get_theme(prefs->self->app);
	row = ADW_COMBO_ROW(adw_combo_row_new());
	adw_combo_row_set_expression(row, gtk_property_expression_new(LATTICE_TYPE_THEME, NULL, "label"));
	adw_combo_row_set_model(row, themes);
	for (i = 0; i < g_list_model_get_n_items(themes); i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(themes, i);

		if (g_strcmp0(lattice_theme_get_nick(t), lattice_theme_get_nick(active)) == 0)
			adw_combo_row_set_selected(row, i);
	}
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Colour theme");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Also colours the terminal frontend");
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_theme_selected), prefs);
	return GTK_WIDGET(row);
}

/*
 * option_row:
 *
 * The row for one option, filled from the stored value, its handler
 * connected after filling (nothing is written while building).
 */
static GtkWidget *
option_row(
	Prefs                     *prefs,
	const LatticeConfigOption *opt
){
	LatticeConfig *config;
	GtkWidget *row;
	g_autofree gchar *title = NULL;
	g_autofree gchar *subtitle = NULL;

	if (g_strcmp0(opt->key, "ui.theme") == 0)
		return theme_row(prefs);
	config = prefs_config(prefs);
	title = lattice_config_option_get_title(opt);
	subtitle = row_subtitle(opt);
	switch (opt->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		row = adw_switch_row_new();
		adw_switch_row_set_active(ADW_SWITCH_ROW(row), lattice_config_get_boolean(config, opt->key));
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
		g_signal_connect(row, "notify::active", G_CALLBACK(on_bool_changed), prefs);
		break;
	case LATTICE_CONFIG_TYPE_INT:
		row = adw_spin_row_new_with_range((gdouble)opt->min, (gdouble)opt->max, 1.0);
		adw_spin_row_set_value(ADW_SPIN_ROW(row), (gdouble)lattice_config_get_int(config, opt->key));
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
		g_signal_connect(row, "notify::value", G_CALLBACK(on_int_changed), prefs);
		break;
	case LATTICE_CONFIG_TYPE_ENUM:
	{
		g_auto(GStrv) choices = lattice_config_option_get_choices(opt);
		g_autofree gchar *value = lattice_config_get_string(config, opt->key);
		guint i;

		row = adw_combo_row_new();
		adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(gtk_string_list_new((const gchar * const *)choices)));
		for (i = 0; choices[i] != NULL; i++)
			if (g_strcmp0(choices[i], value) == 0)
				adw_combo_row_set_selected(ADW_COMBO_ROW(row), i);
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
		g_signal_connect(row, "notify::selected", G_CALLBACK(on_enum_changed), prefs);
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING:
	{
		g_autofree gchar *value = lattice_config_get_string(config, opt->key);

		/* an entry row has no subtitle: the doc line is its tooltip */
		row = adw_entry_row_new();
		gtk_editable_set_text(GTK_EDITABLE(row), value != NULL ? value : "");
		adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
		gtk_widget_set_tooltip_text(row, subtitle);
		g_signal_connect(row, "apply", G_CALLBACK(on_string_apply), prefs);
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING_LIST:
		row = adw_expander_row_new();
		gtk_widget_set_tooltip_text(row, subtitle);
		g_object_set_data_full(G_OBJECT(row), "lattice-rows", g_ptr_array_new(), (GDestroyNotify)g_ptr_array_unref);
		break;
	default:
		return NULL;
	}
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	g_object_set_data(G_OBJECT(row), "lattice-option", (gpointer)opt);
	if (opt->type == LATTICE_CONFIG_TYPE_STRING_LIST)
		list_fill(prefs, row);
	return row;
}

static const gchar *
page_title(
	const gchar *key,
	const gchar **icon
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(pages); i++)
		if (g_strcmp0(pages[i].key, key) == 0)
		{
			*icon = pages[i].icon;
			return pages[i].title;
		}
	*icon = "preferences-other-symbolic";
	return NULL;
}

/* Where the config is saved, under $HOME as ~/... (screenshots carry no home path). */
static gchar *
saved_to(
	LatticeGtkBackend *self
){
	const gchar *save;
	const gchar *home;
	gsize home_len;

	save = lattice_config_get_save_path(lattice_app_get_config(self->app));
	home = g_get_home_dir();
	home_len = strlen(home);
	if (home_len > 1 && g_str_has_prefix(save, home) && save[home_len] == G_DIR_SEPARATOR)
		return g_strdup_printf("Saved to ~%s", save + home_len);
	return g_strdup_printf("Saved to %s", save);
}

/*
 * lattice_gtk_prefs_new:
 *
 * Walks the schema in order (sections precede their children, which are
 * contiguous) and builds pages and groups as it goes.  @page names the
 * page to show first (a top-level section key), or NULL.
 */
AdwDialog *
lattice_gtk_prefs_new(
	LatticeGtkBackend *self,
	const gchar       *page
){
	AdwPreferencesDialog *dialog;
	AdwPreferencesPage *current_page;
	AdwPreferencesPage *notifications_page;
	AdwPreferencesPage *security_page;
	AdwPreferencesGroup *group;
	Prefs *prefs;
	guint i;
	guint n;

	dialog = ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());
	prefs = g_new0(Prefs, 1);
	prefs->self = self;
	g_object_set_data_full(G_OBJECT(dialog), "lattice-prefs", prefs, g_free);
	current_page = NULL;
	notifications_page = NULL;
	security_page = NULL;
	group = NULL;
	n = lattice_config_schema_get_n_options();
	for (i = 0; i < n; i++)
	{
		const LatticeConfigOption *opt = lattice_config_schema_get_option(i);

		if (opt->type == LATTICE_CONFIG_TYPE_SECTION)
		{
			g_autofree gchar *title = lattice_config_option_get_title(opt);
			g_autofree gchar *summary = lattice_config_option_get_summary(opt);
			const gchar *icon;
			const gchar *name;

			/* a top-level section opens a page; every section is a group */
			name = page_title(opt->key, &icon);
			if (strchr(opt->key, '.') == NULL)
			{
				current_page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
				adw_preferences_page_set_title(current_page, name != NULL ? name : title);
				adw_preferences_page_set_icon_name(current_page, icon);
				adw_preferences_page_set_name(current_page, opt->key);
				adw_preferences_dialog_add(dialog, current_page);
				if (g_strcmp0(opt->key, "notifications") == 0)
					notifications_page = current_page;
				else if (g_strcmp0(opt->key, "security") == 0)
					security_page = current_page;
				else if (g_strcmp0(opt->key, "plugins") == 0)
				{
					/* each plugin's requested capabilities, as consent switches, first */
					adw_preferences_page_add(current_page,
					                         ADW_PREFERENCES_GROUP(lattice_gtk_plugins_group_new(self)));
				}
			}
			group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
			adw_preferences_group_set_title(group, name != NULL ? name : title);
			adw_preferences_group_set_description(group, summary);
			if (current_page != NULL)
				adw_preferences_page_add(current_page, group);
			if (g_strcmp0(opt->key, "ui") == 0)
			{
				g_autofree gchar *where = saved_to(self);

				adw_preferences_group_set_description(group, where);
			}
			continue;
		}
		if (group != NULL)
		{
			GtkWidget *row = option_row(prefs, opt);

			if (row != NULL)
				adw_preferences_group_add(group, row);
		}
	}
	/* the account's push rules, below the notifications.* options */
	if (notifications_page != NULL)
		lattice_gtk_notifications_add_groups(self, notifications_page);
	/* the account's ignore list, below the security.* options */
	if (security_page != NULL)
		adw_preferences_page_add(security_page, ADW_PREFERENCES_GROUP(lattice_gtk_ignored_group_new(self)));
	if (page != NULL)
		adw_preferences_dialog_set_visible_page_name(dialog, page);
	return ADW_DIALOG(dialog);
}

/* Ctrl+, : the preferences dialog over the window. */
void
lattice_gtk_show_preferences(
	LatticeGtkBackend *self
){
	const gchar *page;

	page = g_getenv("LATTICE_SCREENSHOT") != NULL ? g_getenv("LATTICE_SCREENSHOT_PREFS_PAGE") : NULL;
	adw_dialog_present(lattice_gtk_prefs_new(self, page), self->window);
}
