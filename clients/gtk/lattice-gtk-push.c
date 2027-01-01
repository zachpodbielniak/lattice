/* lattice-gtk-push.c - notifications through Apple while lattice is closed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * iOS stops an app that left the screen, so only Apple can tell of a new
 * message then (`notifications.push`, off at first).  With it on, lattice
 * asks iOS for this device's token and registers it at the homeserver of
 * every account (lattice_account_add_apple_pusher_async()); off, it takes
 * it back.  What comes is "New message" and a room id: touching it opens
 * the room, once the accounts are read and the app lock is open.
 *
 * A room or a space muted on this device (`notifications.muted_rooms`,
 * `.muted_spaces`) goes along with the pusher, so that the gateway drops its
 * messages for this device alone: the account's push rules stay as they are.
 *
 * With `notifications.push_previews` a notification says who wrote and what:
 * the gateway encrypts it to a key of this device, and a helper opens it with
 * the file this writes (src/account/lattice-previews.c).  These pushers have
 * an app id of their own, which only a gateway that encrypts knows.
 *
 * The number on the app's icon is lattice's own count.  A homeserver sends one
 * too when something is read, of what it takes for unread, and a gateway puts
 * that on the icon; so lattice sets its own again when it comes to the front
 * and when it leaves.
 *
 * The token lets whoever has it and the app's key write to this device: it
 * is never logged, shown or stored.
 */

#include "lattice-gtk-private.h"

#ifdef LATTICE_GTK_IOS

#include <libreios-push.h>

#include "../ios/lattice-ios.h"

/* on an account, while its homeserver has this device: "" on the way there */
#define REGISTERED "lattice-push"
/* and the muted rooms it was given, each on a line */
#define MUTED "lattice-push-muted"
/* what the app id of a pusher with previews ends in, or the library refuses it */
#define PREVIEW ".preview"
/* seconds from a change to the helper's next file */
#define PREVIEWS_DELAY (2)

struct _LatticeGtkPush
{
	LatticeGtkBackend *backend;    /* NULL once stopped */
	GCancellable      *cancellable;
	gchar             *token;      /* secret */
	gchar             *app_id;
	gchar             *room_id;    /* touched, not opened yet */
	gboolean           asking;     /* for the token */
	gboolean           reading;    /* the helper's file, for the key in it */
	gboolean           loaded;     /* the accounts are read: there is something to count */
	gboolean           told;       /* the user changed the option: say what fails */
	guint              mute_id;    /* a look at the mutes, soon */
	guint              previews_id; /* the helper's file, soon */
	gchar             *preview_key; /* the secret half, while previews are on */
	gchar             *preview_public;
	gchar             *previews;   /* the file as it is, or will be once written */
};

static void
push_clear(
	gpointer data
){
	LatticeGtkPush *push = data;

	g_clear_object(&push->cancellable);
	g_free(push->token);
	g_free(push->app_id);
	g_free(push->room_id);
	if (push->preview_key != NULL)
		explicit_bzero(push->preview_key, strlen(push->preview_key));
	if (push->previews != NULL)
		explicit_bzero(push->previews, strlen(push->previews));
	g_free(push->preview_key);
	g_free(push->previews);
	g_free(push->preview_public);
}

static void
push_unref(
	LatticeGtkPush *push
){
	g_rc_box_release_full(push, push_clear);
}

static int
compare_ids(
	const void *a,
	const void *b
){
	return strcmp(*(gchar * const *)a, *(gchar * const *)b);
}

static LatticeConfig *
push_config(
	LatticeGtkPush *push
){
	return lattice_app_get_config(push->backend->app);
}

static gboolean
push_wanted(
	LatticeGtkPush *push
){
	return lattice_config_get_boolean(push_config(push), "notifications.push") &&
	       lattice_config_get_boolean(push_config(push), "notifications.enabled");
}

/*
 * lattice_gtk_push_active:
 *
 * Returns: whether Apple tells of @account_id's messages while lattice is
 *   not in front, so that lattice itself must not tell of them again
 */
gboolean
lattice_gtk_push_active(
	LatticeGtkBackend *self,
	const gchar       *account_id
){
	LatticeAccount *account;
	const gchar *state;

	if (self->push == NULL || account_id == NULL || !push_wanted(self->push))
		return FALSE;
	account = lattice_account_manager_lookup(lattice_app_get_accounts(self->app), account_id);
	state = account != NULL ? g_object_get_data(G_OBJECT(account), REGISTERED) : NULL;
	return state != NULL && *state != '\0';
}

/* ── the room of a notification ──────────────────────────────────────── */

static void
open_touched_room(
	LatticeGtkPush *push
){
	LatticeGtkBackend *self = push->backend;
	LatticeAccountManager *manager = lattice_app_get_accounts(self->app);
	GListModel *accounts = lattice_account_manager_get_accounts(manager);
	LatticeAccount *account;
	g_autofree gchar *room_id = NULL;

	if (push->room_id == NULL || self->window == NULL || self->accounts_loading || lattice_gtk_is_locked(self) ||
	    g_list_model_get_n_items(accounts) == 0)
		return;
	account = lattice_account_manager_find_room_account(manager, push->room_id);
	/* with one account the room can still come with the next sync */
	if (account == NULL && g_list_model_get_n_items(accounts) > 1)
		return;
	room_id = g_steal_pointer(&push->room_id);
	lattice_gtk_show_room(self, account != NULL ? lattice_account_get_user_id(account) : NULL, room_id);
}

static void
on_touched(
	const gchar *room_id,
	gpointer     user_data
){
	LatticeGtkPush *push = user_data;

	if (room_id == NULL)
		return;
	g_free(push->room_id);
	push->room_id = g_strdup(room_id);
	open_touched_room(push);
}

/* ── muted rooms ─────────────────────────────────────────────────────── */

/* Whether @room_id is muted on this device, by itself or through one of @spaces. */
static gboolean
room_muted(
	LatticeGtkPush       *push,
	LatticeRoomListModel *rooms,
	const gchar          *room_id,
	gchar               **spaces
){
	gboolean muted = lattice_app_get_room_muted(push->backend->app, room_id);
	guint i;

	for (i = 0; !muted && spaces != NULL && spaces[i] != NULL; i++)
		muted = lattice_room_list_model_room_in_space(rooms, room_id, spaces[i]);
	return muted;
}

/* The rooms of @account that are muted on this device, by themselves or
 * through a space.  Only its own: a homeserver learns nothing of another's. */
static gchar **
muted_rooms(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	LatticeRoomListModel *rooms = lattice_account_get_rooms(account);
	GStrvBuilder *builder = g_strv_builder_new();
	g_autoptr(GListModel) list = NULL;
	g_auto(GStrv) spaces = NULL;
	gchar **found;
	guint i;

	spaces = lattice_config_get_string_list(push_config(push), "notifications.muted_spaces");
	list = rooms != NULL ? lattice_room_list_model_list_rooms(rooms) : NULL;
	for (i = 0; list != NULL && i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(list, i);
		const gchar *room_id = lattice_room_list_item_get_room_id(item);

		if (room_muted(push, rooms, room_id, spaces))
			g_strv_builder_add(builder, room_id);
	}
	found = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	/* the list is sorted by the newest message */
	qsort(found, g_strv_length(found), sizeof *found, compare_ids);
	return found;
}

/* The bridges of @account whose space is muted on this device: they make rooms
 * while lattice is closed, and @rooms cannot name those. */
static gchar *
muted_bridges(
	LatticeGtkPush *push,
	LatticeAccount *account,
	gchar         **rooms
){
	g_auto(GStrv) spaces = lattice_config_get_string_list(push_config(push), "notifications.muted_spaces");

	return lattice_account_dup_muted_bridges(account, (const gchar * const *)spaces, (const gchar * const *)rooms);
}

/* All that is muted, to tell whether it changed. */
static gchar *
mutes_line(
	gchar      **rooms,
	const gchar *bridges
){
	g_autofree gchar *lines = g_strjoinv("\n", rooms);

	return g_strconcat(lines, "\n", bridges, NULL);
}

static void register_account(LatticeGtkPush *push, LatticeAccount *account);
static void for_each_account(LatticeGtkPush *push, void (*func)(LatticeGtkPush *push, LatticeAccount *account));

/* ── the number on the icon ──────────────────────────────────────────── */

/* The unread messages of every account, without the rooms muted here: those
 * do not notify either.  Nothing before the accounts are read, or a start
 * behind the app lock would take the number away. */
static void
update_badge(
	LatticeGtkPush *push
){
	GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(push->backend->app));
	g_auto(GStrv) spaces = NULL;
	guint total = 0;
	guint i;
	guint j;

	if (!push->loaded)
		return;
	spaces = lattice_config_get_string_list(push_config(push), "notifications.muted_spaces");
	for (i = 0; push_wanted(push) && i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		LatticeRoomListModel *rooms = lattice_account_get_rooms(account);
		g_autoptr(GListModel) list = rooms != NULL ? lattice_room_list_model_list_rooms(rooms) : NULL;

		for (j = 0; list != NULL && j < g_list_model_get_n_items(list); j++)
		{
			g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(list, j);
			guint n = lattice_room_list_item_get_unread_count(item);

			/* a space shows no count of its own */
			if (n == 0 || (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_SPACE) != 0 ||
			    room_muted(push, rooms, lattice_room_list_item_get_room_id(item), spaces))
				continue;
			total = (total > G_MAXUINT - n) ? G_MAXUINT : total + n;
		}
	}
	lattice_ios_push_set_badge(total);
}

static void
on_unread(
	LatticeRoomListModel *rooms,
	GParamSpec           *pspec,
	gpointer              user_data
){
	LatticeGtkBackend *self = user_data;

	(void)rooms;
	(void)pspec;
	if (self->push != NULL)
		update_badge(self->push);
}

/* ── previews ────────────────────────────────────────────────────────── */

static void
wipe(
	gchar **secret
){
	if (*secret != NULL)
		explicit_bzero(*secret, strlen(*secret));
	g_clear_pointer(secret, g_free);
}

static void
free_secret(
	gpointer data
){
	gchar *secret = data;

	wipe(&secret);
}

static void
write_previews_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	g_task_return_boolean(task, lattice_ios_previews_write(data));
}

static void
on_previews_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkPush *push = user_data;

	(void)source;
	if (!g_task_propagate_boolean(G_TASK(result), NULL))
	{
		g_warning("push: could not write or remove what the helper needs for previews");
		/* the next one is written whatever it holds */
		wipe(&push->previews);
	}
	push_unref(push);
}

/* Writes @text for the helper, or removes its file with NULL.  Both go
 * through lattice's ordered I/O thread and are never cancelled: a removal
 * runs after every write asked for before it, so none can bring the file
 * back once previews are off. */
static void
write_previews(
	LatticeGtkPush *push,
	const gchar    *text
){
	g_autoptr(GTask) task = g_task_new(NULL, NULL, on_previews_written, g_rc_box_acquire(push));

	g_task_set_task_data(task, g_strdup(text), free_secret);
	lattice_io_run_in_thread(task, write_previews_thread);
}

static void
read_previews_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	gboolean supported = FALSE;
	gchar *text = lattice_ios_previews_read(&supported);

	(void)source;
	(void)data;
	(void)cancellable;
	if (supported)
		g_task_return_pointer(task, text, free_secret);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
		                        "this build has no helper for previews");
}

/* The key is there, or there will be none: the pushers waited for it. */
static void
on_previews_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkPush *push = user_data;
	g_autoptr(GError) error = NULL;
	gchar *text = g_task_propagate_pointer(G_TASK(result), &error);

	(void)source;
	/* an option changed meanwhile, and has seen to it; or lattice stops */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		push_unref(push);
		return;
	}
	push->reading = FALSE;
	if (error != NULL)
		g_message("push: %s", error->message);
	else
	{
		push->previews = text;
		push->preview_key = lattice_previews_get_key(text);
		if (push->preview_key != NULL)
			push->preview_public = lattice_preview_key_get_public(push->preview_key, NULL);
		else if ((push->preview_key = lattice_preview_key_new(&push->preview_public, &error)) == NULL)
			g_warning("push: no key for previews: %s", error->message);
	}
	for_each_account(push, register_account);
	push_unref(push);
}

/* The device's key, kept in the helper's file; or no file when previews are
 * off.  Until the key is read, register_account() waits. */
static void
follow_previews(
	LatticeGtkPush *push
){
	gboolean on = push_wanted(push) && lattice_config_get_boolean(push_config(push), "notifications.push_previews");
	g_autoptr(GTask) task = NULL;

	push->reading = FALSE;
	if (!on)
	{
		wipe(&push->preview_key);
		wipe(&push->previews);
		g_clear_pointer(&push->preview_public, g_free);
		write_previews(push, NULL);
		return;
	}
	if (push->preview_key != NULL)
		return;
	push->reading = TRUE;
	task = g_task_new(NULL, push->cancellable, on_previews_read, g_rc_box_acquire(push));
	lattice_io_run_in_thread(task, read_previews_thread);
}

static void
on_previews(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkPush *push = user_data;
	gchar *text = lattice_previews_export_finish(result, NULL);

	(void)source;
	/* NULL when an option changed meanwhile, which starts it again */
	if (text != NULL && push->backend != NULL && push->preview_key != NULL)
	{
		if (g_strcmp0(text, push->previews) != 0)
			write_previews(push, text);
		wipe(&push->previews);
		push->previews = g_steal_pointer(&text);
	}
	wipe(&text);
	push_unref(push);
}

static gboolean
on_previews_time(
	gpointer user_data
){
	LatticeGtkPush *push = user_data;

	push->previews_id = 0;
	if (push->preview_key != NULL)
		lattice_previews_export_async(
			lattice_account_manager_get_accounts(lattice_app_get_accounts(push->backend->app)), push->preview_key,
			push->cancellable, on_previews, g_rc_box_acquire(push));
	return G_SOURCE_REMOVE;
}

/* The app id of the pushers: with previews another one. */
static gchar *
pusher_app_id(
	LatticeGtkPush *push,
	gboolean        previews
){
	return g_strconcat(push->app_id, previews ? PREVIEW : NULL, NULL);
}

/* Registers @account's pusher again when other rooms are muted than it has;
 * one on its way there is looked at when it is done. */
static void
refresh_mutes(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	const gchar *registered = g_object_get_data(G_OBJECT(account), REGISTERED);
	g_auto(GStrv) rooms = NULL;
	g_autofree gchar *bridges = NULL;
	g_autofree gchar *now = NULL;

	if (registered == NULL || *registered == '\0')
		return;
	rooms = muted_rooms(push, account);
	bridges = muted_bridges(push, account, rooms);
	now = mutes_line(rooms, bridges);
	if (g_strcmp0(now, g_object_get_data(G_OBJECT(account), MUTED)) == 0)
		return;
	g_object_set_data(G_OBJECT(account), REGISTERED, NULL);
	register_account(push, account);
}

static gboolean
on_mute_time(
	gpointer user_data
){
	LatticeGtkPush *push = user_data;

	push->mute_id = 0;
	update_badge(push);
	for_each_account(push, refresh_mutes);
	return G_SOURCE_REMOVE;
}

/* The mutes, the rooms or their spaces changed; often many at once. */
static void
on_mutes_changed(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->push != NULL && self->push->mute_id == 0 && push_wanted(self->push))
		self->push->mute_id = g_timeout_add(500, on_mute_time, self->push);
	/* a message came, perhaps with a new room key */
	if (self->push != NULL && self->push->previews_id == 0 && self->push->preview_key != NULL)
		self->push->previews_id = g_timeout_add_seconds(PREVIEWS_DELAY, on_previews_time, self->push);
}

/* ── the pushers ─────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkPush *push;    /* ref */
	gchar          *token;
	gchar          *other;   /* the app id with or without previews, that it replaces */
} Registering;

static void
on_registered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Registering *registering = user_data;
	LatticeGtkPush *push = registering->push;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_pusher_finish(LATTICE_ACCOUNT(source), result, &error);

	/* changed meanwhile: that change has seen to it */
	if (push->backend != NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		/* a failure is tried again when the account is next online */
		g_object_set_data_full(source, REGISTERED, ok ? g_strdup(registering->token) : NULL, g_free);
		if (!ok && push->told)
			lattice_gtk_toast(push->backend, error->message);
		else if (!ok)
			g_message("push: %s", error->message);
		else if (push->told)
			lattice_gtk_toast(push->backend, "Notifications come while lattice is closed");
		push->told = FALSE;
		if (ok)
		{
			/* or each message would come twice */
			lattice_account_remove_pusher_async(LATTICE_ACCOUNT(source), registering->other, registering->token, NULL,
			                                    NULL, NULL);
			on_mutes_changed(push->backend);
		}
	}
	push_unref(push);
	g_free(registering->token);
	g_free(registering->other);
	g_free(registering);
}

/* The gateway of the option, or the one beside @account's homeserver. */
static gchar *
gateway_for(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	g_autofree gchar *set = lattice_config_get_string(push_config(push), "notifications.push_gateway");
	const gchar *homeserver = lattice_account_get_homeserver(account);
	gsize n;

	if (set != NULL && *set != '\0')
		return g_steal_pointer(&set);
	if (homeserver == NULL)
		return NULL;
	for (n = strlen(homeserver); n > 0 && homeserver[n - 1] == '/'; n--);
	return g_strdup_printf("%.*s/_matrix/push/v1/notify", (gint)n, homeserver);
}

static void
register_account(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	Registering *registering;
	LatticeRoomListModel *rooms;
	g_auto(GStrv) muted = NULL;
	g_autofree gchar *gateway = NULL;
	g_autofree gchar *device = NULL;
	g_autofree gchar *app_id = NULL;
	g_autofree gchar *bridges = NULL;

	if (push->token == NULL || push->app_id == NULL || push->reading || !push_wanted(push) || !lattice_account_get_signed_in(account) ||
	    lattice_account_get_sync_state(account) != LATTICE_SYNC_STATE_ONLINE ||
	    g_object_get_data(G_OBJECT(account), REGISTERED) != NULL)
		return;
	gateway = gateway_for(push, account);
	device = lattice_ios_push_dup_device_name();
	g_object_set_data_full(G_OBJECT(account), REGISTERED, g_strdup(""), g_free);
	muted = muted_rooms(push, account);
	bridges = muted_bridges(push, account, muted);
	g_object_set_data_full(G_OBJECT(account), MUTED, mutes_line(muted, bridges), g_free);
	rooms = lattice_account_get_rooms(account);
	if (rooms != NULL)
	{
		g_signal_handlers_disconnect_by_func(rooms, on_mutes_changed, push->backend);
		g_signal_connect_object(rooms, "items-changed", G_CALLBACK(on_mutes_changed), push->backend, G_CONNECT_SWAPPED);
		g_signal_connect_object(rooms, "spaces-changed", G_CALLBACK(on_mutes_changed), push->backend, G_CONNECT_SWAPPED);
	}
	registering = g_new0(Registering, 1);
	registering->push = g_rc_box_acquire(push);
	registering->token = g_strdup(push->token);
	registering->other = pusher_app_id(push, push->preview_public == NULL);
	app_id = pusher_app_id(push, push->preview_public != NULL);
	lattice_account_add_apple_pusher_async(account, gateway, push->token, app_id, device,
	                                       lattice_config_get_boolean(push_config(push), "notifications.sound"),
	                                       (const gchar * const *)muted, bridges, push->preview_public, push->cancellable,
	                                       on_registered, registering);
}

static void
on_account_changed(
	LatticeAccount *account,
	GParamSpec     *pspec,
	gpointer        user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeRoomListModel *rooms = lattice_account_get_rooms(account);

	(void)pspec;
	if (self->push == NULL)
		return;
	if (rooms != NULL)
	{
		g_signal_handlers_disconnect_by_func(rooms, on_unread, self);
		g_signal_connect_object(rooms, "notify::total-unread", G_CALLBACK(on_unread), self, 0);
	}
	register_account(self->push, account);
	open_touched_room(self->push);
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

	if (self->push == NULL)
		return;
	/* the room keys of one that is gone go with it */
	if (removed > 0)
	{
		on_mutes_changed(self);
		update_badge(self->push);
	}
	for (i = position; i < position + added; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		/* one that only moved is followed already */
		g_signal_handlers_disconnect_by_func(account, on_account_changed, self);
		g_signal_connect_object(account, "notify::sync-state", G_CALLBACK(on_account_changed), self, 0);
		on_account_changed(account, NULL, self);
	}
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

static void
on_removed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkPush *push = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_account_pusher_finish(LATTICE_ACCOUNT(source), result, &error) && push->backend != NULL)
		lattice_gtk_toast(push->backend, error->message);
	push_unref(push);
}

static void
unregister_account(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	/* one on its way there too: the homeserver takes them in turn */
	if (g_object_get_data(G_OBJECT(account), REGISTERED) == NULL)
		return;
	g_object_set_data(G_OBJECT(account), REGISTERED, NULL);
	if (push->token != NULL && push->app_id != NULL)
	{
		g_autofree gchar *plain = pusher_app_id(push, FALSE);
		g_autofree gchar *previews = pusher_app_id(push, TRUE);

		lattice_account_remove_pusher_async(account, plain, push->token, NULL, on_removed, g_rc_box_acquire(push));
		lattice_account_remove_pusher_async(account, previews, push->token, NULL, on_removed, g_rc_box_acquire(push));
	}
}

static void
forget_registered(
	LatticeGtkPush *push,
	LatticeAccount *account
){
	(void)push;
	g_object_set_data(G_OBJECT(account), REGISTERED, NULL);
}

/* ── the token ───────────────────────────────────────────────────────── */

static void
app_id_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)data;
	(void)cancellable;
	g_task_return_pointer(task, lattice_ios_push_dup_app_id(), g_free);
}

static void
on_app_id(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkPush *push = user_data;

	(void)source;
	g_free(push->app_id);
	push->app_id = g_task_propagate_pointer(G_TASK(result), NULL);
	push->asking = FALSE;
	if (push->backend != NULL)
		for_each_account(push, register_account);
	push_unref(push);
}

static void
on_token(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkPush *push = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GTask) task = NULL;
	gchar *token = libreios_push_get_token_finish(result, &error);

	(void)source;
	if (token == NULL)
	{
		push->asking = FALSE;
		if (push->backend != NULL && push->told)
		{
			push->told = FALSE;
			lattice_gtk_toast(push->backend, error->message);
			/* the switch does not stay on for nothing */
			if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED) ||
			    g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
			{
				(void)lattice_config_set_boolean(push_config(push), "notifications.push", FALSE, NULL);
				lattice_config_save_in_background(push_config(push));
			}
		}
		else
			g_message("push: %s", error->message);
		push_unref(push);
		return;
	}
	g_free(push->token);
	push->token = token;
	task = g_task_new(NULL, NULL, on_app_id, push);
	g_task_run_in_thread(task, app_id_thread);
}

static void
ask_token(
	LatticeGtkPush *push
){
	if (push->asking)
		return;
	push->asking = TRUE;
	libreios_push_get_token_async(NULL, on_token, g_rc_box_acquire(push));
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
	if (push == NULL)
		return;
	g_cancellable_cancel(push->cancellable);
	g_object_unref(push->cancellable);
	push->cancellable = g_cancellable_new();
	follow_previews(push);
	update_badge(push);
	if (!push_wanted(push))
	{
		push->told = FALSE;
		for_each_account(push, unregister_account);
		return;
	}
	/* the same token replaces its pusher, with the new address or sound */
	for_each_account(push, forget_registered);
	push->told = g_strcmp0(key, "notifications.sound") != 0;
	if (push->token != NULL && push->app_id != NULL)
		for_each_account(push, register_account);
	else
		ask_token(push);
}

/* ── start and stop ──────────────────────────────────────────────────── */

static void
on_locked(
	GObject    *lock,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;

	(void)lock;
	(void)pspec;
	if (self->push != NULL)
		open_touched_room(self->push);
}

/*
 * lattice_gtk_push_start:
 *
 * Follows the options and the accounts, before these are loaded.
 */
void
lattice_gtk_push_start(
	LatticeGtkBackend *self
){
	static const gchar *const options[] = {
		"changed::notifications.push", "changed::notifications.push_gateway", "changed::notifications.enabled",
		"changed::notifications.sound", "changed::notifications.push_previews"
	};
	LatticeConfig *config = lattice_app_get_config(self->app);
	GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	guint i;

	self->push = g_rc_box_new0(LatticeGtkPush);
	self->push->backend = self;
	self->push->cancellable = g_cancellable_new();
	g_signal_connect_object(config, "changed::notifications.muted_rooms", G_CALLBACK(on_mutes_changed), self,
	                        G_CONNECT_SWAPPED);
	g_signal_connect_object(config, "changed::notifications.muted_spaces", G_CALLBACK(on_mutes_changed), self,
	                        G_CONNECT_SWAPPED);
	for (i = 0; i < G_N_ELEMENTS(options); i++)
		g_signal_connect_object(config, options[i], G_CALLBACK(on_option), self, 0);
	g_signal_connect_object(accounts, "items-changed", G_CALLBACK(on_accounts_changed), self, 0);
	on_accounts_changed(accounts, 0, 0, g_list_model_get_n_items(accounts), self);
	/* after the lock page is gone (lattice-gtk-lock.c) */
	g_signal_connect_object(lattice_app_get_app_lock(self->app), "notify::locked", G_CALLBACK(on_locked), self,
	                        G_CONNECT_AFTER);
	lattice_ios_push_set_handler(on_touched, self->push);
	follow_previews(self->push);
	/* the token can be another one at each start */
	if (push_wanted(self->push))
		ask_token(self->push);
}

void
lattice_gtk_push_stop(
	LatticeGtkBackend *self
){
	LatticeGtkPush *push = g_steal_pointer(&self->push);

	if (push == NULL)
		return;
	lattice_ios_push_set_handler(NULL, NULL);
	g_cancellable_cancel(push->cancellable);
	g_clear_handle_id(&push->mute_id, g_source_remove);
	g_clear_handle_id(&push->previews_id, g_source_remove);
	push->backend = NULL;
	push_unref(push);
}

/* The accounts are read: lattice_gtk_accounts_load() is over. */
void
lattice_gtk_push_accounts_loaded(
	LatticeGtkBackend *self
){
	if (self->push == NULL)
		return;
	self->push->loaded = TRUE;
	update_badge(self->push);
	open_touched_room(self->push);
}

/* The window came to the front or left it. */
void
lattice_gtk_push_window_changed(
	LatticeGtkBackend *self
){
	if (self->push != NULL)
		update_badge(self->push);
}

void
lattice_gtk_push_withdraw(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	if (self->push != NULL && room_id != NULL)
		lattice_ios_push_withdraw(room_id);
}

#endif /* LATTICE_GTK_IOS */
