/* lattice-locate-client.c - where this computer is, from the desktop's location portal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * "Use my location" of the windowed frontends: the XDG location portal, one
 * position, and its session closed again.  Nothing is asked before the user
 * presses the button, and no portal is started to find out whether there is
 * one.
 */

#include "lattice-locate-client.h"

#define PORTAL_NAME     "org.freedesktop.portal.Desktop"
#define PORTAL_PATH     "/org/freedesktop/portal/desktop"
#define PORTAL_LOCATION "org.freedesktop.portal.Location"

/* How long a position may take: the user is asked in this time, too */
#define ANSWER_SECONDS (30)

/* The portal's accuracy: 4 is the street */
#define ACCURACY_STREET (4)

struct _LatticeLocator
{
	GDBusConnection     *bus;
	GCancellable        *cancel;      /* cancelled when it goes: no answer comes after that */
	LatticeLocatorReady  ready;
	LatticeLocatorDone   done;
	gpointer             user_data;
	gboolean             available;
	gboolean             asking;
	gchar               *session;
	guint                signal_id;
	guint                timeout_id;
};

/* Ends the portal's session, if one is open. */
static void
close_session(
	LatticeLocator *self
){
	if (self->signal_id != 0)
		g_dbus_connection_signal_unsubscribe(self->bus, self->signal_id);
	self->signal_id = 0;
	if (self->session != NULL)
		g_dbus_connection_call(self->bus, PORTAL_NAME, self->session, "org.freedesktop.portal.Session", "Close", NULL, NULL,
		                       G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
	g_clear_pointer(&self->session, g_free);
	g_clear_handle_id(&self->timeout_id, g_source_remove);
}

/* The callback may free @self: nothing of it is touched afterwards. */
static void
answer(
	LatticeLocator *self,
	const gchar    *coordinates
){
	close_session(self);
	self->asking = FALSE;
	self->done(coordinates, self->user_data);
}

static void
on_position(
	GDBusConnection *connection,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *interface,
	const gchar     *name,
	GVariant        *parameters,
	gpointer         user_data
){
	LatticeLocator *self = user_data;
	g_autoptr(GVariant) values = NULL;
	g_autoptr(LatticeLocation) location = NULL;
	const gchar *session;
	gdouble latitude;
	gdouble longitude;

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	(void)name;
	if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(oa{sv})")))
		return;
	g_variant_get(parameters, "(&o@a{sv})", &session, &values);
	if (g_strcmp0(session, self->session) != 0)
		return;
	/* the library says whether it is a place on earth */
	if (g_variant_lookup(values, "Latitude", "d", &latitude) && g_variant_lookup(values, "Longitude", "d", &longitude))
		location = lattice_location_new(latitude, longitude, -1, NULL, NULL);
	if (location != NULL)
	{
		gchar a[G_ASCII_DTOSTR_BUF_SIZE];
		gchar b[G_ASCII_DTOSTR_BUF_SIZE];
		g_autofree gchar *text = g_strdup_printf("%s, %s", g_ascii_formatd(a, sizeof a, "%.6f", latitude),
		                                         g_ascii_formatd(b, sizeof b, "%.6f", longitude));

		answer(self, text);
	}
	else
		answer(self, NULL);
}

static gboolean
on_too_long(
	gpointer user_data
){
	LatticeLocator *self = user_data;

	self->timeout_id = 0;
	answer(self, NULL);
	return G_SOURCE_REMOVE;
}

static void
on_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);

	if (reply == NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		LatticeLocator *self = user_data;

		/* it may have been answered, and asked again, meanwhile */
		if (self->asking)
			answer(self, NULL);
	}
}

static void
on_session(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLocator *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	GVariantBuilder options;

	if (reply == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			answer(self, NULL);
		return;
	}
	g_variant_get(reply, "(o)", &self->session);
	/* listened to before it starts: the first position may be the only one */
	self->signal_id = g_dbus_connection_signal_subscribe(self->bus, PORTAL_NAME, PORTAL_LOCATION, "LocationUpdated", PORTAL_PATH,
	                                                     NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_position, self, NULL);
	self->timeout_id = g_timeout_add_seconds(ANSWER_SECONDS, on_too_long, self);
	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	g_dbus_connection_call(self->bus, PORTAL_NAME, PORTAL_PATH, PORTAL_LOCATION, "Start",
	                       g_variant_new("(osa{sv})", self->session, "", &options), NULL, G_DBUS_CALL_FLAGS_NONE, -1,
	                       self->cancel, on_started, self);
}

static void
on_version(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLocator *self = user_data;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);

	/* cancelled is no reply either: @self is gone then */
	if (reply == NULL)
		return;
	self->available = TRUE;
	self->ready(self->user_data);
}

static void
look_for_portal(
	LatticeLocator *self
){
	g_dbus_connection_call(self->bus, PORTAL_NAME, PORTAL_PATH, "org.freedesktop.DBus.Properties", "Get",
	                       g_variant_new("(ss)", PORTAL_LOCATION, "version"), G_VARIANT_TYPE("(v)"),
	                       G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, self->cancel, on_version, self);
}

static void
on_bus(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GDBusConnection) bus = g_bus_get_finish(result, &error);
	LatticeLocator *self = user_data;

	(void)source;
	/* without a bus nothing is offered; cancelled, @self is gone */
	if (bus == NULL)
		return;
	self->bus = g_steal_pointer(&bus);
	look_for_portal(self);
}

LatticeLocator *
lattice_locator_new(
	GDBusConnection     *bus,
	LatticeLocatorReady  ready,
	LatticeLocatorDone   done,
	gpointer             user_data
){
	LatticeLocator *self = g_new0(LatticeLocator, 1);

	self->cancel = g_cancellable_new();
	self->ready = ready;
	self->done = done;
	self->user_data = user_data;
	if (bus != NULL)
	{
		self->bus = g_object_ref(bus);
		look_for_portal(self);
	}
	else
		g_bus_get(G_BUS_TYPE_SESSION, self->cancel, on_bus, self);
	return self;
}

gboolean
lattice_locator_can_ask(
	LatticeLocator *self
){
	return self != NULL && self->available && !self->asking;
}

void
lattice_locator_ask(
	LatticeLocator *self
){
	GVariantBuilder options;

	if (!lattice_locator_can_ask(self))
		return;
	self->asking = TRUE;
	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string("lattice_location"));
	g_variant_builder_add(&options, "{sv}", "accuracy", g_variant_new_uint32(ACCURACY_STREET));
	g_dbus_connection_call(self->bus, PORTAL_NAME, PORTAL_PATH, PORTAL_LOCATION, "CreateSession",
	                       g_variant_new("(a{sv})", &options), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, self->cancel,
	                       on_session, self);
}

void
lattice_locator_free(
	LatticeLocator *self
){
	if (self == NULL)
		return;
	g_cancellable_cancel(self->cancel);
	close_session(self);
	g_clear_object(&self->cancel);
	g_clear_object(&self->bus);
	g_free(self);
}
