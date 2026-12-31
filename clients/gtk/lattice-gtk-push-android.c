/* lattice-gtk-push-android.c - new messages while lattice does not run, on Android
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Android ends lattice now and then, and after a restart of the phone nothing
 * starts it: the keys want the user's finger.  With `notifications.push`
 * another app, the UnifiedPush distributor (ntfy, say), is told by its server
 * that a message came, and wakes a small part of lattice, which shows "New
 * message" (libredroid-push.h).  It reads nothing and opens nothing.
 *
 *   option on   the distributor gives an address, and each account's
 *               homeserver is told it (lattice_account_set_unified_push_async())
 *   running     a message that comes makes lattice ask its servers at once; it
 *               tells of it itself, with the names it knows
 *   muted       a room muted on this device is left out on the phone: nobody
 *               else is told which they are
 *   option off  the homeservers and the distributor forget the address
 *
 * On other systems this file is empty.
 */

#include "lattice-gtk-private.h"

#ifdef __ANDROID__

#include <libredroid-push.h>

/* after the questions that lattice-gtk-background.c has */
#define SETTLE_MS (3000)
/* on an account: the address its homeserver was told, or is being told */
#define TOLD "lattice-push-told"

struct _LatticeGtkPush
{
	LatticeGtkBackend *backend;      /* NULL once it is over */
	GCancellable      *cancellable;
	gchar             *endpoint;
	guint              settle_id;
	gboolean           started;      /* the distributor was asked in this run */
	gboolean           by_hand;      /* the user just turned it on: say what is wrong */
};

typedef struct
{
	LatticeGtkPush *push;
	gchar          *endpoint;        /* NULL: it was to be forgotten */
} Telling;

static void
push_free(
	gpointer data
){
	LatticeGtkPush *push = data;

	g_object_unref(push->cancellable);
	g_free(push->endpoint);
}

static LatticeConfig *
push_config(
	LatticeGtkPush *push
){
	return lattice_app_get_config(push->backend->app);
}

static gboolean
is_wanted(
	LatticeGtkPush *push
){
	return lattice_config_get_boolean(push_config(push), "notifications.push") &&
	       lattice_config_get_boolean(push_config(push), "notifications.enabled") &&
	       !lattice_app_get_demo(push->backend->app);
}

/* Something is wrong: said once, after the user asked for it; else logged. */
static void
complain(
	LatticeGtkPush *push,
	const gchar    *what
){
	g_message("push: %s", what);
	if (push->by_hand && push->backend->window != NULL)
		lattice_gtk_toast(push->backend, what);
	push->by_hand = FALSE;
}

static void
for_each_account(
	LatticeGtkPush *push,
	void          (*func)(LatticeGtkPush *push, LatticeAccount *account)
){
	GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(push->backend->app));
	guint i;

	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		func(push, account);
	}
}

/* ── the homeservers ─────────────────────────────────────────────────── */

static void
on_told(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Telling *telling = user_data;
	LatticeGtkPush *push = telling->push;
	g_autoptr(GError) error = NULL;

	if (!lattice_account_pusher_finish(LATTICE_ACCOUNT(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		/* once more when the account is online again */
		if (telling->endpoint != NULL && g_strcmp0(g_object_get_data(source, TOLD), telling->endpoint) == 0)
			g_object_set_data(source, TOLD, NULL);
		if (push->backend != NULL)
			complain(push, error->message);
	}
	g_free(telling->endpoint);
	g_free(telling);
	g_rc_box_release_full(push, push_free);
}

static void
tell(
	LatticeGtkPush *push,
	LatticeAccount *account,
	const gchar    *endpoint
){
	g_autofree gchar *gateway = lattice_config_get_string(push_config(push), "notifications.push_gateway");
	Telling *telling = g_new0(Telling, 1);

	telling->push = g_rc_box_acquire(push);
	telling->endpoint = g_strdup(endpoint);
	g_object_set_data_full(G_OBJECT(account), TOLD, g_strdup(endpoint), g_free);
	lattice_account_set_unified_push_async(account, endpoint, gateway, "Android", push->cancellable, on_told, telling);
}

static void
tell_endpoint(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	if (push->endpoint == NULL || !is_wanted(push) || !lattice_account_get_signed_in(account) ||
	    lattice_account_get_sync_state(account) != LATTICE_SYNC_STATE_ONLINE ||
	    g_strcmp0(g_object_get_data(G_OBJECT(account), TOLD), push->endpoint) == 0)
		return;
	tell(push, account, push->endpoint);
}

static void
tell_the_end(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	if (lattice_account_get_signed_in(account) && g_object_get_data(G_OBJECT(account), TOLD) != NULL)
		tell(push, account, NULL);
}

static void
forget_told(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	(void)push;
	g_object_set_data(G_OBJECT(account), TOLD, NULL);
}

/* ── the distributor ─────────────────────────────────────────────────── */

static void
on_endpoint(
	const gchar *endpoint,
	const gchar *problem,
	gpointer     user_data
){
	LatticeGtkPush *push = user_data;

	if (push->backend == NULL)
		return;
	if (endpoint != NULL)
	{
		g_set_str(&push->endpoint, endpoint);
		for_each_account(push, tell_endpoint);
	}
	else if (g_strcmp0(problem, "NO_DISTRIBUTOR") == 0)
		complain(push, "Push needs a UnifiedPush app on this phone: install ntfy, for example, and turn push on again");
	else if (g_strcmp0(problem, "NOT_CHOSEN") == 0)
		complain(push, "No push app was chosen");
	else if (g_strcmp0(problem, "NETWORK") == 0)
		complain(push, "The push app has no connection to its server");
	else if (g_strcmp0(problem, "ACTION_REQUIRED") == 0)
		complain(push, "Open your push app: it needs something from you first");
	else
		complain(push, "The push app does not take lattice");
}

/* A server says there is something new.  What it says is not read: lattice
 * asks its own servers.  When it could not, the notification is shown. */
static gboolean
on_message(
	const gchar *message,
	gpointer     user_data
){
	LatticeGtkPush *push = user_data;
	LatticeGtkBackend *self = push->backend;
	GListModel *accounts;
	guint i;

	(void)message;
	if (self == NULL)
		return FALSE;
	/* out of sight and without the service Android gives no network */
	if (!lattice_gtk_background_is_running(self) &&
	    (self->window == NULL || !lattice_gtk_window_in_front(self->window)))
		return FALSE;
	accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		if (lattice_account_get_signed_in(account))
		{
			lattice_app_check_connection(self->app);
			return TRUE;
		}
	}
	return FALSE;
}

/* The rooms that are muted on this device, one way or the other. */
static GStrv
muted_rooms(
	LatticeGtkPush *push
){
	GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(push->backend->app));
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
	g_auto(GStrv) spaces = lattice_config_get_string_list(push_config(push), "notifications.muted_spaces");
	guint i;
	guint j;
	guint k;

	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		LatticeRoomListModel *rooms = lattice_account_get_rooms(account);
		g_autoptr(GListModel) list = rooms != NULL ? lattice_room_list_model_list_rooms(rooms) : NULL;

		for (j = 0; list != NULL && j < g_list_model_get_n_items(list); j++)
		{
			g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(list, j);
			const gchar *room_id = lattice_room_list_item_get_room_id(item);
			gboolean muted = lattice_app_get_room_muted(push->backend->app, room_id);

			for (k = 0; !muted && spaces != NULL && spaces[k] != NULL; k++)
				muted = lattice_room_list_model_room_in_space(rooms, room_id, spaces[k]);
			/* with the quotes: one id can begin like another */
			if (muted)
				g_strv_builder_take(builder, g_strdup_printf("\"%s\"", room_id));
		}
	}
	return g_strv_builder_end(builder);
}

static void
ask_distributor(
	LatticeGtkPush *push
){
	g_auto(GStrv) muted = muted_rooms(push);
	g_autoptr(GError) error = NULL;
	LibredroidPush what = { 0 };

	what.title = "lattice";
	what.text = "New message";
	what.action = "show-window";
	what.channel = "messages";
	what.channel_name = "Messages";
	/* one without it says that all is read */
	what.needs = "\"event_id\"";
	what.except = (const gchar * const *)muted;
	if (libredroid_push_start(GTK_WINDOW(push->backend->window), &what, on_endpoint, on_message, push, &error))
	{
		push->started = TRUE;
		/* from before this start: the user looks at lattice now */
		libredroid_push_withdraw();
	}
	else
		complain(push, error->message);
}

static void
on_notifications_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkPush *push = user_data;

	/* refused: Android shows none, and the user can change their mind there */
	(void)libredroid_request_permission_finish(GTK_WINDOW(source), result, NULL);
	if (push->backend != NULL && push->backend->window != NULL && is_wanted(push))
		ask_distributor(push);
	g_rc_box_release_full(push, push_free);
}

/* ── when ────────────────────────────────────────────────────────────── */

static gboolean
on_settled(
	gpointer user_data
){
	LatticeGtkPush *push = user_data;
	LatticeGtkBackend *self = push->backend;

	push->settle_id = 0;
	/* a question needs a window that is seen; it comes to the front again */
	if (self->accounts_loading || self->window == NULL || self->closing || !lattice_gtk_window_in_front(self->window) ||
	    !lattice_gtk_window_in_use(self))
		return G_SOURCE_REMOVE;
	if (!is_wanted(push))
		return G_SOURCE_REMOVE;
	/* once, when it is turned on: each time brings up a window of Android's */
	if (push->by_hand && !push->started)
		libredroid_request_permission_async(GTK_WINDOW(self->window), "notifications", NULL, on_notifications_answer,
		                                    g_rc_box_acquire(push));
	else
		ask_distributor(push);
	return G_SOURCE_REMOVE;
}

static void
settle_later(
	LatticeGtkPush *push
){
	g_clear_handle_id(&push->settle_id, g_source_remove);
	push->settle_id = g_timeout_add(SETTLE_MS, on_settled, push);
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
	if (self->push == NULL || self->window == NULL || !lattice_gtk_window_in_front(self->window))
		return;
	/* what it told of is on the screen now */
	if (self->push->started)
		libredroid_push_withdraw();
	/* once in each run: the distributor can have another address since */
	else
		settle_later(self->push);
}

static void
on_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeGtkPush *push = self->push;

	(void)config;
	(void)key;
	if (push == NULL)
		return;
	if (is_wanted(push))
	{
		push->by_hand = TRUE;
		/* another gateway: the homeservers are told again */
		for_each_account(push, forget_told);
		settle_later(push);
		return;
	}
	g_clear_handle_id(&push->settle_id, g_source_remove);
	for_each_account(push, tell_the_end);
	g_clear_pointer(&push->endpoint, g_free);
	if (push->started)
		libredroid_push_stop();
	push->started = FALSE;
}

/* Muted rooms: the part that shows the notification has a list of its own. */
static void
on_mutes_changed(
	LatticeGtkBackend *self
){
	if (self->push != NULL && self->push->started)
		settle_later(self->push);
}

static void
on_account_changed(
	LatticeAccount *account,
	GParamSpec     *pspec,
	gpointer        user_data
){
	LatticeGtkBackend *self = user_data;

	(void)pspec;
	if (self->push == NULL)
		return;
	tell_endpoint(self->push, account);
	/* the first account that is there */
	if (!self->push->started && is_wanted(self->push) &&
	    lattice_account_get_sync_state(account) == LATTICE_SYNC_STATE_ONLINE)
		settle_later(self->push);
}

static void
on_accounts_changed(
	GListModel *accounts,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;
	guint i;

	(void)removed;
	for (i = position; i < position + added; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		/* one that only moved is followed already */
		g_signal_handlers_disconnect_by_func(account, on_account_changed, self);
		g_signal_connect_object(account, "notify::sync-state", G_CALLBACK(on_account_changed), self, 0);
		on_account_changed(account, NULL, self);
	}
}

void
lattice_gtk_push_start(
	LatticeGtkBackend *self
){
	static const gchar *const options[] = {
		"changed::notifications.push", "changed::notifications.push_gateway", "changed::notifications.enabled"
	};
	LatticeConfig *config = lattice_app_get_config(self->app);
	GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	guint i;

	if (self->push != NULL)
		return;
	self->push = g_rc_box_new0(LatticeGtkPush);
	self->push->backend = self;
	self->push->cancellable = g_cancellable_new();
	for (i = 0; i < G_N_ELEMENTS(options); i++)
		g_signal_connect_object(config, options[i], G_CALLBACK(on_option), self, 0);
	g_signal_connect_object(config, "changed::notifications.muted_rooms", G_CALLBACK(on_mutes_changed), self,
	                        G_CONNECT_SWAPPED);
	g_signal_connect_object(config, "changed::notifications.muted_spaces", G_CALLBACK(on_mutes_changed), self,
	                        G_CONNECT_SWAPPED);
	g_signal_connect_object(accounts, "items-changed", G_CALLBACK(on_accounts_changed), self, 0);
	on_accounts_changed(accounts, 0, 0, g_list_model_get_n_items(accounts), self);
	if (self->window != NULL)
		lattice_gtk_window_follow_front(self->window, G_CALLBACK(on_front), self);
}

void
lattice_gtk_push_stop(
	LatticeGtkBackend *self
){
	LatticeGtkPush *push = g_steal_pointer(&self->push);

	if (push == NULL)
		return;
	g_cancellable_cancel(push->cancellable);
	g_clear_handle_id(&push->settle_id, g_source_remove);
	push->backend = NULL;
	/* libredroid keeps a pointer to it until the process ends: so does this */
	if (!push->started)
		g_rc_box_release_full(push, push_free);
}

#endif /* __ANDROID__ */
