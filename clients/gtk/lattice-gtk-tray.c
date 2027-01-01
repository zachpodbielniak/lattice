/* lattice-gtk-tray.c - the window's life: shown, hidden in the tray, quit
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only.  LatticeTray (liblattice) speaks to the desktop's
 * tray, counts what is unread and decides whether closing the window hides
 * it; LatticeInstance finds a copy that runs already.  Here:
 *
 *   close   on_close_request (lattice-gtk-backend.c) asks
 *           lattice_tray_get_close_hides() and hides or quits
 *   hide    the drafts are saved, the microphone and the camera close, what
 *           plays in the window pauses (pop-out windows stay), and nothing
 *           counts as seen: lattice_gtk_window_shows_room() is
 *           false, so messages stay unread and notify.  A call goes on,
 *           and says so
 *   show    from the icon, its menu, a notification, a second start, or
 *           because the icon was lost.  A locked window shows its lock page
 *   quit    Ctrl+Q, M-x quit and the menu's Quit: always ends lattice,
 *           pop-out windows included
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* the notifications that are not about a room's messages */
#define CALL_NOTIFICATION "lattice-call"

/* ── the window ──────────────────────────────────────────────────────── */

static void
withdraw_call(
	LatticeGtkBackend *self
){
	if (self->call_noted)
#ifdef G_OS_WIN32
		lattice_gtk_windows_withdraw(CALL_NOTIFICATION);
#elif defined(__ANDROID__)
		lattice_gtk_background_withdraw(CALL_NOTIFICATION);
#else
		g_application_withdraw_notification(G_APPLICATION(self->adw_app), CALL_NOTIFICATION);
#endif
	self->call_noted = FALSE;
}

/* Whether the window is on screen: not hidden in the tray. */
gboolean
lattice_gtk_window_is_shown(
	LatticeGtkBackend *self
){
	return self->window != NULL && gtk_widget_get_visible(self->window);
}

static void
tell_tray(
	LatticeGtkBackend *self
){
	if (self->tray != NULL && self->window != NULL)
		lattice_tray_set_window_state(self->tray, gtk_widget_get_visible(self->window),
		                              gtk_window_is_active(GTK_WINDOW(self->window)));
}

static void
on_window_state(
	GObject    *window,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)window;
	(void)pspec;
	tell_tray(user_data);
}

/*
 * lattice_gtk_window_show:
 *
 * The window on screen and in front, with the launcher's or the tray's
 * activation @token when there is one (a compositor may refuse the focus
 * without).  The app lock stays as it is.
 */
void
lattice_gtk_window_show(
	LatticeGtkBackend *self,
	const gchar       *token
){
	gboolean was_hidden;

	/* still starting, or on the way out */
	if (self->window == NULL || self->closing)
		return;
	was_hidden = !gtk_widget_get_visible(self->window);
	if (token != NULL)
		gtk_window_set_startup_id(GTK_WINDOW(self->window), token);
	gtk_window_present(GTK_WINDOW(self->window));
#ifdef G_OS_WIN32
	lattice_gtk_windows_raise(self->window);
#endif
	withdraw_call(self);
	/* the keyboard goes where it would after a start */
	if (!was_hidden)
		return;
	if (lattice_gtk_is_locked(self))
		lattice_gtk_lock_show_page(self);
	else if (self->chat != NULL && self->chat->room_id != NULL)
		lattice_gtk_composer_focus(self->chat);
}

/* A notification that names nobody: the lock screen and other programs
 * see it. */
static void
notify_call(
	LatticeGtkBackend *self,
	const gchar       *title,
	const gchar       *body,
	gboolean           urgent
){
#ifdef G_OS_WIN32
	(void)urgent;
	if (!lattice_config_get_boolean(lattice_app_get_config(self->app), "notifications.enabled"))
		return;
	lattice_gtk_windows_notify(self, CALL_NOTIFICATION, title, body, "show-window", NULL);
#elif defined(__ANDROID__)
	g_autoptr(GError) error = NULL;

	if (!lattice_config_get_boolean(lattice_app_get_config(self->app), "notifications.enabled"))
		return;
	if (!lattice_gtk_background_notify(CALL_NOTIFICATION, title, body, NULL, NULL, urgent, &error))
		g_message("a call cannot be told: %s", error->message);
#else
	g_autoptr(GNotification) n = NULL;

	if (!lattice_config_get_boolean(lattice_app_get_config(self->app), "notifications.enabled"))
		return;
	n = g_notification_new(title);
	g_notification_set_body(n, body);
	g_notification_set_default_action(n, "app.show-window");
	if (urgent)
		/* not URGENT: that one is shown through Do Not Disturb */
		g_notification_set_priority(n, G_NOTIFICATION_PRIORITY_HIGH);
	g_application_send_notification(G_APPLICATION(self->adw_app), CALL_NOTIFICATION, n);
#endif
	self->call_noted = TRUE;
}

/*
 * lattice_gtk_window_hide:
 *
 * The window away, lattice running.  Only called while the icon is there
 * to bring it back (the library decides).
 */
void
lattice_gtk_window_hide(
	LatticeGtkBackend *self
){
	LatticeCall *call;

	if (!lattice_gtk_window_is_shown(self) || self->closing)
		return;
#if LATTICE_GTK_MENU_BAR
	if (lattice_gtk_menu_bar_leave_full_screen(self))
		return;
#endif
	/* on disk, should the computer be switched off before it is back */
	lattice_gtk_tiles_foreach(self, lattice_gtk_composer_save_draft);
	/* nothing records or films behind a window nobody sees */
	lattice_gtk_tiles_foreach(self, lattice_gtk_voice_stop_recording);
	lattice_gtk_scan_close(self);
	/* nor does anything play that only the window could stop */
	lattice_gtk_video_pause_inline(self);
	lattice_gtk_audio_pause_inline(self);
	lattice_gtk_player_pause_dialog(self);
	gtk_widget_set_visible(self->window, FALSE);
	lattice_app_set_user_active(self->app, FALSE);
	/* a call the user joined goes on: they hear it, and may have forgotten
	 * that they are heard */
	call = lattice_app_get_active_call(self->app);
	if (self->incoming_call != NULL)
		lattice_gtk_tray_call_rings(self, TRUE);
	/* Android has one for the call itself */
	else if (call != NULL && !LATTICE_GTK_ANDROID)
		notify_call(self, "Your call goes on", LATTICE_GTK_MENU_BAR
		            ? "lattice is in the menu bar. Open it to leave the call."
		            : "lattice is in the tray. Open it to leave the call.", FALSE);
}

/*
 * lattice_gtk_tray_close_hides:
 *
 * What closing the window does now: TRUE to hide it.
 */
gboolean
lattice_gtk_tray_close_hides(
	LatticeGtkBackend *self
){
	return self->tray != NULL && lattice_tray_get_close_hides(self->tray);
}

/*
 * lattice_gtk_quit:
 *
 * Ends lattice, whatever ui.close_to_tray says.  Goes through the window's
 * close, so a dialog that must be answered (a recovery key not saved yet)
 * still holds it; that one is shown then.
 */
void
lattice_gtk_quit(
	LatticeGtkBackend *self
){
	if (self->quitting)
		return;
	if (self->window == NULL)
	{
		g_application_quit(G_APPLICATION(self->adw_app));
		return;
	}
	self->quitting = TRUE;
	gtk_window_close(GTK_WINDOW(self->window));
	if (self->closing)
		return;
	self->quitting = FALSE;
	lattice_gtk_window_show(self, NULL);
}

/* ── a call rings while the window is hidden ─────────────────────────── */

/*
 * lattice_gtk_tray_call_rings:
 *
 * The card over the window (lattice-gtk-call.c) is not seen while the
 * window is hidden: a notification says that a call comes in, not whose.
 */
void
lattice_gtk_tray_call_rings(
	LatticeGtkBackend *self,
	gboolean           rings
){
	if (self->adw_app == NULL || self->app == NULL)
		return;
	/* on Android the window stays "shown" behind another app */
	if (rings && self->window != NULL && (!lattice_gtk_window_is_shown(self) ||
	    (LATTICE_GTK_ANDROID && !lattice_gtk_window_in_front(self->window))))
		notify_call(self, "Incoming call", "Open lattice to answer.", TRUE);
	else if (!rings)
		withdraw_call(self);
}

/* ── the tray's signals ──────────────────────────────────────────────── */

static void
on_tray_show(
	LatticeTray *tray,
	const gchar *token,
	gpointer     user_data
){
	(void)tray;
	lattice_gtk_window_show(user_data, token);
}

static void
on_tray_hide(
	LatticeTray *tray,
	gpointer     user_data
){
	(void)tray;
	lattice_gtk_window_hide(user_data);
}

static void
on_tray_quit(
	LatticeTray *tray,
	gpointer     user_data
){
	(void)tray;
	lattice_gtk_quit(user_data);
}

/* The icon is drawn while there is a tray to show it, and again for every
 * new count. */
static void
draw_icon(
	LatticeGtkBackend *self
){
#if LATTICE_GTK_MENU_BAR
	lattice_gtk_menu_bar_update(self);
#else
	if (lattice_tray_get_shown(self->tray))
		lattice_tray_set_icon(self->tray, lattice_gtk_tray_icon_new(lattice_tray_get_count_label(self->tray)));
#endif
}

static void
on_tray_changed(
	GObject    *tray,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)tray;
	(void)pspec;
	draw_icon(user_data);
}

/* ── actions ─────────────────────────────────────────────────────────── */

static void
on_action_quit(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	(void)action;
	(void)param;
	lattice_gtk_quit(user_data);
}

/* app.show-window: a call's notification was activated. */
static void
on_action_show_window(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	(void)action;
	(void)param;
	lattice_gtk_window_show(user_data, NULL);
}

/* The daemon's icon or a notification was clicked. */
static void
on_daemon_show(
	LatticeDaemonClient *client,
	const gchar         *account_id,
	const gchar         *room_id,
	const gchar         *token,
	gpointer             user_data
){
	LatticeGtkBackend *self = user_data;

	(void)client;
	lattice_gtk_window_show(self, token);
	/* locked: the lock page is all there is to show */
	if (room_id == NULL || lattice_gtk_is_locked(self))
		return;
	lattice_gtk_show_room(self, account_id, room_id);
}

/*
 * lattice_gtk_tray_start:
 *
 * Once the window exists: the actions, the icon (ui.tray), and the name
 * notifications are answered at.
 */
void
lattice_gtk_tray_start(
	LatticeGtkBackend *self
){
	static const GActionEntry actions[] = {
		{ "quit", on_action_quit, NULL, NULL, NULL, { 0 } },
		{ "show-window", on_action_show_window, NULL, NULL, NULL, { 0 } },
	};
#if LATTICE_GTK_MENU_BAR
	static const gchar *quit_accels[] = { "<Meta>q", "<Control>q", NULL };
#else
	static const gchar *quit_accels[] = { "<Control>q", NULL };
#endif
	GDBusConnection *bus;

	g_action_map_add_action_entries(G_ACTION_MAP(self->adw_app), actions, G_N_ELEMENTS(actions), self);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.quit", quit_accels);

	bus = g_application_get_dbus_connection(G_APPLICATION(self->adw_app));
	if (bus == NULL && !LATTICE_GTK_MENU_BAR)
		return;
	/*
	 * The desktop answers a click on a notification by calling the
	 * program at its application id.  A non-unique GApplication exports
	 * the objects for that and never takes the name, so the click reached
	 * nobody.  Only the user's default store takes it (worked out before
	 * the main loop ran): another profile's copy would otherwise get the
	 * clicks on this one's notifications, with room ids it does not know.
	 */
	if (bus != NULL && !lattice_app_get_demo(self->app) && self->default_store && self->app_name_id == 0)
		self->app_name_id = g_bus_own_name_on_connection(bus, g_application_get_application_id(G_APPLICATION(self->adw_app)),
		                                                 G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);

	/* the daemon has an icon of its own, and closing the window leaves
	 * lattice running there: one icon is enough.  Not on macOS, where the
	 * daemon has nothing to do with the desktop */
	if (lattice_app_get_daemon_client(self->app) != NULL)
	{
		g_signal_connect_object(lattice_app_get_daemon_client(self->app), "show-window", G_CALLBACK(on_daemon_show),
		                        self, 0);
		if (!LATTICE_GTK_MENU_BAR)
			return;
	}
	self->tray = LATTICE_GTK_MENU_BAR ? lattice_tray_new_for_frontend(self->app) : lattice_tray_new(self->app, bus);
	g_signal_connect(self->tray, "show-window", G_CALLBACK(on_tray_show), self);
	g_signal_connect(self->tray, "hide-window", G_CALLBACK(on_tray_hide), self);
	g_signal_connect(self->tray, "quit", G_CALLBACK(on_tray_quit), self);
	g_signal_connect(self->tray, "notify::shown", G_CALLBACK(on_tray_changed), self);
	g_signal_connect(self->tray, "notify::count-label", G_CALLBACK(on_tray_changed), self);
	g_signal_connect(self->window, "notify::visible", G_CALLBACK(on_window_state), self);
	g_signal_connect(self->window, "notify::is-active", G_CALLBACK(on_window_state), self);
#if LATTICE_GTK_MENU_BAR
	/* there as soon as the option is on: nobody has to take it first */
	g_signal_connect(self->tray, "notify::tooltip", G_CALLBACK(on_tray_changed), self);
	draw_icon(self);
#endif
}

/* At the end of run(): the icon goes with the window. */
void
lattice_gtk_tray_stop(
	LatticeGtkBackend *self
){
	if (self->tray != NULL)
		g_signal_handlers_disconnect_by_data(self->tray, self);
#if LATTICE_GTK_MENU_BAR
	lattice_gtk_menu_bar_stop();
#endif
	g_clear_object(&self->tray);
	g_clear_handle_id(&self->app_name_id, g_bus_unown_name);
}

/* how long a start waits for a copy that is quitting to let go of the store */
#define LATTICE_GTK_LOCK_WAIT_MS (5000)

/* ── one window per account store ────────────────────────────────────── */

static void
on_instance_show(
	LatticeInstance *instance,
	const gchar     *token,
	gpointer         user_data
){
	(void)instance;
	lattice_gtk_window_show(user_data, token);
}

/*
 * launcher_token:
 *
 * The activation token the launcher (the app grid, a panel) started this
 * copy with, for the window that is shown instead: without it a compositor
 * may leave that window behind the others.  GTK takes it out of the
 * environment as it is loaded, before main(), so it is read from the
 * environment the process was started with (which may carry a stale token
 * inherited from a terminal: the compositor refuses that one, harmlessly).
 * Returns: (nullable)
 */
static gchar *
launcher_token(
	void
){
	static const gchar name[] = "XDG_ACTIVATION_TOKEN=";
	g_autofree gchar *env = NULL;
	gsize length = 0;
	gsize at;

	if (!g_file_get_contents("/proc/self/environ", &env, &length, NULL))
		return NULL;
	/* NUL-separated, and NUL-terminated as a whole */
	for (at = 0; at < length; at += strlen(env + at) + 1)
		if (g_str_has_prefix(env + at, name) && env[at + sizeof name - 1] != '\0')
			return g_strdup(env + at + sizeof name - 1);
	return NULL;
}

/*
 * lattice_gtk_instance_claim:
 *
 * Before anything of the accounts is opened: whether this copy may run.
 * Otherwise the running window is shown and @status is what to exit with.
 * Then the store is locked (lattice_instance_lock(), waiting a little for
 * a copy that is quitting): that, not the bus name, keeps two copies of
 * one device apart, also against a terminal or web copy and without a
 * session bus.  The demo opens no store, so any number of demos run at
 * once.  The lock lasts until the backend goes, after main() has flushed
 * the store; the bus name is given back when the window closes.
 */
gboolean
lattice_gtk_instance_claim(
	LatticeGtkBackend *self,
	gint              *status
){
	g_autoptr(GDBusConnection) bus = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = launcher_token();
	LatticeInstanceResult result;
	const gchar *why;

	*status = 0;
	if (lattice_app_get_demo(self->app) || self->instance != NULL)
		return TRUE;
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	self->instance = lattice_instance_new(
		lattice_account_manager_get_data_dir(lattice_app_get_accounts(self->app)));
	g_signal_connect_object(self->instance, "show", G_CALLBACK(on_instance_show), self, 0);
	result = lattice_instance_claim(self->instance, bus, token);
	why = lattice_instance_result_describe(result);
	/* a client of the daemon: the name keeps it to one window, and the
	 * store is the daemon's */
	if (why == NULL && lattice_app_get_daemon_client(self->app) != NULL)
	{
		self->default_store = lattice_instance_is_default_store(self->instance);
		return TRUE;
	}
	if (why == NULL)
	{
		if (lattice_instance_lock(self->instance, LATTICE_GTK_LOCK_WAIT_MS, &error))
		{
			self->default_store = lattice_instance_is_default_store(self->instance);
			return TRUE;
		}
		/* a terminal or web copy has it (or the window that had the name
		 * is still writing its store after quitting) */
		g_printerr("lattice: %s\n", error->message);
		g_clear_object(&self->instance);
		*status = 1;
		return FALSE;
	}
	g_printerr("lattice: %s\n", why);
	g_clear_object(&self->instance);
	/* shown: what was asked for has happened */
	*status = result == LATTICE_INSTANCE_SHOWN ? 0 : 1;
	return FALSE;
}

/* ── the preferences ─────────────────────────────────────────────────── */

static void
row_update(
	GtkWidget *row
){
	LatticeTray *tray = g_object_get_data(G_OBJECT(row), "lattice-tray");
	const gchar *base = g_object_get_data(G_OBJECT(row), "lattice-tray-base");
	const gchar *key = g_object_get_data(G_OBJECT(row), "lattice-tray-key");
	const gchar *notice;
	g_autofree gchar *text = NULL;

	notice = tray != NULL ? lattice_tray_get_option_notice(tray, key)
	                      : "There is no session bus, so there is no tray icon.";
	text = notice != NULL ? g_strdup_printf("%s\n%s", notice, base) : g_strdup(base);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), text);
}

static void
on_row_tray(
	GObject    *tray,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)tray;
	(void)pspec;
	row_update(user_data);
}

static void
on_row_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	(void)key;
	row_update(user_data);
}

/*
 * lattice_gtk_tray_follow_row:
 *
 * The preferences row of @key (ui.tray, ui.close_to_tray): above its
 * @subtitle it says why the option does nothing now, as long as that is
 * so.
 */
void
lattice_gtk_tray_follow_row(
	LatticeGtkBackend *self,
	GtkWidget         *row,
	const gchar       *key,
	const gchar       *subtitle
){
	LatticeConfig *config = lattice_app_get_config(self->app);

	g_object_set_data_full(G_OBJECT(row), "lattice-tray-base", g_strdup(subtitle), g_free);
	g_object_set_data_full(G_OBJECT(row), "lattice-tray-key", g_strdup(key), g_free);
	if (self->tray != NULL)
	{
		g_object_set_data_full(G_OBJECT(row), "lattice-tray", g_object_ref(self->tray), g_object_unref);
		g_signal_connect_object(self->tray, "notify::available", G_CALLBACK(on_row_tray), row, 0);
		g_signal_connect_object(self->tray, "notify::shown", G_CALLBACK(on_row_tray), row, 0);
		g_signal_connect_object(config, "changed::ui.tray", G_CALLBACK(on_row_option), row, G_CONNECT_AFTER);
		g_signal_connect_object(config, "changed::ui.close_to_tray", G_CALLBACK(on_row_option), row, G_CONNECT_AFTER);
	}
	row_update(row);
}
