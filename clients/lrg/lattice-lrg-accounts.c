/* lattice-lrg-accounts.c - accounts, notifications, the secret prompt
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice-lrg-private.h"

#include <gio/gio.h>

/* ── the prompt liblattice asks for a passphrase through ──────────────── */

#define LATTICE_TYPE_LRG_PROMPT (lattice_lrg_prompt_get_type ())
G_DECLARE_FINAL_TYPE(LatticeLrgPrompt, lattice_lrg_prompt, LATTICE, LRG_PROMPT, GObject)

struct _LatticeLrgPrompt
{
	GObject            parent_instance;
	LatticeLrgBackend *backend;     /* not owned; NULL once it stopped */
};

static void lattice_lrg_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeLrgPrompt, lattice_lrg_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, lattice_lrg_prompt_iface_init))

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
	LatticeLrgPrompt *self = LATTICE_LRG_PROMPT(prompt);
	g_autoptr(GTask) task = g_task_new(prompt, cancellable, callback, user_data);

	if (self->backend == NULL)
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "lattice is closing");
		return;
	}
	lattice_lrg_ask_passphrase(self->backend, title, description, create, task);
}

static gchar *
prompt_ask_finish(
	LatticeSecretPrompt *prompt,
	GAsyncResult        *result,
	GError             **error
){
	(void)prompt;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lattice_lrg_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = prompt_ask_async;
	iface->ask_passphrase_finish = prompt_ask_finish;
}

static void
lattice_lrg_prompt_class_init(
	LatticeLrgPromptClass *klass
){
	(void)klass;
}

static void
lattice_lrg_prompt_init(
	LatticeLrgPrompt *self
){
	(void)self;
}

/* ── notifications ────────────────────────────────────────────────────── */

#define LATTICE_TYPE_LRG_NOTIFIER (lattice_lrg_notifier_get_type ())
G_DECLARE_FINAL_TYPE(LatticeLrgNotifier, lattice_lrg_notifier, LATTICE, LRG_NOTIFIER, GObject)

struct _LatticeLrgNotifier
{
	GObject            parent_instance;
	LatticeLrgBackend *backend;
	GDBusConnection   *bus;
	GHashTable        *shown;       /* shown_key() -> the daemon's id, to replace it */
	guint              clicks;      /* listening for a click on one */
};

static void lattice_lrg_notifier_iface_init(LatticeNotifierInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeLrgNotifier, lattice_lrg_notifier, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, lattice_lrg_notifier_iface_init))

typedef struct
{
	LatticeLrgNotifier *self;
	gchar              *key;    /* shown_key(), or NULL */
} Shown;

/*
 * shown_key:
 *
 * What a notification takes the place of: one of the same account and room.
 * That of a call names no account (lattice_lrg_call_hidden_changed()), so a
 * message in its room never covers the only sign of an open microphone; and
 * two accounts in one room keep theirs apart.
 */
static gchar *
shown_key(
	const gchar *account_id,
	const gchar *room_id
){
	return room_id != NULL ? g_strdup_printf("%s\n%s", account_id != NULL ? account_id : "", room_id) : NULL;
}

static void
on_notified(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Shown *s = user_data;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
	guint id = 0;

	if (reply != NULL)
	{
		g_variant_get(reply, "(u)", &id);
		if (s->key != NULL)
			g_hash_table_insert(s->self->shown, g_strdup(s->key), GUINT_TO_POINTER(id));
	}
	g_object_unref(s->self);
	g_free(s->key);
	g_free(s);
}

/*
 * notifier_show:
 *
 * A desktop notification.  The library gives no body unless the user
 * allowed content (notifications.show_content), and none while locked;
 * what it gives is escaped, for daemons read it as markup.
 */
static gboolean
notifier_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	LatticeLrgNotifier *self = LATTICE_LRG_NOTIFIER(notifier);
	const gchar *body = lattice_notification_get_body(notification);
	const gchar *room = lattice_notification_get_room_id(notification);
	g_autofree gchar *text = g_markup_escape_text(body != NULL ? body : "New message", -1);
	static const gchar *actions[] = { "default", "Open", NULL };
	const gchar *account_id = lattice_notification_get_account_id(notification);
	LatticeAccount *active = self->backend != NULL && self->backend->app != NULL
	                         ? lattice_app_get_active_account(self->backend->app) : NULL;
	g_autofree gchar *key = shown_key(account_id, room);
	GVariantBuilder hints;
	guint replaces;
	Shown *s;

	/* nothing new to somebody who sees it arrive; another account's, of the
	 * same room, is not what they see */
	if (self->backend != NULL &&
	    (account_id == NULL || active == NULL || g_strcmp0(lattice_account_get_user_id(active), account_id) == 0) &&
	    lattice_lrg_shows_room(self->backend->pane, room))
		return TRUE;
	if (self->bus == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "there is no session bus");
		return FALSE;
	}
	replaces = key != NULL ? GPOINTER_TO_UINT(g_hash_table_lookup(self->shown, key)) : 0;
	g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string("org.lattice.Client"));
	g_variant_builder_add(&hints, "{sv}", "suppress-sound",
	                      g_variant_new_boolean(!lattice_notification_get_sound(notification)));
	/* never "critical": shown through Do Not Disturb */
	g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(1));
	s = g_new0(Shown, 1);
	s->self = g_object_ref(self);
	s->key = g_steal_pointer(&key);
	g_dbus_connection_call(self->bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
	                       "org.freedesktop.Notifications", "Notify",
	                       g_variant_new("(sus@s@s@as@a{sv}i)", "lattice", replaces, "org.lattice.Client",
	                                     g_variant_new_string(lattice_notification_get_title(notification)), g_variant_new_string(text),
	                                     g_variant_new_strv(actions, -1), g_variant_builder_end(&hints), -1),
	                       G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, on_notified, s);
	return TRUE;
}

static void
notifier_withdraw(
	LatticeNotifier *notifier,
	const gchar     *account_id,
	const gchar     *room_id
){
	LatticeLrgNotifier *self = LATTICE_LRG_NOTIFIER(notifier);
	g_autofree gchar *key = shown_key(account_id, room_id);
	guint id = key != NULL ? GPOINTER_TO_UINT(g_hash_table_lookup(self->shown, key)) : 0;

	if (id == 0 || self->bus == NULL)
		return;
	g_hash_table_remove(self->shown, key);
	g_dbus_connection_call(self->bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
	                       "org.freedesktop.Notifications", "CloseNotification", g_variant_new("(u)", id), NULL,
	                       G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
}

static void
lattice_lrg_notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = notifier_show;
	iface->withdraw = notifier_withdraw;
}

static void
lattice_lrg_notifier_finalize(
	GObject *object
){
	LatticeLrgNotifier *self = LATTICE_LRG_NOTIFIER(object);

	if (self->clicks != 0)
		g_dbus_connection_signal_unsubscribe(self->bus, self->clicks);
	g_clear_object(&self->bus);
	g_clear_pointer(&self->shown, g_hash_table_unref);
	G_OBJECT_CLASS(lattice_lrg_notifier_parent_class)->finalize(object);
}

static void
lattice_lrg_notifier_class_init(
	LatticeLrgNotifierClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_lrg_notifier_finalize;
}

static void
lattice_lrg_notifier_init(
	LatticeLrgNotifier *self
){
	self->shown = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/* Brings the window up at a room of an account; that account is the one
 * shown then, or an answer would go out under another name.  @room_id is
 * NULL for the window alone. */
static void
show_room(
	LatticeLrgBackend *self,
	const gchar       *account_id,
	const gchar       *room_id
){
	lattice_lrg_raise(self);
	/* locked: the lock page is all there is to show */
	if (room_id == NULL || lattice_lrg_is_locked(self))
		return;
	if (account_id != NULL)
		lattice_account_manager_set_active(lattice_app_get_accounts(self->app), account_id, NULL);
	if (self->rooms != NULL && lattice_room_list_model_lookup(self->rooms, room_id) != NULL)
		lattice_lrg_open_room(self, room_id);
	else
	{
		/* a window just started: as soon as the room is listed */
		lattice_lrg_wait_for_room(self, room_id, account_id);
	}
}

/* A click on a notification of ours: the window, and the room. */
static void
on_clicked(
	GDBusConnection *bus,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *interface,
	const gchar     *name,
	GVariant        *parameters,
	gpointer         user_data
){
	LatticeLrgNotifier *self = user_data;
	GHashTableIter iter;
	gpointer key;
	gpointer known;
	const gchar *action;
	guint id;

	(void)bus;
	(void)sender;
	(void)path;
	(void)interface;
	(void)name;
	if (self->backend == NULL || self->backend->app == NULL || !g_variant_is_of_type(parameters, G_VARIANT_TYPE("(us)")))
		return;
	g_variant_get(parameters, "(u&s)", &id, &action);
	if (g_strcmp0(action, "default") != 0)
		return;
	g_hash_table_iter_init(&iter, self->shown);
	while (g_hash_table_iter_next(&iter, &key, &known))
		if (GPOINTER_TO_UINT(known) == id)
		{
			g_auto(GStrv) parts = g_strsplit(key, "\n", 2);

			show_room(self->backend, *parts[0] != '\0' ? parts[0] : NULL, parts[1]);
			return;
		}
}

static void
on_bus(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgNotifier *self = user_data;

	(void)source;
	self->bus = g_bus_get_finish(result, NULL);
	if (self->bus != NULL && self->backend != NULL)
		self->clicks = g_dbus_connection_signal_subscribe(self->bus, "org.freedesktop.Notifications", "org.freedesktop.Notifications",
		                                                  "ActionInvoked", "/org/freedesktop/Notifications", NULL,
		                                                  G_DBUS_SIGNAL_FLAGS_NONE, on_clicked, self, NULL);
	g_object_unref(self);
}

/* ── the active account ───────────────────────────────────────────────── */

static void
on_action_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	(void)account;
	lattice_lrg_set_status(user_data, message);
}

/* A room joined or made by a command: open it as soon as it is listed. */
static void
on_room_joined(
	LatticeAccount *account,
	const gchar    *room_id,
	gpointer        user_data
){
	LatticeLrgBackend *self = user_data;

	if (lattice_room_list_model_lookup(self->rooms, room_id) != NULL)
	{
		lattice_lrg_open_room(self, room_id);
		return;
	}
	lattice_lrg_wait_for_room(self, room_id, lattice_account_get_user_id(account));
}

/* The account may come first and be signed in a moment later, so this is
 * asked at both. */
static void
leave_sign_in(
	LatticeLrgBackend *self
){
	if (!self->login_nobody || self->account == NULL || !lattice_account_get_signed_in(self->account))
		return;
	self->login_nobody = FALSE;
	if (lattice_app_get_daemon_client(self->app) != NULL)
		lattice_lrg_leave_login(self);
}

/* The daemon wants the window: its icon, or a notification of a room. */
static void
on_daemon_show(
	LatticeDaemonClient *client,
	const gchar         *account_id,
	const gchar         *room_id,
	const gchar         *token,
	gpointer             user_data
){
	(void)client;
	(void)token;
	show_room(user_data, account_id, room_id);
}

static void
watch_account(
	LatticeLrgBackend *self
){
	LatticeAccount *active = lattice_app_get_active_account(self->app);

	if (active == self->account)
		return;
	if (self->account != NULL)
		g_signal_handlers_disconnect_by_data(self->account, self);
	else
		self->login_nobody = TRUE;
	g_set_object(&self->account, active);
	if (active == NULL)
		return;
	/* an account that comes later has not heard whether somebody is here */
	if (self->has_window)
		lattice_app_set_user_active(self->app, self->focused);
	g_signal_connect(active, "action-failed", G_CALLBACK(on_action_failed), self);
	g_signal_connect(active, "room-joined", G_CALLBACK(on_room_joined), self);
	g_signal_connect_swapped(active, "typing-changed", G_CALLBACK(lattice_lrg_wake), self);
	g_signal_connect_swapped(active, "notify::error", G_CALLBACK(lattice_lrg_wake), self);
	g_signal_connect_swapped(active, "notify::signed-in", G_CALLBACK(leave_sign_in), self);
	leave_sign_in(self);
}

static void
on_active_account(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	watch_account(user_data);
	lattice_lrg_wake(user_data);
}

static void
on_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_manager_load_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error);

	if (self->app == NULL || self->quit)
	{
		g_object_unref(self);
		return;
	}
	if (!ok)
	{
		lattice_lrg_set_status(self, error->message);
		/* a wrong passphrase may be tried again; our reference goes along */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_DENIED))
		{
			lattice_lrg_set_status(self, "Wrong passphrase");
			lattice_account_manager_load_async(LATTICE_ACCOUNT_MANAGER(source), NULL, on_loaded, self);
			return;
		}
	}
	watch_account(self);
	/* the lock took the place of the question for the passphrase */
	if (!ok && lattice_lrg_is_locked(self))
		self->accounts_again = TRUE;
	else
		self->accounts_loaded = TRUE;
	lattice_lrg_accounts_check(self);
	g_object_unref(self);
}

/* An account that is signed in, the one shown before any other, or NULL. */
LatticeAccount *
lattice_lrg_accounts_signed_in(
	LatticeLrgBackend *self
){
	GListModel *all = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	guint i;

	if (self->account != NULL && lattice_account_get_signed_in(self->account))
		return self->account;
	for (i = 0; all != NULL && i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(all, i);

		/* the list keeps it */
		if (lattice_account_get_signed_in(account))
			return account;
	}
	return NULL;
}

/*
 * lattice_lrg_accounts_check:
 *
 * With the accounts loaded and nobody signed in, the sign-in page.  Asked
 * after loading and whenever the lock opens, which may have been closed
 * when the page was due, or have taken its place.  When only the session of
 * the account that was shown last has ended, another one is shown: a page
 * over everything would keep the user from it.
 */
void
lattice_lrg_accounts_check(
	LatticeLrgBackend *self
){
	if (lattice_lrg_is_locked(self) || self->page != LRG_PAGE_NONE)
		return;
	if (self->accounts_again)
	{
		self->accounts_again = FALSE;
		lattice_account_manager_load_async(lattice_app_get_accounts(self->app), NULL, on_loaded, g_object_ref(self));
	}
	else if (self->accounts_loaded && !lattice_app_get_demo(self->app))
	{
		LatticeAccount *other = lattice_lrg_accounts_signed_in(self);
		g_autofree gchar *line = NULL;

		if (other == NULL)
			lattice_lrg_open_page(self, LRG_PAGE_LOGIN);
		else if (other != self->account)
		{
			if (self->account != NULL)
				line = g_strdup_printf("%s is signed out: M-x accounts signs it in again. This is %s",
				                       lattice_account_get_user_id(self->account), lattice_account_get_user_id(other));
			(void)lattice_account_manager_set_active(lattice_app_get_accounts(self->app), lattice_account_get_user_id(other), NULL);
			if (line != NULL)
				lattice_lrg_set_status(self, line);
		}
	}
}

/* Installs the prompt and the notifier and loads the stored accounts. */
void
lattice_lrg_accounts_start(
	LatticeLrgBackend *self
){
	LatticeAccountManager *manager = lattice_app_get_accounts(self->app);
	LatticeLrgPrompt *prompt;
	LatticeLrgNotifier *notifier;

	g_signal_connect(self->app, "notify::active-account", G_CALLBACK(on_active_account), self);
	g_signal_connect_swapped(self->app, "notify::sync-state", G_CALLBACK(lattice_lrg_wake), self);
	g_signal_connect_swapped(self->app, "notify::sync-status", G_CALLBACK(lattice_lrg_wake), self);
	if (lattice_app_get_daemon_client(self->app) != NULL)
		g_signal_connect(lattice_app_get_daemon_client(self->app), "show-window", G_CALLBACK(on_daemon_show), self);
	if (lattice_app_get_demo(self->app))
		return;
	prompt = g_object_new(LATTICE_TYPE_LRG_PROMPT, NULL);
	prompt->backend = self;
	notifier = g_object_new(LATTICE_TYPE_LRG_NOTIFIER, NULL);
	notifier->backend = self;
	g_bus_get(G_BUS_TYPE_SESSION, NULL, on_bus, g_object_ref(notifier));
	self->prompt = G_OBJECT(prompt);
	self->notifier = G_OBJECT(notifier);
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(prompt));
	lattice_app_set_notifier(self->app, LATTICE_NOTIFIER(notifier));
	/* make lrg-smoke: nothing reaches a keyring; the session lives in memory */
	if (self->shot_path != NULL && g_strcmp0(g_getenv("LATTICE_GUI_SMOKE"), "1") == 0)
		lattice_account_manager_use_memory_secrets(manager);
	lattice_lrg_held_start(self);
	lattice_account_manager_load_async(manager, NULL, on_loaded, g_object_ref(self));
}

void
lattice_lrg_accounts_stop(
	LatticeLrgBackend *self
){
	lattice_lrg_held_stop(self);
	g_signal_handlers_disconnect_by_data(self->app, self);
	if (lattice_app_get_daemon_client(self->app) != NULL)
		g_signal_handlers_disconnect_by_data(lattice_app_get_daemon_client(self->app), self);
	if (self->account != NULL)
		g_signal_handlers_disconnect_by_data(self->account, self);
	g_clear_object(&self->account);
	if (self->prompt != NULL)
	{
		LATTICE_LRG_PROMPT(self->prompt)->backend = NULL;
		lattice_account_manager_set_secret_prompt(lattice_app_get_accounts(self->app), NULL);
	}
	if (self->notifier != NULL)
	{
		LATTICE_LRG_NOTIFIER(self->notifier)->backend = NULL;
		lattice_app_set_notifier(self->app, NULL);
	}
	g_clear_object(&self->prompt);
	g_clear_object(&self->notifier);
}
