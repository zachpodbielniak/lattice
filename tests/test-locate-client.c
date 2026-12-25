/* test-locate-client.c - "Use my location" of the windowed frontends
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A location portal of our own on a private D-Bus (GTestDBus: its own
 * dbus-daemon, no services, gone with the test).  Neither the real portal nor
 * the developer's session bus is ever asked.
 */

#include <lattice.h>

#include "lattice-locate-client.c"

static const gchar portal_xml[] =
	"<node><interface name='org.freedesktop.portal.Location'>"
	"<method name='CreateSession'><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
	"<method name='Start'><arg type='o' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
	"<arg type='o' direction='out'/></method>"
	"<signal name='LocationUpdated'><arg type='o'/><arg type='a{sv}'/></signal>"
	"<property name='version' type='u' access='read'/>"
	"</interface></node>";
static const gchar session_xml[] =
	"<node><interface name='org.freedesktop.portal.Session'><method name='Close'/></interface></node>";

#define SESSION_PATH "/org/freedesktop/portal/desktop/session/test/one"

typedef enum { SAYS_WHERE, SAYS_NONSENSE, REFUSES, SILENT } Mood;

typedef struct
{
	GDBusConnection *conn;
	guint            object;
	guint            session;
	guint            owner;
	gboolean         owned;
	Mood             mood;
	guint            sessions;
	guint            starts;
	guint            closes;
	guint32          accuracy;
} Portal;

/* What the client was told. */
typedef struct
{
	guint  ready;
	guint  answers;
	gchar *coordinates;
} Heard;

static GTestDBus *test_bus;

static void
tell_where(
	Portal      *p,
	const gchar *session,
	gdouble      latitude,
	gdouble      longitude
){
	GVariantBuilder b;

	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "Latitude", g_variant_new_double(latitude));
	g_variant_builder_add(&b, "{sv}", "Longitude", g_variant_new_double(longitude));
	g_dbus_connection_emit_signal(p->conn, NULL, PORTAL_PATH, PORTAL_LOCATION, "LocationUpdated",
	                              g_variant_new("(oa{sv})", session, &b), NULL);
}

static void
on_call(
	GDBusConnection       *conn,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *interface,
	const gchar           *method,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	Portal *p = user_data;

	if (g_strcmp0(method, "CreateSession") == 0)
	{
		g_autoptr(GVariant) options = g_variant_get_child_value(parameters, 0);

		p->sessions++;
		(void)g_variant_lookup(options, "accuracy", "u", &p->accuracy);
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", SESSION_PATH));
	}
	else if (g_strcmp0(method, "Start") == 0)
	{
		p->starts++;
		if (p->mood == REFUSES)
		{
			g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.portal.Error.NotAllowed", "no");
			return;
		}
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", "/org/freedesktop/portal/desktop/request/test/r"));
		if (p->mood == SAYS_WHERE)
		{
			/* somebody else's session first */
			tell_where(p, "/org/freedesktop/portal/desktop/session/other/one", 1.0, 2.0);
			tell_where(p, SESSION_PATH, 52.5163, 13.3777);
			tell_where(p, SESSION_PATH, 10.0, 10.0);
		}
		else if (p->mood == SAYS_NONSENSE)
			tell_where(p, SESSION_PATH, 1000.0, 13.0);
	}
	else
	{
		p->closes++;
		g_dbus_method_invocation_return_value(invocation, NULL);
	}
}

static GVariant *
on_get(
	GDBusConnection  *conn,
	const gchar      *sender,
	const gchar      *path,
	const gchar      *interface,
	const gchar      *property,
	GError          **error,
	gpointer          user_data
){
	return g_variant_new_uint32(1);
}

static const GDBusInterfaceVTable vtable = { on_call, on_get, NULL, { NULL } };

static void
on_owned(
	GDBusConnection *conn,
	const gchar     *name,
	gpointer         user_data
){
	((Portal *)user_data)->owned = TRUE;
}

static GDBusConnection *
connect_to_bus(void)
{
	g_autoptr(GError) error = NULL;
	GDBusConnection *conn = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(test_bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);

	g_assert_no_error(error);
	return conn;
}

static void
portal_up(
	Portal *p,
	Mood    mood
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(portal_xml, &error);
	g_autoptr(GDBusNodeInfo) session = g_dbus_node_info_new_for_xml(session_xml, &error);

	memset(p, 0, sizeof *p);
	p->mood = mood;
	p->conn = connect_to_bus();
	p->object = g_dbus_connection_register_object(p->conn, PORTAL_PATH, info->interfaces[0], &vtable, p, NULL, &error);
	g_assert_no_error(error);
	p->session = g_dbus_connection_register_object(p->conn, SESSION_PATH, session->interfaces[0], &vtable, p, NULL, &error);
	g_assert_no_error(error);
	p->owner = g_bus_own_name_on_connection(p->conn, PORTAL_NAME, G_BUS_NAME_OWNER_FLAGS_NONE, on_owned, NULL, p, NULL);
	while (!p->owned)
		g_main_context_iteration(NULL, TRUE);
}

static void
portal_down(
	Portal *p
){
	g_bus_unown_name(p->owner);
	g_dbus_connection_unregister_object(p->conn, p->session);
	g_dbus_connection_unregister_object(p->conn, p->object);
	g_dbus_connection_close_sync(p->conn, NULL, NULL);
	g_object_unref(p->conn);
}

static void
heard_ready(
	gpointer user_data
){
	((Heard *)user_data)->ready++;
}

static void
heard_answer(
	const gchar *coordinates,
	gpointer     user_data
){
	Heard *h = user_data;

	h->answers++;
	g_free(h->coordinates);
	h->coordinates = g_strdup(coordinates);
}

static void
until(
	const guint *what,
	guint        n
){
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (*what < n)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(1000);
	}
}

static void
spin(
	guint ms
){
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < end)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(1000);
}

/* One position, the session closed, and asked again only when told to. */
static void
test_once(void)
{
	g_autoptr(GDBusConnection) bus = connect_to_bus();
	LatticeLocator *locator;
	Heard h = { 0 };
	Portal p;

	portal_up(&p, SAYS_WHERE);
	locator = lattice_locator_new(bus, heard_ready, heard_answer, &h);
	g_assert_false(lattice_locator_can_ask(locator));
	until(&h.ready, 1);
	/* it was looked for, not asked */
	g_assert_true(lattice_locator_can_ask(locator));
	g_assert_cmpuint(p.sessions, ==, 0);

	lattice_locator_ask(locator);
	g_assert_false(lattice_locator_can_ask(locator));
	/* a second press while it is asked is none */
	lattice_locator_ask(locator);
	until(&h.answers, 1);
	g_assert_cmpstr(h.coordinates, ==, "52.516300, 13.377700");
	until(&p.closes, 1);
	spin(50);
	g_assert_cmpuint(h.answers, ==, 1);
	g_assert_cmpuint(p.sessions, ==, 1);
	g_assert_cmpuint(p.accuracy, ==, ACCURACY_STREET);

	g_assert_true(lattice_locator_can_ask(locator));
	lattice_locator_ask(locator);
	until(&h.answers, 2);
	lattice_locator_free(locator);
	g_free(h.coordinates);
	portal_down(&p);
}

/* No place on earth, and a refusal, are both "nobody knows". */
static void
test_unknown(void)
{
	static const Mood moods[] = { SAYS_NONSENSE, REFUSES };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(moods); i++)
	{
		g_autoptr(GDBusConnection) bus = connect_to_bus();
		LatticeLocator *locator;
		Heard h = { 0 };
		Portal p;

		portal_up(&p, moods[i]);
		locator = lattice_locator_new(bus, heard_ready, heard_answer, &h);
		until(&h.ready, 1);
		lattice_locator_ask(locator);
		until(&h.answers, 1);
		g_assert_null(h.coordinates);
		until(&p.closes, 1);
		g_assert_true(lattice_locator_can_ask(locator));
		lattice_locator_free(locator);
		portal_down(&p);
	}
}

/* Freed at every step: the session closed, and not a word afterwards. */
static void
test_freed(void)
{
	guint step;

	for (step = 0; step < 4; step++)
	{
		g_autoptr(GDBusConnection) bus = connect_to_bus();
		LatticeLocator *locator;
		Heard h = { 0 };
		Portal p;

		portal_up(&p, SILENT);
		locator = lattice_locator_new(bus, heard_ready, heard_answer, &h);
		if (step > 0)
		{
			until(&h.ready, 1);
			lattice_locator_ask(locator);
		}
		if (step > 1)
			until(&p.sessions, 1);
		if (step > 2)
			until(&p.starts, 1);
		lattice_locator_free(locator);
		if (step > 2)
			until(&p.closes, 1);
		spin(50);
		g_assert_cmpuint(h.ready, ==, step > 0 ? 1 : 0);
		g_assert_cmpuint(h.answers, ==, 0);
		portal_down(&p);
	}
}

/* No portal: nothing is offered. */
static void
test_none(void)
{
	g_autoptr(GDBusConnection) bus = connect_to_bus();
	Heard h = { 0 };
	LatticeLocator *locator = lattice_locator_new(bus, heard_ready, heard_answer, &h);

	spin(200);
	g_assert_cmpuint(h.ready, ==, 0);
	lattice_locator_ask(locator);
	spin(50);
	g_assert_cmpuint(h.answers, ==, 0);
	lattice_locator_free(locator);
	lattice_locator_free(NULL);
}

int
main(
	int    argc,
	char **argv
){
	g_autofree gchar *daemon = g_find_program_in_path("dbus-daemon");
	int status;

	g_test_init(&argc, &argv, NULL);
	if (daemon == NULL)
	{
		g_print("1..0 # SKIP no dbus-daemon for a private test bus\n");
		return 0;
	}
	test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(test_bus);
	g_test_add_func("/locate/once", test_once);
	g_test_add_func("/locate/unknown", test_unknown);
	g_test_add_func("/locate/freed", test_freed);
	g_test_add_func("/locate/none", test_none);
	status = g_test_run();
	g_test_dbus_stop(test_bus);
	g_object_unref(test_bus);
	return status;
}
