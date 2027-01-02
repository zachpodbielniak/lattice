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
 * `ui.theme` stays a combo of the known themes (lattice_app_set_theme()),
 * each with a swatch of its colours; the row below it imports a theme
 * file and removes one of the user's own.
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
	GPtrArray         *dynamic;   /* the rows whose choices come from the model (ai.*.model, *.effort) */
	GCancellable      *cancellable;
	AdwDialog         *dialog;    /* the preferences dialog; owns this */
	AdwComboRow       *theme_row; /* the theme picker */
	GListStore        *themes;    /* LatticeTheme: what the picker shows (the row's model) */
	GtkWidget         *theme_remove; /* "Remove", for a theme of the user's own */
	GPtrArray         *fills;     /* PageFill: the pages that get more rows */
	gint64             made_at;   /* monotonic: it is presented right after */
	guint              waits;     /* pages whose rows waited for it to open */
	GtkWidget         *search_page; /* weak: the search over the pages, while it is there */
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
	{ "media.macos", "macOS", "image-x-generic-symbolic" },   /* a group: its name only */
	{ "plugins", "Plugins", "application-x-addon-symbolic" },
	{ "stickers", "Stickers", "face-smile-symbolic" },
	{ "ai", "AI", "starred-symbolic" },
	{ "logging", "Logging", "utilities-terminal-symbolic" },
};

static LatticeConfig *
prefs_config(
	Prefs *prefs
){
	return lattice_app_get_config(prefs->self->app);
}

static void dynamic_refresh_all(Prefs *prefs);

static void
save_or_toast(
	Prefs *prefs
){
	lattice_gtk_save_config(prefs->self, NULL);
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
	/* a provider, server or model changed: the model and effort lists follow */
	if (g_str_has_prefix(opt->key, "ai.") && !g_str_has_suffix(opt->key, ".effort"))
		dynamic_refresh_all(prefs);
	return TRUE;
}

static void font_parts(Prefs *prefs, const gchar *key, gchar **family, gint *size);
static void ask_ai_change(Prefs *prefs, GtkWidget *row, const LatticeConfigOption *opt, const gchar *value,
                          LatticeAiConfirmation *confirmation);
static void font_row_update(Prefs *prefs, GtkWidget *row);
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
	/* an AI destination or switch that brings on a confirmation (once, or
	 * twice for encrypted rooms and a remote model) is asked about first */
	{
		LatticeAiConfirmation *ai = lattice_ai_confirmation_for_change(prefs_config(prefs), opt->key, value);

		if (ai != NULL)
		{
			ask_ai_change(prefs, row, opt, value, ai);
			lattice_ai_confirmation_unref(ai);
			return;
		}
	}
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
static gchar *row_subtitle(const LatticeConfigOption *opt);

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
 * entry (plain text, with a remove button) and the add row last, which
 * shows the schema's example of an entry.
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
	g_autofree gchar *what = NULL;
	g_autofree gchar *subtitle = NULL;
	g_autofree gchar *add_title = NULL;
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
	/* an example may hold a quote or a "<": it is text */
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(add), FALSE);
	add_title = opt->example != NULL ? g_strdup_printf("Add, for example %s", opt->example)
	                                 : g_strdup("Add\xe2\x80\xa6");
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add), add_title);
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(add), TRUE);
	g_object_set_data(G_OBJECT(add), "lattice-expander", expander);
	g_signal_connect(add, "apply", G_CALLBACK(on_list_add), prefs);
	g_signal_connect(add, "entry-activated", G_CALLBACK(on_list_add), prefs);
	adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), add);
	g_ptr_array_add(rows, add);

	what = row_subtitle(opt);
	subtitle = (list[0] == NULL) ? g_strdup_printf("%s\nNone", what)
	           : g_strdup_printf("%s\n%u entr%s", what, g_strv_length(list), g_strv_length(list) == 1 ? "y" : "ies");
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

		/* a font row is no entry: its size and subtitle */
		if (g_object_get_data(G_OBJECT(row), "lattice-spin") != NULL)
		{
			g_autofree gchar *family = NULL;
			gint size = 0;

			font_parts(prefs, opt->key, &family, &size);
			gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_object_get_data(G_OBJECT(row), "lattice-spin")), size);
			font_row_update(prefs, row);
			break;
		}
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

/* ── the theme picker ────────────────────────────────────────────────── */

/* a swatch's size, px */
#define SWATCH_W (42)
#define SWATCH_H (26)

/* Fills a rounded rectangle with @theme's colour @name, when it has one
 * (a user's palette may be partial). */
static void
swatch_fill(
	cairo_t      *cr,
	LatticeTheme *theme,
	const gchar  *name,
	gdouble       x,
	gdouble       y,
	gdouble       w,
	gdouble       h,
	gdouble       radius
){
	guint8 r;
	guint8 g;
	guint8 b;

	if (!lattice_theme_get_rgb(theme, name, &r, &g, &b))
		return;
	cairo_set_source_rgb(cr, r / 255.0, g / 255.0, b / 255.0);
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - radius, y + radius, radius, -G_PI_2, 0);
	cairo_arc(cr, x + w - radius, y + h - radius, radius, 0, G_PI_2);
	cairo_arc(cr, x + radius, y + h - radius, radius, G_PI_2, G_PI);
	cairo_arc(cr, x + radius, y + radius, radius, G_PI, 3 * G_PI_2);
	cairo_close_path(cr);
	cairo_fill(cr);
}

/*
 * swatch_paint:
 *
 * @theme as a tiny lattice window: the header bar, the room list with a
 * room in the accent colour, and the conversation with a message from
 * someone else and one's own.  Bare stripes of colour say less about how
 * a theme looks, and some read as flags.
 */
static void
swatch_paint(
	cairo_t      *cr,
	LatticeTheme *theme
){
	swatch_fill(cr, theme, "view_bg_color", 0, 0, SWATCH_W, SWATCH_H, 0);
	swatch_fill(cr, theme, "sidebar_bg_color", 0, 0, 14, SWATCH_H, 0);
	swatch_fill(cr, theme, "headerbar_bg_color", 0, 0, SWATCH_W, 6, 0);
	swatch_fill(cr, theme, "accent_color", 3, 9, 8, 3, 1.5);
	swatch_fill(cr, theme, "lattice_dim_fg", 3, 15, 8, 2, 1);
	swatch_fill(cr, theme, "lattice_dim_fg", 3, 20, 6, 2, 1);
	swatch_fill(cr, theme, "lattice_bubble_other_bg", 17, 9, 14, 6, 2);
	swatch_fill(cr, theme, "lattice_bubble_own_bg", 24, 17, 15, 6, 2);
}

/* The theme @nick of the picker's list, or NULL. */
static LatticeTheme *
swatch_theme(
	GListModel  *themes,
	const gchar *nick
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(themes); i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(themes, i);

		if (g_strcmp0(lattice_theme_get_nick(t), nick) == 0)
			return g_steal_pointer(&t);
	}
	return NULL;
}

static void
swatch_draw(
	GtkDrawingArea *area,
	cairo_t        *cr,
	gint            width,
	gint            height,
	gpointer        user_data
){
	LatticeTheme *theme = g_object_get_data(G_OBJECT(area), "lattice-theme");

	(void)width;
	(void)height;
	if (theme == NULL)
		return;
	if (lattice_theme_get_variant(theme) == LATTICE_THEME_VARIANT_SYSTEM)
	{
		/* follows the desktop: half light, half dark */
		g_autoptr(LatticeTheme) light = swatch_theme(user_data, "light");
		g_autoptr(LatticeTheme) dark = swatch_theme(user_data, "dark");

		if (light != NULL)
			swatch_paint(cr, light);
		cairo_move_to(cr, SWATCH_W, 0);
		cairo_line_to(cr, SWATCH_W, SWATCH_H);
		cairo_line_to(cr, 0, SWATCH_H);
		cairo_close_path(cr);
		cairo_clip(cr);
		if (dark != NULL)
			swatch_paint(cr, dark);
		return;
	}
	swatch_paint(cr, theme);
}

/* The mark on the chosen theme of the open list. */
static void
on_theme_mark(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	GtkListItem *item = user_data;
	GtkWidget *mark = g_object_get_data(G_OBJECT(item), "lattice-mark");

	(void)pspec;
	gtk_widget_set_opacity(mark, adw_combo_row_get_selected_item(ADW_COMBO_ROW(object)) == gtk_list_item_get_item(item)
	                             ? 1.0 : 0.0);
}

/* One theme: its swatch and its label, and in the open list whether it is
 * the user's own (it may be called like one that comes with lattice) and
 * the mark. */
static void
on_theme_setup(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *area = gtk_drawing_area_new();
	GtkWidget *label = gtk_label_new(NULL);

	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(area), SWATCH_W);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(area), SWATCH_H);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), swatch_draw,
	                               g_object_ref(adw_combo_row_get_model(ADW_COMBO_ROW(user_data))), g_object_unref);
	gtk_widget_set_valign(area, GTK_ALIGN_CENTER);
	gtk_widget_set_overflow(area, GTK_OVERFLOW_HIDDEN);
	gtk_widget_add_css_class(area, "lattice-theme-swatch");
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_box_append(GTK_BOX(box), area);
	gtk_box_append(GTK_BOX(box), label);
	g_object_set_data(G_OBJECT(item), "lattice-swatch", area);
	g_object_set_data(G_OBJECT(item), "lattice-label", label);
	if (g_object_get_data(G_OBJECT(factory), "lattice-list") != NULL)
	{
		GtkWidget *mark = gtk_image_new_from_icon_name("object-select-symbolic");
		GtkWidget *own = gtk_label_new("Yours");

		gtk_widget_set_hexpand(label, TRUE);
		gtk_widget_add_css_class(own, "dim-label");
		gtk_widget_add_css_class(own, "caption");
		gtk_box_append(GTK_BOX(box), own);
		gtk_box_append(GTK_BOX(box), mark);
		g_object_set_data(G_OBJECT(item), "lattice-own", own);
		g_object_set_data(G_OBJECT(item), "lattice-mark", mark);
	}
	gtk_list_item_set_child(item, box);
}

static void
on_theme_bind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	LatticeTheme *theme = gtk_list_item_get_item(item);
	GtkWidget *area = g_object_get_data(G_OBJECT(item), "lattice-swatch");

	(void)factory;
	g_object_set_data_full(G_OBJECT(area), "lattice-theme", g_object_ref(theme), g_object_unref);
	gtk_widget_queue_draw(area);
	gtk_label_set_text(g_object_get_data(G_OBJECT(item), "lattice-label"), lattice_theme_get_label(theme));
	if (g_object_get_data(G_OBJECT(item), "lattice-mark") != NULL)
	{
		g_signal_connect_object(user_data, "notify::selected", G_CALLBACK(on_theme_mark), item, G_CONNECT_DEFAULT);
		on_theme_mark(user_data, NULL, item);
		gtk_widget_set_visible(g_object_get_data(G_OBJECT(item), "lattice-own"), lattice_theme_is_user_theme(theme));
	}
}

static void
on_theme_unbind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	(void)factory;
	g_signal_handlers_disconnect_by_func(user_data, on_theme_mark, item);
}

/* The factory of the row itself, or of its open list (@list). */
static GtkListItemFactory *
theme_factory(
	AdwComboRow *row,
	gboolean     list
){
	GtkListItemFactory *factory = gtk_signal_list_item_factory_new();

	if (list)
		g_object_set_data(G_OBJECT(factory), "lattice-list", GINT_TO_POINTER(1));
	/* the factories are the row's: they never outlive it */
	g_signal_connect(factory, "setup", G_CALLBACK(on_theme_setup), row);
	g_signal_connect(factory, "bind", G_CALLBACK(on_theme_bind), row);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_theme_unbind), row);
	return factory;
}

/*
 * theme_sync:
 *
 * The picker's list and choice, and whether "Remove" applies, from the
 * app: a theme may come, go or be chosen here, by a key, or through the
 * theme folder.  The list is only touched when it differs, so choosing a
 * theme never disturbs the open list.
 */
static void
theme_sync(
	Prefs *prefs
){
	g_autoptr(GListModel) themes = lattice_app_list_themes(prefs->self->app);
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
	LatticeTheme *active = lattice_app_get_theme(prefs->self->app);
	gboolean was_quiet = prefs->quiet;
	gboolean same;
	guint chosen = GTK_INVALID_LIST_POSITION;
	guint n = g_list_model_get_n_items(themes);
	guint i;

	same = n == g_list_model_get_n_items(G_LIST_MODEL(prefs->themes));
	for (i = 0; i < n; i++)
	{
		LatticeTheme *t = g_list_model_get_item(themes, i);
		g_autoptr(LatticeTheme) shown = g_list_model_get_item(G_LIST_MODEL(prefs->themes), i);

		g_ptr_array_add(items, t);
		same = same && t == shown;
		if (g_strcmp0(lattice_theme_get_nick(t), lattice_theme_get_nick(active)) == 0)
			chosen = i;
	}
	prefs->quiet = TRUE;
	if (!same)
		g_list_store_splice(prefs->themes, 0, g_list_model_get_n_items(G_LIST_MODEL(prefs->themes)), items->pdata, n);
	adw_combo_row_set_selected(prefs->theme_row, chosen);
	prefs->quiet = was_quiet;
	if (prefs->theme_remove != NULL)
		gtk_widget_set_visible(prefs->theme_remove, lattice_theme_is_user_theme(active));
}

static void
on_app_theme(
	LatticeApp *app,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)app;
	(void)pspec;
	theme_sync(g_object_get_data(G_OBJECT(user_data), "lattice-prefs"));
}

/* The theme picker: the library's theme list, each with a swatch of its
 * colours and its LatticeTheme:label. */
static GtkWidget *
theme_row(
	Prefs *prefs
){
	AdwComboRow *row;
	g_autoptr(GListStore) themes = g_list_store_new(LATTICE_TYPE_THEME);
	g_autoptr(GtkListItemFactory) shown = NULL;
	g_autoptr(GtkListItemFactory) listed = NULL;

	row = ADW_COMBO_ROW(adw_combo_row_new());
	adw_combo_row_set_expression(row, gtk_property_expression_new(LATTICE_TYPE_THEME, NULL, "label"));
	adw_combo_row_set_model(row, G_LIST_MODEL(themes));
	shown = theme_factory(row, FALSE);
	listed = theme_factory(row, TRUE);
	adw_combo_row_set_factory(row, shown);
	adw_combo_row_set_list_factory(row, listed);
	prefs->theme_row = row;
	prefs->themes = themes;
	theme_sync(prefs);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Colour theme");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Also colours the terminal frontend");
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_theme_selected), prefs);
	g_object_set_data(G_OBJECT(row), "lattice-prefs", prefs);
	g_signal_connect_object(prefs->self->app, "notify::theme", G_CALLBACK(on_app_theme), row, G_CONNECT_DEFAULT);
	return GTK_WIDGET(row);
}

/* ── the user's own themes: import and remove ────────────────────────── */

/*
 * What is checked, what needs a question and what each refusal says is the
 * library's (lattice_app_import_theme_async()); here are the dialogs.
 * Everything answers later, so each step holds the preferences dialog,
 * which owns @prefs, and shows its questions over the window should the
 * dialog have been closed meanwhile.
 */
typedef struct
{
	Prefs                   *prefs;
	AdwDialog               *dialog; /* a reference: keeps @prefs */
	GFile                   *file;   /* to import */
	LatticeThemeImportFlags  flags;  /* what the user agreed to */
	LatticeThemeImportFlags  asking; /* what the open question is about */
	gchar                   *nick;   /* to remove */
} ThemeJob;

static ThemeJob *
theme_job_new(
	Prefs *prefs
){
	ThemeJob *job = g_new0(ThemeJob, 1);

	job->prefs = prefs;
	job->dialog = g_object_ref(prefs->dialog);
	return job;
}

static void
theme_job_free(
	ThemeJob *job
){
	g_clear_object(&job->file);
	g_free(job->nick);
	g_object_unref(job->dialog);
	g_free(job);
}

static GtkWidget *
theme_job_parent(
	ThemeJob *job
){
	return gtk_widget_get_mapped(GTK_WIDGET(job->dialog)) ? GTK_WIDGET(job->dialog) : job->prefs->self->window;
}

/* An import or a removal that did not work: why.  Ends @job. */
static void
theme_job_fail(
	ThemeJob    *job,
	const gchar *heading,
	const gchar *why
){
	AdwDialog *alert;

	if (!lattice_gtk_is_locked(job->prefs->self))
	{
		alert = adw_alert_dialog_new(heading, why);
		adw_alert_dialog_add_response(ADW_ALERT_DIALOG(alert), "close", "Close");
		adw_dialog_present(alert, theme_job_parent(job));
	}
	theme_job_free(job);
}

/* A question whose answer changes something for good: Cancel is the
 * default, and closing it is Cancel. */
static void
theme_job_ask(
	ThemeJob            *job,
	const gchar         *heading,
	const gchar         *body,
	const gchar         *accept,
	GAsyncReadyCallback  callback
){
	AdwDialog *alert;

	if (lattice_gtk_is_locked(job->prefs->self))
	{
		theme_job_free(job);
		return;
	}
	alert = adw_alert_dialog_new(heading, body);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(alert), "cancel", "Cancel", "accept", accept, NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(alert), "accept", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(alert), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(alert), "cancel");
	adw_alert_dialog_choose(ADW_ALERT_DIALOG(alert), theme_job_parent(job), NULL, callback, job);
}

static gboolean
theme_job_accepted(
	GObject      *source,
	GAsyncResult *result
){
	return g_strcmp0(adw_alert_dialog_choose_finish(ADW_ALERT_DIALOG(source), result), "accept") == 0;
}

static void theme_import(ThemeJob *job);

static void
on_theme_import_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThemeJob *job = user_data;

	if (!theme_job_accepted(source, result))
	{
		theme_job_free(job);
		return;
	}
	job->flags |= job->asking;
	theme_import(job);
}

static void
on_theme_imported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThemeJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *nick = lattice_app_import_theme_finish(LATTICE_APP(source), result, &error);

	/* imported and active: the picker followed notify::theme */
	if (nick != NULL)
		theme_job_free(job);
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		job->asking = LATTICE_THEME_IMPORT_ALLOW_STYLES;
		theme_job_ask(job, "Import a theme that is more than colours?", error->message, "Import Anyway",
		              on_theme_import_answer);
	}
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT))
	{
		job->asking = LATTICE_THEME_IMPORT_REPLACE;
		theme_job_ask(job, "Replace your theme?", error->message, "Replace", on_theme_import_answer);
	}
	else
		theme_job_fail(job, "Theme not imported", error->message);
}

static void
theme_import(
	ThemeJob *job
){
	lattice_app_import_theme_async(job->prefs->self->app, job->file, job->flags, NULL, on_theme_imported, job);
}

static void
on_theme_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThemeJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = lattice_gtk_file_fetch_finish(job->prefs->self, result, &error);

	(void)source;
	if (path == NULL)
	{
		theme_job_fail(job, "Theme not imported", error->message);
		return;
	}
	job->file = g_file_new_for_path(path);
	theme_import(job);
}

static void
on_theme_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThemeJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, &error);

	if (file != NULL)
		lattice_gtk_file_fetch_async(file, on_theme_fetched, job);
	else if (g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_FAILED))
		theme_job_fail(job, "No file could be chosen", error->message);
	else
		theme_job_free(job);
}

static void
on_theme_import(
	GtkButton *button,
	gpointer   user_data
){
	g_autoptr(GtkFileDialog) chooser = gtk_file_dialog_new();
	g_autoptr(GListStore) filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
	g_autoptr(GtkFileFilter) filter = gtk_file_filter_new();

	gtk_file_filter_set_name(filter, "Themes (.json, .css)");
	gtk_file_filter_add_suffix(filter, "json");
	gtk_file_filter_add_suffix(filter, "css");
	g_list_store_append(filters, filter);
	gtk_file_dialog_set_title(chooser, "Import theme");
	gtk_file_dialog_set_accept_label(chooser, "Import");
#ifndef __ANDROID__
	/* Android's picker filters by type only: with suffixes it offers
	 * nothing at all */
	gtk_file_dialog_set_filters(chooser, G_LIST_MODEL(filters));
#endif
	gtk_file_dialog_open(chooser, GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button))), NULL, on_theme_chosen,
	                     theme_job_new(user_data));
}

static void
on_theme_removed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (lattice_app_remove_theme_finish(LATTICE_APP(source), result, &error))
		theme_job_free(user_data);
	else
		theme_job_fail(user_data, "Theme not removed", error->message);
}

static void
on_theme_remove_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThemeJob *job = user_data;

	if (theme_job_accepted(source, result))
		lattice_app_remove_theme_async(job->prefs->self->app, job->nick, NULL, on_theme_removed, job);
	else
		theme_job_free(job);
}

static void
on_theme_remove(
	GtkButton *button,
	gpointer   user_data
){
	Prefs *prefs = user_data;
	LatticeTheme *active = lattice_app_get_theme(prefs->self->app);
	ThemeJob *job = theme_job_new(prefs);
	g_autofree gchar *body = NULL;

	(void)button;
	job->nick = g_strdup(lattice_theme_get_nick(active));
	body = g_strdup_printf("\"%s\" is deleted from your theme folder, and lattice goes back to the System theme.",
	                       lattice_theme_get_label(active));
	theme_job_ask(job, "Remove this theme?", body, "Remove", on_theme_remove_answer);
}

/* The row under the picker: "Import theme…", and "Remove" while one of
 * the user's own themes is active. */
static GtkWidget *
theme_files_row(
	Prefs *prefs
){
	GtkWidget *row = adw_action_row_new();
	GtkWidget *import = gtk_button_new_with_label("Import theme\xe2\x80\xa6");
	GtkWidget *remove = gtk_button_new_with_label("Remove");

	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Your own themes");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Import a .json or .css theme file");
	gtk_widget_set_valign(import, GTK_ALIGN_CENTER);
	g_signal_connect(import, "clicked", G_CALLBACK(on_theme_import), prefs);
	gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(remove, "Remove the theme in use");
	g_signal_connect(remove, "clicked", G_CALLBACK(on_theme_remove), prefs);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), remove);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), import);
	prefs->theme_remove = remove;
	theme_sync(prefs);
	return row;
}

/* ── the font rows (ui.font, ui.monospace_font) ───────────────────────── */

/*
 * The stored value is Pango's "Family Size" ("Inter 11", "JetBrains Mono
 * 10"; empty: the desktop's font).  A font row shows the family, a size
 * beside it (0: the desktop's size) and "Choose…" (GtkFontDialog, only
 * monospaced families for the code font), like clawtilla's appearance
 * page; a reset button goes back to the desktop's font.
 */

/* "Family Size" from a family (nullable) and a size (0: none). */
static gchar *
font_value(
	const gchar *family,
	gint         size
){
	if ((family == NULL || *family == '\0') && size <= 0)
		return g_strdup("");
	if (family == NULL || *family == '\0')
		return g_strdup_printf("%d", size);
	if (size <= 0)
		return g_strdup(family);
	return g_strdup_printf("%s %d", family, size);
}

/* The stored family (or NULL) and size (or 0) of a font option. */
static void
font_parts(
	Prefs        *prefs,
	const gchar  *key,
	gchar       **family,
	gint         *size
){
	g_autofree gchar *value = lattice_config_get_string(prefs_config(prefs), key);
	gdouble points = 0.0;

	(void)lattice_theme_split_font(value, family, &points);
	*size = (gint)points;
}

/* The subtitle: the family, or what follows the desktop. */
static void
font_row_update(
	Prefs     *prefs,
	GtkWidget *row
){
	const LatticeConfigOption *opt = row_option(row);
	g_autofree gchar *family = NULL;
	gint size = 0;
	g_autofree gchar *line = NULL;

	font_parts(prefs, opt->key, &family, &size);
	line = g_strdup_printf("%s%s", family != NULL ? family : "The desktop's font",
	                       size > 0 ? "" : (family != NULL ? ", the desktop's size" : ""));
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), line);
}

/* Stores family and size as one value. */
static void
font_store(
	Prefs       *prefs,
	GtkWidget   *row,
	const gchar *family,
	gint         size
){
	g_autofree gchar *value = font_value(family, size);

	request_write(prefs, row, row_option(row), value);
	font_row_update(prefs, row);
}

static void
on_font_size(
	GtkSpinButton *spin,
	gpointer       user_data
){
	Prefs *prefs = user_data;
	GtkWidget *row = g_object_get_data(G_OBJECT(spin), "lattice-row");
	g_autofree gchar *family = NULL;
	gint size = 0;

	if (prefs->quiet)
		return;
	font_parts(prefs, row_option(row)->key, &family, &size);
	font_store(prefs, row, family, gtk_spin_button_get_value_as_int(spin));
}

/* The font chooser stays open while Preferences close (the app lock closes
 * them): the row and the dialog, which owns @prefs, are held for it. */
typedef struct
{
	Prefs     *prefs;
	AdwDialog *dialog;  /* ref: keeps @prefs */
	GtkWidget *row;     /* ref */
} FontPick;

static void
on_family_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	FontPick *pick = user_data;
	GtkWidget *row = pick->row;
	Prefs *prefs = pick->prefs;
	g_autoptr(PangoFontFamily) chosen = NULL;
	g_autofree gchar *family = NULL;
	gint size = 0;

	chosen = gtk_font_dialog_choose_family_finish(GTK_FONT_DIALOG(source), result, NULL);
	if (chosen != NULL && prefs->self->window != NULL && !lattice_gtk_is_locked(prefs->self))
	{
		font_parts(prefs, row_option(row)->key, &family, &size);
		font_store(prefs, row, pango_font_family_get_name(chosen), size);
	}
	g_object_unref(pick->row);
	g_object_unref(pick->dialog);
	g_free(pick);
}

/* Only monospaced families, for the code font. */
static gboolean
is_monospace(
	gpointer item,
	gpointer user_data
){
	(void)user_data;
	return PANGO_IS_FONT_FAMILY(item) && pango_font_family_is_monospace(PANGO_FONT_FAMILY(item));
}

/* The "Choose…" button, or on a phone the row. */
static void
on_font_choose(
	GtkWidget *button,
	gpointer   user_data
){
	Prefs *prefs = user_data;
	GtkWidget *row = g_object_get_data(G_OBJECT(button), "lattice-row");
	gboolean mono = g_strcmp0(row_option(row)->key, "ui.monospace_font") == 0;
	g_autoptr(GtkFontDialog) dialog = gtk_font_dialog_new();
	FontPick *pick;
	g_autofree gchar *family = NULL;
	gint size = 0;

	gtk_font_dialog_set_title(dialog, mono ? "Code font" : "Font");
	if (mono)
	{
		g_autoptr(GtkCustomFilter) filter = gtk_custom_filter_new(is_monospace, NULL, NULL);

		gtk_font_dialog_set_filter(dialog, GTK_FILTER(filter));
	}
	font_parts(prefs, row_option(row)->key, &family, &size);
	pick = g_new0(FontPick, 1);
	pick->prefs = prefs;
	pick->dialog = g_object_ref(prefs->dialog);
	pick->row = g_object_ref(row);
	gtk_font_dialog_choose_family(dialog, GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button))), NULL, NULL,
	                              on_family_chosen, pick);
}

static void
on_font_reset(
	GtkButton *button,
	gpointer   user_data
){
	Prefs *prefs = user_data;
	GtkWidget *row = g_object_get_data(G_OBJECT(button), "lattice-row");
	GtkWidget *spin = g_object_get_data(G_OBJECT(row), "lattice-spin");

	prefs->quiet = TRUE;
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), 0);
	prefs->quiet = FALSE;
	font_store(prefs, row, NULL, 0);
}

/* One font row: the family as the subtitle, a size, Choose…, reset. */
static GtkWidget *
font_row(
	Prefs                     *prefs,
	const LatticeConfigOption *opt
){
	gboolean mono = g_strcmp0(opt->key, "ui.monospace_font") == 0;
	GtkWidget *row = adw_action_row_new();
	GtkWidget *spin = gtk_spin_button_new_with_range(0, 72, 1);
	GtkWidget *choose = NULL;
	GtkWidget *reset = gtk_button_new_from_icon_name("edit-clear-symbolic");
	g_autofree gchar *family = NULL;
	gint size = 0;

	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), mono ? "Code font" : "Font");
	g_object_set_data(G_OBJECT(row), "lattice-option", (gpointer)opt);
	font_parts(prefs, opt->key, &family, &size);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), size);
	gtk_widget_set_valign(spin, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(spin, "Size in points (0: the desktop's size)");
	gtk_accessible_update_property(GTK_ACCESSIBLE(spin), GTK_ACCESSIBLE_PROPERTY_LABEL,
	                               mono ? "Code font size" : "Font size", -1);
	g_object_set_data(G_OBJECT(spin), "lattice-row", row);
	g_object_set_data(G_OBJECT(row), "lattice-spin", spin);
	g_signal_connect(spin, "value-changed", G_CALLBACK(on_font_size), prefs);
	if (lattice_gtk_is_touch())
	{
		/* a phone has no room for the button beside the name: the row
		 * is one */
		gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
		g_object_set_data(G_OBJECT(row), "lattice-row", row);
		g_signal_connect(row, "activated", G_CALLBACK(on_font_choose), prefs);
	}
	else
	{
		choose = gtk_button_new_with_label("Choose\xe2\x80\xa6");
		gtk_widget_set_valign(choose, GTK_ALIGN_CENTER);
		g_object_set_data(G_OBJECT(choose), "lattice-row", row);
		g_signal_connect(choose, "clicked", G_CALLBACK(on_font_choose), prefs);
	}
	gtk_widget_set_valign(reset, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(reset, "flat");
	gtk_widget_set_tooltip_text(reset, "Back to the desktop's font");
	g_object_set_data(G_OBJECT(reset), "lattice-row", row);
	g_signal_connect(reset, "clicked", G_CALLBACK(on_font_reset), prefs);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), spin);
	if (choose != NULL)
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), choose);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), reset);
	font_row_update(prefs, row);
	return row;
}

/*
 * option_row:
 *
 * The row for one option, filled from the stored value, its handler
 * connected after filling (nothing is written while building).
 */
/* ── AI: model and effort drop-downs, confirmations, keys ────────────── */

/*
 * A dynamic row (LATTICE_CONFIG_FLAG_DYNAMIC: ai.*.model, ai.*.effort) is
 * a drop-down whose choices the library lists at run time
 * (lattice_ai_list_choices_async()): the provider's models, the levels
 * the model takes.  Never free text.  Until the list arrives, and when it
 * cannot be had (the server does not answer, a build without AI), it
 * holds the current value only and says why below the title.  A refresh
 * button asks again.
 */

/* what a model value looks like in the list */
static const gchar *
choice_label(
	const LatticeConfigOption *opt,
	const gchar               *value
){
	if (value == NULL || *value == '\0')
		return "Default";
	if (g_str_has_suffix(opt->key, ".effort") && g_strcmp0(value, "default") == 0)
		return "Default";
	return value;
}

/* a model's label: a cloud model says it leaves the computer */
static gchar *
choice_text(
	const LatticeConfigOption *opt,
	const gchar               *value
){
	if (g_str_has_suffix(opt->key, ".model") && lattice_ai_model_is_cloud(value))
		return g_strdup_printf("%s (remote)", value);
	return g_strdup(choice_label(opt, value));
}

/* puts @values in @row's drop-down, @current selected (added when missing) */
static void
dynamic_set_values(
	Prefs       *prefs,
	GtkWidget   *row,
	GStrv        values
){
	const LatticeConfigOption *opt = row_option(row);
	g_autofree gchar *current = lattice_config_get_string(prefs_config(prefs), opt->key);
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_free);
	GtkStringList *labels = gtk_string_list_new(NULL);
	guint selected = 0;
	guint i;

	/* a model row always offers the provider's default first */
	if (g_str_has_suffix(opt->key, ".model"))
		g_ptr_array_add(all, g_strdup(""));
	for (i = 0; values != NULL && values[i] != NULL; i++)
		if (!(g_str_has_suffix(opt->key, ".model") && *values[i] == '\0'))
			g_ptr_array_add(all, g_strdup(values[i]));
	for (i = 0; i < all->len; i++)
		if (g_strcmp0(g_ptr_array_index(all, i), current != NULL ? current : "") == 0)
			break;
	if (i == all->len)
		g_ptr_array_add(all, g_strdup(current != NULL ? current : ""));
	for (i = 0; i < all->len; i++)
	{
		g_autofree gchar *text = choice_text(opt, g_ptr_array_index(all, i));

		gtk_string_list_append(labels, text);
		if (g_strcmp0(g_ptr_array_index(all, i), current != NULL ? current : "") == 0)
			selected = i;
	}
	g_ptr_array_add(all, NULL);
	g_object_set_data_full(G_OBJECT(row), "lattice-values", g_ptr_array_free(g_steal_pointer(&all), FALSE),
	                       (GDestroyNotify)g_strfreev);
	prefs->quiet = TRUE;
	adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
	adw_combo_row_set_selected(ADW_COMBO_ROW(row), selected);
	prefs->quiet = FALSE;
	g_object_unref(labels);
}

static void
on_dynamic_choices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GtkWidget *row = data;
	Prefs *prefs = g_object_get_data(G_OBJECT(row), "lattice-prefs");
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) values = lattice_ai_list_choices_finish(LATTICE_AI(source), result, &error);
	g_autofree gchar *summary = NULL;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || prefs == NULL)
	{
		g_object_unref(row);
		return;
	}
	summary = lattice_config_option_get_summary(row_option(row));
	if (values == NULL)
	{
		g_autofree gchar *why = g_strdup_printf("%s \xe2\x80\x94 %s (the current value is kept)", summary,
		                                        error->message);

		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), why);
		dynamic_set_values(prefs, row, NULL);
	}
	else
	{
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), summary);
		dynamic_set_values(prefs, row, values);
	}
	g_object_unref(row);
}

static void
dynamic_refresh(
	Prefs     *prefs,
	GtkWidget *row
){
	lattice_ai_list_choices_async(lattice_app_get_ai(prefs->self->app), row_option(row)->key, prefs->cancellable,
	                              on_dynamic_choices, g_object_ref(row));
}

static void
dynamic_refresh_all(
	Prefs *prefs
){
	guint i;

	for (i = 0; prefs->dynamic != NULL && i < prefs->dynamic->len; i++)
		dynamic_refresh(prefs, g_ptr_array_index(prefs->dynamic, i));
}

static void
on_dynamic_selected(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	GStrv values = g_object_get_data(object, "lattice-values");
	guint selected = adw_combo_row_get_selected(ADW_COMBO_ROW(object));

	(void)pspec;
	if (values == NULL || selected >= g_strv_length(values))
		return;
	request_write(user_data, GTK_WIDGET(object), row_option(GTK_WIDGET(object)), values[selected]);
}

static void
on_dynamic_refresh_clicked(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *row = user_data;
	Prefs *prefs = g_object_get_data(G_OBJECT(row), "lattice-prefs");

	(void)button;
	if (prefs != NULL)
		dynamic_refresh(prefs, row);
}

static GtkWidget *
dynamic_row(
	Prefs                     *prefs,
	const LatticeConfigOption *opt
){
	GtkWidget *row = adw_combo_row_new();
	GtkWidget *refresh = gtk_button_new_from_icon_name("view-refresh-symbolic");
	g_autofree gchar *title = lattice_config_option_get_title(opt);
	g_autofree gchar *subtitle = row_subtitle(opt);

	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
	g_object_set_data(G_OBJECT(row), "lattice-option", (gpointer)opt);
	g_object_set_data(G_OBJECT(row), "lattice-prefs", prefs);
	gtk_widget_set_valign(refresh, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(refresh, "flat");
	gtk_widget_set_tooltip_text(refresh, "Ask the provider again");
	g_signal_connect(refresh, "clicked", G_CALLBACK(on_dynamic_refresh_clicked), row);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), refresh);
	dynamic_set_values(prefs, row, NULL);
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_dynamic_selected), prefs);
	if (prefs->dynamic == NULL)
		prefs->dynamic = g_ptr_array_new();
	g_ptr_array_add(prefs->dynamic, row);
	dynamic_refresh(prefs, row);
	return row;
}

/* a change an AI confirmation is about */
typedef struct
{
	Prefs                     *prefs;
	GtkWidget                 *row;
	const LatticeConfigOption *opt;
	gchar                     *value;
	LatticeAiConfirmation     *confirmation;
} AiChange;

static void
on_ai_change_answered(
	gboolean accepted,
	gpointer data
){
	AiChange *c = data;

	if (accepted)
	{
		lattice_ai_confirmation_accept(c->confirmation, prefs_config(c->prefs));
		if (!write_value(c->prefs, c->opt, c->value))
			revert_row(c->prefs, c->row);
	}
	else
		revert_row(c->prefs, c->row);
	lattice_ai_confirmation_unref(c->confirmation);
	g_object_unref(c->row);
	g_free(c->value);
	g_free(c);
}

static void
ask_ai_change(
	Prefs                     *prefs,
	GtkWidget                 *row,
	const LatticeConfigOption *opt,
	const gchar               *value,
	LatticeAiConfirmation     *confirmation
){
	AiChange *c = g_new0(AiChange, 1);

	c->prefs = prefs;
	c->row = g_object_ref(row);
	c->opt = opt;
	c->value = g_strdup(value);
	c->confirmation = lattice_ai_confirmation_ref(confirmation);
	lattice_gtk_ai_confirm_change(prefs->self, row, confirmation, on_ai_change_answered, c);
}

static void
on_key_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	/* the backend, not the preferences: they may be closed by now */
	g_autoptr(LatticeGtkBackend) self = data;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_ai_set_api_key_finish(LATTICE_AI(source), result, &error);

	if (self->window != NULL && !self->closing)
		lattice_gtk_toast(self, ok ? "Saved in lattice's secret store" : error->message);
}

static void
on_key_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	Prefs *prefs = user_data;
	gchar *text = g_strdup(gtk_editable_get_text(GTK_EDITABLE(row)));

	lattice_ai_set_api_key_async(lattice_app_get_ai(prefs->self->app),
	                             g_object_get_data(G_OBJECT(row), "lattice-provider"), text, NULL, on_key_saved,
	                             g_object_ref(prefs->self));
	/* the field is emptied: the key lives only in the secret store */
	explicit_bzero(text, strlen(text));
	g_free(text);
	gtk_editable_set_text(GTK_EDITABLE(row), "");
}

/* the API keys of the hosted providers, kept in the secret store */
static AdwPreferencesGroup *
ai_keys_group(
	Prefs *prefs
){
	static const gchar *const providers[] = { "claude", "openai", "gemini", "grok" };
	static const gchar *const titles[] = { "Claude (Anthropic) API key", "OpenAI API key", "Gemini (Google) API key",
	                                       "Grok (xAI) API key" };
	AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
	guint i;

	adw_preferences_group_set_title(group, "API keys");
	adw_preferences_group_set_description(group, "Kept in lattice's secret store, never in the config. Paste one and "
	                                             "press Enter to save it; apply an empty field to forget it. Ollama "
	                                             "and Claude Code need none.");
	for (i = 0; i < G_N_ELEMENTS(providers); i++)
	{
		GtkWidget *row = adw_password_entry_row_new();

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), titles[i]);
		adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
		g_object_set_data(G_OBJECT(row), "lattice-provider", (gpointer)providers[i]);
		g_signal_connect(row, "apply", G_CALLBACK(on_key_apply), prefs);
		adw_preferences_group_add(group, row);
	}
	return group;
}

static void
prefs_free(
	gpointer data
){
	Prefs *prefs = data;

	if (prefs->cancellable != NULL)
		g_cancellable_cancel(prefs->cancellable);
	g_clear_object(&prefs->cancellable);
	g_clear_pointer(&prefs->dynamic, g_ptr_array_unref);
	g_clear_pointer(&prefs->fills, g_ptr_array_unref);
	g_clear_weak_pointer(&prefs->search_page);
	g_free(prefs);
}

static void
on_choice_setup(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	(void)factory;
	(void)user_data;
	gtk_list_item_set_child(item, gtk_label_new(NULL));
}

static void
on_choice_bind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	(void)factory;
	(void)user_data;
	gtk_label_set_text(GTK_LABEL(gtk_list_item_get_child(item)),
	                   gtk_string_object_get_string(GTK_STRING_OBJECT(gtk_list_item_get_item(item))));
}

/*
 * The chosen value of an enum row, never cut short: libadwaita's own label
 * gives way to a long subtitle until only "..." is left.  The values are the
 * schema's, a word or two.  The open list keeps libadwaita's rows, with
 * their mark.
 */
static void
show_choice_whole(
	AdwComboRow *row
){
	g_autoptr(GtkListItemFactory) shown = gtk_signal_list_item_factory_new();

	adw_combo_row_set_list_factory(row, adw_combo_row_get_factory(row));
	g_signal_connect(shown, "setup", G_CALLBACK(on_choice_setup), NULL);
	g_signal_connect(shown, "bind", G_CALLBACK(on_choice_bind), NULL);
	adw_combo_row_set_factory(row, shown);
}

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
	if (g_strcmp0(opt->key, "ui.font") == 0 || g_strcmp0(opt->key, "ui.monospace_font") == 0)
		return font_row(prefs, opt);
	if ((opt->flags & LATTICE_CONFIG_FLAG_DYNAMIC) != 0)
		return dynamic_row(prefs, opt);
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
		if (g_strcmp0(opt->key, "ui.tray") == 0 || g_strcmp0(opt->key, "ui.close_to_tray") == 0)
			lattice_gtk_tray_follow_row(prefs->self, row, opt->key, subtitle);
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
		show_choice_whole(ADW_COMBO_ROW(row));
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

/* ── the sections on a phone ─────────────────────────────────────────── */

/* The widget of @type under @widget, or NULL. */
static GtkWidget *
find_type(
	GtkWidget *widget,
	GType      type
){
	GtkWidget *child;
	GtkWidget *found = NULL;

	if (g_type_is_a(G_OBJECT_TYPE(widget), type))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL;
	     child = gtk_widget_get_next_sibling(child))
		found = find_type(child, type);
	return found;
}

static void
on_section_picked(
	AdwComboRow *row,
	GParamSpec  *pspec,
	gpointer     user_data
){
	GPtrArray *sections = g_object_get_data(G_OBJECT(user_data), "lattice-sections");
	guint own = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(row), "lattice-section"));
	guint picked = adw_combo_row_get_selected(row);

	(void)pspec;
	if (picked == own || picked >= sections->len)
		return;
	/* the row stays behind on its page, and says that page's name */
	adw_preferences_dialog_set_visible_page(ADW_PREFERENCES_DIALOG(user_data), g_ptr_array_index(sections, picked));
	adw_combo_row_set_selected(row, own);
}

/* A page's section picker comes into sight for the first time: its row. */
static void
on_section_group_visible(
	GtkWidget  *group,
	GParamSpec *pspec,
	gpointer    user_data
){
	GListModel *names = g_object_get_data(G_OBJECT(group), "lattice-names");
	gpointer own = g_object_get_data(G_OBJECT(group), "lattice-section");
	GtkWidget *row;

	(void)pspec;
	if (names == NULL || !gtk_widget_get_visible(group))
		return;
	row = adw_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Section");
	adw_combo_row_set_model(ADW_COMBO_ROW(row), names);
	adw_combo_row_set_selected(ADW_COMBO_ROW(row), GPOINTER_TO_UINT(own));
	g_object_set_data(G_OBJECT(row), "lattice-section", own);
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_section_picked), user_data);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	/* once */
	g_object_set_data(G_OBJECT(group), "lattice-names", NULL);
}

/*
 * add_section_pickers:
 *
 * The bar at the bottom has a button per section.  There are more than
 * fifteen: across a phone each is 20 px wide, too narrow to read or to
 * hit.  Below 48 px each the bar goes, and every page starts with a row
 * that lists the sections instead.  The rows are made then: sixteen lists
 * of sixteen names were a quarter of the time the dialog took to open.
 */
static void
add_section_pickers(
	AdwPreferencesDialog *dialog,
	GPtrArray            *sections
){
	g_autoptr(GtkStringList) names = gtk_string_list_new(NULL);
	AdwBreakpoint *narrow;
	GtkWidget *bar = find_type(adw_dialog_get_child(ADW_DIALOG(dialog)), ADW_TYPE_VIEW_SWITCHER_BAR);
	guint i;

	for (i = 0; i < sections->len; i++)
		gtk_string_list_append(names, adw_preferences_page_get_title(g_ptr_array_index(sections, i)));
	g_object_set_data_full(G_OBJECT(dialog), "lattice-sections", g_ptr_array_ref(sections), (GDestroyNotify)g_ptr_array_unref);
	/* a dialog with breakpoints has to name its smallest size */
	gtk_widget_set_size_request(GTK_WIDGET(dialog), 300, 200);
	narrow = adw_breakpoint_new(adw_breakpoint_condition_new_length(ADW_BREAKPOINT_CONDITION_MAX_WIDTH,
	                                                               48.0 * sections->len, ADW_LENGTH_UNIT_PX));
	for (i = 0; i < sections->len; i++)
	{
		GtkWidget *group = adw_preferences_group_new();

		gtk_widget_set_visible(group, FALSE);
		g_object_set_data_full(G_OBJECT(group), "lattice-names", g_object_ref(names), g_object_unref);
		g_object_set_data(G_OBJECT(group), "lattice-section", GUINT_TO_POINTER(i));
		g_signal_connect(group, "notify::visible", G_CALLBACK(on_section_group_visible), dialog);
		adw_preferences_page_insert(g_ptr_array_index(sections, i), ADW_PREFERENCES_GROUP(group), 0);
		adw_breakpoint_add_setters(narrow, G_OBJECT(group), "visible", TRUE, NULL);
	}
	if (bar != NULL)
		adw_breakpoint_add_setters(narrow, G_OBJECT(bar), "visible", FALSE, NULL);
	adw_dialog_add_breakpoint(ADW_DIALOG(dialog), narrow);
}

/* Where a page's options start in the schema (index + 1; unset once the page is filled). */
#define PAGE_FIRST_KEY "lattice-first-option"

/* The rows a page starts with, more than a tall window shows, and how many
 * follow at a time once the dialog stands still. */
#define FIRST_ROWS (14)
#define MORE_ROWS  (6)

/* How long a dialog takes to open, with something to spare (ms). */
#define OPENING_MS (400)

typedef struct
{
	Prefs               *prefs;
	AdwPreferencesPage  *page;      /* ref */
	AdwPreferencesGroup *group;     /* where the next row goes */
	AdwPreferencesGroup *ai_group;
	const gchar         *section;
	gboolean             no_ai;
	guint                first;
	guint                next;      /* the option that comes next */
	guint                source_id; /* the wait, then the idle */
} PageFill;

static void
page_fill_free(
	gpointer data
){
	PageFill *fill = data;

	g_clear_handle_id(&fill->source_id, g_source_remove);
	g_object_unref(fill->page);
	g_free(fill);
}

/* Up to @rows more rows; the last call adds what stands below the options.
 * Returns %TRUE when the page is complete. */
static gboolean
page_fill_rows(
	PageFill *fill,
	guint     rows
){
	Prefs *prefs = fill->prefs;
	LatticeGtkBackend *self = prefs->self;
	AdwPreferencesPage *page = fill->page;
	guint n = lattice_config_schema_get_n_options();

	for (; fill->next < n; fill->next++)
	{
		const LatticeConfigOption *opt = lattice_config_schema_get_option(fill->next);
		GtkWidget *row;

		/* the next top-level section is another page's */
		if (fill->next > fill->first && (strchr(opt->key, '.') == NULL || fill->no_ai))
			break;
		if (!lattice_config_option_is_for_this_system(opt))
			continue;
		if (rows == 0)
			return FALSE;
		if (opt->type == LATTICE_CONFIG_TYPE_SECTION)
		{
			g_autofree gchar *title = lattice_config_option_get_title(opt);
			g_autofree gchar *summary = lattice_config_option_get_summary(opt);
			const gchar *icon;
			const gchar *name;

			/* every section is a group */
			name = page_title(opt->key, &icon);
			fill->group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
			adw_preferences_group_set_title(fill->group, name != NULL ? name : title);
			lattice_gtk_group_set_description_plain(GTK_WIDGET(fill->group), summary);
			adw_preferences_page_add(page, fill->group);
			if (g_strcmp0(opt->key, "ui") == 0)
			{
				g_autofree gchar *where = saved_to(self);

				lattice_gtk_group_set_description_plain(GTK_WIDGET(fill->group), where);
			}
			if (g_strcmp0(opt->key, "ai") == 0)
				fill->ai_group = fill->group;
			continue;
		}
		if (fill->group == NULL)
			continue;
		row = option_row(prefs, opt);
		if (row != NULL)
		{
			adw_preferences_group_add(fill->group, row);
			rows--;
		}
		if (g_strcmp0(opt->key, "ui.theme") == 0)
			adw_preferences_group_add(fill->group, theme_files_row(prefs));
	}
	/* the account's push rules, below the notifications.* options */
	if (g_strcmp0(fill->section, "notifications") == 0)
		lattice_gtk_notifications_add_groups(self, page);
	/* the account's ignore list, below the security.* options */
	else if (g_strcmp0(fill->section, "security") == 0)
		adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(lattice_gtk_ignored_group_new(self)));
	else if (fill->no_ai && fill->ai_group != NULL)
		adw_preferences_group_set_description(fill->ai_group,
		                                      "This lattice was built without AI. Rebuild it with "
		                                      "make AI=1 to choose a provider and a model here.");
	/* the hosted providers' keys, below the ai.* options */
	else if (fill->ai_group != NULL)
		adw_preferences_page_add(page, ai_keys_group(prefs));
	return TRUE;
}

static gboolean
on_page_fill_more(
	gpointer user_data
){
	PageFill *fill = user_data;

	if (!page_fill_rows(fill, MORE_ROWS))
		return G_SOURCE_CONTINUE;
	fill->source_id = 0;
	g_ptr_array_remove(fill->prefs->fills, fill);
	return G_SOURCE_REMOVE;
}

/* the dialog has opened: the rest, whenever there is nothing to draw */
static gboolean
on_page_fill_opened(
	gpointer user_data
){
	PageFill *fill = user_data;

	fill->source_id = g_idle_add(on_page_fill_more, fill);
	return G_SOURCE_REMOVE;
}

/*
 * page_fill:
 *
 * Builds @page's groups and rows, once: the options from the section it
 * stands for up to the next top-level one.  A page is filled when it is
 * first shown.  Filling all of them with the dialog took a second or more
 * for the hundred-odd rows nobody was looking at, each time it opened.
 *
 * A page measures all its rows before it draws any, so a long one starts
 * with those the window shows; the others follow a few at a time, each
 * time after what is there was drawn.  Not while the dialog opens: a few
 * rows take several frames, and its animation stood still for them.
 */
static void
page_fill(
	Prefs              *prefs,
	AdwPreferencesPage *page
){
	PageFill *fill;
	gint64 left;
	guint first = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(page), PAGE_FIRST_KEY));

	if (first == 0)
		return;
	g_object_set_data(G_OBJECT(page), PAGE_FIRST_KEY, NULL);
	fill = g_new0(PageFill, 1);
	fill->prefs = prefs;
	fill->page = g_object_ref(page);
	fill->first = first - 1;
	fill->next = fill->first;
	fill->section = lattice_config_schema_get_option(fill->first)->key;
	/* a build without AI has no providers or models to list: its AI
	 * page is one explanation, not rows that can never be filled */
	fill->no_ai = g_strcmp0(fill->section, "ai") == 0 && !lattice_ai_is_supported();
	/* each plugin's requested capabilities, as consent switches, first */
	if (g_strcmp0(fill->section, "plugins") == 0)
		adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(lattice_gtk_plugins_group_new(prefs->self)));
	if (page_fill_rows(fill, FIRST_ROWS))
	{
		page_fill_free(fill);
		return;
	}
	if (prefs->fills == NULL)
		prefs->fills = g_ptr_array_new_with_free_func(page_fill_free);
	g_ptr_array_add(prefs->fills, fill);
	/* a page picked in the open dialog has nothing to wait for */
	left = OPENING_MS - (g_get_monotonic_time() - prefs->made_at) / 1000;
	if (left > 0)
	{
		prefs->waits++;
		fill->source_id = g_timeout_add((guint)left, on_page_fill_opened, fill);
	}
	else
		fill->source_id = g_idle_add(on_page_fill_more, fill);
}

/* Another page is on show: its rows, if this is the first time. */
static void
on_visible_page(
	GObject    *dialog,
	GParamSpec *pspec,
	gpointer    user_data
){
	AdwPreferencesPage *page = adw_preferences_dialog_get_visible_page(ADW_PREFERENCES_DIALOG(dialog));

	(void)pspec;
	if (page != NULL)
		page_fill(user_data, page);
}

/* ── searching the settings ──────────────────────────────────────────── */

/* The most results shown; more is a query to go on typing. */
#define SEARCH_MAX (40)

/* How long a row may take to be laid out before it is not scrolled to. */
#define REVEAL_US (2 * G_USEC_PER_SEC)

typedef struct
{
	Prefs                     *prefs;
	AdwDialog                 *dialog; /* ref: keeps @prefs */
	const LatticeConfigOption *option;
	gint64                     until;
} Reveal;

static void
reveal_free(
	gpointer data
){
	Reveal *reveal = data;

	g_object_unref(reveal->dialog);
	g_free(reveal);
}

/* The row of @option under @widget, or NULL. */
static GtkWidget *
find_option_row(
	Prefs                     *prefs,
	GtkWidget                 *widget,
	const LatticeConfigOption *option
){
	GtkWidget *child;
	GtkWidget *found = NULL;

	if (row_option(widget) == option ||
	    (widget == GTK_WIDGET(prefs->theme_row) && g_strcmp0(option->key, "ui.theme") == 0))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL;
	     child = gtk_widget_get_next_sibling(child))
		found = find_option_row(prefs, child, option);
	return found;
}

/* Scrolls to the row and focuses it, once it has a place. */
static gboolean
on_reveal_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	Reveal *reveal = user_data;
	GtkWidget *row = find_option_row(reveal->prefs, widget, reveal->option);
	GtkWidget *viewport;
	GtkRoot *root;

	(void)clock;
	if (g_get_monotonic_time() > reveal->until || row == NULL)
		return G_SOURCE_REMOVE;
	if (!gtk_widget_get_mapped(row) || gtk_widget_get_height(row) == 0)
		return G_SOURCE_CONTINUE;
	/* the focus ring says which row it is, also after a click */
	root = gtk_widget_get_root(row);
	gtk_widget_grab_focus(row);
	if (GTK_IS_WINDOW(root))
		gtk_window_set_focus_visible(GTK_WINDOW(root), TRUE);
	viewport = gtk_widget_get_ancestor(row, GTK_TYPE_VIEWPORT);
	if (viewport != NULL)
		gtk_viewport_scroll_to(GTK_VIEWPORT(viewport), row, NULL);
	return G_SOURCE_REMOVE;
}

/*
 * show_option:
 *
 * Shows @option's page with its row in view.  A page gets its rows a few
 * at a time, so what is still to come of this one is made now.
 */
static void
show_option(
	Prefs                     *prefs,
	const LatticeConfigOption *option
){
	AdwPreferencesDialog *dialog = ADW_PREFERENCES_DIALOG(prefs->dialog);
	g_autofree gchar *section = g_strndup(option->key, strcspn(option->key, "."));
	AdwPreferencesPage *page;
	Reveal *reveal;
	guint i;

	adw_preferences_dialog_set_visible_page_name(dialog, section);
	page = adw_preferences_dialog_get_visible_page(dialog);
	if (page == NULL)
		return;
	page_fill(prefs, page);
	for (i = 0; prefs->fills != NULL && i < prefs->fills->len; i++)
	{
		PageFill *fill = g_ptr_array_index(prefs->fills, i);

		if (fill->page != page)
			continue;
		(void)page_fill_rows(fill, G_MAXUINT);
		g_ptr_array_remove_index(prefs->fills, i);
		break;
	}
	reveal = g_new0(Reveal, 1);
	reveal->prefs = prefs;
	reveal->dialog = g_object_ref(prefs->dialog);
	reveal->option = option;
	reveal->until = g_get_monotonic_time() + REVEAL_US;
	gtk_widget_add_tick_callback(GTK_WIDGET(page), on_reveal_tick, reveal, reveal_free);
}

static void
on_result_activated(
	AdwActionRow *row,
	gpointer      user_data
){
	Prefs *prefs = user_data;
	const LatticeConfigOption *option = g_object_get_data(G_OBJECT(row), "lattice-result");

	(void)adw_preferences_dialog_pop_subpage(ADW_PREFERENCES_DIALOG(prefs->dialog));
	show_option(prefs, option);
}

/* "Privacy" or "Media: Video": where an option is. */
static gchar *
option_place(
	const LatticeConfigOption *option
){
	g_autofree gchar *top = g_strndup(option->key, strcspn(option->key, "."));
	const gchar *section = lattice_config_option_get_section(option);
	g_autofree gchar *top_title = lattice_config_option_get_title(lattice_config_schema_lookup(top));
	g_autofree gchar *title = lattice_config_option_get_title(lattice_config_schema_lookup(section));
	const gchar *icon;
	const gchar *page = page_title(top, &icon);

	if (page == NULL)
		page = top_title;
	return g_strcmp0(section, top) == 0 ? g_strdup(page) : g_strdup_printf("%s: %s", page, title);
}

static void
on_prefs_search(
	GtkSearchEntry *entry,
	gpointer        user_data
){
	Prefs *prefs = user_data;
	const gchar *query = gtk_editable_get_text(GTK_EDITABLE(entry));
	GtkWidget *stack = g_object_get_data(G_OBJECT(entry), "lattice-results");
	GtkWidget *page = adw_preferences_page_new();
	GtkWidget *options = adw_preferences_group_new();
	GtkWidget *keys = adw_preferences_group_new();
	GtkWidget *before = gtk_stack_get_child_by_name(GTK_STACK(stack), "results");
	g_auto(GStrv) found = lattice_config_schema_search(query);
	g_autoptr(GPtrArray) bound = prefs->self->commands != NULL
	                             ? lattice_commands_search_keys(prefs->self->commands, query) : g_ptr_array_new();
	guint shown = 0;
	guint i;

	for (i = 0; found[i] != NULL && shown < SEARCH_MAX; i++)
	{
		const LatticeConfigOption *option = lattice_config_schema_lookup(found[i]);
		g_autofree gchar *title = lattice_config_option_get_title(option);
		g_autofree gchar *summary = lattice_config_option_get_summary(option);
		g_autofree gchar *place = option_place(option);
		g_autofree gchar *line = g_strdup_printf("%s\n%s", place, summary);
		GtkWidget *row;

		/* without AI its page has no rows to go to */
		if (g_str_has_prefix(option->key, "ai.") && !lattice_ai_is_supported())
			continue;
		row = adw_action_row_new();
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), line);
		adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 3);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), gtk_image_new_from_icon_name("go-next-symbolic"));
		g_object_set_data(G_OBJECT(row), "lattice-result", (gpointer)option);
		gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
		g_signal_connect(row, "activated", G_CALLBACK(on_result_activated), prefs);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(options), row);
		if (shown++ == 0)
			g_object_set_data(G_OBJECT(entry), "lattice-first", row);
	}
	if (shown == 0)
		g_object_set_data(G_OBJECT(entry), "lattice-first", NULL);
	/* keys only say what they do; they are changed in keys.bindings */
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(keys), "Keys");
	for (i = 0; i < bound->len && i < SEARCH_MAX; i++)
	{
		const LatticeCandidate *key = g_ptr_array_index(bound, i);
		GtkWidget *row = adw_action_row_new();
		g_autofree gchar *keys_shown = lattice_key_sequence_describe(lattice_candidate_get_value(key));
		GtkWidget *label = gtk_label_new(keys_shown);

		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), lattice_candidate_get_label(key));
		gtk_widget_add_css_class(label, "dim-label");
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), label);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(keys), row);
	}
	gtk_widget_set_visible(options, shown > 0);
	gtk_widget_set_visible(keys, bound->len > 0);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(options));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(keys));
	if (before != NULL)
		gtk_stack_remove(GTK_STACK(stack), before);
	gtk_stack_add_named(GTK_STACK(stack), page, "results");
	gtk_stack_set_visible_child_name(GTK_STACK(stack), shown > 0 || bound->len > 0 ? "results"
	                                                   : *query == '\0' ? "start" : "none");
}

/* Enter: the best result. */
static void
on_prefs_search_enter(
	GtkSearchEntry *entry,
	gpointer        user_data
){
	GtkWidget *row;

	/* what was typed last may still wait for its search */
	on_prefs_search(entry, user_data);
	row = g_object_get_data(G_OBJECT(entry), "lattice-first");
	if (row != NULL)
		on_result_activated(ADW_ACTION_ROW(row), user_data);
}

static void
on_prefs_search_stop(
	GtkSearchEntry *entry,
	gpointer        user_data
){
	Prefs *prefs = user_data;

	(void)entry;
	(void)adw_preferences_dialog_pop_subpage(ADW_PREFERENCES_DIALOG(prefs->dialog));
}

/* The search page over the pages, its entry ready; @query (nullable) is in it. */
static GtkWidget *
prefs_search_open(
	Prefs       *prefs,
	const gchar *query
){
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *header = adw_header_bar_new();
	GtkWidget *entry = gtk_search_entry_new();
	GtkWidget *stack = gtk_stack_new();
	GtkWidget *start = adw_status_page_new();
	GtkWidget *none = adw_status_page_new();
	AdwNavigationPage *page;

	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(entry), "Search settings");
	gtk_accessible_update_property(GTK_ACCESSIBLE(entry), GTK_ACCESSIBLE_PROPERTY_LABEL, "Search settings", -1);
	gtk_widget_set_hexpand(entry, TRUE);
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), entry);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(start), "system-search-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(start), "Search settings");
	adw_status_page_set_description(ADW_STATUS_PAGE(start),
	                                "In your own words: \xe2\x80\x9conline status\xe2\x80\x9d, "
	                                "\xe2\x80\x9c" "dark mode\xe2\x80\x9d, \xe2\x80\x9cshortcuts\xe2\x80\x9d");
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(none), "system-search-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(none), "Nothing found");
	adw_status_page_set_description(ADW_STATUS_PAGE(none), "Try another word for it.");
	gtk_stack_set_hhomogeneous(GTK_STACK(stack), FALSE);
	gtk_stack_add_named(GTK_STACK(stack), start, "start");
	gtk_stack_add_named(GTK_STACK(stack), none, "none");
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), stack);
	g_object_set_data(G_OBJECT(entry), "lattice-results", stack);
	g_signal_connect(entry, "search-changed", G_CALLBACK(on_prefs_search), prefs);
	g_signal_connect(entry, "activate", G_CALLBACK(on_prefs_search_enter), prefs);
	g_signal_connect(entry, "stop-search", G_CALLBACK(on_prefs_search_stop), prefs);
	page = adw_navigation_page_new(toolbar, "Search settings");
	adw_preferences_dialog_push_subpage(ADW_PREFERENCES_DIALOG(prefs->dialog), page);
	gtk_widget_grab_focus(entry);
	if (query != NULL)
	{
		gtk_editable_set_text(GTK_EDITABLE(entry), query);
		on_prefs_search(GTK_SEARCH_ENTRY(entry), prefs);
	}
	prefs->search_page = GTK_WIDGET(page);
	g_object_add_weak_pointer(G_OBJECT(page), (gpointer *)&prefs->search_page);
	return entry;
}

static void
on_prefs_search_button(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	(void)prefs_search_open(user_data, NULL);
}

/* Ctrl+F: not once more over itself. */
static gboolean
on_prefs_search_key(
	GtkWidget *widget,
	GVariant  *args,
	gpointer   user_data
){
	Prefs *prefs = user_data;

	(void)widget;
	(void)args;
	if (prefs->search_page == NULL)
		(void)prefs_search_open(prefs, NULL);
	return TRUE;
}

/* The magnifier in the header, and Ctrl+F. */
static void
add_prefs_search(
	Prefs *prefs
){
	GtkWidget *header = find_type(adw_dialog_get_child(prefs->dialog), ADW_TYPE_HEADER_BAR);
	GtkEventController *keys = gtk_shortcut_controller_new();
	GtkWidget *button;

	gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys),
	                                     gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_f, GDK_CONTROL_MASK),
	                                                      gtk_callback_action_new(on_prefs_search_key, prefs, NULL)));
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	gtk_widget_add_controller(GTK_WIDGET(prefs->dialog), keys);
	if (header == NULL)
		return;
	button = gtk_button_new_from_icon_name("system-search-symbolic");
	gtk_widget_set_tooltip_text(button, "Search settings (Ctrl+F)");
	gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, "Search settings", -1);
	g_signal_connect(button, "clicked", G_CALLBACK(on_prefs_search_button), prefs);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), button);
}

/*
 * follow_pages:
 *
 * The rows of page buttons (in the title and at the bottom) follow
 * @stack, or nothing.  They make all their buttons again for every page
 * that is added, so they are let go while the pages go in: that was two
 * thirds of the time it took to build the dialog.
 */
static void
follow_pages(
	AdwPreferencesDialog *dialog,
	AdwViewStack         *stack
){
	GtkWidget *child = adw_dialog_get_child(ADW_DIALOG(dialog));
	/* the bar has a switcher of its own, which is the bar's to set, and
	 * comes first: the title's is looked for in the header */
	GtkWidget *header = find_type(child, ADW_TYPE_HEADER_BAR);
	GtkWidget *title = header != NULL ? find_type(header, ADW_TYPE_VIEW_SWITCHER) : NULL;
	GtkWidget *bar = find_type(child, ADW_TYPE_VIEW_SWITCHER_BAR);

	if (title != NULL)
		adw_view_switcher_set_stack(ADW_VIEW_SWITCHER(title), stack);
	if (bar != NULL)
		adw_view_switcher_bar_set_stack(ADW_VIEW_SWITCHER_BAR(bar), stack);
}

/*
 * lattice_gtk_prefs_new:
 *
 * Walks the schema in order (sections precede their children, which are
 * contiguous) and makes a page per top-level section; page_fill() builds a
 * page's groups and rows when it is first shown.  @page names the page to
 * show first (a top-level section key), or NULL.
 */
AdwDialog *
lattice_gtk_prefs_new(
	LatticeGtkBackend *self,
	const gchar       *page
){
	AdwPreferencesDialog *dialog;
	g_autoptr(GPtrArray) sections = g_ptr_array_new();
	GtkWidget *stack;
	Prefs *prefs;
	guint i;
	guint n;

	dialog = ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());
	prefs = g_new0(Prefs, 1);
	prefs->self = self;
	prefs->cancellable = g_cancellable_new();
	prefs->made_at = g_get_monotonic_time();
	prefs->dialog = ADW_DIALOG(dialog);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-prefs", prefs, prefs_free);
	/* wide enough for every page's button at the bottom to show its
	 * whole name, and tall: an AdwDialog cannot be dragged larger, so it
	 * starts large and shrinks itself to a smaller window */
	lattice_gtk_dialog_allow_narrow(ADW_DIALOG(dialog));
	adw_dialog_set_content_width(ADW_DIALOG(dialog), 1040);
	adw_dialog_set_content_height(ADW_DIALOG(dialog), 900);
	stack = find_type(adw_dialog_get_child(ADW_DIALOG(dialog)), ADW_TYPE_VIEW_STACK);
	if (stack != NULL)
		follow_pages(dialog, NULL);
	n = lattice_config_schema_get_n_options();
	for (i = 0; i < n; i++)
	{
		const LatticeConfigOption *opt = lattice_config_schema_get_option(i);
		g_autofree gchar *title = NULL;
		AdwPreferencesPage *section;
		const gchar *icon;
		const gchar *name;

		if (opt->type != LATTICE_CONFIG_TYPE_SECTION || strchr(opt->key, '.') != NULL ||
		    !lattice_config_option_is_for_this_system(opt))
			continue;
		title = lattice_config_option_get_title(opt);
		name = page_title(opt->key, &icon);
		section = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
		adw_preferences_page_set_title(section, name != NULL ? name : title);
		adw_preferences_page_set_icon_name(section, icon);
		adw_preferences_page_set_name(section, opt->key);
		g_object_set_data(G_OBJECT(section), PAGE_FIRST_KEY, GUINT_TO_POINTER(i + 1));
		adw_preferences_dialog_add(dialog, section);
		g_ptr_array_add(sections, section);
	}
	if (stack != NULL)
		follow_pages(dialog, ADW_VIEW_STACK(stack));
	add_section_pickers(dialog, sections);
	add_prefs_search(prefs);
	/* only the page on show is measured, not every one filled so far */
	if (stack != NULL)
	{
		adw_view_stack_set_hhomogeneous(ADW_VIEW_STACK(stack), FALSE);
		adw_view_stack_set_vhomogeneous(ADW_VIEW_STACK(stack), FALSE);
	}
	if (page != NULL)
		adw_preferences_dialog_set_visible_page_name(dialog, page);
	g_signal_connect(dialog, "notify::visible-page", G_CALLBACK(on_visible_page), prefs);
	on_visible_page(G_OBJECT(dialog), NULL, prefs);
	return ADW_DIALOG(dialog);
}

/* Ctrl+, : the preferences dialog over the window. */
void
lattice_gtk_show_preferences(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;
	const gchar *page;

	/* never over the lock page: the settings are the account's, and the
	 * lock's own switch is among them */
	if (lattice_gtk_is_locked(self))
		return;
	page = g_getenv("LATTICE_SCREENSHOT") != NULL ? g_getenv("LATTICE_SCREENSHOT_PREFS_PAGE") : NULL;
	dialog = lattice_gtk_prefs_new(self, page);
	adw_dialog_present(dialog, self->window);
	/* a picture of the search */
	if (g_getenv("LATTICE_SCREENSHOT") != NULL && g_getenv("LATTICE_SCREENSHOT_PREFS_SEARCH") != NULL)
		(void)prefs_search_open(g_object_get_data(G_OBJECT(dialog), "lattice-prefs"),
		                        g_getenv("LATTICE_SCREENSHOT_PREFS_SEARCH"));
}

/* ── make gui-smoke: every option has its row ────────────────────────── */

typedef struct
{
	LatticeGtkBackend *self;
	AdwDialog         *dialog;   /* ref */
	guint              option;   /* where the next page is looked for in the schema */
	guint              waited;
	guint              pages;
	guint              at_first; /* rows there were with one page seen */
} PrefsSmoke;

/* the options that have a row under @widget, in the order they are shown */
static void
smoke_find_options(
	Prefs     *prefs,
	GtkWidget *widget,
	GPtrArray *keys
){
	const LatticeConfigOption *opt = row_option(widget);
	GtkWidget *child;

	if (opt != NULL)
		g_ptr_array_add(keys, (gpointer)opt->key);
	else if (widget == GTK_WIDGET(prefs->theme_row))
		g_ptr_array_add(keys, (gpointer)"ui.theme");
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		smoke_find_options(prefs, child, keys);
}

/* the groups under @widget: what is not an option is in one of its own */
static guint
smoke_count_groups(
	GtkWidget *widget
){
	GtkWidget *child;
	guint n = ADW_IS_PREFERENCES_GROUP(widget) ? 1 : 0;

	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		n += smoke_count_groups(child);
	return n;
}

/* Every page was on show: each option of the schema has one row, in the
 * schema's order. */
static void
smoke_prefs_report(
	PrefsSmoke *smoke,
	Prefs      *prefs
){
	g_autoptr(GPtrArray) found = g_ptr_array_new();
	guint n = lattice_config_schema_get_n_options();
	guint wanted = 0;
	guint good = 0;
	guint i;

	smoke_find_options(prefs, GTK_WIDGET(smoke->dialog), found);
	for (i = 0; i < n; i++)
	{
		const LatticeConfigOption *opt = lattice_config_schema_get_option(i);

		/* without AI its page is one explanation; another system's
		 * options have no row */
		if (opt->type == LATTICE_CONFIG_TYPE_SECTION || !lattice_config_option_is_for_this_system(opt) ||
		    (g_str_has_prefix(opt->key, "ai.") && !lattice_ai_is_supported()))
			continue;
		if (wanted < found->len && strcmp(g_ptr_array_index(found, wanted), opt->key) == 0)
			good++;
		else if (good == wanted)
			g_print("gui-smoke: preferences: %s expected, %s found\n", opt->key,
			        wanted < found->len ? (const gchar *)g_ptr_array_index(found, wanted) : "nothing");
		wanted++;
	}
	g_print("gui-smoke: preferences: %u pages, %u rows for %u options, %u in their place, %s\n", smoke->pages,
	        found->len, wanted, good, smoke->at_first < found->len ? "built when shown" : "BUILT AT ONCE");
	g_print("gui-smoke: preferences: %u page(s) picked in the open dialog had to wait\n", prefs->waits);
}

/* Enter in the search: the option's row has the focus and is in sight. */
static gboolean
smoke_prefs_searched(
	gpointer user_data
){
	PrefsSmoke *smoke = user_data;
	GtkWidget *focus = gtk_root_get_focus(gtk_widget_get_root(GTK_WIDGET(smoke->dialog)));
	GtkWidget *row = focus;
	GtkWidget *viewport;
	graphene_rect_t at;
	gboolean seen = FALSE;

	while (row != NULL && row_option(row) == NULL)
		row = gtk_widget_get_parent(row);
	viewport = row != NULL ? gtk_widget_get_ancestor(row, GTK_TYPE_VIEWPORT) : NULL;
	if (viewport != NULL && gtk_widget_compute_bounds(row, viewport, &at))
		seen = at.origin.y >= 0 && at.origin.y + at.size.height <= gtk_widget_get_height(viewport);
	g_print("gui-smoke: preferences: \"online status\" and Enter: page %s, %s, %s\n",
	        adw_preferences_dialog_get_visible_page_name(ADW_PREFERENCES_DIALOG(smoke->dialog)),
	        row != NULL ? row_option(row)->key : "no row", seen ? "in sight" : "OUT OF SIGHT");
	adw_dialog_force_close(smoke->dialog);
	g_object_unref(smoke->dialog);
	g_application_quit(G_APPLICATION(smoke->self->adw_app));
	g_free(smoke);
	return G_SOURCE_REMOVE;
}

static gboolean
smoke_prefs_tick(
	gpointer data
){
	PrefsSmoke *smoke = data;
	Prefs *prefs = g_object_get_data(G_OBJECT(smoke->dialog), "lattice-prefs");
	AdwPreferencesDialog *dialog = ADW_PREFERENCES_DIALOG(smoke->dialog);
	guint n = lattice_config_schema_get_n_options();

	/* the first long page is picked once the dialog stands still */
	if (g_get_monotonic_time() - prefs->made_at < (OPENING_MS + 50) * (gint64)1000)
		return G_SOURCE_CONTINUE;
	/* the page on show gets its rows a few at a time */
	if (prefs->fills != NULL && prefs->fills->len > 0 && smoke->waited++ < 200)
		return G_SOURCE_CONTINUE;
	smoke->waited = 0;
	if (smoke->pages > 0)
		g_print("gui-smoke: preferences page %s: %u group(s)\n",
		        adw_preferences_dialog_get_visible_page_name(dialog),
		        smoke_count_groups(GTK_WIDGET(adw_preferences_dialog_get_visible_page(dialog))));
	if (smoke->pages == 1)
	{
		g_autoptr(GPtrArray) found = g_ptr_array_new();

		smoke_find_options(prefs, GTK_WIDGET(smoke->dialog), found);
		smoke->at_first = found->len;
	}
	for (; smoke->option < n; smoke->option++)
	{
		const LatticeConfigOption *opt = lattice_config_schema_get_option(smoke->option);

		if (opt->type != LATTICE_CONFIG_TYPE_SECTION || strchr(opt->key, '.') != NULL)
			continue;
		adw_preferences_dialog_set_visible_page_name(dialog, opt->key);
		smoke->option++;
		smoke->pages++;
		return G_SOURCE_CONTINUE;
	}
	smoke_prefs_report(smoke, prefs);
	adw_dialog_force_close(smoke->dialog);
	g_object_unref(smoke->dialog);
	/* new preferences, whose privacy page nobody has seen: found by
	 * another name, and gone to */
	smoke->dialog = g_object_ref_sink(lattice_gtk_prefs_new(smoke->self, "logging"));
	adw_dialog_present(smoke->dialog, smoke->self->window);
	prefs = g_object_get_data(G_OBJECT(smoke->dialog), "lattice-prefs");
	g_signal_emit_by_name(prefs_search_open(prefs, "online status"), "activate");
	g_timeout_add(1200, smoke_prefs_searched, smoke);
	return G_SOURCE_REMOVE;
}

/**
 * lattice_gtk_prefs_smoke:
 * @self: the backend, with the demo's window on show
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_PREFS=1): closes the preferences while
 * a page still gets its rows, then opens them again, shows every page and
 * says whether each option of the schema has its row, and which pages
 * waited for the dialog to open: the first one's further rows, no others.
 */
void
lattice_gtk_prefs_smoke(
	LatticeGtkBackend *self
){
	AdwDialog *gone = lattice_gtk_prefs_new(self, "ui");
	Prefs *prefs = g_object_get_data(G_OBJECT(gone), "lattice-prefs");
	PrefsSmoke *smoke = g_new0(PrefsSmoke, 1);

	adw_dialog_present(gone, self->window);
	g_print("gui-smoke: preferences closed %s\n", prefs->fills != NULL && prefs->fills->len > 0
	        ? "with rows still to come" : "COMPLETE");
	g_print("gui-smoke: preferences: %u page(s) waited for the dialog to open\n", prefs->waits);
	adw_dialog_force_close(gone);

	smoke->self = self;
	/* on a short page: the long one is picked later */
	smoke->dialog = g_object_ref_sink(lattice_gtk_prefs_new(self, "logging"));
	adw_dialog_present(smoke->dialog, self->window);
	g_timeout_add(30, smoke_prefs_tick, smoke);
}
