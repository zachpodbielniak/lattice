/* lattice-gtk-lock.c - the app lock in the GTK frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only: LatticeAppLock (liblattice) keeps the idle clock,
 * decides when to lock and checks the PIN or passphrase.  This file
 * reports input to it (a capture-phase legacy controller on the window:
 * keys, clicks, scrolls, touches), swaps the whole window content for a
 * lock page while it is locked (every open dialog is closed first, a
 * dialog presented while locked is closed too, and every other window is
 * hidden until unlock, so nothing of a room stays on screen), and offers
 * "App lock…" (set the PIN or passphrase, lock now).  A window created
 * locked starts on the lock page.  Entries holding a secret are cleared
 * as soon as the library has it.
 */

#include "lattice-gtk-private.h"
#ifdef LATTICE_GTK_IOS
#include "../ios/lattice-ios.h"
#endif

static void
lock_status(
	LatticeGtkBackend *self,
	const gchar       *text
){
	gtk_label_set_text(GTK_LABEL(self->lock_error), text != NULL ? text : "");
	gtk_widget_set_visible(self->lock_error, text != NULL);
}

/* A recovery key that waits for the unlock, and what is said with it. */
typedef struct
{
	gchar *key;
	gchar *warning;  /* (nullable) */
} LockedKey;

static LockedKey *
locked_key_new(
	gchar       *key,
	const gchar *warning
){
	LockedKey *locked = g_new0(LockedKey, 1);

	locked->key = key;
	locked->warning = g_strdup(warning);
	return locked;
}

static void
locked_key_free(
	gpointer data
){
	LockedKey *locked = data;

	if (locked->key != NULL)
		lattice_secret_free(locked->key);
	g_free(locked->warning);
	g_free(locked);
}

/*
 * close_dialogs:
 *
 * Closes every dialog over the window: nothing of a room may stay
 * visible.  A recovery key not yet confirmed as saved is kept to show
 * again after unlocking (it is shown only once).  A dialog marked
 * "lattice-lock-exempt" (the start-up passphrase prompt, which shows
 * nothing of a room) stays, and so does whatever is under it.
 */
static void
close_dialogs(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;
	gchar *key;
	guint guard;

	for (guard = 0; guard < 16; guard++)
	{
		g_autofree gchar *warning = NULL;

		dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
		if (dialog == NULL || g_object_get_data(G_OBJECT(dialog), "lattice-lock-exempt") != NULL)
			break;
		key = lattice_gtk_recovery_key_take(dialog, &warning);
		if (key != NULL)
			g_ptr_array_add(self->lock_keys, locked_key_new(key, warning));
		adw_dialog_force_close(dialog);
	}
}

/* A dialog presented while locked (an async result arriving behind the
 * lock page) is closed before it is drawn: G_PRIORITY_HIGH runs ahead of
 * the frame clock's paint. */
static gboolean
lock_sweep(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	self->lock_sweep_id = 0;
	if (self->window != NULL && lattice_gtk_is_locked(self))
		close_dialogs(self);
	return G_SOURCE_REMOVE;
}

static void
on_visible_dialog(
	GObject    *window,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;

	(void)window;
	(void)pspec;
	if (self->lock_sweep_id == 0 && lattice_gtk_is_locked(self) &&
	    adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window)) != NULL)
		self->lock_sweep_id = g_idle_add_full(G_PRIORITY_HIGH, lock_sweep, self, NULL);
}

/*
 * hide_other_windows:
 *
 * Every other toplevel (a game, video or audio pop-out, a fullscreen
 * player, the shortcuts window) is hidden while locked and kept, to come
 * back on unlock: the lock page covers the main window only, and a
 * mapped pop-out would still show and act (a game move still sends).
 */
static void
hide_other_windows(
	LatticeGtkBackend *self
){
	g_autoptr(GList) toplevels = gtk_window_list_toplevels();
	GList *l;

	for (l = toplevels; l != NULL; l = l->next)
	{
		GtkWidget *window = l->data;

		if (window == self->window || !gtk_widget_get_visible(window))
			continue;
		g_ptr_array_add(self->lock_hidden, g_object_ref(window));
		gtk_widget_set_visible(window, FALSE);
	}
}

/* The windows hidden by the lock, back; one closed meanwhile stays gone. */
static void
restore_other_windows(
	LatticeGtkBackend *self
){
	g_autoptr(GList) toplevels = gtk_window_list_toplevels();
	guint i;

	for (i = 0; i < self->lock_hidden->len; i++)
	{
		GtkWidget *window = g_ptr_array_index(self->lock_hidden, i);

		if (g_list_find(toplevels, window) != NULL)
			gtk_window_present(GTK_WINDOW(window));
	}
	g_ptr_array_set_size(self->lock_hidden, 0);
}

/*
 * after_unlock:
 *
 * What waited for the lock to open: recovery keys made while locked (or
 * whose dialog the lock closed) are shown, and every pane at its bottom
 * marks its room (or thread) read: nothing was marked behind the lock page.
 */
static void
after_unlock(
	LatticeGtkBackend *self
){
	g_autoptr(GPtrArray) keys = NULL;
	guint i;

	keys = g_steal_pointer(&self->lock_keys);
	self->lock_keys = g_ptr_array_new_with_free_func(locked_key_free);
	for (i = 0; i < keys->len; i++)
	{
		LockedKey *locked = g_ptr_array_index(keys, i);

		lattice_gtk_recovery_key_show(self, g_steal_pointer(&locked->key), locked->warning);
	}
	lattice_gtk_mark_all_seen(self);
	lattice_gtk_share_follow(self);
	lattice_gtk_background_follow(self);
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
 * switched off.  Showing the window and quitting stay.
 */
static void
set_actions_enabled(
	LatticeGtkBackend *self,
	gboolean           enabled
){
	/* these reveal nothing: the window comes up with its lock page, and a
	 * locked lattice can be quit */
	static const gchar *const always[] = { "quit", "show-window", "open-room", NULL };
	g_auto(GStrv) names = NULL;
	guint i;

	if (self->adw_app == NULL)
		return;
	names = g_action_group_list_actions(G_ACTION_GROUP(self->adw_app));
	for (i = 0; names != NULL && names[i] != NULL; i++)
	{
		GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self->adw_app), names[i]);

		if (action != NULL && G_IS_SIMPLE_ACTION(action) && !g_strv_contains(always, names[i]))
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
		LatticeAccountManager *accounts = lattice_app_get_accounts(self->app);
		gboolean passphrase;
		gboolean system_key;
		gboolean typed;

		lock = lattice_app_get_app_lock(self->app);
		passphrase = lattice_app_lock_get_method(lock) == LATTICE_APP_LOCK_METHOD_PASSPHRASE;
		system_key = passphrase && lattice_account_manager_get_system_key_opens(accounts);
		typed = !system_key || lattice_account_manager_get_passphrase_known(accounts);
		close_dialogs(self);
		hide_other_windows(self);
		/* nobody is recorded behind the lock: what was said waits in the
		 * preview */
		lattice_gtk_tiles_foreach(self, lattice_gtk_voice_stop_recording);
		adw_status_page_set_description(ADW_STATUS_PAGE(self->lock_page),
		                                !typed ? "Unlock with " LATTICE_GTK_PHONE_KEY "."
		                                : system_key ? "Use " LATTICE_GTK_PHONE_KEY ", or enter your passphrase."
		                                : passphrase ? "Enter your passphrase to continue."
		                                : "Enter your app-lock PIN or passphrase to continue.");
		gtk_editable_set_text(GTK_EDITABLE(self->lock_entry), "");
		lock_status(self, NULL);
		gtk_widget_set_visible(self->lock_system, system_key);
		gtk_widget_set_visible(self->lock_list, typed);
		gtk_widget_set_visible(self->lock_unlock, typed);
		/* one button stands out: the fingerprint, where there is one */
		if (system_key)
			gtk_widget_remove_css_class(self->lock_unlock, "suggested-action");
		else
			gtk_widget_add_css_class(self->lock_unlock, "suggested-action");
		gtk_stack_set_visible_child_name(GTK_STACK(self->lock_stack), "locked");
		/* a window still being built has no focus to give yet: on_activate
		 * shows the page again once the window is presented */
		if (gtk_widget_get_root(self->lock_entry) != NULL)
			gtk_widget_grab_focus(system_key ? self->lock_system : self->lock_entry);
	}
	else
	{
		gtk_editable_set_text(GTK_EDITABLE(self->lock_entry), "");
		gtk_stack_set_visible_child_name(GTK_STACK(self->lock_stack), "app");
		restore_other_windows(self);
		if (self->chat != NULL)
			lattice_gtk_composer_focus(self->chat);
		after_unlock(self);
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
	gtk_widget_set_sensitive(self->lock_system, TRUE);
	if (!lattice_app_lock_unlock_finish(LATTICE_APP_LOCK(source), result, &error))
	{
		lock_status(self, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? NULL : error->message);
		if (!gtk_widget_get_visible(self->lock_system))
			gtk_widget_grab_focus(self->lock_entry);
	}
}

/* The system asks, liblattice checks: nothing when lattice is not locked, or
 * when it asks already. */
void
lattice_gtk_lock_ask_system(
	LatticeGtkBackend *self
){
	if (self->lock_system == NULL || !lattice_gtk_is_locked(self) || !gtk_widget_get_sensitive(self->lock_system))
		return;
	lock_status(self, NULL);
	gtk_widget_set_sensitive(self->lock_system, FALSE);
	gtk_widget_set_sensitive(self->lock_unlock, FALSE);
	gtk_widget_set_sensitive(self->lock_entry, FALSE);
	lattice_app_lock_unlock_with_system_key_async(lattice_app_get_app_lock(self->app), NULL, on_unlocked, self);
}

/* "Use fingerprint or screen lock" */
static void
on_system_unlock_clicked(
	GtkWidget *widget,
	gpointer   user_data
){
	(void)widget;
	lattice_gtk_lock_ask_system(user_data);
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
	LatticeAppLock *lock = lattice_app_get_app_lock(self->app);
	gboolean was_locked = lattice_app_lock_get_locked(lock);

	switch (gdk_event_get_event_type(event))
	{
	case GDK_KEY_PRESS:
	case GDK_BUTTON_PRESS:
	case GDK_SCROLL:
	case GDK_TOUCH_BEGIN:
		lattice_app_lock_report_activity(lock);
		break;
	default:
		break;
	}
	/* the first event after a suspend may have closed the lock: it goes nowhere */
	return !was_locked && lattice_app_lock_get_locked(lock);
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
	self->lock_system = gtk_button_new_with_label(
#ifdef LATTICE_GTK_IOS
	                                              "Unlock"
#else
	                                              "Use fingerprint or screen lock"
#endif
	                                             );
	gtk_widget_add_css_class(self->lock_system, "suggested-action");
	gtk_widget_add_css_class(self->lock_system, "pill");
	gtk_widget_set_halign(self->lock_system, GTK_ALIGN_CENTER);
	gtk_widget_set_visible(self->lock_system, FALSE);
	g_signal_connect(self->lock_system, "clicked", G_CALLBACK(on_system_unlock_clicked), self);
	gtk_box_append(GTK_BOX(box), self->lock_system);
	list = gtk_list_box_new();
	self->lock_list = list;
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
	if (self->lock_hidden == NULL)
		self->lock_hidden = g_ptr_array_new_with_free_func(g_object_unref);
	if (self->lock_keys == NULL)
		self->lock_keys = g_ptr_array_new_with_free_func(locked_key_free);

	/* every input restarts the idle clock */
	legacy = gtk_event_controller_legacy_new();
	gtk_event_controller_set_propagation_phase(legacy, GTK_PHASE_CAPTURE);
	g_signal_connect(legacy, "event", G_CALLBACK(on_any_event), self);
	gtk_widget_add_controller(self->window, legacy);

	/* a dialog an async result presents behind the lock page is closed */
	g_signal_connect(self->window, "notify::visible-dialog", G_CALLBACK(on_visible_dialog), self);

	lock = lattice_app_get_app_lock(self->app);
	g_signal_connect_object(lock, "notify::locked", G_CALLBACK(on_locked_notify), self, 0);
	g_signal_connect_object(lattice_app_get_config(self->app), "changed::security.app_lock",
	                        G_CALLBACK(on_app_lock_option), self, 0);
	/* locked already (security.app_lock with a stored PIN locks at
	 * start-up): the lock page is the first thing the window shows */
	if (lattice_app_lock_get_locked(lock))
		show_locked(self, TRUE);
	return self->lock_stack;
}

/**
 * lattice_gtk_lock_defer_recovery_key:
 * @self: the backend
 * @key: (transfer full): a recovery key about to be shown
 * @warning: (nullable): what to say with it
 *
 * While locked a new recovery key (a set-up finishing behind the lock
 * page) waits, and is shown once unlocked.
 *
 * Returns: %TRUE when @key was taken to show later; %FALSE when unlocked
 *   (show it now; @key is untouched)
 */
gboolean
lattice_gtk_lock_defer_recovery_key(
	LatticeGtkBackend *self,
	gchar             *key,
	const gchar       *warning
){
	if (!lattice_gtk_is_locked(self) || self->lock_keys == NULL)
		return FALSE;
	g_ptr_array_add(self->lock_keys, locked_key_new(key, warning));
	return TRUE;
}

/*
 * lattice_gtk_lock_teardown:
 *
 * The frontend closes: windows kept hidden are released, keys still
 * waiting are wiped.
 */
void
lattice_gtk_lock_teardown(
	LatticeGtkBackend *self
){
	g_clear_handle_id(&self->lock_sweep_id, g_source_remove);
	g_clear_pointer(&self->lock_hidden, g_ptr_array_unref);
	g_clear_pointer(&self->lock_keys, g_ptr_array_unref);
}

/*
 * lattice_gtk_lock_show_page:
 *
 * The lock page, its entry focused.  Screenshots
 * (LATTICE_SCREENSHOT_APP_LOCK) use it to show the page without locking
 * the demo; on_activate calls it once the window is presented when the
 * app started locked.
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

static void
on_system_lock_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	(void)dialog;
	if (g_strcmp0(response, "lock") == 0)
		lattice_gtk_lock_now(user_data);
}

#ifdef LATTICE_GTK_IOS
/* What the switch asked for is done, or it goes back. */
static void
on_asks_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeIosKey *key = LATTICE_IOS_KEY(source);
	AdwSwitchRow *row = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_ios_key_set_asks_finish(key, result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), error->message);
	gtk_widget_set_sensitive(GTK_WIDGET(row), TRUE);
	adw_switch_row_set_active(row, lattice_ios_key_get_asks(key));
	g_object_unref(row);
}

static void
on_asks_switch(
	GObject    *row,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeIosKey *key = user_data;
	gboolean asks = adw_switch_row_get_active(ADW_SWITCH_ROW(row));

	(void)pspec;
	if (asks == lattice_ios_key_get_asks(key))
		return;
	gtk_widget_set_sensitive(GTK_WIDGET(row), FALSE);
	lattice_ios_key_set_asks_async(key, asks, on_asks_set, g_object_ref(row));
}

/* The passphrase is in the Keychain; whether iOS asks before it gives it out
 * is the user's choice, off at first (there is a passcode before it). */
static void
show_asks(
	LatticeGtkBackend *self
){
	LatticeIosKey *key = LATTICE_IOS_KEY(self->system_key);
	AdwDialog *dialog;
	GtkWidget *list;
	GtkWidget *row;
	g_autofree gchar *title = g_strdup_printf("Ask for %s", lattice_ios_key_get_method(key));

	dialog = adw_alert_dialog_new("App lock", "With this on, lattice is locked when you leave it, and opens with "
	                              LATTICE_GTK_PHONE_KEY ".");
	list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	row = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), lattice_ios_key_get_asks(key));
	g_signal_connect_object(row, "notify::active", G_CALLBACK(on_asks_switch), key, 0);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), list);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Done", NULL);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_dialog_present(dialog, self->window);
}
#endif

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
#ifdef LATTICE_GTK_IOS
	if (self->system_key != NULL && lattice_account_manager_get_system_key_opens(lattice_app_get_accounts(self->app)))
	{
		show_asks(self);
		return;
	}
#endif
	/* no PIN beside it: the system's key is all that opens lattice */
	if (!lattice_account_manager_get_passphrase_known(lattice_app_get_accounts(self->app)))
	{
		dialog = adw_alert_dialog_new("App lock", "After the idle time in Preferences (Security), lattice hides "
		                              "everything until you unlock it with " LATTICE_GTK_PHONE_KEY ".");
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "lock", "Lock now", NULL);
		adw_alert_dialog_set_response_enabled(ADW_ALERT_DIALOG(dialog), "lock",
		                                      lattice_app_lock_get_method(lock) != LATTICE_APP_LOCK_METHOD_NONE);
		adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
		g_signal_connect(dialog, "response", G_CALLBACK(on_system_lock_response), self);
		adw_dialog_present(dialog, self->window);
		return;
	}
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
