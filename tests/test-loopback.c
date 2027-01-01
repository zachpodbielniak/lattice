/* test-loopback.c - what the sign-in listener accepts
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The listener needs only a GET without a body.  Every other request has
 * its connection closed once the headers are in: the client, on a thread
 * of its own, sends part of a body and expects the close (no answer)
 * while the body is unfinished, and expects that no more is accepted.  The
 * listener runs on the main context and keeps waiting for the redirect.
 */

#include <lattice.h>
#include <gio/gio.h>
#include <string.h>

#include "account/lattice-account-private.h"

/* how long one socket operation may take, in seconds */
#define IO_S (5)
/* more than any socket buffers hold */
#define MORE_BYTES (64 * 1024 * 1024)

typedef struct
{
	guint16  port;
	gchar   *request;     /* the head, and any body to send with it */
	gboolean more;        /* keep sending body after the request */
	gchar    answer[64];  /* the start of what came back */
	gssize   answered;    /* bytes, 0 for a plain close, -1 for an error */
	gboolean timed_out;
	gsize    sent;
	gint     done;
} Client;

/* Sends all of @data; FALSE once the peer takes no more. */
static gboolean
send_all(
	GSocket     *socket,
	const gchar *data,
	gsize        length
){
	gsize sent = 0;

	while (sent < length)
	{
		gssize n = g_socket_send(socket, data + sent, length - sent, NULL, NULL);

		if (n <= 0)
			return FALSE;
		sent += (gsize)n;
	}
	return TRUE;
}

static gpointer
client_thread(
	gpointer user_data
){
	Client *client = user_data;
	g_autoptr(GSocket) socket = NULL;
	g_autoptr(GInetAddress) address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	g_autoptr(GSocketAddress) peer = g_inet_socket_address_new(address, client->port);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filler = NULL;

	socket = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, &error);
	g_assert_no_error(error);
	g_socket_set_timeout(socket, IO_S);
	g_socket_connect(socket, peer, NULL, &error);
	g_assert_no_error(error);
	(void)send_all(socket, client->request, strlen(client->request));

	/* the close, or an answer */
	client->answered = g_socket_receive(socket, client->answer, sizeof client->answer - 1, NULL, &error);
	client->timed_out = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);

	if (client->more && !client->timed_out)
	{
		filler = g_malloc0(65536);
		while (client->sent < MORE_BYTES && send_all(socket, filler, 65536))
			client->sent += 65536;
	}
	g_atomic_int_set(&client->done, 1);
	g_main_context_wakeup(NULL);
	return NULL;
}

/* Runs @client against the listener, which is served from here. */
static void
client_run(
	Client *client
){
	GThread *thread = g_thread_new("client", client_thread, client);

	while (!g_atomic_int_get(&client->done))
		g_main_context_iteration(NULL, TRUE);
	g_thread_join(thread);
}

static gboolean
accept_any(
	const gchar *url,
	gpointer     user_data
){
	(void)url;
	(void)user_data;
	return TRUE;
}

static void
on_waited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/*
 * One request, made from @format, in which the first "%s" is the redirect
 * path and the second the "host:port".  With @refused it must be dropped
 * unanswered; either way the sign-in still completes afterwards.
 */
static void
check_request(
	const gchar *format,
	gboolean     more,
	gboolean     refused
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *url = NULL;
	LatticeLoopback *loopback;
	Client client = { 0 };
	Client browser = { 0 };

	loopback = lattice_loopback_new("/sso", &error);
	g_assert_no_error(error);
	uri = g_uri_parse(lattice_loopback_get_redirect_uri(loopback), G_URI_FLAGS_NONE, &error);
	g_assert_no_error(error);
	client.port = (guint16)g_uri_get_port(uri);
	browser.port = client.port;
	host = g_strdup_printf("127.0.0.1:%u", (guint)client.port);
	lattice_loopback_wait_async(loopback, 60, accept_any, NULL, NULL, on_waited, &result);

	{
		g_auto(GStrv) parts = g_strsplit(format, "%s", 3);

		g_assert_cmpuint(g_strv_length(parts), ==, 3);
		client.request = g_strconcat(parts[0], g_uri_get_path(uri), parts[1], host, parts[2], NULL);
	}
	client.more = more;
	client_run(&client);
	g_free(client.request);

	if (refused)
	{
		g_assert_false(client.timed_out);
		g_assert_cmpint(client.answered, <=, 0);
		if (more)
			g_assert_cmpuint(client.sent, <, MORE_BYTES);
		g_assert_null(result);

		browser.request = g_strdup_printf("GET %s?loginToken=x HTTP/1.1\r\nHost: %s\r\n\r\n",
		                                  g_uri_get_path(uri), host);
		client_run(&browser);
		g_free(browser.request);
		g_assert_true(g_str_has_prefix(browser.answer, "HTTP/1.1 200 "));
	}
	else
		g_assert_true(g_str_has_prefix(client.answer, "HTTP/1.1 200 "));

	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	url = lattice_loopback_wait_finish(loopback, result, &error);
	g_assert_no_error(error);
	g_assert_nonnull(url);
	lattice_loopback_free(loopback);
}

static void
test_chunked(void)
{
	check_request("GET %s HTTP/1.1\r\nHost: %s\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nabcd\r\n", TRUE, TRUE);
}

static void
test_large_length(void)
{
	check_request("GET %s HTTP/1.1\r\nHost: %s\r\nContent-Length: 209715200\r\n\r\nabcd", TRUE, TRUE);
}

static void
test_negative_length(void)
{
	check_request("GET %s HTTP/1.1\r\nHost: %s\r\nContent-Length: -1\r\n\r\nabcd", TRUE, TRUE);
}

static void
test_https_uri(void)
{
	check_request("GET https://127.0.0.1%s HTTP/1.1\r\nHost: %s\r\nContent-Length: 209715200\r\n\r\nabcd", TRUE, TRUE);
}

/* a method other than GET, with and without a body */
static void
test_post(void)
{
	check_request("POST %s HTTP/1.1\r\nHost: %s\r\nOrigin: https://example.org\r\n"
	              "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 209715200\r\n\r\na=b", TRUE, TRUE);
	check_request("POST %s HTTP/1.1\r\nHost: %s\r\nOrigin: https://example.org\r\nContent-Length: 0\r\n\r\n",
	              FALSE, TRUE);
}

static void
test_get(void)
{
	check_request("GET %s?loginToken=x HTTP/1.1\r\nHost: %s\r\n\r\n", FALSE, FALSE);
	check_request("GET %s?loginToken=x HTTP/1.1\r\nHost: %s\r\nContent-Length: 0\r\n\r\n", FALSE, FALSE);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/loopback/get", test_get);
	g_test_add_func("/loopback/chunked", test_chunked);
	g_test_add_func("/loopback/large-length", test_large_length);
	g_test_add_func("/loopback/negative-length", test_negative_length);
	g_test_add_func("/loopback/https-uri", test_https_uri);
	g_test_add_func("/loopback/post", test_post);
	return g_test_run();
}
