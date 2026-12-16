/* lattice-instance.c - one running window per account store
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two copies of lattice on one store are two copies of one Matrix device:
 * both load the same Megolm and Olm sessions into memory when they start
 * and write them back, so they encrypt different messages with the same
 * key and index (the other side refuses the second as a replay), and a key
 * sent to the device reaches only the copy that synced first.  So a window
 * claims its store while it runs, and a later start shows that window
 * instead of opening the store again.
 *
 *   claim    the window asks the session bus for a name made from the
 *            store's directory.  The bus gives it to one program only, so
 *            two starts at the same moment cannot both win.
 *   show     a start that does not get the name calls Show on its owner,
 *            which presents its window (from the tray too, ui.close_to_tray)
 *   check    a frontend without a window (the terminal, the web server)
 *            calls Ping: is there a window on this store?
 *
 * The name comes from the directory, so other profiles ($HOME,
 * $XDG_DATA_HOME) never meet, and it is a hash: the path is not on the
 * bus.  Show takes the launcher's activation token and does nothing but
 * emit ::show; it never opens the app lock.  Without a session bus, or
 * with something that is no lattice on the name, lattice starts as usual.
 *
 * These calls block, for at most the timeout.  They are for a program's
 * start, before its main loop runs and before anything is on screen.
 */

#include "lattice.h"

#include <stdlib.h>
#include <string.h>

#define INSTANCE_PATH  "/org/lattice/Client/Copy"
#define INSTANCE_IFACE "org.lattice.Client.Copy"
#define NAME_PREFIX    "org.lattice.Client.Copy.x"

/* RequestName: do not wait in line; its answers */
#define NAME_FLAG_DO_NOT_QUEUE (4u)
#define NAME_REPLY_OWNER       (1u)
#define NAME_REPLY_ALREADY     (4u)

/* a copy that is just quitting gives the name back: how often to try again */
#define CLAIM_TRIES (3)

/* the longest activation token passed on */
#define TOKEN_MAX (512)

/**
 * LatticeInstance:
 *
 * The claim of one running window on an account store, and the way a
 * later start finds it.
 */
struct _LatticeInstance
{
	GObject          parent_instance;

	gchar           *name;        /* the well-known name of the store's window */
	GDBusConnection *bus;         /* while claimed */
	guint            object_id;
	guint            timeout_ms;
};

G_DEFINE_FINAL_TYPE(LatticeInstance, lattice_instance, G_TYPE_OBJECT)

enum
{
	SIGNAL_SHOW,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static const gchar instance_xml[] =
	"<node>"
	" <interface name='" INSTANCE_IFACE "'>"
	"  <method name='Show'><arg name='activation_token' type='s' direction='in'/></method>"
	"  <method name='Ping'/>"
	" </interface>"
	"</node>";

static void
lattice_instance_dispose(
	GObject *object
){
	lattice_instance_release(LATTICE_INSTANCE(object));
	G_OBJECT_CLASS(lattice_instance_parent_class)->dispose(object);
}

static void
lattice_instance_finalize(
	GObject *object
){
	g_free(LATTICE_INSTANCE(object)->name);
	G_OBJECT_CLASS(lattice_instance_parent_class)->finalize(object);
}

static void
lattice_instance_class_init(
	LatticeInstanceClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_instance_dispose;
	object_class->finalize = lattice_instance_finalize;

	/**
	 * LatticeInstance::show:
	 * @self: the instance
	 * @activation_token: (nullable): the launcher's activation token, to
	 *   present the window with
	 *
	 * lattice was started again (or another program on the session bus
	 * asked): show the window.  The app lock stays as it is.
	 */
	signals[SIGNAL_SHOW] = g_signal_new("show", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                    G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
lattice_instance_init(
	LatticeInstance *self
){
	self->timeout_ms = LATTICE_INSTANCE_TIMEOUT_MS;
}

/*
 * resolve_dir:
 *
 * @path with symbolic links resolved.  The store's directory may not exist
 * yet (a first start), so the part that exists is resolved and the rest
 * kept: the name must not change once the directory is made (/home is a
 * link on some systems).
 */
static gchar *
resolve_dir(
	const gchar *path
){
	g_autofree gchar *head = g_canonicalize_filename(path, NULL);
	g_autofree gchar *tail = NULL;

	for (;;)
	{
		gchar *real = realpath(head, NULL);
		gchar *base;
		gchar *dir;

		if (real != NULL)
		{
			gchar *out = tail != NULL ? g_build_filename(real, tail, NULL) : g_strdup(real);

			free(real);
			return out;
		}
		dir = g_path_get_dirname(head);
		if (strcmp(dir, head) == 0)
		{
			g_free(dir);
			return g_canonicalize_filename(path, NULL);
		}
		base = g_path_get_basename(head);
		if (tail != NULL)
		{
			gchar *longer = g_build_filename(base, tail, NULL);

			g_free(base);
			base = longer;
		}
		g_free(tail);
		tail = base;
		g_free(head);
		head = dir;
	}
}

/**
 * lattice_instance_new:
 * @data_dir: where the accounts and their stores are
 *   (lattice_account_manager_get_data_dir())
 *
 * The instance for the store in @data_dir; nothing is on the bus yet.
 * Follows symbolic links, so it reads the disk: call it at start-up, not
 * on a running main loop.
 *
 * Returns: (transfer full): a new #LatticeInstance
 */
LatticeInstance *
lattice_instance_new(
	const gchar *data_dir
){
	LatticeInstance *self;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *hash = NULL;

	g_return_val_if_fail(data_dir != NULL, NULL);
	self = g_object_new(LATTICE_TYPE_INSTANCE, NULL);
	dir = resolve_dir(data_dir);
	hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, dir, -1);
	self->name = g_strdup_printf(NAME_PREFIX "%.32s", hash);
	return self;
}

/**
 * lattice_instance_get_bus_name:
 * @self: a #LatticeInstance
 *
 * Returns: (transfer none): the name the store's window has on the session
 *   bus
 */
const gchar *
lattice_instance_get_bus_name(
	LatticeInstance *self
){
	g_return_val_if_fail(LATTICE_IS_INSTANCE(self), NULL);
	return self->name;
}

/**
 * lattice_instance_set_timeout:
 * @self: a #LatticeInstance
 * @timeout_ms: milliseconds
 *
 * How long a running copy is given to answer (%LATTICE_INSTANCE_TIMEOUT_MS
 * unless set).  Tests shorten it.
 */
void
lattice_instance_set_timeout(
	LatticeInstance *self,
	guint            timeout_ms
){
	g_return_if_fail(LATTICE_IS_INSTANCE(self));
	self->timeout_ms = MAX(timeout_ms, 1);
}

static void
instance_method(
	GDBusConnection       *connection,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *interface,
	const gchar           *method,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	LatticeInstance *self = LATTICE_INSTANCE(user_data);
	const gchar *token = NULL;

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	/* GDBus checked the name and the arguments; Ping only wants an answer */
	if (strcmp(method, "Show") == 0)
	{
		g_variant_get(parameters, "(&s)", &token);
		g_signal_emit(self, signals[SIGNAL_SHOW], 0,
		              *token != '\0' && strlen(token) <= TOKEN_MAX ? token : NULL);
	}
	g_dbus_method_invocation_return_value(invocation, NULL);
}

static const GDBusInterfaceVTable instance_vtable = { instance_method, NULL, NULL, { 0 } };

/*
 * call_owner:
 *
 * Calls @method on the name's owner; @answered is the result when it
 * answers.  Sets @gone when the owner left (or there is none): the name
 * may be free now.
 */
static LatticeInstanceResult
call_owner(
	LatticeInstance       *self,
	GDBusConnection       *bus,
	const gchar           *method,
	GVariant              *parameters,
	LatticeInstanceResult  answered,
	gboolean              *gone
){
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GError) error = NULL;

	*gone = FALSE;
	reply = g_dbus_connection_call_sync(bus, self->name, INSTANCE_PATH, INSTANCE_IFACE, method, parameters,
	                                    G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NO_AUTO_START,
	                                    (gint)self->timeout_ms, NULL, &error);
	if (reply != NULL)
		return answered;
	if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
	    g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER) ||
	    g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY))
	{
		/* no such name, or the owner left the bus without answering (it
		 * was quitting) */
		*gone = TRUE;
		return LATTICE_INSTANCE_ALONE;
	}
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ||
	    g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_TIMED_OUT))
		return LATTICE_INSTANCE_SILENT;
	/* an answer no lattice gives: not a copy of ours */
	g_warning("Another program holds %s; starting without it", self->name);
	return LATTICE_INSTANCE_ALONE;
}

/**
 * lattice_instance_claim:
 * @self: a #LatticeInstance
 * @bus: (nullable): the session bus, or %NULL when there is none
 * @activation_token: (nullable): the activation token this start was given
 *
 * Claims the store for this window, for as long as @self and @bus live, or
 * shows the window that holds it.  #LatticeInstance::show is emitted on
 * the thread-default main context of the caller.  Blocks, for at most the
 * timeout: call it before the main loop runs.
 *
 * |[<!-- language="C" -->
 * g_autoptr(LatticeInstance) instance = lattice_instance_new (data_dir);
 *
 * if (lattice_instance_claim (instance, bus, NULL) != LATTICE_INSTANCE_ALONE)
 *     return 0;
 * ]|
 *
 * Returns: %LATTICE_INSTANCE_ALONE to go on; anything else means another
 *   window has the store and this one must not open it
 */
LatticeInstanceResult
lattice_instance_claim(
	LatticeInstance *self,
	GDBusConnection *bus,
	const gchar     *activation_token
){
	g_autoptr(GDBusNodeInfo) info = NULL;
	guint tries;

	g_return_val_if_fail(LATTICE_IS_INSTANCE(self), LATTICE_INSTANCE_ALONE);
	g_return_val_if_fail(bus == NULL || G_IS_DBUS_CONNECTION(bus), LATTICE_INSTANCE_ALONE);
	if (bus == NULL || self->object_id != 0)
		return LATTICE_INSTANCE_ALONE;
	if (activation_token == NULL || strlen(activation_token) > TOKEN_MAX ||
	    !g_utf8_validate(activation_token, -1, NULL))
		activation_token = "";
	/* the object first: whoever sees the name may call it at once */
	info = g_dbus_node_info_new_for_xml(instance_xml, NULL);
	self->object_id = g_dbus_connection_register_object(bus, INSTANCE_PATH, info->interfaces[0], &instance_vtable,
	                                                    self, NULL, NULL);
	if (self->object_id == 0)
		return LATTICE_INSTANCE_ALONE;
	self->bus = g_object_ref(bus);
	for (tries = 0; tries < CLAIM_TRIES; tries++)
	{
		g_autoptr(GVariant) reply = NULL;
		g_autoptr(GError) error = NULL;
		LatticeInstanceResult result;
		guint32 answer;
		gboolean gone;

		reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		                                    "org.freedesktop.DBus", "RequestName",
		                                    g_variant_new("(su)", self->name, NAME_FLAG_DO_NOT_QUEUE),
		                                    G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, (gint)self->timeout_ms,
		                                    NULL, &error);
		if (reply == NULL)
		{
			g_debug("instance: no name: %s", error->message);
			break;
		}
		g_variant_get(reply, "(u)", &answer);
		if (answer == NAME_REPLY_OWNER || answer == NAME_REPLY_ALREADY)
			return LATTICE_INSTANCE_ALONE;
		result = call_owner(self, bus, "Show", g_variant_new("(s)", activation_token), LATTICE_INSTANCE_SHOWN, &gone);
		if (result != LATTICE_INSTANCE_ALONE)
		{
			lattice_instance_release(self);
			return result;
		}
		if (!gone)
			break;
	}
	/* no name to be had: start as if there were no bus */
	lattice_instance_release(self);
	return LATTICE_INSTANCE_ALONE;
}

/**
 * lattice_instance_check:
 * @self: a #LatticeInstance
 * @bus: (nullable): the session bus, or %NULL when there is none
 *
 * Whether a window holds the store.  Claims nothing and shows nothing: for
 * a frontend that has no window of its own (the terminal, the web
 * server).  Blocks like lattice_instance_claim().
 *
 * Returns: %LATTICE_INSTANCE_ALONE when no window holds the store,
 *   %LATTICE_INSTANCE_RUNNING or %LATTICE_INSTANCE_SILENT otherwise
 */
LatticeInstanceResult
lattice_instance_check(
	LatticeInstance *self,
	GDBusConnection *bus
){
	gboolean gone;

	g_return_val_if_fail(LATTICE_IS_INSTANCE(self), LATTICE_INSTANCE_ALONE);
	g_return_val_if_fail(bus == NULL || G_IS_DBUS_CONNECTION(bus), LATTICE_INSTANCE_ALONE);
	if (bus == NULL)
		return LATTICE_INSTANCE_ALONE;
	return call_owner(self, bus, "Ping", NULL, LATTICE_INSTANCE_RUNNING, &gone);
}

/**
 * lattice_instance_check_session:
 * @self: a #LatticeInstance
 *
 * lattice_instance_check() over a connection of its own to the session bus,
 * closed again at once: a terminal or server process is not tied to the
 * desktop session by it.
 *
 * Returns: %LATTICE_INSTANCE_ALONE when no window holds the store (or
 *   there is no session bus)
 */
LatticeInstanceResult
lattice_instance_check_session(
	LatticeInstance *self
){
	g_autofree gchar *address = NULL;
	g_autoptr(GDBusConnection) bus = NULL;
	LatticeInstanceResult result;

	g_return_val_if_fail(LATTICE_IS_INSTANCE(self), LATTICE_INSTANCE_ALONE);
	address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (address == NULL)
		return LATTICE_INSTANCE_ALONE;
	bus = g_dbus_connection_new_for_address_sync(address,
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL,
		NULL);
	if (bus == NULL)
		return LATTICE_INSTANCE_ALONE;
	result = lattice_instance_check(self, bus);
	g_dbus_connection_close_sync(bus, NULL, NULL);
	return result;
}

/**
 * lattice_instance_result_describe:
 * @result: a #LatticeInstanceResult
 *
 * Returns: (nullable): one line for the terminal saying why lattice does
 *   not start, or %NULL for %LATTICE_INSTANCE_ALONE
 */
const gchar *
lattice_instance_result_describe(
	LatticeInstanceResult result
){
	switch (result)
	{
	case LATTICE_INSTANCE_SHOWN:
		return "already running with these accounts: its window is shown";
	case LATTICE_INSTANCE_RUNNING:
		return "already running with these accounts in a window, which may be hidden in the tray. Quit it there "
		       "first (Ctrl+Q, or Quit in the icon's menu)";
	case LATTICE_INSTANCE_SILENT:
		return "already running with these accounts, but it does not answer. End that process, then start lattice "
		       "again";
	case LATTICE_INSTANCE_ALONE:
	default:
		return NULL;
	}
}

/**
 * lattice_instance_release:
 * @self: a #LatticeInstance
 *
 * Gives the store's name back: the next start opens a window of its own.
 * Does nothing when nothing is claimed.
 */
void
lattice_instance_release(
	LatticeInstance *self
){
	g_return_if_fail(LATTICE_IS_INSTANCE(self));
	if (self->object_id == 0)
		return;
	g_dbus_connection_unregister_object(self->bus, self->object_id);
	self->object_id = 0;
	/* no answer is waited for: the bus drops the name with the connection
	 * in any case */
	g_dbus_connection_call(self->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
	                       "ReleaseName", g_variant_new("(s)", self->name), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
	                       NULL, NULL);
	g_clear_object(&self->bus);
}
