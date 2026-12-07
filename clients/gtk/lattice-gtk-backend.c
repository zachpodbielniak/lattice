/* lattice-gtk-backend.c - the GTK4/libadwaita frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only.  Every value shown comes from LatticeApp and every
 * action calls into liblattice; this file decides layout and pixels.
 *
 * Theming uses three display-wide CSS providers, each created once and
 * reloaded in place:
 *   structure  - lattice_theme_get_structure_css(): widget layout in named
 *                colours (PRIORITY_APPLICATION)
 *   palette    - the active theme's @define-color lines
 *                (PRIORITY_APPLICATION + 1)
 *   user       - ~/.config/lattice/style.css if present (PRIORITY_USER)
 * plus AdwStyleManager's colour scheme from the theme's variant.
 *
 * LATTICE_SCREENSHOT=/path.png renders the main window to a PNG once it
 * is drawn and quits: for docs and visual regression checks.  With the
 * demo account the first room is open; LATTICE_SCREENSHOT_SIZE=WxH sets
 * the window size.  Only ever under tools/lattice-headless.sh.
 *
 * The window, its shortcuts and the preferences live here; the room list,
 * the conversation, its rows and the composer have files of their own
 * (lattice-gtk-private.h lists them).
 */

#include "lattice-gtk-private.h"

#include <stdio.h>
#include <string.h>

#include "../clients.h"

#define LATTICE_GTK_APP_ID "org.lattice.Client"

G_DEFINE_FINAL_TYPE(LatticeGtkBackend, lattice_gtk_backend, LATTICE_TYPE_BACKEND)

static const gchar * const gtk_aliases[] = { "gtk", NULL };

/* ── theming ─────────────────────────────────────────────────────────── */

/*
 * apply_theme:
 *
 * Pushes the app's active theme into the CSS providers and the style
 * manager.  Called at start-up and whenever LatticeApp:theme notifies.
 */
static void
apply_theme(
	LatticeGtkBackend *self
){
	LatticeTheme *theme;
	AdwStyleManager *style;
	g_autofree gchar *user_path = NULL;
	g_autofree gchar *user_text = NULL;

	theme = lattice_app_get_theme(self->app);
	style = adw_style_manager_get_default();
	switch (lattice_theme_get_variant(theme))
	{
	case LATTICE_THEME_VARIANT_SYSTEM:
		adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_DEFAULT);
		break;
	case LATTICE_THEME_VARIANT_LIGHT:
		adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_FORCE_LIGHT);
		break;
	case LATTICE_THEME_VARIANT_DARK:
		adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_FORCE_DARK);
		break;
	}

	gtk_css_provider_load_from_string(self->palette_css, lattice_theme_get_css(theme));

	user_path = g_build_filename(g_get_user_config_dir(), "lattice", "style.css", NULL);
	if (g_file_get_contents(user_path, &user_text, NULL, NULL))
		gtk_css_provider_load_from_string(self->user_css, user_text);
	else
		gtk_css_provider_load_from_string(self->user_css, "");
}

static void
on_theme_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	apply_theme(LATTICE_GTK_BACKEND(user_data));
}

static void
install_css(
	LatticeGtkBackend *self
){
	GdkDisplay *display;

	display = gdk_display_get_default();
	self->structure_css = gtk_css_provider_new();
	self->palette_css = gtk_css_provider_new();
	self->user_css = gtk_css_provider_new();
	gtk_css_provider_load_from_string(self->structure_css, lattice_theme_get_structure_css());
	gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(self->structure_css),
	                                           GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
	gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(self->palette_css),
	                                           GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
	gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(self->user_css),
	                                           GTK_STYLE_PROVIDER_PRIORITY_USER);
	apply_theme(self);
	g_signal_connect_object(self->app, "notify::theme", G_CALLBACK(on_theme_notify), self, 0);
}

/* ── toasts and errors ───────────────────────────────────────────────── */

/*
 * lattice_gtk_toast:
 *
 * A transient message over the window.  @text is plain text from
 * liblattice (an error, a command's output) and is shown as such: a toast
 * title is markup unless told otherwise.
 */
void
lattice_gtk_toast(
	LatticeGtkBackend *self,
	const gchar       *text
){
	g_autofree gchar *escaped = NULL;

	escaped = g_markup_escape_text(text != NULL ? text : "", -1);
	adw_toast_overlay_add_toast(self->toasts, adw_toast_new(escaped));
}

/* ── preferences ─────────────────────────────────────────────────────── */

/*
 * Each preference row writes through liblattice (validate, store with the
 * user's comments preserved, save atomically); the UI only reports errors.
 */

static void
save_or_toast(
	LatticeGtkBackend *self
){
	g_autoptr(GError) error = NULL;

	if (!lattice_config_save(lattice_app_get_config(self->app), &error))
		lattice_gtk_toast(self, error->message);
}

static void
on_theme_selected(
	AdwComboRow *row,
	GParamSpec  *pspec,
	gpointer     user_data
){
	LatticeGtkBackend *self;
	LatticeTheme *theme;
	g_autoptr(GError) error = NULL;

	(void)pspec;
	self = LATTICE_GTK_BACKEND(user_data);
	theme = adw_combo_row_get_selected_item(row);
	if (theme == NULL)
		return;
	if (!lattice_app_set_theme(self->app, lattice_theme_get_nick(theme), &error))
		lattice_gtk_toast(self, error->message);
}

/*
 * write_bool:
 *
 * Stores and saves a boolean option (after any confirmation).
 */
static void
write_bool(
	LatticeGtkBackend *self,
	const gchar       *key,
	gboolean           value
){
	g_autoptr(GError) error = NULL;

	if (!lattice_config_set_boolean(lattice_app_get_config(self->app), key, value, &error))
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	save_or_toast(self);
}

static void on_bool_pref(AdwSwitchRow *row, GParamSpec *pspec, gpointer user_data);

/*
 * on_confirm_response:
 *
 * The user answered the "loosen a security setting" question.  On
 * "cancel" the switch flips back without writing anything; the handler is
 * blocked while it does so, so the revert does not ask again.
 */
static void
on_confirm_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	AdwSwitchRow *row;
	LatticeGtkBackend *self;
	const gchar *key;

	row = ADW_SWITCH_ROW(user_data);
	self = g_object_get_data(G_OBJECT(dialog), "lattice-backend");
	key = g_object_get_data(G_OBJECT(row), "lattice-key");
	if (g_strcmp0(response, "confirm") == 0)
	{
		write_bool(self, key, adw_switch_row_get_active(row));
		return;
	}
	g_signal_handlers_block_by_func(row, on_bool_pref, self);
	adw_switch_row_set_active(row, !adw_switch_row_get_active(row));
	g_signal_handlers_unblock_by_func(row, on_bool_pref, self);
}

static void
on_bool_pref(
	AdwSwitchRow *row,
	GParamSpec   *pspec,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	const gchar *key;
	gboolean value;
	AdwDialog *dialog;
	const LatticeConfigOption *opt;

	(void)pspec;
	self = LATTICE_GTK_BACKEND(user_data);
	key = g_object_get_data(G_OBJECT(row), "lattice-key");
	value = adw_switch_row_get_active(row);
	if (!lattice_config_needs_confirmation(lattice_app_get_config(self->app), key, value ? "true" : "false"))
	{
		write_bool(self, key, value);
		return;
	}

	/* Loosening a security default: the library says ask first. */
	opt = lattice_config_schema_lookup(key);
	dialog = adw_alert_dialog_new("Lower a privacy protection?", opt->doc);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Keep protected",
	                               "confirm", "Change it", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "confirm",
	                                         ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data(G_OBJECT(dialog), "lattice-backend", self);
	g_signal_connect_object(dialog, "response", G_CALLBACK(on_confirm_response), row, 0);
	adw_dialog_present(dialog, GTK_WIDGET(row));
}

static void
on_int_pref(
	AdwSpinRow *row,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self;
	const gchar *key;
	g_autoptr(GError) error = NULL;

	(void)pspec;
	self = LATTICE_GTK_BACKEND(user_data);
	key = g_object_get_data(G_OBJECT(row), "lattice-key");
	if (!lattice_config_set_int(lattice_app_get_config(self->app), key,
	                            (gint64)adw_spin_row_get_value(row), &error))
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	save_or_toast(self);
}

/*
 * bool_row / int_row:
 *
 * Build a preference row for a schema option: title from the caller,
 * subtitle from the schema's first doc line, bounds from the schema.
 */
static GtkWidget *
bool_row(
	LatticeGtkBackend *self,
	const gchar       *key,
	const gchar       *title
){
	const LatticeConfigOption *opt;
	GtkWidget *row;
	g_auto(GStrv) doc = NULL;

	opt = lattice_config_schema_lookup(key);
	doc = g_strsplit(opt->doc, "\n", 2);
	row = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), doc[0]);
	adw_switch_row_set_active(ADW_SWITCH_ROW(row),
	                          lattice_config_get_boolean(lattice_app_get_config(self->app), key));
	g_object_set_data_full(G_OBJECT(row), "lattice-key", g_strdup(key), g_free);
	g_signal_connect(row, "notify::active", G_CALLBACK(on_bool_pref), self);
	return row;
}

static GtkWidget *
int_row(
	LatticeGtkBackend *self,
	const gchar       *key,
	const gchar       *title
){
	const LatticeConfigOption *opt;
	GtkWidget *row;
	g_auto(GStrv) doc = NULL;

	opt = lattice_config_schema_lookup(key);
	doc = g_strsplit(opt->doc, "\n", 2);
	row = adw_spin_row_new_with_range((gdouble)opt->min, (gdouble)opt->max, 1.0);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), doc[0]);
	adw_spin_row_set_value(ADW_SPIN_ROW(row),
	                       (gdouble)lattice_config_get_int(lattice_app_get_config(self->app), key));
	g_object_set_data_full(G_OBJECT(row), "lattice-key", g_strdup(key), g_free);
	g_signal_connect(row, "notify::value", G_CALLBACK(on_int_pref), self);
	return row;
}

static void
show_preferences(
	LatticeGtkBackend *self
){
	AdwPreferencesDialog *dialog;
	AdwPreferencesPage *page;
	AdwPreferencesGroup *group;
	AdwComboRow *themes_row;
	g_autoptr(GListModel) themes = NULL;
	LatticeTheme *active;
	guint i;
	g_autofree gchar *subtitle = NULL;

	dialog = ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());

	/* Appearance */
	page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
	adw_preferences_page_set_title(page, "Appearance");
	adw_preferences_page_set_icon_name(page, "applications-graphics-symbolic");
	group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
	adw_preferences_group_set_title(group, "Theme");
	{
		const gchar *save = lattice_config_get_save_path(lattice_app_get_config(self->app));
		const gchar *home = g_get_home_dir();
		gsize home_len = strlen(home);

		/* Show paths under $HOME as ~/... : shorter, and screenshots of
		 * this dialog never carry the user's home directory. */
		if (home_len > 1 && g_str_has_prefix(save, home) && save[home_len] == G_DIR_SEPARATOR)
			subtitle = g_strdup_printf("Saved to ~%s", save + home_len);
		else
			subtitle = g_strdup_printf("Saved to %s", save);
	}
	adw_preferences_group_set_description(group, subtitle);

	/* The library's theme model binds straight to the row, labelled by
	 * LatticeTheme:label. */
	themes = lattice_app_list_themes(self->app);
	active = lattice_app_get_theme(self->app);
	themes_row = ADW_COMBO_ROW(adw_combo_row_new());
	adw_combo_row_set_expression(themes_row,
	                             gtk_property_expression_new(LATTICE_TYPE_THEME, NULL, "label"));
	adw_combo_row_set_model(themes_row, themes);
	for (i = 0; i < g_list_model_get_n_items(themes); i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(themes, i);

		if (g_strcmp0(lattice_theme_get_nick(t), lattice_theme_get_nick(active)) == 0)
			adw_combo_row_set_selected(themes_row, i);
	}
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(themes_row), "Colour theme");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(themes_row), "Also colours the terminal frontend");
	g_signal_connect(themes_row, "notify::selected", G_CALLBACK(on_theme_selected), self);
	adw_preferences_group_add(group, GTK_WIDGET(themes_row));
	adw_preferences_page_add(page, group);

	group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
	adw_preferences_group_set_title(group, "Timeline");
	adw_preferences_group_add(group, int_row(self, "ui.chat_width", "Message column width"));
	adw_preferences_group_add(group, bool_row(self, "ui.compact", "Compact layout"));
	adw_preferences_group_add(group, bool_row(self, "ui.show_avatars", "Show avatars"));
	adw_preferences_group_add(group, bool_row(self, "ui.show_read_receipts", "Show read receipts"));
	adw_preferences_page_add(page, group);
	adw_preferences_dialog_add(dialog, page);

	/* Privacy & security */
	page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
	adw_preferences_page_set_title(page, "Privacy");
	adw_preferences_page_set_icon_name(page, "security-high-symbolic");
	group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
	adw_preferences_group_set_title(group, "What others see");
	adw_preferences_group_add(group, bool_row(self, "security.send_read_receipts", "Send read receipts"));
	adw_preferences_group_add(group, bool_row(self, "security.send_typing", "Send typing notifications"));
	adw_preferences_page_add(page, group);
	group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
	adw_preferences_group_set_title(group, "Notifications");
	adw_preferences_group_add(group, bool_row(self, "notifications.enabled", "Notifications"));
	adw_preferences_group_add(group, bool_row(self, "notifications.show_content", "Show message text"));
	adw_preferences_page_add(page, group);
	adw_preferences_dialog_add(dialog, page);

	adw_dialog_present(ADW_DIALOG(dialog), self->window);
}

/* ── window ──────────────────────────────────────────────────────────── */

static void
on_action_preferences(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	(void)action;
	(void)param;
	show_preferences(LATTICE_GTK_BACKEND(user_data));
}

static void
on_action_about(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	LatticeGtkBackend *self;
	AdwDialog *about;

	(void)action;
	(void)param;
	self = LATTICE_GTK_BACKEND(user_data);
	about = adw_about_dialog_new();
	adw_about_dialog_set_application_name(ADW_ABOUT_DIALOG(about), "lattice");
	adw_about_dialog_set_version(ADW_ABOUT_DIALOG(about), lattice_get_version());
	adw_about_dialog_set_developer_name(ADW_ABOUT_DIALOG(about), "Zach Podbielniak");
	adw_about_dialog_set_license_type(ADW_ABOUT_DIALOG(about), GTK_LICENSE_AGPL_3_0);
	adw_about_dialog_set_comments(ADW_ABOUT_DIALOG(about), "A Matrix client, library first.");
	adw_dialog_present(about, self->window);
}

/*
 * screenshot_tick:
 *
 * Renders the window into a texture with the window's own renderer and
 * writes it as PNG, then quits.  Runs on an idle after the first frame so
 * the layout has been allocated.
 */
static gboolean
screenshot_tick(
	gpointer user_data
){
	LatticeGtkBackend *self;
	const gchar *path;
	GdkPaintable *paintable;
	GtkSnapshot *snapshot;
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	GskRenderer *renderer;
	gint w;
	gint h;

	self = LATTICE_GTK_BACKEND(user_data);
	path = g_getenv("LATTICE_SCREENSHOT");
	w = gtk_widget_get_width(self->window);
	h = gtk_widget_get_height(self->window);
	paintable = gtk_widget_paintable_new(self->window);
	snapshot = gtk_snapshot_new();
	gdk_paintable_snapshot(paintable, snapshot, w, h);
	node = gtk_snapshot_free_to_node(snapshot);
	renderer = gtk_native_get_renderer(GTK_NATIVE(self->window));
	if (node != NULL && renderer != NULL)
	{
		texture = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, w, h));
		if (!gdk_texture_save_to_png(texture, path))
			g_printerr("lattice: could not write %s\n", path);
	}
	g_object_unref(paintable);
	g_application_quit(G_APPLICATION(self->adw_app));
	return G_SOURCE_REMOVE;
}

/* ── shortcuts ───────────────────────────────────────────────────────── */

/*
 * on_window_key:
 *
 * Window-wide keys, before any widget sees them: Ctrl+K room search,
 * Alt+Up/Down previous and next room, Escape leaves reply or edit mode
 * wherever focus is.
 */
static gboolean
on_window_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	LatticeGtkBackend *self;
	GdkModifierType mods;

	(void)controller;
	(void)keycode;
	self = LATTICE_GTK_BACKEND(user_data);
	mods = state & gtk_accelerator_get_default_mod_mask();
	if (mods == GDK_CONTROL_MASK && (keyval == GDK_KEY_k || keyval == GDK_KEY_K))
	{
		lattice_gtk_sidebar_focus_search(self);
		return TRUE;
	}
	if (mods == GDK_ALT_MASK && (keyval == GDK_KEY_Up || keyval == GDK_KEY_Down))
	{
		lattice_gtk_sidebar_move(self, keyval == GDK_KEY_Up ? -1 : 1);
		return TRUE;
	}
	if (mods == GDK_ALT_MASK && keyval == GDK_KEY_End)
	{
		lattice_gtk_chat_scroll_to_bottom(self->chat);
		return TRUE;
	}
	return FALSE;
}

static void
on_action_shortcuts(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	LatticeGtkBackend *self;
	AdwDialog *dialog;
	GtkWidget *label;
	static const gchar text[] =
		"Ctrl+K\tsearch rooms\n"
		"Alt+Up / Alt+Down\tprevious / next room\n"
		"Enter\tsend (composer.send_on_enter)\n"
		"Shift+Enter\tnew line\n"
		"Up (empty composer)\tedit your last message\n"
		"Escape\tclose completion, cancel reply or edit\n"
		"Tab / Up / Down\tcompletion: / commands, @ people, : emoji, # rooms\n"
		"Alt+End\tjump to the latest message\n"
		"Right-click a message\treply, react, edit, copy, view source, delete\n"
		"Ctrl+,\tpreferences\n"
		"Ctrl+Q\tquit";

	(void)action;
	(void)param;
	self = LATTICE_GTK_BACKEND(user_data);
	label = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_selectable(GTK_LABEL(label), FALSE);
	dialog = adw_alert_dialog_new("Keyboard shortcuts", NULL);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), label);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", "Close");
	adw_dialog_present(dialog, self->window);
}

/* Appearance options the transcript draws with: rebuild its rows. */
static void
on_appearance_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkBackend *self;

	(void)config;
	(void)key;
	self = LATTICE_GTK_BACKEND(user_data);
	if (self->chat != NULL)
		lattice_gtk_chat_reload(self->chat);
}

static void
on_demo_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	lattice_gtk_sidebar_bind(LATTICE_GTK_BACKEND(user_data));
}

/* The split view's collapsed state shows the "rooms" button in the header. */
static void
on_collapsed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self;

	(void)pspec;
	self = LATTICE_GTK_BACKEND(user_data);
	gtk_widget_set_visible(self->chat->sidebar_button,
	                       adw_overlay_split_view_get_collapsed(ADW_OVERLAY_SPLIT_VIEW(object)));
}

/* Saves the open room's draft before the window goes. */
static gboolean
on_close_request(
	GtkWindow *window,
	gpointer   user_data
){
	LatticeGtkBackend *self;

	(void)window;
	self = LATTICE_GTK_BACKEND(user_data);
	if (self->chat != NULL)
		lattice_gtk_composer_unbind(self->chat);
	return FALSE;
}

/* "WxH" from LATTICE_SCREENSHOT_SIZE, for screenshots only. */
static void
screenshot_size(
	gint *w,
	gint *h
){
	const gchar *size;
	gint parsed_w;
	gint parsed_h;

	size = g_getenv("LATTICE_SCREENSHOT_SIZE");
	if (size != NULL && sscanf(size, "%dx%d", &parsed_w, &parsed_h) == 2 &&
	    parsed_w >= 320 && parsed_w <= 4096 && parsed_h >= 240 && parsed_h <= 4096)
	{
		*w = parsed_w;
		*h = parsed_h;
	}
}

static void
on_activate(
	GApplication *application,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	GtkWidget *sidebar;
	AdwBreakpoint *breakpoint;
	GtkEventController *keys;
	LatticeConfig *config;
	gint width;
	gint height;
	static const GActionEntry actions[] = {
		{ "preferences", on_action_preferences, NULL, NULL, NULL, { 0 } },
		{ "about", on_action_about, NULL, NULL, NULL, { 0 } },
		{ "shortcuts", on_action_shortcuts, NULL, NULL, NULL, { 0 } },
	};
	static const gchar *prefs_accels[] = { "<Control>comma", NULL };
	static const gchar *quit_accels[] = { "<Control>q", NULL };

	(void)application;
	self = LATTICE_GTK_BACKEND(user_data);
	if (self->window != NULL)
	{
		gtk_window_present(GTK_WINDOW(self->window));
		return;
	}
	install_css(self);
	g_action_map_add_action_entries(G_ACTION_MAP(self->adw_app), actions, G_N_ELEMENTS(actions), self);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.preferences", prefs_accels);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "window.close", quit_accels);

	self->window = adw_application_window_new(GTK_APPLICATION(self->adw_app));
	gtk_window_set_title(GTK_WINDOW(self->window), "lattice");
	width = 1100;
	height = 720;
	screenshot_size(&width, &height);
	gtk_window_set_default_size(GTK_WINDOW(self->window), width, height);
	gtk_widget_set_size_request(self->window, 360, 360);
	g_signal_connect(self->window, "close-request", G_CALLBACK(on_close_request), self);

	self->split = ADW_OVERLAY_SPLIT_VIEW(adw_overlay_split_view_new());
	self->chat = lattice_gtk_chat_new(self);
	sidebar = lattice_gtk_sidebar_new(self);
	adw_overlay_split_view_set_sidebar(self->split, sidebar);
	adw_overlay_split_view_set_content(self->split, self->chat->root);
	adw_overlay_split_view_set_min_sidebar_width(self->split, 280);
	adw_overlay_split_view_set_max_sidebar_width(self->split, 340);
	g_signal_connect(self->split, "notify::collapsed", G_CALLBACK(on_collapsed), self);

	self->toasts = ADW_TOAST_OVERLAY(adw_toast_overlay_new());
	adw_toast_overlay_set_child(self->toasts, GTK_WIDGET(self->split));
	adw_application_window_set_content(ADW_APPLICATION_WINDOW(self->window), GTK_WIDGET(self->toasts));

	/* narrow windows: the room list slides over the conversation */
	breakpoint = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 720sp"));
	{
		GValue yes = G_VALUE_INIT;

		g_value_init(&yes, G_TYPE_BOOLEAN);
		g_value_set_boolean(&yes, TRUE);
		adw_breakpoint_add_setter(breakpoint, G_OBJECT(self->split), "collapsed", &yes);
		g_value_unset(&yes);
	}
	adw_application_window_add_breakpoint(ADW_APPLICATION_WINDOW(self->window), breakpoint);

	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_window_key), self);
	gtk_widget_add_controller(self->window, keys);

	config = lattice_app_get_config(self->app);
	g_signal_connect_object(config, "changed::ui.compact", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.chat_width", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.show_avatars", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.show_read_receipts", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.time_format", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(self->app, "notify::demo", G_CALLBACK(on_demo_changed), self, 0);

	lattice_gtk_sidebar_bind(self);
	/* with an account, open the first room (the demo's showcase) */
	if (lattice_app_get_demo(self->app))
		lattice_gtk_sidebar_select_first(self);
	gtk_window_present(GTK_WINDOW(self->window));
	if (lattice_app_get_demo(self->app))
		lattice_gtk_composer_focus(self->chat);

	if (g_getenv("LATTICE_SCREENSHOT") != NULL)
	{
		if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_PREFS"), "1") == 0)
			show_preferences(self);
		g_timeout_add(1500, screenshot_tick, self);
	}
}

/* ── LatticeBackend ──────────────────────────────────────────────────── */

static const gchar *
gtk_backend_get_name(
	LatticeBackend *backend
){
	(void)backend;
	return "gtk4";
}

static const gchar * const *
gtk_backend_get_aliases(
	LatticeBackend *backend
){
	(void)backend;
	return gtk_aliases;
}

static const gchar *
gtk_backend_get_description(
	LatticeBackend *backend
){
	(void)backend;
	return "GTK4/libadwaita desktop frontend";
}

/*
 * A GTK frontend needs a Wayland or X11 display.  Checking the
 * environment rather than calling gtk_init_check() keeps selection cheap
 * and side-effect free.
 */
static gboolean
gtk_backend_is_available(
	LatticeBackend  *backend,
	GError         **error
){
	const gchar *wayland;
	const gchar *x11;

	(void)backend;
	wayland = g_getenv("WAYLAND_DISPLAY");
	x11 = g_getenv("DISPLAY");
	if ((wayland != NULL && *wayland != '\0') || (x11 != NULL && *x11 != '\0'))
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "no graphical display");
	return FALSE;
}

static gint
gtk_backend_run(
	LatticeBackend  *backend,
	LatticeApp      *app,
	gint             argc,
	gchar          **argv
){
	LatticeGtkBackend *self;
	gint status;

	self = LATTICE_GTK_BACKEND(backend);
	self->app = app;
	self->adw_app = adw_application_new(LATTICE_GTK_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(self->adw_app, "activate", G_CALLBACK(on_activate), self);
	/* plugins load once the frontend is up; their commands reach the composer */
	lattice_plugin_manager_load_all(lattice_app_get_plugins(app));
	status = g_application_run(G_APPLICATION(self->adw_app), argc, argv);
	g_clear_pointer(&self->chat, lattice_gtk_chat_free);
	if (self->rooms != NULL && self->rooms_changed_id != 0)
		g_signal_handler_disconnect(self->rooms, self->rooms_changed_id);
	self->rooms_changed_id = 0;
	g_clear_object(&self->rooms);
	g_clear_object(&self->room_selection);
	g_clear_object(&self->adw_app);
	self->window = NULL;
	self->app = NULL;
	return status;
}

static void
lattice_gtk_backend_finalize(
	GObject *object
){
	LatticeGtkBackend *self;

	self = LATTICE_GTK_BACKEND(object);
	g_clear_object(&self->structure_css);
	g_clear_object(&self->palette_css);
	g_clear_object(&self->user_css);
	G_OBJECT_CLASS(lattice_gtk_backend_parent_class)->finalize(object);
}

static void
lattice_gtk_backend_class_init(
	LatticeGtkBackendClass *klass
){
	LatticeBackendClass *backend_class;

	G_OBJECT_CLASS(klass)->finalize = lattice_gtk_backend_finalize;
	backend_class = LATTICE_BACKEND_CLASS(klass);
	backend_class->get_name = gtk_backend_get_name;
	backend_class->get_aliases = gtk_backend_get_aliases;
	backend_class->get_description = gtk_backend_get_description;
	backend_class->is_available = gtk_backend_is_available;
	backend_class->run = gtk_backend_run;
}

static void
lattice_gtk_backend_init(
	LatticeGtkBackend *self
){
	(void)self;
}

/**
 * lattice_gtk_backend_new:
 *
 * Returns: (transfer full): the GTK frontend
 */
LatticeBackend *
lattice_gtk_backend_new(void)
{
	return g_object_new(LATTICE_TYPE_GTK_BACKEND, NULL);
}
