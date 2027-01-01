/* lattice-loopback.c - the loopback listener SSO and OIDC sign-in return to
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A browser-based sign-in (SSO with `m.login.token`, OAuth 2.0 / OIDC with
 * PKCE) ends with the browser being sent to a redirect URI the client
 * chose.  A native client listens for it on the loopback interface
 * (RFC 8252, section 7.3).  This listener is hardened accordingly:
 *
 *   - it binds 127.0.0.1 only (never a wildcard address, never IPv6
 *     any), on a port the kernel picks;
 *   - its path carries 128 random bits, so another local program cannot
 *     guess it, and the caller's check (SSO: a random `state` compared in
 *     constant time; OIDC: matrix-glib's state check) validates each
 *     redirect: a forged or replayed request is answered 400 and the
 *     login keeps waiting (after LOOPBACK_MAX_REJECTED bad attempts it
 *     fails);
 *   - only `GET` without a body is accepted: any other method, a
 *     chunked body or a declared length other than 0 has its connection
 *     closed once the headers are in;
 *   - the `Host` must be exactly `127.0.0.1:<port>` (DNS rebinding cannot
 *     reach it through another name);
 *   - the page it answers with is static, `no-store`, `no-referrer` and
 *     `default-src 'none'`, and echoes nothing from the request;
 *   - after one accepted redirect, a timeout (default five minutes) or a
 *     cancellation it answers nothing more, and freeing it closes the
 *     socket.
 *
 * The captured URL (it contains the login token or the authorization
 * code) is handed to the caller and never logged.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"

#include <libsoup/soup.h>
#include <string.h>

#define LOOPBACK_MAX_REJECTED (8)

struct _LatticeLoopback
{
	SoupServer           *server;
	gchar                *path;
	gchar                *host;          /* "127.0.0.1:<port>" */
	gchar                *redirect_uri;
	GTask                *task;          /* the pending wait, or NULL */
	LatticeLoopbackCheck  check;
	gpointer              check_data;
	guint                 timeout_id;
	GCancellable         *cancellable;
	gulong                cancel_id;
	guint                 rejected;
	gboolean              finished;
	gchar                *result;        /* the accepted URL, until delivered */
	guint                 deliver_id;
};

static const gchar page_ok[] =
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>lattice</title></head>"
	"<body><p>Signed in. You can close this window and return to lattice.</p></body></html>";
static const gchar page_bad[] =
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>lattice</title></head>"
	"<body><p>This sign-in response is not valid.</p></body></html>";
static const gchar page_gone[] =
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>lattice</title></head>"
	"<body><p>lattice is not waiting for a sign-in.</p></body></html>";

/* Answers with a static page and headers that keep it out of caches and referrers. */
static void
respond(
	SoupServerMessage *msg,
	guint              status,
	const gchar       *page
){
	SoupMessageHeaders *headers;

	headers = soup_server_message_get_response_headers(msg);
	soup_message_headers_replace(headers, "Cache-Control", "no-store");
	soup_message_headers_replace(headers, "Referrer-Policy", "no-referrer");
	soup_message_headers_replace(headers, "Content-Security-Policy", "default-src 'none'");
	soup_message_headers_replace(headers, "X-Content-Type-Options", "nosniff");
	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(msg, "text/html; charset=utf-8", SOUP_MEMORY_STATIC, page, strlen(page));
}

/* Stops waiting: no more timers or cancellation callbacks. */
static void
disarm(
	LatticeLoopback *self
){
	if (self->timeout_id != 0)
	{
		g_source_remove(self->timeout_id);
		self->timeout_id = 0;
	}
	if (self->cancellable != NULL && self->cancel_id != 0)
		g_cancellable_disconnect(self->cancellable, self->cancel_id);
	self->cancel_id = 0;
	g_clear_object(&self->cancellable);
}

/*
 * finish_idle:
 *
 * Completes the pending task from an idle, never from inside the server
 * callback: the caller's callback may free this listener.
 */
static gboolean
finish_idle(
	gpointer user_data
){
	LatticeLoopback *self;
	GTask *task;

	self = user_data;
	self->deliver_id = 0;
	disarm(self);
	task = g_steal_pointer(&self->task);
	if (task == NULL)
		return G_SOURCE_REMOVE;
	if (self->result != NULL)
		g_task_return_pointer(task, g_steal_pointer(&self->result), g_free);
	else if (g_task_return_error_if_cancelled(task))
		;
	else
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "too many invalid sign-in responses; try again");
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

static void
finish(
	LatticeLoopback *self
){
	self->finished = TRUE;
	disarm(self);
	if (self->deliver_id == 0)
		self->deliver_id = g_idle_add(finish_idle, self);
}

static void
on_request(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	LatticeLoopback *self;
	const gchar *host;
	const gchar *raw_query;
	g_autofree gchar *url = NULL;

	(void)server;
	(void)query;
	self = user_data;

	/* our host:port and our random path, while someone waits (only a
	 * GET without a body gets this far: on_got_headers()) */
	host = soup_message_headers_get_one(soup_server_message_get_request_headers(msg), "Host");
	if (g_strcmp0(host, self->host) != 0 || g_strcmp0(path, self->path) != 0)
	{
		respond(msg, 404, page_bad);
		return;
	}
	if (self->task == NULL || self->finished)
	{
		respond(msg, 410, page_gone);
		return;
	}

	raw_query = g_uri_get_query(soup_server_message_get_uri(msg));
	url = (raw_query != NULL) ? g_strconcat(self->redirect_uri, "?", raw_query, NULL) : g_strdup(self->redirect_uri);
	if (self->check != NULL && !self->check(url, self->check_data))
	{
		respond(msg, 400, page_bad);
		self->rejected++;
		if (self->rejected >= LOOPBACK_MAX_REJECTED)
			finish(self);
		return;
	}
	respond(msg, 200, page_ok);
	self->result = g_steal_pointer(&url);
	finish(self);
}

/*
 * on_got_headers:
 * @msg: a request whose headers have just arrived
 * @user_data: unused
 *
 * The browser sends a GET without a body.  Anything else is dropped here:
 * the connection is taken from libsoup and closed without an answer, since
 * a status alone does not end the reading.  That includes a message which
 * already has a status (libsoup sets one for some request URIs).
 */
static void
on_got_headers(
	SoupServerMessage *msg,
	gpointer           user_data
){
	SoupMessageHeaders *headers;
	SoupEncoding encoding;
	g_autoptr(GIOStream) stream = NULL;

	(void)user_data;
	headers = soup_server_message_get_request_headers(msg);
	encoding = soup_message_headers_get_encoding(headers);
	/* a length that does not parse as 0 or more is not 0 either */
	if (g_strcmp0(soup_server_message_get_method(msg), "GET") == 0 &&
	    (encoding == SOUP_ENCODING_NONE ||
	     (encoding == SOUP_ENCODING_CONTENT_LENGTH && soup_message_headers_get_content_length(headers) == 0)))
		return;

	soup_message_body_set_accumulate(soup_server_message_get_request_body(msg), FALSE);
	stream = soup_server_message_steal_connection(msg);
	/* the close holds the stream until it is done */
	if (stream != NULL)
		g_io_stream_close_async(stream, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
}

static void
on_request_started(
	SoupServer        *server,
	SoupServerMessage *msg,
	gpointer           user_data
){
	(void)server;
	g_signal_connect(msg, "got-headers", G_CALLBACK(on_got_headers), user_data);
}

/*
 * lattice_loopback_new:
 * @path: the path prefix ("/sso", "/oidc"); a random segment is added
 *
 * Starts listening on 127.0.0.1 at a kernel-chosen port.
 */
LatticeLoopback *
lattice_loopback_new(
	const gchar  *path,
	GError      **error
){
	LatticeLoopback *self;
	guint8 random[16];
	g_autofree gchar *hex = NULL;
	GSList *uris;
	guint port;
	guint i;

	if (!matrix_secure_random(random, sizeof random, error))
		return NULL;
	hex = g_malloc(sizeof random * 2 + 1);
	for (i = 0; i < sizeof random; i++)
		g_snprintf(hex + i * 2, 3, "%02x", random[i]);

	self = g_new0(LatticeLoopback, 1);
	self->path = g_strdup_printf("%s/%s", path, hex);
	self->server = soup_server_new("server-header", NULL, NULL);
	soup_server_add_handler(self->server, NULL, on_request, self, NULL);
	g_signal_connect(self->server, "request-started", G_CALLBACK(on_request_started), self);
	if (!soup_server_listen_local(self->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, error))
	{
		lattice_loopback_free(self);
		return NULL;
	}
	uris = soup_server_get_uris(self->server);
	port = (uris != NULL) ? (guint)g_uri_get_port(uris->data) : 0;
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	if (port == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_IO, "could not listen on the loopback interface");
		lattice_loopback_free(self);
		return NULL;
	}
	self->host = g_strdup_printf("127.0.0.1:%u", port);
	self->redirect_uri = g_strdup_printf("http://%s%s", self->host, self->path);
	return self;
}

/* The URI the browser must be sent back to. */
const gchar *
lattice_loopback_get_redirect_uri(
	LatticeLoopback *self
){
	return self->redirect_uri;
}

static gboolean
on_timeout(
	gpointer user_data
){
	LatticeLoopback *self;
	GTask *task;

	self = user_data;
	self->timeout_id = 0;
	self->finished = TRUE;
	disarm(self);
	task = g_steal_pointer(&self->task);
	if (task != NULL)
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
		                        "the browser did not return to lattice in time");
		g_object_unref(task);
	}
	return G_SOURCE_REMOVE;
}

static void
on_cancelled(
	GCancellable *cancellable,
	gpointer      user_data
){
	LatticeLoopback *self;

	(void)cancellable;
	self = user_data;
	/* a cancellation callback must not disconnect itself: defer */
	self->finished = TRUE;
	if (self->deliver_id == 0)
		self->deliver_id = g_idle_add(finish_idle, self);
}

/*
 * lattice_loopback_wait_async:
 *
 * Waits for one redirect @check accepts, at most @timeout_s seconds.
 */
void
lattice_loopback_wait_async(
	LatticeLoopback      *self,
	guint                 timeout_s,
	LatticeLoopbackCheck  check,
	gpointer              check_data,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	GTask *task;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_loopback_wait_async);
	if (self->task != NULL || self->finished)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the listener is already in use");
		g_object_unref(task);
		return;
	}
	self->task = task;
	self->check = check;
	self->check_data = check_data;
	self->timeout_id = g_timeout_add_seconds(MAX(timeout_s, 1), on_timeout, self);
	if (cancellable != NULL)
	{
		self->cancellable = g_object_ref(cancellable);
		self->cancel_id = g_cancellable_connect(cancellable, G_CALLBACK(on_cancelled), self, NULL);
	}
}

/* Returns: the accepted redirect URL (secret: wipe it), or NULL. */
gchar *
lattice_loopback_wait_finish(
	LatticeLoopback  *self,
	GAsyncResult     *result,
	GError          **error
){
	(void)self;
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* Stops listening and frees the listener (any pending wait is cancelled). */
void
lattice_loopback_free(
	LatticeLoopback *self
){
	GTask *task;

	if (self == NULL)
		return;
	disarm(self);
	if (self->deliver_id != 0)
		g_source_remove(self->deliver_id);
	task = g_steal_pointer(&self->task);
	if (task != NULL)
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "sign-in cancelled");
		g_object_unref(task);
	}
	if (self->server != NULL)
	{
		soup_server_disconnect(self->server);
		g_object_unref(self->server);
	}
	if (self->result != NULL)
		matrix_secure_free_string(self->result);
	g_free(self->path);
	g_free(self->host);
	g_free(self->redirect_uri);
	g_free(self);
}
