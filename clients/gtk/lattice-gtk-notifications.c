/* lattice-gtk-notifications.c - notification rules: the preferences groups and a room's level
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Draws liblattice's LatticeNotificationSettings (the account's push
 * rules on its homeserver, or the demo's in-memory copy):
 *
 *   the Notifications page of the preferences dialog gains a "Rules"
 *   group (one AdwSwitchRow per LatticeNotificationToggle, titled and
 *   described by the library) and a "Keywords" group (a row per keyword
 *   with a remove button, and an entry row that adds one);
 *
 *   a room's settings gain a "Notifications" group with the room's level
 *   (default, all messages, mentions and keywords, mute) as a combo row.
 *
 * Every row redraws from the library on LatticeNotificationSettings::
 * changed, so it shows what the server holds; a refused edit is a toast
 * and the row goes back.  Nothing here decides anything: labels, keyword
 * validation and the rules behind each switch are the library's.
 */

#include "lattice-gtk-private.h"

/* ── the preferences groups ──────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend           *self;
	LatticeNotificationSettings *settings;   /* ref */
	GtkWidget                   *switches[LATTICE_NOTIFICATION_N_TOGGLES];
	GtkWidget                   *keywords;   /* AdwPreferencesGroup */
	GtkWidget                   *add_row;    /* AdwEntryRow */
	GPtrArray                   *keyword_rows;
	gboolean                     quiet;      /* redrawing: no edits */
} Rules;

static void
rules_free(
	gpointer data
){
	Rules *r;

	r = data;
	g_signal_handlers_disconnect_by_data(r->settings, r);
	g_object_unref(r->settings);
	g_ptr_array_unref(r->keyword_rows);
	g_free(r);
}

static void rules_redraw(Rules *r);

/* An edit finished: a refusal is a toast, and the rows show the truth. */
static void
on_rules_edit_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;

	self = user_data;
	if (!lattice_notification_settings_finish(LATTICE_NOTIFICATION_SETTINGS(source), result, &error))
	{
		lattice_gtk_toast(self, error->message);
		/* every row re-reads the server's state (the toggle goes back) */
		g_signal_emit_by_name(source, "changed");
	}
}

static void
on_switch_toggled(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Rules *r;
	guint toggle;

	(void)pspec;
	r = user_data;
	if (r->quiet)
		return;
	toggle = GPOINTER_TO_UINT(g_object_get_data(object, "lattice-toggle"));
	lattice_notification_settings_set_enabled_async(r->settings, (LatticeNotificationToggle)toggle,
	                                                adw_switch_row_get_active(ADW_SWITCH_ROW(object)), NULL,
	                                                on_rules_edit_done, r->self);
}

static void
on_keyword_remove(
	GtkButton *button,
	gpointer   user_data
){
	Rules *r;

	r = user_data;
	lattice_notification_settings_remove_keyword_async(r->settings,
	                                                   g_object_get_data(G_OBJECT(button), "lattice-keyword"), NULL,
	                                                   on_rules_edit_done, r->self);
}

static void
on_keyword_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	Rules *r;
	g_autoptr(GError) error = NULL;
	const gchar *text;

	r = user_data;
	text = gtk_editable_get_text(GTK_EDITABLE(row));
	/* the library's check first: a refusal never reaches the server */
	if (!lattice_notification_settings_check_keyword(text, NULL, &error))
	{
		lattice_gtk_toast(r->self, error->message);
		return;
	}
	lattice_notification_settings_add_keyword_async(r->settings, text, NULL, on_rules_edit_done, r->self);
	gtk_editable_set_text(GTK_EDITABLE(row), "");
}

/* Rebuilds the switches' states and the keyword rows from the library. */
static void
rules_redraw(
	Rules *r
){
	g_auto(GStrv) keywords = NULL;
	guint i;

	r->quiet = TRUE;
	for (i = 0; i < LATTICE_NOTIFICATION_N_TOGGLES; i++)
		adw_switch_row_set_active(ADW_SWITCH_ROW(r->switches[i]),
		                          lattice_notification_settings_get_enabled(r->settings,
		                                                                    (LatticeNotificationToggle)i));
	for (i = 0; i < r->keyword_rows->len; i++)
		adw_preferences_group_remove(ADW_PREFERENCES_GROUP(r->keywords), r->keyword_rows->pdata[i]);
	g_ptr_array_set_size(r->keyword_rows, 0);
	keywords = lattice_notification_settings_get_keywords(r->settings);
	for (i = 0; keywords != NULL && keywords[i] != NULL; i++)
	{
		GtkWidget *row;
		GtkWidget *button;

		row = adw_action_row_new();
		/* keywords are the user's own text, but never markup */
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), keywords[i]);
		button = gtk_button_new_from_icon_name("user-trash-symbolic");
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_set_tooltip_text(button, "Remove this keyword");
		g_object_set_data_full(G_OBJECT(button), "lattice-keyword", g_strdup(keywords[i]), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_keyword_remove), r);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(r->keywords), row);
		g_ptr_array_add(r->keyword_rows, row);
	}
	r->quiet = FALSE;
}

static void
on_settings_changed(
	LatticeNotificationSettings *settings,
	gpointer                     user_data
){
	(void)settings;
	rules_redraw(user_data);
}

/*
 * Screenshots only (LATTICE_SCREENSHOT_NOTIFICATIONS=1, under
 * tools/lattice-headless.sh): scroll the page down to the rules.
 */
static gboolean
screenshot_scroll(
	gpointer user_data
){
	GtkWidget *group;
	GtkWidget *scroller;

	group = user_data;
	scroller = gtk_widget_get_ancestor(group, GTK_TYPE_SCROLLED_WINDOW);
	if (scroller != NULL)
	{
		GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller));

		gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
	}
	g_object_unref(group);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_notifications_add_groups:
 *
 * Adds the "Rules" and "Keywords" groups to the preferences dialog's
 * Notifications page; nothing while signed out.
 */
void
lattice_gtk_notifications_add_groups(
	LatticeGtkBackend  *self,
	AdwPreferencesPage *page
){
	LatticeNotificationSettings *settings;
	GtkWidget *group;
	Rules *r;
	guint i;

	settings = lattice_app_get_notification_settings(self->app);
	if (settings == NULL)
		return;
	r = g_new0(Rules, 1);
	r->self = self;
	r->settings = g_object_ref(settings);
	r->keyword_rows = g_ptr_array_new();

	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Rules");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      lattice_app_get_demo(self->app)
	                                      ? "The demo account keeps these in memory."
	                                      : "Kept as push rules on your homeserver: every session of this account follows them.");
	for (i = 0; i < LATTICE_NOTIFICATION_N_TOGGLES; i++)
	{
		GtkWidget *row;

		row = adw_switch_row_new();
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
		                              lattice_notification_toggle_get_label((LatticeNotificationToggle)i));
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
		                            lattice_notification_toggle_get_description((LatticeNotificationToggle)i));
		g_object_set_data(G_OBJECT(row), "lattice-toggle", GUINT_TO_POINTER(i));
		g_signal_connect(row, "notify::active", G_CALLBACK(on_switch_toggled), r);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
		r->switches[i] = row;
	}
	/* the group owns the state; the settings forget it with the group */
	g_object_set_data_full(G_OBJECT(group), "lattice-rules", r, rules_free);
	adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(group));

	r->keywords = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(r->keywords), "Keywords");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(r->keywords),
	                                      "Messages containing one of these words notify and are highlighted.");
	r->add_row = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(r->add_row), "Add a keyword");
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(r->add_row), TRUE);
	g_signal_connect(r->add_row, "apply", G_CALLBACK(on_keyword_apply), r);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(r->keywords), r->add_row);
	adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(r->keywords));

	g_signal_connect(settings, "changed", G_CALLBACK(on_settings_changed), r);
	rules_redraw(r);
	if (g_getenv("LATTICE_SCREENSHOT") != NULL &&
	    g_strcmp0(g_getenv("LATTICE_SCREENSHOT_NOTIFICATIONS"), "1") == 0)
		g_timeout_add(800, screenshot_scroll, g_object_ref(group));
}

/* ── a room's level ──────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend           *self;
	LatticeNotificationSettings *settings;   /* ref */
	gchar                       *room_id;
	GtkWidget                   *row;        /* AdwComboRow */
	gboolean                     quiet;
} Level;

static void
level_free(
	gpointer data
){
	Level *l;

	l = data;
	g_signal_handlers_disconnect_by_data(l->settings, l);
	g_object_unref(l->settings);
	g_free(l->room_id);
	g_free(l);
}

static void
level_redraw(
	Level *l
){
	l->quiet = TRUE;
	adw_combo_row_set_selected(ADW_COMBO_ROW(l->row),
	                           (guint)lattice_notification_settings_get_room_level(l->settings, l->room_id));
	l->quiet = FALSE;
}

static void
on_level_changed(
	LatticeNotificationSettings *settings,
	gpointer                     user_data
){
	(void)settings;
	level_redraw(user_data);
}

static void
on_level_selected(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Level *l;

	(void)object;
	(void)pspec;
	l = user_data;
	if (l->quiet)
		return;
	lattice_notification_settings_set_room_level_async(
		l->settings, l->room_id, (LatticeRoomNotificationLevel)adw_combo_row_get_selected(ADW_COMBO_ROW(l->row)),
		NULL, on_rules_edit_done, l->self);
}

/*
 * lattice_gtk_notifications_room_group_new:
 *
 * A "Notifications" group with @room_id's level, or NULL while signed
 * out.
 */
GtkWidget *
lattice_gtk_notifications_room_group_new(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	LatticeNotificationSettings *settings;
	g_autoptr(GtkStringList) labels = NULL;
	GtkWidget *group;
	Level *l;
	guint i;

	settings = lattice_app_get_notification_settings(self->app);
	if (settings == NULL || room_id == NULL)
		return NULL;
	labels = gtk_string_list_new(NULL);
	for (i = 0; i <= LATTICE_ROOM_NOTIFICATION_MUTE; i++)
		gtk_string_list_append(labels, lattice_room_notification_level_get_label((LatticeRoomNotificationLevel)i));
	l = g_new0(Level, 1);
	l->self = self;
	l->settings = g_object_ref(settings);
	l->room_id = g_strdup(room_id);
	l->row = adw_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(l->row), "Notify me about");
	adw_combo_row_set_model(ADW_COMBO_ROW(l->row), G_LIST_MODEL(labels));
	level_redraw(l);
	g_signal_connect(l->row, "notify::selected", G_CALLBACK(on_level_selected), l);

	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Notifications");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "Mentions and keywords still notify unless the room is muted.");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), l->row);
	g_object_set_data_full(G_OBJECT(group), "lattice-level", l, level_free);
	g_signal_connect(settings, "changed", G_CALLBACK(on_level_changed), l);
	return group;
}
