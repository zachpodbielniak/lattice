/* test-screen-cast.c - LatticeScreenCast against a fake ScreenCast portal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A private D-Bus (GTestDBus: its own dbus-daemon, no services, gone when
 * the binary ends) carries a fake org.freedesktop.portal.Desktop
 * implemented here: CreateSession, SelectSources, Start and
 * OpenPipeWireRemote with their Request objects and ::Response signals,
 * the Session object (Close, ::Closed).  It records what lattice asks for,
 * so the tests pin that nothing is ever persisted (persist_mode 0, no
 * restore_token: the desktop asks the user every time), one monitor or
 * window is asked for, and the parent window is passed through; and it
 * answers with a cancelled picker, a closed session, hostile results (no
 * stream, node 0, no source types) or no portal at all.  No real portal,
 * screen or PipeWire is touched: the "PipeWire" fd is /dev/null.
 */

#include <lattice.h>
#include <gio/gunixfdlist.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"

typedef enum
{
	START_OK,
	START_CANCEL,
	START_NO_STREAM,
	START_NODE_ZERO
} StartMode;

typedef struct
{
	GDBusConnection *conn;
	guint            owner_id;
	guint            object_id;
	guint            session_id;
	gboolean         owned;
	guint32          source_types;
	StartMode        start_mode;
	/* what lattice asked */
	GVariant        *select_options;
	gchar           *parent_window;
	gchar           *session_path;
	guint            closes;
	guint            starts;
} FakePortal;

static const gchar portal_xml[] =
	"<node>"
	" <interface name='org.freedesktop.portal.ScreenCast'>"
	"  <method name='CreateSession'><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
	"  <method name='SelectSources'><arg type='o' direction='in'/><arg type='a{sv}' direction='in'/>"
	"   <arg type='o' direction='out'/></method>"
	"  <method name='Start'><arg type='o' direction='in'/><arg type='s' direction='in'/>"
	"   <arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
	"  <method name='OpenPipeWireRemote'><arg type='o' direction='in'/><arg type='a{sv}' direction='in'/>"
	"   <arg type='h' direction='out'/></method>"
	"  <property name='AvailableSourceTypes' type='u' access='read'/>"
	"  <property name='AvailableCursorModes' type='u' access='read'/>"
	"  <property name='version' type='u' access='read'/>"
	" </interface>"
	"</node>";

static const gchar session_xml[] =
	"<node>"
	" <interface name='org.freedesktop.portal.Session'>"
	"  <method name='Close'/>"
	"  <signal name='Closed'><arg type='a{sv}'/></signal>"
	" </interface>"
	"</node>";

/* The Request path the portal uses for @sender's @token. */
static gchar *
request_path(
	const gchar *sender,
	const gchar *token
){
	g_autofree gchar *s = g_strdup(sender + 1);
	gchar *p;

	for (p = s; *p != '\0'; p++)
		if (*p == '.')
			*p = '_';
	return g_strdup_printf(PORTAL_PATH "/request/%s/%s", s, token);
}

typedef struct
{
	FakePortal *portal;
	gchar      *sender;
	gchar      *path;
	guint32     response;
	GVariant   *results;
} PendingResponse;

static gboolean
emit_response(
	gpointer data
){
	PendingResponse *r;

	r = data;
	g_dbus_connection_emit_signal(r->portal->conn, r->sender, r->path, "org.freedesktop.portal.Request", "Response",
	                              g_variant_new("(u@a{sv})", r->response, r->results), NULL);
	g_variant_unref(r->results);
	g_free(r->sender);
	g_free(r->path);
	g_free(r);
	return G_SOURCE_REMOVE;
}

/* Answers the method with the Request path, then (after it) ::Response. */
static void
answer(
	FakePortal            *portal,
	GDBusMethodInvocation *invocation,
	GVariant              *options,
	guint32                response,
	GVariant              *results
){
	const gchar *token;
	PendingResponse *r;

	g_assert_true(g_variant_lookup(options, "handle_token", "&s", &token));
	r = g_new0(PendingResponse, 1);
	r->portal = portal;
	r->sender = g_strdup(g_dbus_method_invocation_get_sender(invocation));
	r->path = request_path(r->sender, token);
	r->response = response;
	r->results = g_variant_ref_sink(results);
	g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", r->path));
	g_idle_add(emit_response, r);
}

static void
session_method(
	GDBusConnection       *conn,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *iface,
	const gchar           *method,
	GVariant              *params,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	FakePortal *portal;

	portal = user_data;
	if (g_strcmp0(method, "Close") == 0)
		portal->closes++;
	g_dbus_method_invocation_return_value(invocation, NULL);
}

static const GDBusInterfaceVTable session_vtable = { session_method, NULL, NULL, { 0 } };

static void
portal_method(
	GDBusConnection       *conn,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *iface,
	const gchar           *method,
	GVariant              *params,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	FakePortal *portal;
	g_autoptr(GVariant) options = NULL;
	GVariantBuilder results;

	portal = user_data;
	g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
	if (g_strcmp0(method, "CreateSession") == 0)
	{
		const gchar *token;
		g_autofree gchar *s = g_strdup(sender + 1);
		gchar *p;
		g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(session_xml, NULL);

		g_variant_get(params, "(@a{sv})", &options);
		g_assert_true(g_variant_lookup(options, "session_handle_token", "&s", &token));
		for (p = s; *p != '\0'; p++)
			if (*p == '.')
				*p = '_';
		g_free(portal->session_path);
		portal->session_path = g_strdup_printf(PORTAL_PATH "/session/%s/%s", s, token);
		portal->session_id = g_dbus_connection_register_object(conn, portal->session_path, info->interfaces[0],
		                                                       &session_vtable, portal, NULL, NULL);
		g_variant_builder_add(&results, "{sv}", "session_handle", g_variant_new_string(portal->session_path));
		answer(portal, invocation, options, 0, g_variant_builder_end(&results));
		return;
	}
	if (g_strcmp0(method, "SelectSources") == 0)
	{
		const gchar *session;

		g_variant_get(params, "(&o@a{sv})", &session, &options);
		g_assert_cmpstr(session, ==, portal->session_path);
		g_clear_pointer(&portal->select_options, g_variant_unref);
		portal->select_options = g_variant_ref(options);
		answer(portal, invocation, options, 0, g_variant_builder_end(&results));
		return;
	}
	if (g_strcmp0(method, "Start") == 0)
	{
		const gchar *session;
		const gchar *parent;
		GVariantBuilder streams;

		g_variant_get(params, "(&o&s@a{sv})", &session, &parent, &options);
		g_assert_cmpstr(session, ==, portal->session_path);
		g_free(portal->parent_window);
		portal->parent_window = g_strdup(parent);
		portal->starts++;
		g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
		if (portal->start_mode == START_OK || portal->start_mode == START_NODE_ZERO)
			g_variant_builder_add(&streams, "(u@a{sv})", portal->start_mode == START_OK ? 42u : 0u,
			                      g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0));
		g_variant_builder_add(&results, "{sv}", "streams", g_variant_builder_end(&streams));
		answer(portal, invocation, options, portal->start_mode == START_CANCEL ? 1 : 0,
		       g_variant_builder_end(&results));
		return;
	}
	if (g_strcmp0(method, "OpenPipeWireRemote") == 0)
	{
		g_autoptr(GUnixFDList) fds = g_unix_fd_list_new();
		gint fd;
		gint index;

		g_variant_builder_clear(&results);
		fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
		g_assert_cmpint(fd, >=, 0);
		index = g_unix_fd_list_append(fds, fd, NULL);
		close(fd);
		g_dbus_method_invocation_return_value_with_unix_fd_list(invocation, g_variant_new("(h)", index), fds);
		return;
	}
	g_variant_builder_clear(&results);
	g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "no %s", method);
}

static GVariant *
portal_property(
	GDBusConnection  *conn,
	const gchar      *sender,
	const gchar      *path,
	const gchar      *iface,
	const gchar      *name,
	GError          **error,
	gpointer          user_data
){
	FakePortal *portal;

	portal = user_data;
	if (g_strcmp0(name, "AvailableSourceTypes") == 0)
		return g_variant_new_uint32(portal->source_types);
	if (g_strcmp0(name, "AvailableCursorModes") == 0)
		return g_variant_new_uint32(1 | 2 | 4);
	return g_variant_new_uint32(5);
}

static const GDBusInterfaceVTable portal_vtable = { portal_method, portal_property, NULL, { 0 } };

static void
on_name_acquired(
	GDBusConnection *conn,
	const gchar     *name,
	gpointer         user_data
){
	((FakePortal *)user_data)->owned = TRUE;
}

static FakePortal *
fake_portal_new(
	GTestDBus *bus
){
	FakePortal *portal;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDBusNodeInfo) info = NULL;

	portal = g_new0(FakePortal, 1);
	portal->source_types = 1 | 2 | 4;
	portal->conn = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL,
		&error);
	g_assert_no_error(error);
	info = g_dbus_node_info_new_for_xml(portal_xml, &error);
	g_assert_no_error(error);
	portal->object_id = g_dbus_connection_register_object(portal->conn, PORTAL_PATH, info->interfaces[0],
	                                                      &portal_vtable, portal, NULL, &error);
	g_assert_no_error(error);
	portal->owner_id = g_bus_own_name_on_connection(portal->conn, PORTAL_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
	                                                on_name_acquired, NULL, portal, NULL);
	while (!portal->owned)
		g_main_context_iteration(NULL, TRUE);
	return portal;
}

static void
fake_portal_free(
	FakePortal *portal
){
	g_bus_unown_name(portal->owner_id);
	if (portal->session_id != 0)
		g_dbus_connection_unregister_object(portal->conn, portal->session_id);
	g_dbus_connection_unregister_object(portal->conn, portal->object_id);
	g_dbus_connection_flush_sync(portal->conn, NULL, NULL);
	g_dbus_connection_close_sync(portal->conn, NULL, NULL);
	g_object_unref(portal->conn);
	g_clear_pointer(&portal->select_options, g_variant_unref);
	g_free(portal->parent_window);
	g_free(portal->session_path);
	g_free(portal);
}

static void
store_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	*(GAsyncResult **)user_data = g_object_ref(result);
}

static void
wait_for(
	GAsyncResult **result
){
	gint64 deadline;

	deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	while (*result == NULL)
	{
		g_main_context_iteration(NULL, TRUE);
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
	}
}

static void
spin(
	guint ms
){
	gint64 until;

	until = g_get_monotonic_time() + (gint64)ms * 1000;
	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

/* Starts @cast with @parent; returns whether it went active, *error set. */
static gboolean
start(
	LatticeScreenCast  *cast,
	const gchar        *parent,
	GError            **error
){
	g_autoptr(GAsyncResult) result = NULL;

	lattice_screen_cast_start_async(cast, parent, NULL, store_result, &result);
	wait_for(&result);
	return lattice_screen_cast_start_finish(cast, result, error);
}

static GTestDBus *test_bus;

static gboolean
have_bus(void)
{
	if (test_bus == NULL)
	{
		g_test_skip("no dbus-daemon for a private test bus");
		return FALSE;
	}
	return TRUE;
}

/* Picked and stopped; nothing persisted; the session closed. */
static void
test_start_stop(void)
{
	FakePortal *portal;
	g_autoptr(LatticeScreenCast) cast = NULL;
	g_autoptr(GError) error = NULL;
	guint32 u;
	gboolean b;
	gint fd;

	if (!have_bus())
		return;
	portal = fake_portal_new(test_bus);
	cast = lattice_screen_cast_new();
	g_assert_false(lattice_screen_cast_get_active(cast));
	g_assert_cmpint(lattice_screen_cast_get_fd(cast), ==, -1);
	g_assert_true(start(cast, "wayland:handle-1", &error));
	g_assert_no_error(error);
	g_assert_true(lattice_screen_cast_get_active(cast));
	g_assert_cmpuint(lattice_screen_cast_get_node_id(cast), ==, 42);
	fd = lattice_screen_cast_get_fd(cast);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpstr(portal->parent_window, ==, "wayland:handle-1");

	/* what was asked: one monitor or window (not virtual), the cursor
	 * drawn in, nothing persisted, never a restore token */
	g_assert_nonnull(portal->select_options);
	g_assert_true(g_variant_lookup(portal->select_options, "types", "u", &u));
	g_assert_cmpuint(u, ==, 1 | 2);
	g_assert_true(g_variant_lookup(portal->select_options, "multiple", "b", &b));
	g_assert_false(b);
	g_assert_true(g_variant_lookup(portal->select_options, "cursor_mode", "u", &u));
	g_assert_cmpuint(u, ==, 2);
	g_assert_true(g_variant_lookup(portal->select_options, "persist_mode", "u", &u));
	g_assert_cmpuint(u, ==, 0);
	g_assert_null(g_variant_lookup_value(portal->select_options, "restore_token", NULL));

	/* a second start while active is refused */
	g_assert_false(start(cast, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);

	/* stop: the session is closed, the fd too */
	lattice_screen_cast_stop(cast);
	g_assert_false(lattice_screen_cast_get_active(cast));
	g_assert_cmpint(lattice_screen_cast_get_fd(cast), ==, -1);
	g_assert_cmpuint(lattice_screen_cast_get_node_id(cast), ==, 0);
	while (portal->closes == 0)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(fcntl(fd, F_GETFD), ==, -1);

	/* asking again asks again (the picker every time) */
	g_assert_true(start(cast, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(portal->starts, ==, 2);
	g_assert_cmpstr(portal->parent_window, ==, "");
	lattice_screen_cast_stop(cast);
	g_clear_object(&cast);
	spin(50);
	fake_portal_free(portal);
}

/* The user cancels the picker: G_IO_ERROR_CANCELLED, the session closed. */
static void
test_cancelled(void)
{
	FakePortal *portal;
	g_autoptr(LatticeScreenCast) cast = NULL;
	g_autoptr(GError) error = NULL;

	if (!have_bus())
		return;
	portal = fake_portal_new(test_bus);
	portal->start_mode = START_CANCEL;
	cast = lattice_screen_cast_new();
	g_assert_false(start(cast, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_false(lattice_screen_cast_get_active(cast));
	while (portal->closes == 0)
		g_main_context_iteration(NULL, TRUE);
	g_clear_object(&cast);
	spin(50);
	fake_portal_free(portal);
}

static void
on_closed(
	LatticeScreenCast *cast,
	gpointer           user_data
){
	(*(guint *)user_data)++;
}

/* The desktop's own "stop sharing": ::closed, inactive, fd closed. */
static void
test_closed_by_desktop(void)
{
	FakePortal *portal;
	g_autoptr(LatticeScreenCast) cast = NULL;
	g_autoptr(GError) error = NULL;
	guint closed;
	gint fd;

	if (!have_bus())
		return;
	portal = fake_portal_new(test_bus);
	cast = lattice_screen_cast_new();
	closed = 0;
	g_signal_connect(cast, "closed", G_CALLBACK(on_closed), &closed);
	g_assert_true(start(cast, NULL, &error));
	fd = lattice_screen_cast_get_fd(cast);
	g_dbus_connection_emit_signal(portal->conn, NULL, portal->session_path, "org.freedesktop.portal.Session",
	                              "Closed", g_variant_new("(@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sv}"),
	                                                                                    NULL, 0)), NULL);
	while (closed == 0)
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(lattice_screen_cast_get_active(cast));
	g_assert_cmpint(fcntl(fd, F_GETFD), ==, -1);
	/* the portal closed it itself: lattice does not ask it to again */
	spin(50);
	g_assert_cmpuint(portal->closes, ==, 0);
	g_clear_object(&cast);
	spin(50);
	fake_portal_free(portal);
}

/* Answers that make no sense are failures, never a share. */
static void
test_hostile(void)
{
	FakePortal *portal;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *long_parent = NULL;
	LatticeScreenCast *cast;

	if (!have_bus())
		return;
	portal = fake_portal_new(test_bus);

	/* no stream picked */
	portal->start_mode = START_NO_STREAM;
	cast = lattice_screen_cast_new();
	g_assert_false(start(cast, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_assert_false(lattice_screen_cast_get_active(cast));
	g_clear_error(&error);
	g_object_unref(cast);

	/* a stream without a node */
	portal->start_mode = START_NODE_ZERO;
	cast = lattice_screen_cast_new();
	g_assert_false(start(cast, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);
	g_object_unref(cast);

	/* a portal that can capture neither a monitor nor a window */
	portal->start_mode = START_OK;
	portal->source_types = 4;
	cast = lattice_screen_cast_new();
	g_assert_false(start(cast, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	g_object_unref(cast);

	/* an oversized parent handle is not passed on */
	portal->source_types = 1;
	long_parent = g_strnfill(300, 'x');
	cast = lattice_screen_cast_new();
	g_assert_true(start(cast, long_parent, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(portal->parent_window, ==, "");
	lattice_screen_cast_stop(cast);
	g_object_unref(cast);
	spin(50);
	fake_portal_free(portal);
}

/* No portal on the bus: not supported (and nothing activated). */
static void
test_no_portal(void)
{
	g_autoptr(LatticeScreenCast) cast = NULL;
	g_autoptr(GError) error = NULL;

	if (!have_bus())
		return;
	cast = lattice_screen_cast_new();
	g_assert_false(start(cast, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_assert_false(lattice_screen_cast_get_active(cast));
}

/* ── a phone, which has no portal ────────────────────────────────────── */

typedef struct
{
	gboolean refuses;   /* there is no window to ask from */
	guint    asked;
	guint    shown;
	guint    stopped;
	gint     width;
	gint     height;
} FakePhone;

static gboolean
phone_ask(
	gpointer   user_data,
	GError   **error
){
	FakePhone *phone = user_data;

	phone->asked++;
	if (phone->refuses)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "no window");
	return !phone->refuses;
}

static gboolean
phone_show(
	gpointer   window,
	gint       width,
	gint       height,
	gpointer   user_data,
	GError   **error
){
	FakePhone *phone = user_data;

	(void)error;
	g_assert_nonnull(window);
	phone->shown++;
	phone->width = width;
	phone->height = height;
	return TRUE;
}

static void
phone_stop(
	gpointer user_data
){
	((FakePhone *)user_data)->stopped++;
}

static void
count_closed(
	LatticeScreenCast *cast,
	gpointer           user_data
){
	(void)cast;
	(*(guint *)user_data)++;
}

/* The frontend asks Android, and what Android says arrives: allowed, turned,
 * refused, ended from outside; one cast at a time. */
static void
test_phone(void)
{
	FakePhone phone = { 0 };
	g_autoptr(LatticeScreenCast) cast = lattice_screen_cast_new();
	g_autoptr(LatticeScreenCast) other = lattice_screen_cast_new();
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	guint closed = 0;

	lattice_screen_cast_set_phone(phone_ask, phone_show, phone_stop, &phone);
	g_signal_connect(cast, "closed", G_CALLBACK(count_closed), &closed);
	/* nobody asked: nothing to answer */
	lattice_screen_cast_phone_event(LATTICE_SCREEN_PHONE_READY, 100, 200);
	g_assert_cmpuint(phone.shown, ==, 0);

	lattice_screen_cast_start_async(cast, NULL, NULL, store_result, &result);
	g_assert_cmpuint(phone.asked, ==, 1);
	/* the screen is taken */
	g_assert_false(start(other, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	g_assert_cmpuint(phone.stopped, ==, 0);
	lattice_screen_cast_phone_event(LATTICE_SCREEN_PHONE_READY, 1080, 2400);
	spin(20);
	g_assert_true(lattice_screen_cast_start_finish(cast, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_true(lattice_screen_cast_get_active(cast));
	g_assert_cmpuint(phone.shown, ==, 1);

	/* turned: the same cast, another place */
	lattice_screen_cast_phone_event(LATTICE_SCREEN_PHONE_RESIZED, 2400, 1080);
	g_assert_cmpuint(phone.shown, ==, 2);
	g_assert_cmpint(phone.width, >, phone.height);
	g_assert_cmpuint(closed, ==, 0);

	/* ended in Android's bar */
	lattice_screen_cast_phone_event(LATTICE_SCREEN_PHONE_ENDED, 0, 0);
	g_assert_cmpuint(closed, ==, 1);
	g_assert_false(lattice_screen_cast_get_active(cast));
	g_assert_cmpuint(phone.stopped, ==, 1);

	/* refused, and then the other one may */
	lattice_screen_cast_start_async(cast, NULL, NULL, store_result, &result);
	lattice_screen_cast_phone_event(LATTICE_SCREEN_PHONE_REFUSED, 0, 0);
	spin(20);
	g_assert_false(lattice_screen_cast_start_finish(cast, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_cmpuint(closed, ==, 1);
	lattice_screen_cast_start_async(other, NULL, NULL, store_result, &result);
	lattice_screen_cast_phone_event(LATTICE_SCREEN_PHONE_READY, 0, 0);
	spin(20);
	/* a screen without a size */
	g_assert_false(lattice_screen_cast_start_finish(other, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);

	phone.refuses = TRUE;
	g_assert_false(start(cast, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	lattice_screen_cast_set_phone(NULL, NULL, NULL, NULL);
}

int
main(
	int    argc,
	char **argv
){
	g_autofree gchar *daemon = NULL;
	gint status;

	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/screen-cast/no-portal", test_no_portal);
	g_test_add_func("/screen-cast/start-stop", test_start_stop);
	g_test_add_func("/screen-cast/cancelled", test_cancelled);
	g_test_add_func("/screen-cast/closed-by-desktop", test_closed_by_desktop);
	g_test_add_func("/screen-cast/hostile", test_hostile);
	g_test_add_func("/screen-cast/phone", test_phone);
	/* a private bus of our own; never the session's */
	daemon = g_find_program_in_path("dbus-daemon");
	if (daemon != NULL)
	{
		test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
		g_test_dbus_up(test_bus);
	}
	status = g_test_run();
	if (test_bus != NULL)
	{
		g_test_dbus_down(test_bus);
		g_object_unref(test_bus);
	}
	return status;
}
