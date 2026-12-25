/* test-daemon-notify.c - what the daemon tells the desktop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Linked with liblattice's objects, not its library, for the notifier the
 * daemon makes.  A notification service of the test's own answers on a
 * private D-Bus (GTestDBus), never the real session's.
 *
 * Above all: nothing is "critical".  GNOME, gowl's notifyd and others show
 * a critical notification through Do Not Disturb, and a mention is no
 * reason to decide that for the user.
 */

#include "ipc/lattice-daemon-private.h"

static guint     calls;
static guint     urgencies;   /* how many of them said how urgent they are */
static guint8    highest;
static gboolean  silent;

static void
on_method(
	GDBusConnection       *connection,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *interface,
	const gchar           *method,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	g_autoptr(GVariant) hints = NULL;
	guint8 urgency = 0;

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	(void)user_data;
	if (g_strcmp0(method, "Notify") != 0)
	{
		g_dbus_method_invocation_return_value(invocation, NULL);
		return;
	}
	hints = g_variant_get_child_value(parameters, 6);
	/* the specification's type is a byte: another one would be ignored */
	if (g_variant_lookup(hints, "urgency", "y", &urgency))
		urgencies++;
	highest = MAX(highest, urgency);
	g_variant_lookup(hints, "suppress-sound", "b", &silent);
	g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", ++calls));
}

static GDBusConnection *
connect_to(
	GTestDBus *bus
){
	g_autoptr(GError) error = NULL;
	GDBusConnection *connection;

	connection = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(bus),
	                                                    G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
	                                                    G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL,
	                                                    &error);
	g_assert_no_error(error);
	return connection;
}

static GDBusConnection *
service_up(
	GTestDBus *bus
){
	static const GDBusInterfaceVTable vtable = { on_method, NULL, NULL, { NULL } };
	static const gchar xml[] =
		"<node><interface name='org.freedesktop.Notifications'>"
		"<method name='Notify'><arg type='s' direction='in'/><arg type='u' direction='in'/>"
		"<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
		"<arg type='as' direction='in'/><arg type='a{sv}' direction='in'/><arg type='i' direction='in'/>"
		"<arg type='u' direction='out'/></method>"
		"<method name='CloseNotification'><arg type='u' direction='in'/></method>"
		"</interface></node>";
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(xml, NULL);
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GError) error = NULL;
	GDBusConnection *service = connect_to(bus);

	g_dbus_connection_register_object(service, "/org/freedesktop/Notifications", info->interfaces[0], &vtable, NULL,
	                                  NULL, &error);
	g_assert_no_error(error);
	reply = g_dbus_connection_call_sync(service, "org.freedesktop.DBus", "/org/freedesktop/DBus",
	                                    "org.freedesktop.DBus", "RequestName",
	                                    g_variant_new("(su)", "org.freedesktop.Notifications", 4), NULL,
	                                    G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);
	g_assert_no_error(error);
	return service;
}

/* One of every reason there is, a mention among them, with a sound. */
static void
test_do_not_disturb(void)
{
	g_autofree gchar *program = g_find_program_in_path("dbus-daemon");
	g_autoptr(GTestDBus) bus = NULL;
	g_autoptr(GDBusConnection) service = NULL;
	g_autoptr(GDBusConnection) daemon = NULL;
	g_autoptr(LatticeDaemonNotifier) notifier = NULL;
	GEnumClass *reasons = g_type_class_ref(LATTICE_TYPE_NOTIFICATION_REASON);
	guint i;

	if (program == NULL)
	{
		g_type_class_unref(reasons);
		g_test_skip("no dbus-daemon");
		return;
	}
	bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(bus);
	service = service_up(bus);
	daemon = connect_to(bus);
	notifier = lattice_daemon_notifier_new(daemon, NULL, NULL, NULL);
	g_assert_cmpuint(reasons->n_values, >, 1);
	for (i = 0; i < reasons->n_values; i++)
	{
		g_autoptr(LatticeNotification) notification = NULL;
		g_autoptr(GError) error = NULL;
		gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

		notification = lattice_notification_new("@alice:mock.test", "!main:mock.test", "$event", "Bob",
		                                        "alice: soup is on",
		                                        (LatticeNotificationReason)reasons->values[i].value);
		g_assert_true(lattice_notifier_show(LATTICE_NOTIFIER(notifier), notification, &error));
		g_assert_no_error(error);
		while (calls <= i && g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
		g_assert_cmpuint(calls, ==, i + 1);
		g_assert_cmpuint(urgencies, ==, i + 1);
		g_assert_cmpuint(highest, <, 2);
		g_assert_cmpint(silent, ==, !lattice_notification_get_sound(notification));
	}
	/* the last answers */
	for (i = 0; i < 50; i++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_type_class_unref(reasons);
	lattice_daemon_notifier_detach(notifier);
	g_dbus_connection_close_sync(service, NULL, NULL);
	g_dbus_connection_close_sync(daemon, NULL, NULL);
	g_clear_object(&notifier);
	g_clear_object(&service);
	g_clear_object(&daemon);
	g_test_dbus_down(bus);
}

int
main(
	int   argc,
	char *argv[]
){
	g_setenv("GIO_USE_VFS", "local", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/daemon-notify/do-not-disturb", test_do_not_disturb);
	return g_test_run();
}
