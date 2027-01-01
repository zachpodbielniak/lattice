/* lattice-gtk-background.c - lattice on Android while it is not on the screen
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Android stops an app soon after it left the screen, and takes its network
 * away.  With ui.background lattice tells it to go on: a foreground service,
 * for which Android shows a quiet notification.  The accounts then stay
 * connected in this same process, which holds the opened keys; there is no
 * daemon to start, and none could open them, as the user's finger does.
 *
 *   start    once an account is signed in and the window is in front:
 *            Android refuses it later
 *   woken    now and then while the phone sleeps: each account asks its
 *            server on a new connection
 *   recents  the user swipes lattice away: the window goes, the process
 *            stays, and the window comes back on a new surface
 *   quit     the service ends with lattice
 *
 * After Android killed the app, or the phone was switched off, the user
 * opens and unlocks lattice once: the keys are not to be had without them.
 *
 * The user is asked for two things: to allow notifications, and, once, to
 * exempt lattice from Android's battery saving, which else holds messages
 * back when the phone lies still for long.
 *
 * On other systems nothing here does anything.
 */

#include "lattice-gtk-private.h"

#ifdef __ANDROID__

#include <libredroid-background.h>
#include <libredroid-notification.h>

/* after the window came to the front: its questions do not meet the
 * fingerprint's, nor does Android start a service for a window it still
 * brings up */
#define SETTLE_MS (1500)
/* what a tapped notification does: "open-room ACCOUNT ROOM" or this */
#define ACTION_SHOW "show-window"
#define ACTION_ROOM "open-room"
/* in lattice's own folder: the battery question was asked */
#define ASKED_FILE "battery-asked"

struct _LatticeGtkBackground
{
	LatticeGtkBackend *backend;
	GCancellable      *cancel;
	guint              settle_id;
	gboolean           running;       /* Android was told */
	gboolean           asking;        /* a question is on the screen, or was in this run */
};

static void tell_android(LatticeGtkBackground *bg);

static gboolean
is_wanted(
	LatticeGtkBackground *bg
){
	return lattice_config_get_boolean(lattice_app_get_config(bg->backend->app), "ui.background") &&
	       !lattice_app_get_demo(bg->backend->app);
}

/* an account that has something to stay connected for */
static gboolean
has_account(
	LatticeGtkBackground *bg
){
	GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(bg->backend->app));
	guint i;

	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		if (lattice_account_get_signed_in(account))
			return TRUE;
	}
	return FALSE;
}

/* ── what the user has to allow ──────────────────────────────────────── */

static gchar *
asked_path(
	LatticeGtkBackground *bg
){
	return g_build_filename(lattice_account_manager_get_data_dir(lattice_app_get_accounts(bg->backend->app)),
	                        ASKED_FILE, NULL);
}

static void
on_marked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	/* asked again at the next start, then */
	if (!g_file_replace_contents_finish(G_FILE(source), result, NULL, &error))
		g_message("the battery question will be asked again: %s", error->message);
}

/* Whether it was asked before; the first time it is asked now. */
static void
on_asked_known(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackground *bg;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), result, &error);

	/* gone meanwhile: user_data is, too */
	if (info != NULL || !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
		return;
	bg = user_data;
	if (!lattice_gtk_window_in_use(bg->backend) ||
	    libredroid_background_is_unrestricted(GTK_WINDOW(bg->backend->window)))
	{
		bg->asking = FALSE;
		return;
	}
	g_file_replace_contents_async(G_FILE(source), "1\n", 2, NULL, FALSE, G_FILE_CREATE_PRIVATE, NULL, on_marked, NULL);
	libredroid_background_ask_unrestricted(GTK_WINDOW(bg->backend->window));
}

static void
on_notifications_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeGtkBackground *bg = self->background;
	g_autofree gchar *path = NULL;
	g_autoptr(GFile) file = NULL;

	/* without them lattice still stays connected; the service began before
	 * they were allowed, and its notification was not shown */
	if (libredroid_request_permission_finish(GTK_WINDOW(source), result, NULL) && bg != NULL && bg->running &&
	    self->window != NULL)
		tell_android(bg);
	if (bg != NULL)
	{
		path = asked_path(bg);
		file = g_file_new_for_path(path);
		g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT,
		                        bg->cancel, on_asked_known, bg);
	}
	g_object_unref(self);
}

/* ── the service ─────────────────────────────────────────────────────── */

static void
on_woken(
	gpointer user_data
){
	LatticeGtkBackground *bg = user_data;

	lattice_app_check_connection(bg->backend->app);
}

static void
stop(
	LatticeGtkBackground *bg
){
	if (!bg->running)
		return;
	bg->running = FALSE;
	libredroid_background_stop();
	if (bg->backend->app != NULL)
		lattice_app_set_stays_connected(bg->backend->app, FALSE);
}

/* Starts the service, or shows its notification again. */
static void
tell_android(
	LatticeGtkBackground *bg
){
	LatticeGtkBackend *self = bg->backend;
	g_autoptr(GError) error = NULL;

	if (libredroid_background_start(GTK_WINDOW(self->window), "Connected",
	                                "New messages arrive while lattice is closed", on_woken, bg, &error))
	{
		bg->running = TRUE;
		lattice_app_set_stays_connected(self->app, TRUE);
	}
	else
		/* once more when the window is in front again */
		g_message("lattice cannot stay connected in the background: %s", error->message);
}

/* The accounts, the option or the window changed, and it has settled. */
static gboolean
on_settled(
	gpointer user_data
){
	LatticeGtkBackground *bg = user_data;
	LatticeGtkBackend *self = bg->backend;

	bg->settle_id = 0;
	/* the accounts are still being read: this comes again */
	if (self->accounts_loading || self->window == NULL || self->closing)
		return G_SOURCE_REMOVE;
	if (!is_wanted(bg) || !has_account(bg))
	{
		stop(bg);
		return G_SOURCE_REMOVE;
	}
	/* Android starts it only for an app that is on the screen */
	if (!lattice_gtk_window_in_front(self->window))
		return G_SOURCE_REMOVE;
	if (!bg->running)
		tell_android(bg);
	if (!bg->asking && lattice_gtk_window_in_use(self))
	{
		bg->asking = TRUE;
		libredroid_request_permission_async(GTK_WINDOW(self->window), "notifications", NULL,
		                                    on_notifications_answer, g_object_ref(self));
	}
	return G_SOURCE_REMOVE;
}

static void
settle_later(
	LatticeGtkBackground *bg
){
	g_clear_handle_id(&bg->settle_id, g_source_remove);
	bg->settle_id = g_timeout_add(SETTLE_MS, on_settled, bg);
}

static void
on_front(
	GObject    *source,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;

	(void)source;
	(void)pspec;
	if (self->background != NULL && self->window != NULL && lattice_gtk_window_in_front(self->window))
		settle_later(self->background);
}

/* ── notifications ───────────────────────────────────────────────────── */

static void
on_tapped(
	const gchar *action,
	gpointer     user_data
){
	LatticeGtkBackend *self = user_data;
	g_auto(GStrv) words = g_strsplit(action != NULL ? action : "", " ", 3);

	if (self->adw_app == NULL)
		return;
	if (g_strcmp0(words[0], ACTION_ROOM) == 0 && g_strv_length(words) == 3)
		g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), ACTION_ROOM,
		                               g_variant_new("(ss)", words[1], words[2]));
	else
		g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), ACTION_SHOW, NULL);
}

/*
 * lattice_gtk_background_notify:
 * @id: a later one with the same id replaces it
 * @account_id: (nullable): the account and
 * @room_id: (nullable): the room that a tap opens; without them it opens
 *   lattice as it is
 * @urgent: whether it is about the user, or a call: a channel of its own in
 *   Android's settings, so that it can sound different
 */
gboolean
lattice_gtk_background_notify(
	const gchar  *id,
	const gchar  *title,
	const gchar  *body,
	const gchar  *account_id,
	const gchar  *room_id,
	gboolean      urgent,
	GError      **error
){
	g_autofree gchar *action = room_id != NULL && account_id != NULL
	                           ? g_strdup_printf(ACTION_ROOM " %s %s", account_id, room_id) : g_strdup(ACTION_SHOW);
	LibredroidNotification n = { 0 };

	n.id = id;
	n.title = title;
	n.text = body;
	n.action = action;
	n.channel = urgent ? "urgent" : "messages";
	n.channel_name = urgent ? "Mentions and calls" : "Messages";
	n.urgent = urgent;
	return libredroid_notification_show(&n, error);
}

void
lattice_gtk_background_withdraw(
	const gchar *id
){
	libredroid_notification_withdraw(id);
}

/* ── the backend's side ──────────────────────────────────────────────── */

/* Android closed the window: it was removed from the recent apps.  The
 * process may go on, for the service or a call, and so does the window,
 * hidden, until lattice is opened again. */
static void
on_force_close(
	GtkWindow *window,
	gpointer   user_data
){
	lattice_gtk_window_hide(user_data);
	gtk_window_set_hide_on_close(window, TRUE);
}

static void
after_force_close(
	GtkWindow *window,
	gpointer   user_data
){
	(void)user_data;
	/* Quit closes it for good */
	gtk_window_set_hide_on_close(window, FALSE);
}

/* The option: at once.  Turned on by hand, it asks again for what is missing. */
static void
on_option(
	LatticeGtkBackground *bg
){
	if (is_wanted(bg) && lattice_gtk_window_in_use(bg->backend) &&
	    !libredroid_background_is_unrestricted(GTK_WINDOW(bg->backend->window)))
		libredroid_background_ask_unrestricted(GTK_WINDOW(bg->backend->window));
	settle_later(bg);
}

void
lattice_gtk_background_start(
	LatticeGtkBackend *self
){
	LatticeGtkBackground *bg;

	if (self->background != NULL || self->window == NULL)
		return;
	bg = g_new0(LatticeGtkBackground, 1);
	bg->backend = self;
	bg->cancel = g_cancellable_new();
	self->background = bg;
	g_signal_connect_swapped(lattice_app_get_config(self->app), "changed::ui.background", G_CALLBACK(on_option), bg);
	g_signal_connect(self->window, "force-close", G_CALLBACK(on_force_close), self);
	g_signal_connect_after(self->window, "force-close", G_CALLBACK(after_force_close), self);
	lattice_gtk_window_follow_front(self->window, G_CALLBACK(on_front), self);
	libredroid_notification_listen(GTK_WINDOW(self->window), on_tapped, self);
	settle_later(bg);
}

void
lattice_gtk_background_follow(
	LatticeGtkBackend *self
){
	if (self->background != NULL)
		settle_later(self->background);
}

void
lattice_gtk_background_teardown(
	LatticeGtkBackend *self
){
	LatticeGtkBackground *bg = g_steal_pointer(&self->background);

	if (bg == NULL)
		return;
	stop(bg);
	g_cancellable_cancel(bg->cancel);
	g_object_unref(bg->cancel);
	g_clear_handle_id(&bg->settle_id, g_source_remove);
	g_signal_handlers_disconnect_by_data(lattice_app_get_config(self->app), bg);
	g_free(bg);
}

/* Whether lattice stays connected out of sight. */
gboolean
lattice_gtk_background_is_running(
	LatticeGtkBackend *self
){
	return self->background != NULL && self->background->running;
}

#else /* !__ANDROID__ */

gboolean
lattice_gtk_background_is_running(
	LatticeGtkBackend *self
){
	(void)self;
	return FALSE;
}

void
lattice_gtk_background_start(
	LatticeGtkBackend *self
){
	(void)self;
}

void
lattice_gtk_background_follow(
	LatticeGtkBackend *self
){
	(void)self;
}

void
lattice_gtk_background_teardown(
	LatticeGtkBackend *self
){
	(void)self;
}

#endif
