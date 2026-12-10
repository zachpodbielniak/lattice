/* lattice-gtk-lock.c - the app lock in the GTK frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only: LatticeAppLock (liblattice) keeps the idle clock,
 * decides when to lock and checks the PIN or passphrase.  This file
 * reports input to it (a capture-phase legacy controller on the window:
 * keys, clicks, scrolls, touches), swaps the whole window content for a
 * lock page while it is locked (every open dialog is closed first, so
 * nothing of a room stays on screen), and offers "App lock…" (set the
 * PIN or passphrase, lock now).  Entries holding a secret are cleared
 * as soon as the library has it.
 */

#include "lattice-gtk-private.h"

static void
lock_status(
	LatticeGtkBackend *self,
	const gchar       *text
){
	gtk_label_set_text(GTK_LABEL(self->lock_error), text != NULL ? text : "");
	gtk_widget_set_visible(self->lock_error, text != NULL);
}

/* Closes every dialog over the window: nothing of a room may stay visible. */
static void
close_dialogs(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;
	guint guard;

	for (guard = 0; guard < 16; guard++)
	{
		dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
		if (dialog == NULL)
			break;
		adw_dialog_force_close(dialog);
	}
}

/*
 * lattice_gtk_is_locked:
 *
 * Whether the app lock is closed.  Everything that could act or show
 * something past the lock page asks this first: the lock page covers the
 * window's content, it does not unregister a shortcut.
 */
gboolean
lattice_gtk_is_locked(
	LatticeGtkBackend *self
){
	LatticeAppLock *lock;

	lock = (self != NULL && self->app != NULL) ? lattice_app_get_app_lock(self->app) : NULL;
	return lock != NULL && lattice_app_lock_get_locked(lock);
}

/*
 * set_actions_enabled:
 *
 * The application's actions (Preferences and its Ctrl+, , Security,
 * Shortcuts, About) off while locked and on again after: Preferences over
 * the lock page showed the account's settings and let the lock itself be
 * switched off.
 */
static void
set_actions_enabled(
	LatticeGtkBackend *self,
	gboolean           enabled
){
	g_auto(GStrv) names = NULL;
	guint i;

	if (self->adw_app == NULL)
		return;
	names = g_action_group_list_actions(G_ACTION_GROUP(self->adw_app));
	for (i = 0; names != NULL && names[i] != NULL; i++)
	{
		GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self->adw_app), names[i]);

		if (action != NULL && G_IS_SIMPLE_ACTION(action))
			g_simple_action_set_enabled(G_SIMPLE_ACTION(action), enabled);
	}
}

/*
 * show_locked:
 *
 * The lock page, or the app again.  The page says what unlocks it (the
 * start-up passphrase or the app-lock PIN).
 */
static void
show_locked(
	LatticeGtkBackend *self,
	gboolean           locked
){
	LatticeAppLock *lock;

	if (self->lock_stack == NULL)
		return;
	set_actions_enabled(self, !locked);
	if (locked)
	{
		lock = lattice_app_get_app_lock(self->app);
		close_dialogs(self);
		adw_status_page_set_description(ADW_STATUS_PAGE(self->lock_page),
		                                lattice_app_lock_get_method(lock) == LATTICE_APP_LOCK_METHOD_PASSPHRASE
		                                ? "Enter your passphrase to continue."
		                                : "Enter your app-lock PIN or passphrase to continue.");
		gtk_editable_set_text(GTK_EDITABLE(self->lock_entry), "");
		lock_status(self, NULL);
		gtk_stack_set_visible_child_name(GTK_STACK(self->lock_stack), "locked");
		gtk_widget_grab_focus(self->lock_entry);
	}
	else
	{
		gtk_editable_set_text(GTK_EDITABLE(self->lock_entry), "");
		gtk_stack_set_visible_child_name(GTK_STACK(self->lock_stack), "app");
		if (self->chat != NULL)
			lattice_gtk_composer_focus(self->chat);
	}
}

static void
on_locked_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;

	show_locked(self, lattice_app_lock_get_locked(LATTICE_APP_LOCK(object)));
}

static void
on_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	if (self->lock_unlock == NULL)
		return;
	gtk_widget_set_sensitive(self->lock_unlock, TRUE);
	gtk_widget_set_sensitive(self->lock_entry, TRUE);
	if (!lattice_app_lock_unlock_finish(LATTICE_APP_LOCK(source), result, &error))
	{
		lock_status(self, error->message);
		gtk_widget_grab_focus(self->lock_entry);
	}
}

static void
on_unlock_clicked(
	GtkWidget *widget,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *secret = NULL;

	secret = g_strdup(gtk_editable_get_text(GTK_EDITABLE(self->lock_entry)));
	/* the entry forgets it at once; the library checks a copy in a thread */
	gtk_editable_set_text(GTK_EDITABLE(self->lock_entry), "");
	if (*secret == '\0')
	{
		lattice_secret_free(g_steal_pointer(&secret));
		return;
	}
	lock_status(self, "Checking\xe2\x80\xa6");
	gtk_widget_set_sensitive(self->lock_unlock, FALSE);
	gtk_widget_set_sensitive(self->lock_entry, FALSE);
	lattice_app_lock_unlock_async(lattice_app_get_app_lock(self->app), secret, NULL, on_unlocked, self);
	lattice_secret_free(g_steal_pointer(&secret));
}

/* Any input: the idle clock starts again (never consumes the event). */
static gboolean
on_any_event(
	GtkEventControllerLegacy *controller,
	GdkEvent                 *event,
	gpointer                  user_data
){
	LatticeGtkBackend *self = user_data;

	switch (gdk_event_get_event_type(event))
	{
	case GDK_KEY_PRESS:
	case GDK_BUTTON_PRESS:
	case GDK_SCROLL:
	case GDK_TOUCH_BEGIN:
		lattice_app_lock_report_activity(lattice_app_get_app_lock(self->app));
		break;
	default:
		break;
	}
	return FALSE;
}

static void
on_refreshed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeAppLock *lock = LATTICE_APP_LOCK(source);

	(void)lattice_app_lock_refresh_finish(lock, result, NULL);
	if (self->window != NULL && lattice_app_lock_get_enabled(lock) &&
	    lattice_app_lock_get_method(lock) == LATTICE_APP_LOCK_METHOD_NONE)
		lattice_gtk_lock_settings_show(self);
}

/* security.app_lock turned on with nothing to unlock with: ask for a PIN. */
static void
on_app_lock_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeAppLock *lock = lattice_app_get_app_lock(self->app);

	if (!lattice_app_lock_get_enabled(lock) || lattice_app_get_demo(self->app))
		return;
	if (lattice_app_lock_get_method(lock) == LATTICE_APP_LOCK_METHOD_PASSPHRASE)
		return;
	lattice_app_lock_refresh_async(lock, NULL, on_refreshed, self);
}

/*
 * lattice_gtk_lock_wrap:
 *
 * The window content: @app, and the lock page beside it in a stack.
 * Reports input to the app lock and follows its #LatticeAppLock:locked.
 */
GtkWidget *
lattice_gtk_lock_wrap(
	LatticeGtkBackend *self,
	GtkWidget         *app
){
	GtkWidget *box;
	GtkWidget *list;
	GtkWidget *clamp;
	GtkEventController *legacy;
	LatticeAppLock *lock;

	self->lock_stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(self->lock_stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
	gtk_stack_add_named(GTK_STACK(self->lock_stack), app, "app");

	/* the lock page: a status page with a password row and Unlock */
	self->lock_page = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(self->lock_page), "system-lock-screen-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(self->lock_page), "lattice is locked");
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	self->lock_entry = adw_password_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(self->lock_entry), "PIN or passphrase");
	g_signal_connect(self->lock_entry, "entry-activated", G_CALLBACK(on_unlock_clicked), self);
	gtk_list_box_append(GTK_LIST_BOX(list), self->lock_entry);
	gtk_box_append(GTK_BOX(box), list);
	self->lock_error = gtk_label_new(NULL);
	gtk_widget_add_css_class(self->lock_error, "dim-label");
	gtk_widget_set_visible(self->lock_error, FALSE);
	gtk_box_append(GTK_BOX(box), self->lock_error);
	self->lock_unlock = gtk_button_new_with_label("Unlock");
	gtk_widget_add_css_class(self->lock_unlock, "suggested-action");
	gtk_widget_add_css_class(self->lock_unlock, "pill");
	gtk_widget_set_halign(self->lock_unlock, GTK_ALIGN_CENTER);
	g_signal_connect(self->lock_unlock, "clicked", G_CALLBACK(on_unlock_clicked), self);
	gtk_box_append(GTK_BOX(box), self->lock_unlock);
	clamp = adw_clamp_new();
	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 360);
	adw_clamp_set_child(ADW_CLAMP(clamp), box);
	adw_status_page_set_child(ADW_STATUS_PAGE(self->lock_page), clamp);
	gtk_stack_add_named(GTK_STACK(self->lock_stack), self->lock_page, "locked");
	gtk_stack_set_visible_child_name(GTK_STACK(self->lock_stack), "app");

	/* every input restarts the idle clock */
	legacy = gtk_event_controller_legacy_new();
	gtk_event_controller_set_propagation_phase(legacy, GTK_PHASE_CAPTURE);
	g_signal_connect(legacy, "event", G_CALLBACK(on_any_event), self);
	gtk_widget_add_controller(self->window, legacy);

	lock = lattice_app_get_app_lock(self->app);
	g_signal_connect_object(lock, "notify::locked", G_CALLBACK(on_locked_notify), self, 0);
	g_signal_connect_object(lattice_app_get_config(self->app), "changed::security.app_lock",
	                        G_CALLBACK(on_app_lock_option), self, 0);
	return self->lock_stack;
}

/*
 * lattice_gtk_lock_show_page:
 *
 * Screenshots only (LATTICE_SCREENSHOT_APP_LOCK): the lock page as it
 * looks when locked, without locking the demo.
 */
void
lattice_gtk_lock_show_page(
	LatticeGtkBackend *self
){
	show_locked(self, TRUE);
}

/* ── App lock… (set the PIN, lock now) ──────────────────────────────── */

static void
on_secret_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_app_lock_set_secret_finish(LATTICE_APP_LOCK(source), result, &error))
		lattice_gtk_toast(self, error->message);
	else
		lattice_gtk_toast(self, "The app-lock PIN is set");
}

static void
on_lock_settings_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *first = g_object_get_data(G_OBJECT(dialog), "first");
	GtkWidget *second = g_object_get_data(G_OBJECT(dialog), "second");
	g_autofree gchar *pin = g_strdup(gtk_editable_get_text(GTK_EDITABLE(first)));
	g_autofree gchar *again = g_strdup(gtk_editable_get_text(GTK_EDITABLE(second)));
	g_autoptr(GError) error = NULL;

	gtk_editable_set_text(GTK_EDITABLE(first), "");
	gtk_editable_set_text(GTK_EDITABLE(second), "");
	if (g_strcmp0(response, "set") == 0)
	{
		if (g_strcmp0(pin, again) != 0)
			lattice_gtk_toast(self, "The two entries differ");
		else
			lattice_app_lock_set_secret_async(lattice_app_get_app_lock(self->app), pin, NULL, on_secret_set, self);
	}
	else if (g_strcmp0(response, "lock") == 0)
	{
		if (!lattice_app_lock_lock(lattice_app_get_app_lock(self->app), &error))
			lattice_gtk_toast(self, error->message);
	}
	lattice_secret_free(g_steal_pointer(&pin));
	lattice_secret_free(g_steal_pointer(&again));
}

/*
 * lattice_gtk_lock_settings_show:
 *
 * "App lock…": set or replace the PIN or passphrase (typed twice), or
 * lock now.  security.app_lock and the timeout are in Preferences.
 */
void
lattice_gtk_lock_settings_show(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;
	GtkWidget *list;
	GtkWidget *first;
	GtkWidget *second;
	LatticeAppLock *lock;
	const gchar *body;

	lock = lattice_app_get_app_lock(self->app);
	body = lattice_app_lock_get_method(lock) == LATTICE_APP_LOCK_METHOD_PASSPHRASE
	       ? "Your start-up passphrase unlocks lattice. A PIN set here is used if you switch to the keyring."
	       : "After the idle time in Preferences (Security), lattice hides everything until this PIN or "
	         "passphrase is entered. Only a salted hash of it is kept, in your keyring.";
	dialog = adw_alert_dialog_new("App lock", body);
	list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	first = adw_password_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(first), "New PIN or passphrase");
	gtk_list_box_append(GTK_LIST_BOX(list), first);
	second = adw_password_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(second), "Repeat it");
	gtk_list_box_append(GTK_LIST_BOX(list), second);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), list);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "lock", "Lock now", "set",
	                               "Set PIN", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "set", ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_response_enabled(ADW_ALERT_DIALOG(dialog), "lock",
	                                      lattice_app_lock_get_method(lock) != LATTICE_APP_LOCK_METHOD_NONE);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data(G_OBJECT(dialog), "first", first);
	g_object_set_data(G_OBJECT(dialog), "second", second);
	g_signal_connect(dialog, "response", G_CALLBACK(on_lock_settings_response), self);
	adw_dialog_present(dialog, self->window);
}

/* /lock: lock now (or say why it cannot). */
void
lattice_gtk_lock_now(
	LatticeGtkBackend *self
){
	g_autoptr(GError) error = NULL;

	if (!lattice_app_lock_lock(lattice_app_get_app_lock(self->app), &error))
		lattice_gtk_toast(self, error->message);
}
