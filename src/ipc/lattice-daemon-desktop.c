/* lattice-daemon-desktop.c - the daemon's notifications
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The daemon shows them, whatever clients are connected, so a message is
 * one notification and not one per client.  It has no window and no
 * toolkit: they go to org.freedesktop.Notifications over GIO, which every
 * desktop (and gowl) answers.  A click opens the room in a client.
 *
 * What a notification says is decided before it gets here (the bridge:
 * notifications.show_content, the app lock).
 */

#include "lattice.h"
#include "ipc/lattice-daemon-private.h"

#define SERVICE "org.freedesktop.Notifications"
#define PATH    "/org/freedesktop/Notifications"

struct _LatticeDaemonNotifier
{
	GObject                 parent_instance;

	GDBusConnection        *bus;
	guint                   sub;
	GHashTable             *ids;     /* "account\nroom" -> the shown one's id */
	gchar                  *token;   /* the activation token of the next click */
	LatticeDaemonShowsRoom  shows;
	LatticeDaemonOpenRoom   open;
	gpointer                user_data;
	gboolean                watched; /* the watches are a client's to tell of */
	guint                   next;     /* keys of the notifications of no room */
};

static void lattice_daemon_notifier_iface_init(LatticeNotifierInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeDaemonNotifier, lattice_daemon_notifier, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, lattice_daemon_notifier_iface_init))

static void
lattice_daemon_notifier_dispose(
	GObject *object
){
	LatticeDaemonNotifier *self = LATTICE_DAEMON_NOTIFIER(object);

	lattice_daemon_notifier_detach(self);
	g_clear_object(&self->bus);
	g_clear_pointer(&self->ids, g_hash_table_unref);
	g_clear_pointer(&self->token, g_free);
	G_OBJECT_CLASS(lattice_daemon_notifier_parent_class)->dispose(object);
}

static void
lattice_daemon_notifier_class_init(
	LatticeDaemonNotifierClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_daemon_notifier_dispose;
}

static void
lattice_daemon_notifier_init(
	LatticeDaemonNotifier *self
){
	self->ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

void
lattice_daemon_notifier_set_watched(
	LatticeDaemonNotifier *self,
	gboolean               watched
){
	self->watched = watched;
}

void
lattice_daemon_notifier_detach(
	LatticeDaemonNotifier *self
){
	if (self->sub != 0)
		g_dbus_connection_signal_unsubscribe(self->bus, self->sub);
	self->sub = 0;
	self->shows = NULL;
	self->open = NULL;
}

/* A click, or a notification that went away. */
static void
on_signal(
	GDBusConnection *connection,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *interface,
	const gchar     *signal,
	GVariant        *parameters,
	gpointer         user_data
){
	LatticeDaemonNotifier *self = user_data;
	GHashTableIter it;
	gpointer key;
	gpointer value;
	guint32 id;

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	if (g_strcmp0(signal, "ActivationToken") == 0 && g_variant_is_of_type(parameters, G_VARIANT_TYPE("(us)")))
	{
		g_free(self->token);
		g_variant_get(parameters, "(us)", &id, &self->token);
		return;
	}
	if (g_strcmp0(signal, "ActionInvoked") == 0 && g_variant_is_of_type(parameters, G_VARIANT_TYPE("(us)")))
		g_variant_get(parameters, "(u&s)", &id, NULL);
	else if (g_strcmp0(signal, "NotificationClosed") == 0 &&
	         g_variant_is_of_type(parameters, G_VARIANT_TYPE("(uu)")))
		g_variant_get(parameters, "(uu)", &id, NULL);
	else
		return;
	g_hash_table_iter_init(&it, self->ids);
	while (g_hash_table_iter_next(&it, &key, &value))
	{
		g_auto(GStrv) parts = NULL;

		if (GPOINTER_TO_UINT(value) != id)
			continue;
		parts = g_strsplit(key, "\n", 2);
		g_hash_table_iter_remove(&it);
		if (g_strcmp0(signal, "ActionInvoked") == 0 && self->open != NULL)
		{
			g_autofree gchar *token = g_steal_pointer(&self->token);

			/* of no room: just the window */
			if (*parts[0] == '\0')
				self->open(NULL, NULL, token, self->user_data);
			else
				self->open(parts[0], parts[1], token, self->user_data);
		}
		return;
	}
}

LatticeDaemonNotifier *
lattice_daemon_notifier_new(
	GDBusConnection        *bus,
	LatticeDaemonShowsRoom  shows,
	LatticeDaemonOpenRoom   open_room,
	gpointer                user_data
){
	LatticeDaemonNotifier *self = g_object_new(LATTICE_TYPE_DAEMON_NOTIFIER, NULL);

	self->shows = shows;
	self->open = open_room;
	self->user_data = user_data;
	if (bus != NULL)
	{
		self->bus = g_object_ref(bus);
		self->sub = g_dbus_connection_signal_subscribe(bus, SERVICE, SERVICE, NULL, PATH, NULL,
		                                               G_DBUS_SIGNAL_FLAGS_NONE, on_signal, self, NULL);
	}
	return self;
}

typedef struct
{
	LatticeDaemonNotifier *self;   /* ref */
	gchar                 *key;
} Shown;

static void
on_shown(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Shown *shown = user_data;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GError) error = NULL;
	guint32 id;

	reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	if (reply == NULL)
		g_debug("daemon: no notification shown: %s", error->message);
	else
	{
		g_variant_get(reply, "(u)", &id);
		g_hash_table_replace(shown->self->ids, g_steal_pointer(&shown->key), GUINT_TO_POINTER(id));
	}
	g_object_unref(shown->self);
	g_free(shown->key);
	g_free(shown);
}

static gboolean
notifier_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	LatticeDaemonNotifier *self = LATTICE_DAEMON_NOTIFIER(notifier);
	const gchar *account = lattice_notification_get_account_id(notification);
	const gchar *room = lattice_notification_get_room_id(notification);
	gboolean of_room = account != NULL && room != NULL;
	const gchar *body = lattice_notification_get_body(notification);
	LatticeNotificationReason reason = lattice_notification_get_reason(notification);
	g_autofree gchar *text = NULL;
	GVariantBuilder actions;
	GVariantBuilder hints;
	Shown *shown;
	gchar *key;

	if (self->watched && reason == LATTICE_NOTIFICATION_REASON_WATCH)
		return TRUE;
	/* the user is looking at it */
	if (of_room && self->shows != NULL && self->shows(account, room, self->user_data))
		return TRUE;
	if (self->bus == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "no session bus");
		return FALSE;
	}
	/* the body may be read as markup: a message is not */
	text = g_markup_escape_text(body != NULL ? body : "New message", -1);
	/* of no room (a plugin's): it takes the place of no other */
	key = of_room ? g_strdup_printf("%s\n%s", account, room) : g_strdup_printf("\n%u", ++self->next);
	g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
	g_variant_builder_add(&actions, "s", "default");
	g_variant_builder_add(&actions, "s", "Open");
	g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string("org.lattice.Client"));
	g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string("im.received"));
	g_variant_builder_add(&hints, "{sv}", "suppress-sound",
	                      g_variant_new_boolean(!lattice_notification_get_sound(notification)));
	/* never "critical" (2), not even for a mention: desktops show those
	 * through Do Not Disturb, and that is the user's to decide */
	g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(1));
	shown = g_new0(Shown, 1);
	shown->self = g_object_ref(self);
	shown->key = key;
	/* one per room: a newer message takes the place of the older one */
	g_dbus_connection_call(self->bus, SERVICE, PATH, SERVICE, "Notify",
	                       g_variant_new("(susssasa{sv}i)", "lattice",
	                                     GPOINTER_TO_UINT(g_hash_table_lookup(self->ids, key)), "org.lattice.Client",
	                                     lattice_notification_get_title(notification), text, &actions, &hints, -1),
	                       G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_shown, shown);
	return TRUE;
}

static void
notifier_withdraw(
	LatticeNotifier *notifier,
	const gchar     *account_id,
	const gchar     *room_id
){
	LatticeDaemonNotifier *self = LATTICE_DAEMON_NOTIFIER(notifier);
	g_autofree gchar *key = g_strdup_printf("%s\n%s", account_id, room_id);
	guint id = GPOINTER_TO_UINT(g_hash_table_lookup(self->ids, key));

	if (id == 0 || self->bus == NULL)
		return;
	g_hash_table_remove(self->ids, key);
	g_dbus_connection_call(self->bus, SERVICE, PATH, SERVICE, "CloseNotification", g_variant_new("(u)", id), NULL,
	                       G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void
lattice_daemon_notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = notifier_show;
	iface->withdraw = notifier_withdraw;
}
