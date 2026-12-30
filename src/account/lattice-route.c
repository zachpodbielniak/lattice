/* lattice-route.c - which way leads to the network
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GNetworkMonitor tells when the network comes back or is another one,
 * and an account that waits for its next try then asks its server at
 * once.  On Android it tells nothing: an app may not listen to the
 * kernel's routes there.  What an app can do is ask which of its own
 * addresses it would use to reach a far one.  The account does that every
 * two seconds while the user looks at it (watch_route() in
 * lattice-account.c), and another answer means another network.
 *
 * Asking sends nothing: "connecting" a datagram socket only looks up the
 * route.  The far addresses are the ones reserved for documentation, so
 * they are nobody's.  It runs on a worker thread all the same, because
 * Android asks its network daemon.
 */

#include "lattice.h"
#include "account/lattice-route-private.h"

#define FAR_IPV4 "192.0.2.1"
#define FAR_IPV6 "2001:db8::1"
#define FAR_PORT (9)

/* only touched on the main thread */
static gboolean  test_on;
static gchar    *test_route;

/*
 * lattice_route_needed_internal:
 *
 * Whether the routes have to be asked for because the system does not
 * tell when they change.
 */
gboolean
lattice_route_needed_internal(void)
{
#ifdef __ANDROID__
	return TRUE;
#else
	return test_on;
#endif
}

/* tests: what the lookups find, on every system */
void
lattice_route_set_test_internal(
	gboolean     on,
	const gchar *route
){
	test_on = on;
	g_free(test_route);
	test_route = g_strdup(route);
}

/* Our own address on the way to @far, or NULL: there is no way. */
static gchar *
source_address(
	GSocketFamily  family,
	const gchar   *far
){
	g_autoptr(GSocket) sock = NULL;
	g_autoptr(GSocketAddress) to = NULL;
	g_autoptr(GSocketAddress) from = NULL;

	sock = g_socket_new(family, G_SOCKET_TYPE_DATAGRAM, G_SOCKET_PROTOCOL_UDP, NULL);
	to = g_inet_socket_address_new_from_string(far, FAR_PORT);
	if (sock == NULL || to == NULL || !g_socket_connect(sock, to, NULL, NULL))
		return NULL;
	from = g_socket_get_local_address(sock, NULL);
	if (!G_IS_INET_SOCKET_ADDRESS(from))
		return NULL;
	return g_inet_address_to_string(g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(from)));
}

static void
lookup_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	g_autofree gchar *ipv4 = source_address(G_SOCKET_FAMILY_IPV4, FAR_IPV4);
	g_autofree gchar *ipv6 = source_address(G_SOCKET_FAMILY_IPV6, FAR_IPV6);

	(void)source;
	(void)task_data;
	(void)cancellable;
	if (ipv4 == NULL && ipv6 == NULL)
		g_task_return_pointer(task, NULL, NULL);
	else
		g_task_return_pointer(task, g_strdup_printf("%s %s", ipv4 != NULL ? ipv4 : "-", ipv6 != NULL ? ipv6 : "-"),
		                      g_free);
}

/*
 * lattice_route_lookup_async_internal:
 * @source: (type GObject.Object): the object that asks; kept alive meanwhile
 * @callback: called with the answer
 * @user_data: for @callback
 *
 * Asks for the addresses this machine reaches the network from.
 */
void
lattice_route_lookup_async_internal(
	gpointer            source,
	GAsyncReadyCallback callback,
	gpointer            user_data
){
	g_autoptr(GTask) task = g_task_new(source, NULL, callback, user_data);

	g_task_set_source_tag(task, lattice_route_lookup_async_internal);
	if (test_on)
		g_task_return_pointer(task, g_strdup(test_route), g_free);
	else
		g_task_run_in_thread(task, lookup_thread);
}

/*
 * lattice_route_lookup_finish_internal:
 * @result: what the callback was given
 *
 * Returns: (transfer full) (nullable): the addresses, as text to compare
 *   with an earlier answer; %NULL: no network
 */
gchar *
lattice_route_lookup_finish_internal(
	GAsyncResult *result
){
	return g_task_propagate_pointer(G_TASK(result), NULL);
}
