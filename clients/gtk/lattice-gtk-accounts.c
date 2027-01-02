/* lattice-gtk-accounts.c - accounts in the GTK frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the GTK frontend does about accounts; every decision is
 * liblattice's (LatticeAccountManager, LatticeAccount):
 *
 *   - at start-up (outside the demo) it hands the library a notifier
 *     (GNotification) and a passphrase prompt (an alert with a password
 *     entry, for `security.secret_backend: passphrase`), then loads the
 *     account list;
 *   - it follows the active account: its sync state and error in the
 *     sidebar header, its typing changes in the conversation header, its
 *     failed actions as toasts, and a room joined by command is opened
 *     when it shows up;
 *   - the account switcher in the sidebar header: the accounts (the
 *     active one checked), add an account, profile, new room, direct
 *     chat, join, the public directory, sign out.  Its popover is plain
 *     buttons (a list box in a popover selects a row as it opens);
 *   - the profile dialog (display name, avatar) and the sign-out alert
 *     (optionally deleting the account's local data).
 *
 * Notification text is the library's: the body is NULL unless
 * `notifications.show_content` allows it, and then "New message" is
 * shown instead.  Nothing here ever sees a token.
 */

#include "lattice-gtk-private.h"

#ifdef LATTICE_GTK_IOS
#include "../ios/lattice-ios.h"
#endif

/* ── the notifier ────────────────────────────────────────────────────── */

#define LATTICE_TYPE_GTK_NOTIFIER (lattice_gtk_notifier_get_type ())
G_DECLARE_FINAL_TYPE(LatticeGtkNotifier, lattice_gtk_notifier, LATTICE, GTK_NOTIFIER, GObject)

struct _LatticeGtkNotifier
{
	GObject            parent_instance;
	LatticeGtkBackend *backend;   /* borrowed for the run */
};

static void lattice_gtk_notifier_iface_init(LatticeNotifierInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeGtkNotifier, lattice_gtk_notifier, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, lattice_gtk_notifier_iface_init))

/* A notification id per room: what withdraw() removes. */
static gchar *
notification_id(
	const gchar *account_id,
	const gchar *room_id
){
	static guint next = 0;

	/* of no room (a plugin's): it takes the place of no other */
	if (room_id == NULL)
		return g_strdup_printf("lattice-plugin-%u", ++next);
	return g_strdup_printf("lattice-%s-%s", account_id != NULL ? account_id : "", room_id != NULL ? room_id : "");
}

/*
 * notifier_show:
 *
 * A desktop notification, unless the user is looking at that room in
 * the focused window.  Activating it opens the room as the account that was
 * notified (app.open-room).
 */
static gboolean
notifier_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	LatticeGtkNotifier *self;
#if !defined(G_OS_WIN32) && !defined(__ANDROID__)
	g_autoptr(GNotification) n = NULL;
#endif
	g_autofree gchar *id = NULL;
	LatticeAccount *account;
	const gchar *body;
	const gchar *account_id;
	const gchar *room_id;

	(void)error;
	self = LATTICE_GTK_NOTIFIER(notifier);
	if (self->backend == NULL || self->backend->adw_app == NULL)
		return FALSE;
	account = lattice_app_get_active_account(self->backend->app);
	/* another account can be in the same room: that is not what is seen */
	if ((account == NULL || lattice_notification_get_account_id(notification) == NULL ||
	     g_strcmp0(lattice_account_get_user_id(account), lattice_notification_get_account_id(notification)) == 0) &&
	    lattice_gtk_window_shows_room(self->backend, lattice_notification_get_room_id(notification)))
		return TRUE;
#ifdef LATTICE_GTK_IOS
	/* out of sight Apple tells of it: not twice */
	if (lattice_notification_get_room_id(notification) != NULL &&
	    !lattice_gtk_window_in_front(self->backend->window) &&
	    lattice_gtk_push_active(self->backend, lattice_notification_get_account_id(notification)))
		return TRUE;
#endif
	body = lattice_notification_get_body(notification);
	account_id = lattice_notification_get_account_id(notification);
	room_id = lattice_notification_get_room_id(notification);
#ifdef G_OS_WIN32
	id = notification_id(account_id, room_id);
	lattice_gtk_windows_notify(self->backend, id, lattice_notification_get_title(notification),
	                           body != NULL ? body : "New message", "open-room",
	                           g_variant_new("(ss)", account_id != NULL ? account_id : "",
	                                         room_id != NULL ? room_id : ""));
#elif defined(__ANDROID__)
	id = notification_id(account_id, room_id);
	return lattice_gtk_background_notify(id, lattice_notification_get_title(notification),
	                                     body != NULL ? body : "New message", account_id, room_id,
	                                     lattice_notification_get_reason(notification) ==
	                                     LATTICE_NOTIFICATION_REASON_MENTION ||
	                                     lattice_notification_get_reason(notification) ==
	                                     LATTICE_NOTIFICATION_REASON_HIGHLIGHT, error);
#else
	n = g_notification_new(lattice_notification_get_title(notification));
	g_notification_set_body(n, body != NULL ? body : "New message");
	g_notification_set_default_action_and_target(n, "app.open-room", "(ss)", account_id != NULL ? account_id : "",
	                                              room_id != NULL ? room_id : "");
	if (lattice_notification_get_reason(notification) == LATTICE_NOTIFICATION_REASON_MENTION ||
	    lattice_notification_get_reason(notification) == LATTICE_NOTIFICATION_REASON_HIGHLIGHT)
		g_notification_set_priority(n, G_NOTIFICATION_PRIORITY_HIGH);
	id = notification_id(lattice_notification_get_account_id(notification),
	                     lattice_notification_get_room_id(notification));
	g_application_send_notification(G_APPLICATION(self->backend->adw_app), id, n);
#endif
	return TRUE;
}

static void
notifier_withdraw(
	LatticeNotifier *notifier,
	const gchar     *account_id,
	const gchar     *room_id
){
	LatticeGtkNotifier *self;
	g_autofree gchar *id = NULL;

	self = LATTICE_GTK_NOTIFIER(notifier);
	if (self->backend == NULL || self->backend->adw_app == NULL)
		return;
	id = notification_id(account_id, room_id);
#ifdef G_OS_WIN32
	lattice_gtk_windows_withdraw(id);
#elif defined(__ANDROID__)
	lattice_gtk_background_withdraw(id);
#else
	g_application_withdraw_notification(G_APPLICATION(self->backend->adw_app), id);
#endif
#ifdef LATTICE_GTK_IOS
	lattice_gtk_push_withdraw(self->backend, room_id);
#endif
}

static void
lattice_gtk_notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = notifier_show;
	iface->withdraw = notifier_withdraw;
}

static void
lattice_gtk_notifier_class_init(
	LatticeGtkNotifierClass *klass
){
	(void)klass;
}

static void
lattice_gtk_notifier_init(
	LatticeGtkNotifier *self
){
	(void)self;
}

/* ── the passphrase prompt ───────────────────────────────────────────── */

#define LATTICE_TYPE_GTK_PROMPT (lattice_gtk_prompt_get_type ())
G_DECLARE_FINAL_TYPE(LatticeGtkPrompt, lattice_gtk_prompt, LATTICE, GTK_PROMPT, GObject)

struct _LatticeGtkPrompt
{
	GObject            parent_instance;
	LatticeGtkBackend *backend;
};

static void lattice_gtk_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeGtkPrompt, lattice_gtk_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, lattice_gtk_prompt_iface_init))

/*
 * on_prompt_response:
 *
 * The user answered.  The passphrase goes straight into the task (the
 * library wipes it); the entries are cleared.  With @create the two
 * entries must match; a mismatch asks again.
 */
static void
on_prompt_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	GTask *task;
	GtkWidget *first;
	GtkWidget *second;
	const gchar *a;

	task = G_TASK(user_data);
	first = g_object_get_data(G_OBJECT(dialog), "lattice-first");
	second = g_object_get_data(G_OBJECT(dialog), "lattice-second");
	a = gtk_editable_get_text(GTK_EDITABLE(first));
	if (g_strcmp0(response, "unlock") != 0)
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
	else if (*a == '\0')
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the passphrase is empty");
	else if (second != NULL && g_strcmp0(a, gtk_editable_get_text(GTK_EDITABLE(second))) != 0)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the passphrases differ");
	else
		g_task_return_pointer(task, g_strdup(a), (GDestroyNotify)lattice_secret_free);
	gtk_editable_set_text(GTK_EDITABLE(first), "");
	if (second != NULL)
		gtk_editable_set_text(GTK_EDITABLE(second), "");
	g_object_unref(task);
}

/*
 * present_prompt:
 *
 * While the window has only just come up, the question is there at once:
 * it is drawn for the first time, which takes too long to fade in (macOS
 * compiles shaders for it), and nothing can be done before it is answered.
 * The setting is given back, not set to what it was: GTK stops following
 * the desktop for one that the program has set.
 */
static void
present_prompt(
	LatticeGtkBackend *backend,
	AdwDialog         *dialog
){
	GtkSettings *settings = gtk_settings_get_default();
	gboolean animations = FALSE;

	if (backend != NULL && backend->accounts_loading && settings != NULL)
		g_object_get(settings, "gtk-enable-animations", &animations, NULL);
	if (animations)
		g_object_set(settings, "gtk-enable-animations", FALSE, NULL);
	adw_dialog_present(dialog, backend != NULL ? backend->window : NULL);
	if (animations)
		gtk_settings_reset_property(settings, "gtk-enable-animations");
}

static void
prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeGtkPrompt *self;
	GTask *task;
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *first;
	GtkWidget *second;

	self = LATTICE_GTK_PROMPT(prompt);
	task = g_task_new(prompt, cancellable, callback, user_data);
	dialog = adw_alert_dialog_new(title, description);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	first = gtk_password_entry_new();
	gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(first), TRUE);
	/* Enter answers; with two entries only in the last one */
	g_object_set(first, "activates-default", !create, NULL);
	gtk_box_append(GTK_BOX(box), first);
	second = NULL;
	if (create)
	{
		second = gtk_password_entry_new();
		gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(second), TRUE);
		g_object_set(second, "activates-default", TRUE, NULL);
		gtk_box_append(GTK_BOX(box), gtk_label_new("Repeat it"));
		gtk_box_append(GTK_BOX(box), second);
	}
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), box);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel",
	                               "unlock", create ? "Create" : "Unlock", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "unlock", ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "unlock");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_dialog_set_focus(dialog, first);
	g_object_set_data(G_OBJECT(dialog), "lattice-first", first);
	g_object_set_data(G_OBJECT(dialog), "lattice-second", second);
	g_signal_connect(dialog, "response", G_CALLBACK(on_prompt_response), task);
	/* the start-up passphrase prompt shows nothing of a room: the app
	 * lock leaves it up (lattice-gtk-lock.c closes every other dialog) */
	g_object_set_data(G_OBJECT(dialog), "lattice-lock-exempt", GINT_TO_POINTER(TRUE));
	present_prompt(self->backend, dialog);
}

static gchar *
prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	(void)prompt;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lattice_gtk_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = prompt_ask_async;
	iface->ask_passphrase_finish = prompt_ask_finish;
}

static void
lattice_gtk_prompt_class_init(
	LatticeGtkPromptClass *klass
){
	(void)klass;
}

static void
lattice_gtk_prompt_init(
	LatticeGtkPrompt *self
){
	(void)self;
}

/* ── following the active account ────────────────────────────────────── */

/**
 * lattice_gtk_window_in_front:
 * @window: a window
 *
 * GTK calls a window active once a key or a finger reached it, and on
 * Android it stays so when another app is opened.  There the surface knows
 * better: Android tells it when the window gets and loses the focus.  On
 * iOS it stays active as well, but is suspended once the app left the screen.
 *
 * Returns: whether @window has the focus, and can be seen
 */
gboolean
lattice_gtk_window_in_front(
	GtkWidget *window
){
#ifdef __ANDROID__
	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(window));

	return surface != NULL && GDK_IS_TOPLEVEL(surface) &&
	       (gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) & GDK_TOPLEVEL_STATE_FOCUSED) != 0;
#elif defined(LATTICE_GTK_IOS)
	return gtk_window_is_active(GTK_WINDOW(window)) && !gtk_window_is_suspended(GTK_WINDOW(window));
#else
	return gtk_window_is_active(GTK_WINDOW(window));
#endif
}

typedef struct
{
	gchar     *signal;
	GCallback  callback;
	gpointer   data;
} SurfaceFollower;

static void
surface_follower_free(
	gpointer  data,
	GClosure *closure
){
	SurfaceFollower *f = data;

	(void)closure;
	g_free(f->signal);
	g_free(f);
}

static void
on_follow_realize(
	GtkWidget *window,
	gpointer   user_data
){
	SurfaceFollower *f = user_data;

	g_signal_connect(gtk_native_get_surface(GTK_NATIVE(window)), f->signal, f->callback, f->data);
}

/**
 * lattice_gtk_window_follow_surface:
 * @window: a window
 * @signal: a signal of its #GdkSurface
 * @callback: the handler
 * @user_data: data for @callback
 *
 * A window gets another surface when it was unrealized: on Android that
 * happens when the user removes lattice from the recent apps and opens it
 * again.  The handler is on every one of them, from now on.
 */
void
lattice_gtk_window_follow_surface(
	GtkWidget   *window,
	const gchar *signal,
	GCallback    callback,
	gpointer     user_data
){
	SurfaceFollower *f = g_new0(SurfaceFollower, 1);

	f->signal = g_strdup(signal);
	f->callback = callback;
	f->data = user_data;
	g_signal_connect_data(window, "realize", G_CALLBACK(on_follow_realize), f, surface_follower_free, G_CONNECT_DEFAULT);
	if (gtk_widget_get_realized(window))
		on_follow_realize(window, f);
}

/**
 * lattice_gtk_window_follow_front:
 * @window: a window
 * @callback: called like a "notify" handler, when
 *   lattice_gtk_window_in_front() may have changed; its first argument is
 *   the object that told it, not always @window
 * @user_data: data for @callback
 */
void
lattice_gtk_window_follow_front(
	GtkWidget *window,
	GCallback  callback,
	gpointer   user_data
){
#ifdef __ANDROID__
	gtk_widget_realize(window);
	lattice_gtk_window_follow_surface(window, "notify::state", callback, user_data);
#else
	g_signal_connect(window, "notify::is-active", callback, user_data);
#ifdef LATTICE_GTK_IOS
	g_signal_connect(window, "notify::suspended", callback, user_data);
#endif
#endif
}

/* Whether the user is at the window right now: it is open (not hidden in
 * the tray), has the focus, and no lock page covers it. */
gboolean
lattice_gtk_window_in_use(
	LatticeGtkBackend *self
){
	return self->window != NULL && !self->closing && gtk_widget_get_visible(self->window) &&
	       lattice_gtk_window_in_front(self->window) && !lattice_gtk_is_locked(self);
}

/* Whether the user is looking at @room_id right now. */
gboolean
lattice_gtk_window_shows_room(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	/* any pane showing it (lattice-gtk-tiles.c); behind the lock page
	 * nothing is shown (not marked read, and its notifications appear) */
	return room_id != NULL && lattice_gtk_window_in_use(self) && lattice_gtk_tiles_find(self, room_id) != NULL;
}

static void
on_typing_changed(
	LatticeAccount *account,
	const gchar    *room_id,
	gpointer        user_data
){
	LatticeGtkBackend *self;

	(void)account;
	self = user_data;
	if (lattice_gtk_tiles_find(self, room_id) != NULL)
		lattice_gtk_chat_update_subtitle(lattice_gtk_tiles_find(self, room_id));
}

static void
on_action_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	(void)account;
	lattice_gtk_toast(user_data, message);
}

/* A room asked for by command: open it now or when it appears. */
static void
on_room_joined(
	LatticeAccount *account,
	const gchar    *room_id,
	gpointer        user_data
){
	LatticeGtkBackend *self;

	(void)account;
	self = user_data;
	if (!lattice_gtk_sidebar_select_room(self, room_id))
	{
		g_free(self->pending_room);
		self->pending_room = g_strdup(room_id);
	}
}

static void
on_account_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	/* the switcher's face and the status line */
	lattice_gtk_accounts_refresh(user_data);
}

/* Moves the account signals over to the (new) active account. */
static void
watch_active(
	LatticeGtkBackend *self
){
	LatticeAccount *active;

	active = lattice_app_get_active_account(self->app);
	if (self->watched == active)
		return;
	if (self->watched != NULL)
		g_signal_handlers_disconnect_by_data(self->watched, self);
	g_set_object(&self->watched, active);
	if (active == NULL)
		return;
	g_signal_connect(active, "typing-changed", G_CALLBACK(on_typing_changed), self);
	g_signal_connect(active, "action-failed", G_CALLBACK(on_action_failed), self);
	g_signal_connect(active, "room-joined", G_CALLBACK(on_room_joined), self);
	g_signal_connect(active, "notify::sync-state", G_CALLBACK(on_account_state), self);
	g_signal_connect(active, "notify::error", G_CALLBACK(on_account_state), self);
	g_signal_connect(active, "notify::display-name", G_CALLBACK(on_account_state), self);
	g_signal_connect(active, "notify::avatar-mxc", G_CALLBACK(on_account_state), self);
}

/* The room list is another object now (sign-in, switch, demo). */
static void
on_rooms_changed(
	LatticeApp *app,
	gpointer    user_data
){
	LatticeGtkBackend *self;

	(void)app;
	self = user_data;
	watch_active(self);
	lattice_gtk_security_follow(self);
	lattice_gtk_video_clear(self);
	lattice_gtk_media_clear(self);
	lattice_gtk_sidebar_bind(self);
	lattice_gtk_accounts_refresh(self);
	lattice_gtk_tiles_foreach(self, lattice_gtk_chat_update_welcome);
	lattice_gtk_share_follow(self);
	lattice_gtk_background_follow(self);
}

static void
on_active_account(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	on_rooms_changed(NULL, user_data);
}

static void
on_sync_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;

	(void)object;
	(void)pspec;
	lattice_gtk_sidebar_update_status(self);
	if (self->closing || self->window == NULL)
		return;
	/* on a phone the conversation covers that line, and has it as well */
	lattice_gtk_tiles_foreach(self, lattice_gtk_chat_update_subtitle);
	if (lattice_gtk_threads_get_chat(self) != NULL)
		lattice_gtk_chat_update_subtitle(lattice_gtk_threads_get_chat(self));
}

static void
on_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;

	self = user_data;
	self->accounts_loading = FALSE;
	lattice_gtk_background_follow(self);
	if (self->window != NULL)
		lattice_gtk_sidebar_update_empty(self);
	if (!lattice_account_manager_load_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error) &&
	    self->window != NULL)
	{
		/* on Android an empty window would be all there is: ask again */
		if (self->system_key != NULL &&
		    lattice_account_manager_get_secret_store(LATTICE_ACCOUNT_MANAGER(source)) == NULL &&
		    g_list_model_get_n_items(lattice_account_manager_get_accounts(LATTICE_ACCOUNT_MANAGER(source))) > 0)
			lattice_gtk_locked_out_show(self, error);
		else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_gtk_toast(self, error->message);
	}
	on_rooms_changed(NULL, self);
#ifdef LATTICE_GTK_IOS
	lattice_gtk_push_accounts_loaded(self);
#endif
	if (error == NULL && self->sign_in_again && self->window != NULL)
	{
		self->sign_in_again = FALSE;
		lattice_gtk_login_again(self);
	}
}

/* Reads the accounts and signs them in; again after a failed unlock. */
void
lattice_gtk_accounts_load(
	LatticeGtkBackend *self
){
	/* until then nobody can tell whether there is an account: the empty
	 * pages do not ask to sign in */
	self->accounts_loading = TRUE;
	lattice_gtk_sidebar_update_empty(self);
	lattice_gtk_tiles_foreach(self, lattice_gtk_chat_update_welcome);
	lattice_account_manager_load_async(lattice_app_get_accounts(self->app), NULL, on_loaded, self);
}

/**
 * lattice_gtk_show_room:
 * @self: the backend
 * @account_id: (nullable): the account the room is meant for; %NULL or empty
 *   for the active one
 * @room_id: the room
 *
 * Opens @room_id as @account_id, which becomes the active account.  A room
 * that is not listed yet opens when it is.
 */
void
lattice_gtk_show_room(
	LatticeGtkBackend *self,
	const gchar       *account_id,
	const gchar       *room_id
){
	LatticeAccount *active = lattice_app_get_active_account(self->app);
	LatticeGtkChat *chat;
	g_autoptr(GError) error = NULL;

	if (account_id != NULL && *account_id != '\0' &&
	    (active == NULL || g_strcmp0(lattice_account_get_user_id(active), account_id) != 0) &&
	    !lattice_account_manager_set_active(lattice_app_get_accounts(self->app), account_id, &error))
	{
		/* signed out since: the room is not opened as somebody else */
		lattice_gtk_toast(self, error->message);
		return;
	}
	if (room_id == NULL || *room_id == '\0')
		return;
	/* the switch is told to the list at once, whatever else follows it */
	if (self->rooms != lattice_app_get_rooms(self->app))
		on_rooms_changed(self->app, self);
	chat = lattice_gtk_tiles_find(self, room_id);
	if (chat != NULL)
		lattice_gtk_tiles_focus(self, chat);
	else if (!lattice_gtk_sidebar_select_room(self, room_id))
	{
		g_free(self->pending_room);
		self->pending_room = g_strdup(room_id);
	}
}

/* app.open-room: a notification was activated. */
static void
on_action_open_room(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	LatticeGtkBackend *self;
	const gchar *account_id;
	const gchar *room_id;

	(void)action;
	self = user_data;
	g_variant_get(param, "(&s&s)", &account_id, &room_id);
	lattice_gtk_window_show(self, NULL);
	/* locked: the lock page is all there is to show */
	if (self->window != NULL && !lattice_gtk_is_locked(self))
		lattice_gtk_show_room(self, account_id, room_id);
}

/*
 * lattice_gtk_accounts_start:
 *
 * Follows the app's room list and active account; outside the demo,
 * installs the notifier and the passphrase prompt and loads the accounts.
 */
void
lattice_gtk_accounts_start(
	LatticeGtkBackend *self
){
	LatticeAccountManager *manager;
	LatticeGtkNotifier *notifier;
	LatticeGtkPrompt *prompt;
	static const GActionEntry actions[] = {
		{ "open-room", on_action_open_room, "(ss)", NULL, NULL, { 0 } },
	};

	g_action_map_add_action_entries(G_ACTION_MAP(self->adw_app), actions, G_N_ELEMENTS(actions), self);
	g_signal_connect_object(self->app, "rooms-changed", G_CALLBACK(on_rooms_changed), self, 0);
	g_signal_connect_object(self->app, "notify::active-account", G_CALLBACK(on_active_account), self, 0);
	g_signal_connect_object(self->app, "notify::sync-state", G_CALLBACK(on_sync_state), self, 0);
	g_signal_connect_object(self->app, "notify::sync-status", G_CALLBACK(on_sync_state), self, 0);
	g_signal_connect_object(self->app, "notify::sync-fraction", G_CALLBACK(on_sync_state), self, 0);
	if (lattice_app_get_demo(self->app))
		return;

	manager = lattice_app_get_accounts(self->app);
	notifier = g_object_new(LATTICE_TYPE_GTK_NOTIFIER, NULL);
	notifier->backend = self;
	self->notifier = G_OBJECT(notifier);
	lattice_app_set_notifier(self->app, LATTICE_NOTIFIER(notifier));
	prompt = g_object_new(LATTICE_TYPE_GTK_PROMPT, NULL);
	prompt->backend = self;
	self->prompt = G_OBJECT(prompt);
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(prompt));
	self->system_key = lattice_gtk_system_key_new(self);
	lattice_account_manager_set_system_key(manager, self->system_key);
	/* make gui-smoke: nothing reaches a keyring; the session lives in memory */
	if (self->smoke)
		lattice_account_manager_use_memory_secrets(manager);
	lattice_gtk_held_start(self);
#ifdef LATTICE_GTK_IOS
	/* before the first picture */
	lattice_media_set_heic_decoder(lattice_ios_heic_decode);
#endif
#if defined(LATTICE_GTK_IOS) || defined(__ANDROID__)
	lattice_gtk_push_start(self);
#endif
	lattice_gtk_accounts_load(self);
}

/* At the end of run(): the library keeps no pointer into the window. */
void
lattice_gtk_accounts_stop(
	LatticeGtkBackend *self
){
	lattice_gtk_held_stop(self);
#if defined(LATTICE_GTK_IOS) || defined(__ANDROID__)
	lattice_gtk_push_stop(self);
#endif
	if (self->notifier != NULL)
	{
		LATTICE_GTK_NOTIFIER(self->notifier)->backend = NULL;
		lattice_app_set_notifier(self->app, NULL);
	}
	if (self->prompt != NULL)
	{
		LATTICE_GTK_PROMPT(self->prompt)->backend = NULL;
		lattice_account_manager_set_secret_prompt(lattice_app_get_accounts(self->app), NULL);
	}
	g_clear_object(&self->notifier);
	g_clear_object(&self->prompt);
	lattice_account_manager_set_system_key(lattice_app_get_accounts(self->app), NULL);
	g_clear_object(&self->system_key);
	if (self->watched != NULL)
		g_signal_handlers_disconnect_by_data(self->watched, self);
	g_clear_object(&self->watched);
	g_clear_pointer(&self->pending_room, g_free);
	lattice_account_manager_stop_all(lattice_app_get_accounts(self->app));
}

/* ── signing out ─────────────────────────────────────────────────────── */

static void
on_logged_out(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	LatticeGtkBackend *self;

	self = user_data;
	if (!lattice_account_logout_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_gtk_toast(self, error->message);
	else
		lattice_gtk_toast(self, "Signed out");
}

static void
on_signout_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self;
	LatticeAccount *account;
	GtkWidget *check;

	self = user_data;
	if (g_strcmp0(response, "signout") != 0)
		return;
	account = g_object_get_data(G_OBJECT(dialog), "lattice-account");
	check = g_object_get_data(G_OBJECT(dialog), "lattice-delete");
	lattice_account_logout_async(account, gtk_check_button_get_active(GTK_CHECK_BUTTON(check)), NULL,
	                             on_logged_out, self);
}

static void
show_signout(
	LatticeGtkBackend *self,
	LatticeAccount    *account
){
	AdwDialog *dialog;
	GtkWidget *check;
	g_autofree gchar *label = lattice_account_get_label(account);
	g_autofree gchar *body = NULL;

	body = g_strdup_printf("lattice signs %s out on the server and forgets its sign-in on this computer.", label);
	dialog = adw_alert_dialog_new("Sign out?", body);
	check = gtk_check_button_new_with_label("Also delete this account's messages and keys stored here");
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), check);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "signout", "Sign out", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "signout", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-account", g_object_ref(account), g_object_unref);
	g_object_set_data(G_OBJECT(dialog), "lattice-delete", check);
	g_signal_connect(dialog, "response", G_CALLBACK(on_signout_response), self);
	adw_dialog_present(dialog, self->window);
}

/* ── profile ─────────────────────────────────────────────────────────── */

static void
on_profile_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_account_profile_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_gtk_toast(user_data, error->message);
	else
		lattice_gtk_toast(user_data, "Profile updated");
}

static void
on_name_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	LatticeGtkBackend *self;
	LatticeAccount *account;

	self = user_data;
	account = lattice_app_get_active_account(self->app);
	if (account != NULL)
		lattice_account_set_display_name_async(account, gtk_editable_get_text(GTK_EDITABLE(row)), NULL,
		                                       on_profile_done, self);
}

static void
on_avatar_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = lattice_gtk_file_fetch_finish(self, result, &error);

	(void)source;
	if (path != NULL && account != NULL)
		lattice_account_set_avatar_async(account, path, NULL, on_profile_done, self);
	else if (path == NULL && self->window != NULL)
		lattice_gtk_toast(self, error->message);
}

static void
on_avatar_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);

	if (file != NULL)
		lattice_gtk_file_fetch_async(file, on_avatar_fetched, user_data);
}

static void
on_avatar_clicked(
	GtkButton *button,
	gpointer   user_data
){
	g_autoptr(GtkFileDialog) chooser = gtk_file_dialog_new();

	(void)button;
	gtk_file_dialog_set_title(chooser, "Choose an avatar");
	lattice_gtk_file_dialog_avatar(chooser);
	gtk_file_dialog_open(chooser, GTK_WINDOW(LATTICE_GTK_BACKEND(user_data)->window), NULL, on_avatar_chosen,
	                     user_data);
}

/* The profile's Status row applied: shared with presence, or why not. */
static void
on_status_apply(
	AdwEntryRow       *row,
	LatticeGtkBackend *self
){
	g_autoptr(GError) error = NULL;

	if (lattice_app_set_status_message(self->app, gtk_editable_get_text(GTK_EDITABLE(row)), &error))
		lattice_gtk_toast(self, "Status set");
	else
		lattice_gtk_toast(self, error->message);
}

/*
 * lattice_gtk_profile_dialog:
 *
 * The active account's display name and avatar.  The avatar is stripped
 * of metadata by the library before upload.
 */
void
lattice_gtk_profile_dialog(
	LatticeGtkBackend *self
){
	LatticeAccount *account;
	AdwDialog *dialog;
	GtkWidget *toolbar;
	GtkWidget *page;
	GtkWidget *group;
	GtkWidget *name;
	GtkWidget *avatar_row;
	GtkWidget *button;

	account = lattice_app_get_active_account(self->app);
	if (account == NULL)
	{
		lattice_gtk_toast(self, "Sign in first");
		return;
	}
	dialog = adw_dialog_new();
	adw_dialog_set_title(dialog, "Profile");
	adw_dialog_set_content_width(dialog, 420);
	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	page = adw_preferences_page_new();
	group = adw_preferences_group_new();
	/* the user id as the homeserver gave it: text, never markup */
	lattice_gtk_group_set_title_plain(group, lattice_account_get_user_id(account));
	name = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(name), "Display name");
	gtk_editable_set_text(GTK_EDITABLE(name), lattice_account_get_display_name(account));
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(name), TRUE);
	g_signal_connect(name, "apply", G_CALLBACK(on_name_apply), self);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), name);
	avatar_row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(avatar_row), "Avatar");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(avatar_row), "Location and camera data are removed before upload");
	button = gtk_button_new_with_label("Choose\xe2\x80\xa6");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_signal_connect(button, "clicked", G_CALLBACK(on_avatar_clicked), self);
	adw_action_row_add_suffix(ADW_ACTION_ROW(avatar_row), button);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), avatar_row);
	/* the status, shared with presence (security.send_presence) */
	{
		GtkWidget *status = adw_entry_row_new();
		const gchar *current = lattice_account_get_status_message(account);

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(status), "Status");
		gtk_widget_add_css_class(status, "lattice-status-row");
		if (current != NULL)
			gtk_editable_set_text(GTK_EDITABLE(status), current);
		adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(status), TRUE);
		gtk_widget_set_tooltip_text(status, lattice_config_get_boolean(lattice_app_get_config(self->app),
		                                                              "security.send_presence")
		                            ? "Shared with your presence; empty clears it"
		                            : "Shared only with your presence: turn on security.send_presence "
		                              "in Preferences first");
		g_signal_connect(status, "apply", G_CALLBACK(on_status_apply), self);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), status);
	}
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), page);
	adw_dialog_set_child(dialog, toolbar);
	adw_dialog_present(dialog, self->window);
}

/* ── the account switcher ────────────────────────────────────────────── */

typedef void (*MenuFunc)(LatticeGtkBackend *self);

static void
popdown(
	LatticeGtkBackend *self
){
	gtk_menu_button_popdown(GTK_MENU_BUTTON(self->account_button));
}

static void
on_account_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;

	self = user_data;
	popdown(self);
	if (!lattice_account_manager_set_active(lattice_app_get_accounts(self->app),
	                                        g_object_get_data(G_OBJECT(button), "lattice-user"), &error))
		lattice_gtk_toast(self, error->message);
}

static void
on_menu_item(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self;
	MenuFunc func;

	self = user_data;
	popdown(self);
	func = (MenuFunc)g_object_get_data(G_OBJECT(button), "lattice-func");
	if (func != NULL)
		func(self);
}

static void
menu_sign_out(
	LatticeGtkBackend *self
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);

	if (account != NULL)
		show_signout(self, account);
}

static GtkWidget *
plain_button(
	const gchar *label,
	const gchar *icon
){
	GtkWidget *button;
	GtkWidget *content;

	content = adw_button_content_new();
	adw_button_content_set_label(ADW_BUTTON_CONTENT(content), label);
	adw_button_content_set_icon_name(ADW_BUTTON_CONTENT(content), icon);
	gtk_widget_set_halign(content, GTK_ALIGN_START);
	button = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(button), content);
	gtk_widget_add_css_class(button, "flat");
	return button;
}

static void
add_item(
	LatticeGtkBackend *self,
	GtkWidget         *box,
	const gchar       *label,
	const gchar       *icon,
	MenuFunc           func
){
	GtkWidget *button;

	button = plain_button(label, icon);
	g_object_set_data(G_OBJECT(button), "lattice-func", (gpointer)func);
	g_signal_connect(button, "clicked", G_CALLBACK(on_menu_item), self);
	gtk_box_append(GTK_BOX(box), button);
}

/*
 * fill_popover:
 *
 * The switcher's content, rebuilt each time it opens: one button per
 * account (plain-text labels: display names are untrusted), then the
 * account actions.  Signed-out accounts show their error.
 */
static void
fill_popover(
	GtkMenuButton *menu_button,
	gpointer       user_data
){
	LatticeGtkBackend *self;
	GtkWidget *popover;
	GtkWidget *box;
	GListModel *accounts;
	LatticeAccount *active;
	gboolean signed_in;
	guint i;

	self = user_data;
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	active = lattice_app_get_active_account(self->app);
	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		GtkWidget *button;
		GtkWidget *row;
		GtkWidget *avatar;
		GtkWidget *text;
		GtkWidget *name;
		GtkWidget *sub;
		const gchar *error;

		row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		/* initials until the picture arrives */
		avatar = adw_avatar_new(28, lattice_account_get_display_name(account), TRUE);
		lattice_gtk_media_load_avatar(self, avatar, lattice_account_get_avatar_mxc(account));
		gtk_box_append(GTK_BOX(row), avatar);
		text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		name = gtk_label_new(lattice_account_get_display_name(account));
		gtk_label_set_xalign(GTK_LABEL(name), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
		gtk_box_append(GTK_BOX(text), name);
		error = lattice_account_get_error(account);
		sub = gtk_label_new(error != NULL ? error : lattice_account_get_user_id(account));
		gtk_label_set_xalign(GTK_LABEL(sub), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(sub, "dim-label");
		gtk_widget_add_css_class(sub, "caption");
		gtk_box_append(GTK_BOX(text), sub);
		gtk_widget_set_hexpand(text, TRUE);
		gtk_box_append(GTK_BOX(row), text);
		if (account == active)
			gtk_box_append(GTK_BOX(row), gtk_image_new_from_icon_name("object-select-symbolic"));
		button = gtk_button_new();
		gtk_button_set_child(GTK_BUTTON(button), row);
		gtk_widget_add_css_class(button, "flat");
		g_object_set_data_full(G_OBJECT(button), "lattice-user", g_strdup(lattice_account_get_user_id(account)),
		                       g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_account_clicked), self);
		gtk_box_append(GTK_BOX(box), button);
	}
	if (g_list_model_get_n_items(accounts) > 0)
		gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

	signed_in = active != NULL && lattice_account_get_signed_in(active);
	add_item(self, box, "Add account\xe2\x80\xa6", "list-add-symbolic", lattice_gtk_login_show);
	if (signed_in)
	{
		add_item(self, box, "Profile\xe2\x80\xa6", "avatar-default-symbolic", lattice_gtk_profile_dialog);
		add_item(self, box, "Security & Privacy\xe2\x80\xa6", "channel-secure-symbolic", lattice_gtk_security_show);
		add_item(self, box, "Account settings\xe2\x80\xa6", "emblem-system-symbolic", lattice_gtk_account_admin_show);
		add_item(self, box, "App lock\xe2\x80\xa6", "system-lock-screen-symbolic", lattice_gtk_lock_settings_show);
		gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
		add_item(self, box, "New room\xe2\x80\xa6", "list-add-symbolic", lattice_gtk_create_room_show);
		add_item(self, box, "New space\xe2\x80\xa6", "view-grid-symbolic", lattice_gtk_create_space_show);
		add_item(self, box, "Start a direct chat\xe2\x80\xa6", "mail-send-symbolic", lattice_gtk_start_dm_show);
		add_item(self, box, "Join a room\xe2\x80\xa6", "go-jump-symbolic", lattice_gtk_join_room_show);
		{
			GtkWidget *button = plain_button("Explore public rooms\xe2\x80\xa6", "system-search-symbolic");

			g_signal_connect_swapped(button, "clicked", G_CALLBACK(popdown), self);
			g_signal_connect_swapped(button, "clicked", G_CALLBACK(lattice_gtk_directory_show), self);
			gtk_box_append(GTK_BOX(box), button);
		}
	}
	if (active != NULL)
	{
		gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
		add_item(self, box, "Sign out\xe2\x80\xa6", "system-log-out-symbolic", menu_sign_out);
	}
	popover = gtk_popover_new();
	gtk_widget_add_css_class(popover, "menu");
	gtk_popover_set_child(GTK_POPOVER(popover), lattice_gtk_touch_menu_child(self->window, box));
	gtk_menu_button_set_popover(menu_button, popover);
}

/*
 * update_face:
 *
 * The switcher's face: the active account's avatar (initials until the
 * picture arrives, or without one), or a generic icon with no account.
 * Runs on every change of the account's state: a picture is asked for when
 * it is another one, never while it is on its way, and one that failed
 * again only once the account came back online.
 */
static void
update_face(
	LatticeGtkBackend *self,
	LatticeAccount    *active
){
	GtkMenuButton *button = GTK_MENU_BUTTON(self->account_button);
	GtkWidget *avatar = gtk_menu_button_get_child(button);
	const gchar *mxc;
	gboolean online;
	gboolean away;

	if (active == NULL)
	{
		if (avatar != NULL || gtk_menu_button_get_icon_name(button) == NULL)
			gtk_menu_button_set_icon_name(button, "system-users-symbolic");
		return;
	}
	if (avatar == NULL || !ADW_IS_AVATAR(avatar))
	{
		avatar = adw_avatar_new(24, NULL, TRUE);
		gtk_menu_button_set_child(button, avatar);
	}
	adw_avatar_set_text(ADW_AVATAR(avatar), lattice_account_get_display_name(active));
	mxc = lattice_account_get_avatar_mxc(active);
	/* "away": the account was not online at some time since the last try
	 * (the homeserver answers while the first sync is taken in, too) */
	online = lattice_account_get_sync_state(active) == LATTICE_SYNC_STATE_ONLINE ||
	         lattice_account_get_sync_state(active) == LATTICE_SYNC_STATE_SYNCING;
	away = !online || g_object_get_data(G_OBJECT(avatar), "lattice-face-away") != NULL;
	g_object_set_data(G_OBJECT(avatar), "lattice-face-away", GINT_TO_POINTER(away));
	if (g_strcmp0(mxc, g_object_get_data(G_OBJECT(avatar), "lattice-face-mxc")) == 0 &&
	    (mxc == NULL || lattice_gtk_media_get_load_state(avatar) != LATTICE_GTK_LOAD_FAILED || !online || !away))
		return;
	g_object_set_data(G_OBJECT(avatar), "lattice-face-away", GINT_TO_POINTER(!online));
	g_object_set_data_full(G_OBJECT(avatar), "lattice-face-mxc", g_strdup(mxc), g_free);
	/* without the key a picture still on its way is not drawn over this one */
	g_object_set_data(G_OBJECT(avatar), "lattice-media-key", NULL);
	adw_avatar_set_custom_image(ADW_AVATAR(avatar), NULL);
	lattice_gtk_media_load_avatar(self, avatar, mxc);
}

/**
 * lattice_gtk_accounts_avatar_failed:
 * @self: the backend
 * @avatar: an avatar whose picture did not arrive
 *
 * The account may have come online while the switcher's picture was still
 * failing: nothing else would ask for it again then.
 */
void
lattice_gtk_accounts_avatar_failed(
	LatticeGtkBackend *self,
	GtkWidget         *avatar
){
	if (self->account_button != NULL &&
	    gtk_menu_button_get_child(GTK_MENU_BUTTON(self->account_button)) == avatar)
		update_face(self, lattice_app_get_active_account(self->app));
}

/* The active account changed, or something about it did. */
void
lattice_gtk_accounts_refresh(
	LatticeGtkBackend *self
){
	LatticeAccount *active;
	g_autofree gchar *tooltip = NULL;

	if (self->account_button == NULL)
		return;
	active = lattice_app_get_active_account(self->app);
	tooltip = (active != NULL) ? lattice_account_get_label(active) : g_strdup("Accounts");
	gtk_widget_set_tooltip_text(self->account_button, tooltip);
	update_face(self, active);
	lattice_gtk_sidebar_update_status(self);
}

GtkWidget *
lattice_gtk_account_button_new(
	LatticeGtkBackend *self
){
	self->account_button = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(self->account_button), "system-users-symbolic");
	gtk_menu_button_set_create_popup_func(GTK_MENU_BUTTON(self->account_button), fill_popover, self, NULL);
	gtk_widget_set_tooltip_text(self->account_button, "Accounts");
	return self->account_button;
}

/* ── make gui-smoke: the switcher's face ─────────────────────────────── */

/* How long one step may take. */
#define FACE_STEP_US (15 * G_USEC_PER_SEC)

typedef enum
{
	FACE_INITIALS,   /* an account without a picture */
	FACE_PICTURE,    /* a picture was set, and arrived */
	FACE_REMOVED,    /* it was removed */
	FACE_SWITCHED,   /* another account is the active one */
	FACE_DONE
} FaceStep;

typedef struct
{
	LatticeGtkBackend *backend;
	FaceStep           step;
	gint64             since;
} FaceSmoke;

/* Whether the button shows what @step expects; says so when it does. */
static gboolean
face_reached(
	FaceSmoke *smoke
){
	GtkWidget *face = gtk_menu_button_get_child(GTK_MENU_BUTTON(smoke->backend->account_button));
	LatticeAccount *active = lattice_app_get_active_account(smoke->backend->app);
	static const gchar *const names[] = { "initials", "picture", "removed", "switched" };
	gboolean picture;

	if (active == NULL || face == NULL || !ADW_IS_AVATAR(face))
		return FALSE;
	picture = adw_avatar_get_custom_image(ADW_AVATAR(face)) != NULL;
	if (picture != (smoke->step == FACE_PICTURE) || lattice_account_get_display_name(active) == NULL ||
	    g_strcmp0(adw_avatar_get_text(ADW_AVATAR(face)), lattice_account_get_display_name(active)) != 0 ||
	    /* the user id stands in until the profile is there */
	    g_str_has_prefix(lattice_account_get_display_name(active), "@") ||
	    g_str_has_prefix(lattice_account_get_user_id(active), "@bob:") != (smoke->step == FACE_SWITCHED))
		return FALSE;
	/* until the server said so, the account still has the old picture */
	if (smoke->step == FACE_REMOVED && lattice_account_get_avatar_mxc(active) != NULL)
		return FALSE;
	g_print("gui-smoke: face: %s: %s, \"%s\"\n", names[smoke->step], picture ? "a picture" : "initials",
	        adw_avatar_get_text(ADW_AVATAR(face)));
	return TRUE;
}

static void
on_face_profile(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_account_profile_finish(LATTICE_ACCOUNT(source), result, &error))
		g_print("gui-smoke: face: the profile was not changed: %s\n", error->message);
}

static void
on_face_second(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeGtkBackend) self = user_data;
	LatticeAccount *account = LATTICE_ACCOUNT(source);
	g_autoptr(GError) error = NULL;

	if (!lattice_account_login_finish(account, result, &error) ||
	    !lattice_account_manager_set_active(lattice_app_get_accounts(self->app),
	                                        lattice_account_get_user_id(account), &error))
		g_print("gui-smoke: face: no second account: %s\n", error->message);
}

/* What leads to the next step. */
static void
face_next(
	FaceSmoke *smoke
){
	LatticeGtkBackend *self = smoke->backend;
	LatticeAccount *active = lattice_app_get_active_account(self->app);

	smoke->step++;
	smoke->since = g_get_monotonic_time();
	if (smoke->step == FACE_PICTURE)
		lattice_account_set_avatar_async(active, g_getenv("LATTICE_GUI_SMOKE_FACE"), NULL, on_face_profile, NULL);
	else if (smoke->step == FACE_REMOVED)
		lattice_account_set_avatar_async(active, NULL, NULL, on_face_profile, NULL);
	else if (smoke->step == FACE_SWITCHED)
	{
		g_autoptr(GError) error = NULL;
		LatticeAccount *second = lattice_account_manager_new_account(lattice_app_get_accounts(self->app),
		                                                             g_getenv("LATTICE_GUI_SMOKE_SERVER"), &error);

		if (second == NULL)
			g_print("gui-smoke: face: no second account: %s\n", error->message);
		else
			lattice_account_login_password_async(second, "bob", "battery staple", NULL, on_face_second,
			                                     g_object_ref(self));
	}
}

static gboolean
face_tick(
	gpointer user_data
){
	FaceSmoke *smoke = user_data;

	/* what the account's signals do, more often: a picture on its way must
	 * not be asked for again (the mock homeserver counts) */
	lattice_gtk_accounts_refresh(smoke->backend);
	if (face_reached(smoke))
		face_next(smoke);
	else if (g_get_monotonic_time() - smoke->since > FACE_STEP_US)
	{
		g_print("gui-smoke: face: step %d was not reached\n", (gint)smoke->step);
		smoke->step = FACE_DONE;
	}
	if (smoke->step != FACE_DONE)
		return G_SOURCE_CONTINUE;
	g_application_quit(G_APPLICATION(smoke->backend->adw_app));
	g_free(smoke);
	return G_SOURCE_REMOVE;
}

/**
 * lattice_gtk_accounts_smoke_face:
 * @self: the backend, signed in to the mock homeserver
 *
 * `make gui-smoke` (LATTICE_GUI_SMOKE_FACE=picture.png): the account
 * button through an account without a picture, one set, one removed and
 * another account; prints what it shows, and quits.
 */
void
lattice_gtk_accounts_smoke_face(
	LatticeGtkBackend *self
){
	FaceSmoke *smoke = g_new0(FaceSmoke, 1);

	smoke->backend = self;
	smoke->since = g_get_monotonic_time();
	g_timeout_add(5, face_tick, smoke);
}

/* ── make gui-smoke: what waits for the first use ────────────────────── */

static void
on_smoke_animations(
	GtkSettings *settings,
	GParamSpec  *pspec,
	gpointer     user_data
){
	gboolean on = TRUE;

	(void)pspec;
	g_object_get(settings, "gtk-enable-animations", &on, NULL);
	g_string_append(user_data, on ? " on" : " off");
}

/* the composer's emoji button under @widget, or NULL */
static GtkWidget *
smoke_find_emoji_button(
	GtkWidget *widget
){
	GtkWidget *child;
	GtkWidget *found = NULL;

	if (GTK_IS_MENU_BUTTON(widget) &&
	    g_strcmp0(gtk_menu_button_get_icon_name(GTK_MENU_BUTTON(widget)), "face-smile-symbolic") == 0)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL;
	     child = gtk_widget_get_next_sibling(child))
		found = smoke_find_emoji_button(child);
	return found;
}

/* The page for "no room open", as it is with the accounts opened or not. */
static void
smoke_print_page(
	LatticeGtkBackend *self,
	gboolean           loading
){
	const gchar *text;

	self->accounts_loading = loading;
	lattice_gtk_chat_update_welcome(self->chat);
	text = adw_status_page_get_description(ADW_STATUS_PAGE(self->chat->welcome));
	g_print("gui-smoke: accounts %s: page %s, %s\n", loading ? "loading" : "opened",
	        self->chat->home_stack != NULL ? gtk_stack_get_visible_child_name(GTK_STACK(self->chat->home_stack)) : "-",
	        text != NULL && g_str_has_prefix(text, "Opening your accounts") ? "says so" : "says nothing of it");
}

/**
 * lattice_gtk_accounts_smoke_start:
 * @self: the backend, signed in, with a room open
 *
 * make gui-smoke: what a start shows and what it puts off.  The page
 * while the accounts are being opened and after; the question for the
 * passphrase, which turns animations off for itself alone; the emoji
 * chooser, which is made when its button is first pressed.
 */
void
lattice_gtk_accounts_smoke_start(
	LatticeGtkBackend *self
){
	GtkSettings *settings = gtk_settings_get_default();
	g_autoptr(GString) seen = g_string_new(NULL);
	g_autoptr(LatticeSecretPrompt) prompt = g_object_new(LATTICE_TYPE_GTK_PROMPT, NULL);
	GtkWidget *emoji = smoke_find_emoji_button(self->window);
	AdwDialog *dialog;
	gboolean before = FALSE;
	gulong id;

	smoke_print_page(self, TRUE);
	LATTICE_GTK_PROMPT(prompt)->backend = self;
	id = g_signal_connect(settings, "notify::gtk-enable-animations", G_CALLBACK(on_smoke_animations), seen);
	lattice_secret_prompt_ask_passphrase_async(prompt, "gui-smoke", NULL, FALSE, NULL, NULL, NULL);
	g_signal_handler_disconnect(settings, id);
	dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
	g_print("gui-smoke: passphrase question %s, animations%s\n", dialog != NULL ? "shown" : "NOT SHOWN", seen->str);
	if (dialog != NULL)
		adw_dialog_close(dialog);
	smoke_print_page(self, FALSE);

	if (emoji == NULL)
	{
		g_print("gui-smoke: no emoji button\n");
		return;
	}
	before = gtk_menu_button_get_popover(GTK_MENU_BUTTON(emoji)) != NULL;
	gtk_menu_button_popup(GTK_MENU_BUTTON(emoji));
	g_print("gui-smoke: emoji chooser %s at the start, %s once asked for\n", before ? "MADE" : "not made",
	        gtk_menu_button_get_popover(GTK_MENU_BUTTON(emoji)) != NULL ? "made" : "NOT MADE");
	gtk_menu_button_popdown(GTK_MENU_BUTTON(emoji));
}
