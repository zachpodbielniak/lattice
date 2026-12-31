/* lattice-screen-cast.c - choosing a screen to share through the XDG ScreenCast portal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The one place lattice asks the desktop for a screen.  It speaks the
 * xdg-desktop-portal ScreenCast interface over D-Bus (GIO only: no
 * toolkit, no GStreamer), so both frontends can use it; the call turns
 * what it yields (a PipeWire remote and a stream node) into a pipewiresrc.
 *
 *   CreateSession   a portal session (its own Request, answered by
 *                   ::Response)
 *   SelectSources   a monitor or a window, ONE stream, the cursor drawn
 *                   in (when offered), persist_mode 0 and never a
 *                   restore_token: nothing is remembered, so the desktop
 *                   asks the user every time
 *   Start           the desktop's picker, parented to the frontend's
 *                   window ("wayland:<handle>", "x11:<xid>" or ""); the
 *                   user chooses or cancels
 *   OpenPipeWireRemote   the PipeWire fd for that session
 *
 * Every answer is the portal's, not a stranger's, but it is still checked
 * (types, a non-zero node, an fd that arrived).  A cancelled picker is
 * G_IO_ERROR_CANCELLED; no portal is LATTICE_ERROR_NOT_SUPPORTED.  When
 * the desktop ends the session (its "stop sharing" control) ::closed is
 * emitted; lattice_screen_cast_stop() closes the session and the fd.
 */

#include "lattice.h"

#include "call/lattice-screen-private.h"

#include <gio/gunixfdlist.h>
#include <string.h>
#include <unistd.h>

#define PORTAL_BUS_NAME   "org.freedesktop.portal.Desktop"
#define PORTAL_PATH       "/org/freedesktop/portal/desktop"
#define PORTAL_SCREENCAST "org.freedesktop.portal.ScreenCast"
#define PORTAL_REQUEST    "org.freedesktop.portal.Request"
#define PORTAL_SESSION    "org.freedesktop.portal.Session"

/* ScreenCast source types and cursor modes (bit flags). */
#define SOURCE_MONITOR    (1u)
#define SOURCE_WINDOW     (2u)
#define CURSOR_HIDDEN     (1u)
#define CURSOR_EMBEDDED   (2u)

/* At most this many streams are looked at in Start's answer. */
#define MAX_STREAMS       (16)

typedef enum
{
	STEP_NONE,
	STEP_CREATE,
	STEP_SELECT,
	STEP_START
} Step;

/**
 * LatticeScreenCast:
 *
 * One screen (or window) the user picked through the desktop's
 * ScreenCast portal, as a PipeWire stream.
 */
struct _LatticeScreenCast
{
	GObject          parent_instance;

	GDBusConnection *bus;
	gchar           *session;        /* the portal session handle, or NULL */
	gint             fd;             /* the PipeWire remote, or -1 */
	guint32          node;
	gboolean         active;
	guint            closed_sub;     /* Session::Closed */

	/* a start in progress */
	GTask           *task;
	Step             step;
	gchar           *request_path;
	guint            response_sub;
	gchar           *parent_window;
	guint32          types;
	guint32          cursor;
	guint32          version;
	gulong           cancel_id;

	gboolean         on_phone;       /* Android was asked, not the portal */
};

G_DEFINE_FINAL_TYPE(LatticeScreenCast, lattice_screen_cast, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ACTIVE,
	PROP_NODE_ID,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_CLOSED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void finish(LatticeScreenCast *self, GError *error);

/* The frontend's way to Android's capture.  A phone has one screen, so one
 * cast at a time has it.  Main thread only. */
static struct
{
	LatticeScreenPhoneAsk   ask;
	LatticeScreenPhoneShow  show;
	LatticeScreenPhoneStop  stop;
	gpointer                user_data;
	LatticeScreenCast      *cast;       /* not a ref */
} phone;

static void
lattice_screen_cast_dispose(
	GObject *object
){
	LatticeScreenCast *self;

	self = LATTICE_SCREEN_CAST(object);
	if (self->task != NULL)
		finish(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "The screen cast went away"));
	lattice_screen_cast_stop(self);
	g_clear_object(&self->bus);
	G_OBJECT_CLASS(lattice_screen_cast_parent_class)->dispose(object);
}

static void
lattice_screen_cast_finalize(
	GObject *object
){
	LatticeScreenCast *self;

	self = LATTICE_SCREEN_CAST(object);
	g_free(self->session);
	g_free(self->request_path);
	g_free(self->parent_window);
	G_OBJECT_CLASS(lattice_screen_cast_parent_class)->finalize(object);
}

static void
lattice_screen_cast_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeScreenCast *self;

	self = LATTICE_SCREEN_CAST(object);
	switch (prop_id)
	{
	case PROP_ACTIVE:  g_value_set_boolean(value, self->active); break;
	case PROP_NODE_ID: g_value_set_uint(value, self->node); break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_screen_cast_class_init(
	LatticeScreenCastClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_screen_cast_dispose;
	object_class->finalize = lattice_screen_cast_finalize;
	object_class->get_property = lattice_screen_cast_get_property;

	/**
	 * LatticeScreenCast:active:
	 *
	 * Whether a picked screen is being cast (between a successful start
	 * and lattice_screen_cast_stop() or the desktop closing it).
	 */
	props[PROP_ACTIVE] = g_param_spec_boolean("active", NULL, NULL, FALSE, ro);
	/**
	 * LatticeScreenCast:node-id:
	 *
	 * The PipeWire node of the picked stream (0 when not active).
	 */
	props[PROP_NODE_ID] = g_param_spec_uint("node-id", NULL, NULL, 0, G_MAXUINT32, 0, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeScreenCast::closed:
	 * @self: the screen cast
	 *
	 * The desktop ended the session (the user stopped sharing from the
	 * desktop's own control); the cast is no longer active.
	 */
	signals[SIGNAL_CLOSED] = g_signal_new("closed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                      G_TYPE_NONE, 0);
}

static void
lattice_screen_cast_init(
	LatticeScreenCast *self
){
	self->fd = -1;
}

/* ── helpers ─────────────────────────────────────────────────────────── */

/* A request or session token: unique in this process, not secret. */
static gchar *
new_token(
	const gchar *what
){
	static gint counter;

	return g_strdup_printf("lattice_%s_%d_%d", what, (gint)getpid(), g_atomic_int_add(&counter, 1));
}

/* The Request object path the portal will use for @token. */
static gchar *
request_path_for(
	LatticeScreenCast *self,
	const gchar       *token
){
	g_autofree gchar *sender = NULL;
	gchar *p;

	sender = g_strdup(g_dbus_connection_get_unique_name(self->bus) + 1);   /* skip ':' */
	for (p = sender; *p != '\0'; p++)
		if (*p == '.')
			*p = '_';
	return g_strdup_printf(PORTAL_PATH "/request/%s/%s", sender, token);
}

static void
unsubscribe_response(
	LatticeScreenCast *self
){
	if (self->response_sub != 0)
	{
		g_dbus_connection_signal_unsubscribe(self->bus, self->response_sub);
		self->response_sub = 0;
	}
	g_clear_pointer(&self->request_path, g_free);
}

/* Closes the portal session (fire and forget) and the PipeWire fd. */
static void
close_session(
	LatticeScreenCast *self
){
	if (self->on_phone)
	{
		self->on_phone = FALSE;
		if (phone.cast == self)
		{
			phone.cast = NULL;
			/* first the capture, then where its pictures went */
			if (phone.stop != NULL)
				phone.stop(phone.user_data);
			lattice_screen_feed_close_internal();
		}
	}
	if (self->closed_sub != 0)
	{
		g_dbus_connection_signal_unsubscribe(self->bus, self->closed_sub);
		self->closed_sub = 0;
	}
	if (self->session != NULL && self->bus != NULL)
		g_dbus_connection_call(self->bus, PORTAL_BUS_NAME, self->session, PORTAL_SESSION, "Close", NULL, NULL,
		                       G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, NULL, NULL, NULL);
	g_clear_pointer(&self->session, g_free);
	if (self->fd >= 0)
	{
		close(self->fd);
		self->fd = -1;
	}
	self->node = 0;
}

/* Ends the start in progress: @error (taken), or NULL for success. */
static void
finish(
	LatticeScreenCast *self,
	GError            *error
){
	GTask *task;

	unsubscribe_response(self);
	if (self->cancel_id != 0)
	{
		g_cancellable_disconnect(g_task_get_cancellable(self->task), self->cancel_id);
		self->cancel_id = 0;
	}
	self->step = STEP_NONE;
	task = g_steal_pointer(&self->task);
	if (task == NULL)
	{
		g_clear_error(&error);
		return;
	}
	if (error != NULL)
	{
		close_session(self);
		g_task_return_error(task, error);
	}
	else
	{
		self->active = TRUE;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_NODE_ID]);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ACTIVE]);
		g_task_return_boolean(task, TRUE);
	}
	g_object_unref(task);
}

/* ── the portal's answers ────────────────────────────────────────────── */

static void
on_session_closed(
	GDBusConnection *bus,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *iface,
	const gchar     *signal,
	GVariant        *params,
	gpointer         user_data
){
	LatticeScreenCast *self;
	gboolean was_active;

	self = LATTICE_SCREEN_CAST(user_data);
	if (g_strcmp0(path, self->session) != 0)
		return;
	/* the portal already closed it: do not ask it again */
	g_clear_pointer(&self->session, g_free);
	was_active = self->active;
	if (self->task != NULL)
	{
		finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                                 "The desktop closed the screen-sharing session"));
		return;
	}
	lattice_screen_cast_stop(self);
	if (was_active)
		g_signal_emit(self, signals[SIGNAL_CLOSED], 0);
}

/* ── Android's capture ───────────────────────────────────────────────── */

/**
 * lattice_screen_cast_set_phone: (skip)
 * @ask: (nullable): shows Android's question; %NULL when there is no way to
 * @show: sends the pictures somewhere
 * @stop: ends the capture
 * @user_data: data for all three
 *
 * Android has no ScreenCast portal: only its own question, which needs a
 * window, lets an app see the screen.  The frontend that has one says how
 * here, and passes on what happens to lattice_screen_cast_phone_event().
 * From then on lattice_screen_cast_start_async() asks that way.
 *
 * Since: 0.74.0
 */
void
lattice_screen_cast_set_phone(
	LatticeScreenPhoneAsk  ask,
	LatticeScreenPhoneShow show,
	LatticeScreenPhoneStop stop,
	gpointer               user_data
){
	g_return_if_fail(ask == NULL || (show != NULL && stop != NULL));
	phone.ask = ask;
	phone.show = show;
	phone.stop = stop;
	phone.user_data = user_data;
}

/* Whether a frontend can ask Android. */
gboolean
lattice_screen_cast_has_phone_internal(void)
{
	return phone.ask != NULL;
}

/* A place for pictures of the screen, which is @width x @height, and the
 * capture goes there. */
static gboolean
show_on_phone(
	gint     width,
	gint     height,
	GError **error
){
	gpointer window;
	gboolean ok;

	if (width < 1 || height < 1)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the screen has no size");
		return FALSE;
	}
	window = lattice_screen_feed_open_internal(&width, &height, error);
	ok = window != NULL && phone.show(window, width, height, phone.user_data, error);
	/* the one before is not written to any more */
	lattice_screen_feed_forget_internal();
	return ok;
}

/**
 * lattice_screen_cast_phone_event:
 * @event: what happened
 * @width: the width of the screen, with %LATTICE_SCREEN_PHONE_READY and
 *   %LATTICE_SCREEN_PHONE_RESIZED
 * @height: its height
 *
 * What Android says about the capture that lattice_screen_cast_set_phone()
 * lets lattice ask for.  Main thread only.
 *
 * Since: 0.74.0
 */
void
lattice_screen_cast_phone_event(
	LatticeScreenPhoneEvent event,
	gint                    width,
	gint                    height
){
	LatticeScreenCast *self = phone.cast;
	g_autoptr(GError) error = NULL;

	if (self == NULL)
		return;
	g_object_ref(self);
	switch (event)
	{
	case LATTICE_SCREEN_PHONE_READY:
		if (self->task != NULL)
			(void)show_on_phone(width, height, &error);
		if (error != NULL)
			g_prefix_error_literal(&error, "Android shows no picture of the screen: ");
		if (self->task != NULL)
			finish(self, g_steal_pointer(&error));
		break;
	case LATTICE_SCREEN_PHONE_RESIZED:
		if (self->active && !show_on_phone(width, height, &error))
			g_message("call: the screen turned, and its picture did not: %s", error->message);
		break;
	case LATTICE_SCREEN_PHONE_REFUSED:
	case LATTICE_SCREEN_PHONE_ENDED:
	default:
		if (self->task != NULL)
			finish(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Screen sharing was not allowed"));
		else if (self->active)
		{
			lattice_screen_cast_stop(self);
			g_signal_emit(self, signals[SIGNAL_CLOSED], 0);
		}
		break;
	}
	g_object_unref(self);
}

static void
ask_phone(
	LatticeScreenCast *self
){
	GError *error = NULL;

	if (phone.cast != NULL)
	{
		finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "A screen is already being shared"));
		return;
	}
	phone.cast = self;
	self->on_phone = TRUE;
	if (!phone.ask(phone.user_data, &error))
		finish(self, error);
}

static void request(LatticeScreenCast *self, const gchar *method, const gchar *session, gboolean with_parent);

#ifndef G_OS_WIN32
static void
on_pipewire_remote(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeScreenCast) self = LATTICE_SCREEN_CAST(user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GUnixFDList) fds = NULL;
	gint32 index;
	gint fd;

	reply = g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(source), &fds, result, &error);
	if (self->task == NULL)
		return;
	if (reply == NULL)
	{
		finish(self, g_error_new(LATTICE_ERROR, LATTICE_ERROR_FAILED, "The desktop did not open the screen stream: %s",
		                         error->message));
		return;
	}
	g_variant_get(reply, "(h)", &index);
	fd = (fds != NULL && index >= 0 && index < g_unix_fd_list_get_length(fds))
	     ? g_unix_fd_list_get(fds, index, NULL) : -1;
	if (fd < 0)
	{
		finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                                 "The desktop sent no PipeWire connection for the screen"));
		return;
	}
	self->fd = fd;
	finish(self, NULL);
}
#endif

/* Start's answer: the first stream's PipeWire node. */
static gboolean
take_stream(
	LatticeScreenCast *self,
	GVariant          *results
){
	g_autoptr(GVariant) streams = NULL;
	g_autoptr(GVariant) props_dict = NULL;
	guint32 node;

	streams = g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
	if (streams == NULL || g_variant_n_children(streams) == 0 || g_variant_n_children(streams) > MAX_STREAMS)
		return FALSE;
	g_variant_get_child(streams, 0, "(u@a{sv})", &node, &props_dict);
	if (node == 0)
		return FALSE;
	self->node = node;
	return TRUE;
}

static void
on_response(
	GDBusConnection *bus,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *iface,
	const gchar     *signal,
	GVariant        *params,
	gpointer         user_data
){
	LatticeScreenCast *self;
	g_autoptr(GVariant) results = NULL;
	guint32 response;
	const gchar *handle;

	self = LATTICE_SCREEN_CAST(user_data);
	if (self->task == NULL || g_strcmp0(path, self->request_path) != 0 ||
	    !g_variant_is_of_type(params, G_VARIANT_TYPE("(ua{sv})")))
		return;
	g_variant_get(params, "(u@a{sv})", &response, &results);
	unsubscribe_response(self);
	if (response == 1)
	{
		finish(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Screen sharing was cancelled"));
		return;
	}
	if (response != 0)
	{
		finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                                 "The desktop refused to share the screen"));
		return;
	}
	switch (self->step)
	{
	case STEP_CREATE:
		if (!g_variant_lookup(results, "session_handle", "&s", &handle) || !g_variant_is_object_path(handle))
		{
			finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED,
			                                 "The screen-cast portal made no session"));
			return;
		}
		self->session = g_strdup(handle);
		self->closed_sub = g_dbus_connection_signal_subscribe(self->bus, PORTAL_BUS_NAME, PORTAL_SESSION, "Closed",
		                                                      self->session, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
		                                                      on_session_closed, self, NULL);
		self->step = STEP_SELECT;
		request(self, "SelectSources", self->session, FALSE);
		break;
	case STEP_SELECT:
		self->step = STEP_START;
		request(self, "Start", self->session, TRUE);
		break;
	case STEP_START:
		if (!take_stream(self, results))
		{
			finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED,
			                                 "The desktop picked no screen to share"));
			return;
		}
		self->step = STEP_NONE;
#ifdef G_OS_WIN32
		/* a portal answers with a descriptor, which Windows cannot pass on
		 * (nor is there a portal: this is never reached) */
		finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                                 "Sharing the screen is not possible on Windows yet"));
#else
		g_dbus_connection_call_with_unix_fd_list(self->bus, PORTAL_BUS_NAME, PORTAL_PATH, PORTAL_SCREENCAST,
		                                         "OpenPipeWireRemote",
		                                         g_variant_new("(oa{sv})", self->session, NULL),
		                                         G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL,
		                                         g_task_get_cancellable(self->task), on_pipewire_remote,
		                                         g_object_ref(self));
#endif
		break;
	case STEP_NONE:
	default:
		break;
	}
}

static void
on_request_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeScreenCast) self = LATTICE_SCREEN_CAST(user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = NULL;
	const gchar *handle;

	reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	if (self->task == NULL)
		return;
	if (reply == NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			finish(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Screen sharing was cancelled"));
		else
			finish(self, g_error_new(LATTICE_ERROR, LATTICE_ERROR_FAILED, "The screen-cast portal failed: %s",
			                         error->message));
		return;
	}
	/* an old portal may answer on another path than the one predicted */
	g_variant_get(reply, "(&o)", &handle);
	if (self->request_path != NULL && g_strcmp0(handle, self->request_path) != 0 && self->response_sub != 0)
	{
		g_dbus_connection_signal_unsubscribe(self->bus, self->response_sub);
		g_free(self->request_path);
		self->request_path = g_strdup(handle);
		self->response_sub = g_dbus_connection_signal_subscribe(self->bus, PORTAL_BUS_NAME, PORTAL_REQUEST,
		                                                        "Response", self->request_path, NULL,
		                                                        G_DBUS_SIGNAL_FLAGS_NONE, on_response, self, NULL);
	}
}

/*
 * request:
 *
 * One portal call that answers through a Request object: subscribe to
 * its ::Response first (on the predicted path, so no answer is missed),
 * then call @method with a fresh handle_token.
 */
static void
request(
	LatticeScreenCast *self,
	const gchar       *method,
	const gchar       *session,
	gboolean           with_parent
){
	g_autofree gchar *token = NULL;
	GVariantBuilder options;
	GVariant *params;

	token = new_token("request");
	g_free(self->request_path);
	self->request_path = request_path_for(self, token);
	self->response_sub = g_dbus_connection_signal_subscribe(self->bus, PORTAL_BUS_NAME, PORTAL_REQUEST, "Response",
	                                                        self->request_path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
	                                                        on_response, self, NULL);
	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
	if (g_strcmp0(method, "CreateSession") == 0)
	{
		g_autofree gchar *session_token = new_token("session");

		g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string(session_token));
		params = g_variant_new("(a{sv})", &options);
	}
	else if (g_strcmp0(method, "SelectSources") == 0)
	{
		/* one monitor or window; the cursor drawn in when offered;
		 * nothing persisted, no restore token: the user is asked every
		 * time */
		g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(self->types));
		g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
		if (self->cursor != 0)
			g_variant_builder_add(&options, "{sv}", "cursor_mode", g_variant_new_uint32(self->cursor));
		if (self->version >= 4)
			g_variant_builder_add(&options, "{sv}", "persist_mode", g_variant_new_uint32(0));
		params = g_variant_new("(oa{sv})", session, &options);
	}
	else
		params = with_parent ? g_variant_new("(osa{sv})", session, self->parent_window, &options)
		                     : g_variant_new("(oa{sv})", session, &options);
	g_dbus_connection_call(self->bus, PORTAL_BUS_NAME, PORTAL_PATH, PORTAL_SCREENCAST, method, params,
	                       G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, g_task_get_cancellable(self->task),
	                       on_request_sent, g_object_ref(self));
}

/* The portal's ScreenCast properties: what it can capture. */
static void
on_properties(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeScreenCast) self = LATTICE_SCREEN_CAST(user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GVariant) all = NULL;
	guint32 available;
	guint32 cursors;

	reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	if (self->task == NULL)
		return;
	if (reply == NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			finish(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Screen sharing was cancelled"));
		else
			finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
			                                 "This desktop has no screen-cast portal (xdg-desktop-portal with a "
			                                 "ScreenCast backend)"));
		return;
	}
	all = g_variant_get_child_value(reply, 0);
	available = 0;
	cursors = 0;
	self->version = 0;
	g_variant_lookup(all, "AvailableSourceTypes", "u", &available);
	g_variant_lookup(all, "AvailableCursorModes", "u", &cursors);
	g_variant_lookup(all, "version", "u", &self->version);
	self->types = available & (SOURCE_MONITOR | SOURCE_WINDOW);
	if (self->types == 0)
	{
		finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                                 "The desktop's screen-cast portal offers no screen or window"));
		return;
	}
	self->cursor = (cursors & CURSOR_EMBEDDED) != 0 ? CURSOR_EMBEDDED : 0;
	self->step = STEP_CREATE;
	request(self, "CreateSession", NULL, FALSE);
}

static void
on_bus(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeScreenCast) self = LATTICE_SCREEN_CAST(user_data);
	g_autoptr(GError) error = NULL;
	GDBusConnection *bus;

	bus = g_bus_get_finish(result, &error);
	if (self->task == NULL)
	{
		g_clear_object(&bus);
		return;
	}
	if (bus == NULL)
	{
		finish(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                                 "No desktop session bus: screen sharing needs the XDG desktop portal"));
		return;
	}
	g_clear_object(&self->bus);
	self->bus = bus;
	g_dbus_connection_call(self->bus, PORTAL_BUS_NAME, PORTAL_PATH, "org.freedesktop.DBus.Properties", "GetAll",
	                       g_variant_new("(s)", PORTAL_SCREENCAST), G_VARIANT_TYPE("(a{sv})"),
	                       G_DBUS_CALL_FLAGS_NONE, 5000, g_task_get_cancellable(self->task), on_properties,
	                       g_object_ref(self));
}

/* Cancelling while the picker is up closes its Request (the dialog goes). */
static void
on_cancelled(
	GCancellable *cancellable,
	gpointer      user_data
){
	LatticeScreenCast *self;

	self = LATTICE_SCREEN_CAST(user_data);
	if (self->bus != NULL && self->request_path != NULL)
		g_dbus_connection_call(self->bus, PORTAL_BUS_NAME, self->request_path, PORTAL_REQUEST, "Close", NULL, NULL,
		                       G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, NULL, NULL, NULL);
}

static gboolean
finish_cancelled_idle(
	gpointer user_data
){
	LatticeScreenCast *self;

	self = LATTICE_SCREEN_CAST(user_data);
	if (self->task != NULL && g_cancellable_is_cancelled(g_task_get_cancellable(self->task)))
		finish(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Screen sharing was cancelled"));
	return G_SOURCE_REMOVE;
}

static void
on_cancelled_main(
	GCancellable *cancellable,
	gpointer      user_data
){
	on_cancelled(cancellable, user_data);
	/* finish outside the handler (g_cancellable_disconnect() from within
	 * would deadlock) */
	g_idle_add_full(G_PRIORITY_DEFAULT, finish_cancelled_idle, g_object_ref(user_data), g_object_unref);
}

/* ── public ──────────────────────────────────────────────────────────── */

/**
 * lattice_screen_cast_new:
 *
 * Returns: (transfer full): a screen cast that has asked nothing yet
 */
LatticeScreenCast *
lattice_screen_cast_new(void)
{
	return g_object_new(LATTICE_TYPE_SCREEN_CAST, NULL);
}

/**
 * lattice_screen_cast_start_async:
 * @self: a #LatticeScreenCast
 * @parent_window: (nullable): the window the desktop's picker belongs to,
 *   in the portal's notation (`wayland:<exported handle>`,
 *   `x11:<xid in hex>`), or %NULL / "" for none
 * @cancellable: (nullable): cancels the request (and closes the picker)
 * @callback: (scope async): called when the user picked (or did not)
 * @user_data: data for @callback
 *
 * On Android it shows the system's own question instead, through
 * lattice_screen_cast_set_phone().  Elsewhere:
 *
 * Asks the desktop, through the XDG ScreenCast portal on the session bus,
 * which screen or window to share.  The desktop always shows its picker:
 * nothing is persisted and no restore token is ever sent.  Fails with
 * %G_IO_ERROR_CANCELLED when the user cancels, %LATTICE_ERROR_NOT_SUPPORTED
 * without a portal, %LATTICE_ERROR_CONFLICT while a start runs or a cast
 * is active.
 */
void
lattice_screen_cast_start_async(
	LatticeScreenCast   *self,
	const gchar         *parent_window,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_SCREEN_CAST(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_screen_cast_start_async);
	if (self->task != NULL || self->active)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
		                        self->active ? "A screen is already being shared" : "Already asking for a screen");
		g_object_unref(task);
		return;
	}
	self->task = task;
	g_free(self->parent_window);
	/* a parent handle is a short token; anything else is dropped */
	self->parent_window = g_strdup(parent_window != NULL && strlen(parent_window) < 256 &&
	                               g_utf8_validate(parent_window, -1, NULL) ? parent_window : "");
	if (cancellable != NULL)
		self->cancel_id = g_cancellable_connect(cancellable, G_CALLBACK(on_cancelled_main), self, NULL);
	if (phone.ask != NULL)
	{
		ask_phone(self);
		return;
	}
	g_bus_get(G_BUS_TYPE_SESSION, cancellable, on_bus, g_object_ref(self));
}

/**
 * lattice_screen_cast_start_finish:
 * @self: a #LatticeScreenCast
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the user picked a screen (the cast is active)
 */
gboolean
lattice_screen_cast_start_finish(
	LatticeScreenCast  *self,
	GAsyncResult       *result,
	GError            **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_screen_cast_get_active:
 * @self: a #LatticeScreenCast
 *
 * Returns: whether a picked screen is being cast
 */
gboolean
lattice_screen_cast_get_active(
	LatticeScreenCast *self
){
	g_return_val_if_fail(LATTICE_IS_SCREEN_CAST(self), FALSE);
	return self->active;
}

/**
 * lattice_screen_cast_get_fd:
 * @self: a #LatticeScreenCast
 *
 * The PipeWire remote the portal opened for the session (pipewiresrc's
 * "fd"; it duplicates it).  Owned by @self and closed by
 * lattice_screen_cast_stop().
 *
 * Returns: the file descriptor, or -1 when not active
 */
gint
lattice_screen_cast_get_fd(
	LatticeScreenCast *self
){
	g_return_val_if_fail(LATTICE_IS_SCREEN_CAST(self), -1);
	return self->active ? self->fd : -1;
}

/**
 * lattice_screen_cast_get_node_id:
 * @self: a #LatticeScreenCast
 *
 * Returns: the PipeWire node of the picked stream (pipewiresrc's "path"),
 *   or 0 when not active
 */
guint
lattice_screen_cast_get_node_id(
	LatticeScreenCast *self
){
	g_return_val_if_fail(LATTICE_IS_SCREEN_CAST(self), 0);
	return self->active ? self->node : 0;
}

/**
 * lattice_screen_cast_stop:
 * @self: a #LatticeScreenCast
 *
 * Ends the cast: closes the portal session (the desktop's sharing
 * indicator goes away) and the PipeWire fd.  Stop the pipeline reading it
 * first.  Not active is not an error.
 */
void
lattice_screen_cast_stop(
	LatticeScreenCast *self
){
	gboolean was_active;

	g_return_if_fail(LATTICE_IS_SCREEN_CAST(self));
	was_active = self->active;
	close_session(self);
	self->active = FALSE;
	if (was_active)
	{
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_NODE_ID]);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ACTIVE]);
	}
}
