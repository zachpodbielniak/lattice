/* lattice-net.c - address checks for local listeners (loopback, Host)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The decisions a local HTTP listener (the web frontend) needs about
 * addresses, made once here so they are tested headlessly:
 *
 *   - whether a configured listen address is loopback (anything else
 *     puts the listener on the network and must be confirmed);
 *   - whether a request's `Host` header names this listener.  A browser
 *     sends the name it resolved, so a page on attacker.example whose
 *     DNS later answers 127.0.0.1 (DNS rebinding) arrives with
 *     `Host: attacker.example`: only IP literals, `localhost` (for a
 *     loopback listener) and the exact port are accepted, never a name.
 *
 * Everything here is pure string and address parsing; nothing resolves
 * a name or opens a socket.
 */

#include "lattice.h"
#include "matrix-glib.h"

#include <string.h>

/*
 * parse_address:
 *
 * An IP literal (IPv4 dotted quad or IPv6, without brackets) as a
 * GInetAddress, or NULL.  GLib's parser is strict about both forms on
 * Linux and leaves them to the system on Windows, so the form is checked.
 */
static GInetAddress *
parse_address(
	const gchar *address
){
	g_autoptr(GInetAddress) inet = NULL;
	g_autofree gchar *text = NULL;
	gchar end;

	if (address == NULL || *address == '\0' || strlen(address) > LATTICE_NET_MAX_HOST)
		return NULL;
	/* Windows' own parser also takes "[::1]", 0x7f000001 and 2130706433;
	 * what follows a % is an interface's name */
	end = address[strspn(address, "0123456789abcdefABCDEF:.")];
	if (end != '\0' && end != '%')
		return NULL;
	inet = g_inet_address_new_from_string(address);
	if (inet == NULL || g_inet_address_get_family(inet) != G_SOCKET_FAMILY_IPV4)
		return g_steal_pointer(&inet);
	text = g_inet_address_to_string(inet);
	return (strcmp(text, address) == 0) ? g_steal_pointer(&inet) : NULL;
}

/**
 * lattice_net_address_is_loopback:
 * @address: (nullable): an IP literal or `localhost`
 *
 * Whether a listener bound to @address is reachable from this host only:
 * `localhost`, 127.0.0.0/8 or ::1.  Names other than `localhost` are not
 * resolved and count as not loopback.
 *
 * Returns: %TRUE for a loopback address
 */
gboolean
lattice_net_address_is_loopback(
	const gchar *address
){
	g_autoptr(GInetAddress) inet = NULL;

	if (g_strcmp0(address, "localhost") == 0)
		return TRUE;
	inet = parse_address(address);
	return inet != NULL && g_inet_address_get_is_loopback(inet);
}

/**
 * lattice_net_address_is_wildcard:
 * @address: (nullable): an IP literal
 *
 * Returns: %TRUE for `0.0.0.0` and `::` (every interface)
 */
gboolean
lattice_net_address_is_wildcard(
	const gchar *address
){
	g_autoptr(GInetAddress) inet = NULL;

	inet = parse_address(address);
	return inet != NULL && g_inet_address_get_is_any(inet);
}

/*
 * split_host:
 *
 * Splits a `Host` header value into the host part (brackets removed for
 * IPv6) and the port.  Refuses anything that is not exactly
 * `host:port` or `[v6]:port` with a decimal port of 1..65535: no
 * userinfo, no path, no spaces, no missing port (the listener never
 * runs on a default port, so a browser always sends one).
 */
static gboolean
split_host(
	const gchar  *value,
	gchar       **host,
	guint        *port
){
	const gchar *colon;
	const gchar *p;
	guint64 number;
	gchar *end;

	*host = NULL;
	*port = 0;
	if (value == NULL || *value == '\0' || strlen(value) > LATTICE_NET_MAX_HOST)
		return FALSE;
	for (p = value; *p != '\0'; p++)
	{
		/* printable ASCII without spaces, '@', '/', '\\', '%' or '#' */
		if (*p <= ' ' || *p > '~' || strchr("@/\\%#?", *p) != NULL)
			return FALSE;
	}
	if (value[0] == '[')
	{
		const gchar *close = strchr(value, ']');

		if (close == NULL || close[1] != ':')
			return FALSE;
		*host = g_strndup(value + 1, (gsize)(close - value - 1));
		colon = close + 1;
		/* brackets hold an IPv6 address, nothing else */
		if (strchr(*host, ':') == NULL)
		{
			g_clear_pointer(host, g_free);
			return FALSE;
		}
	}
	else
	{
		colon = strchr(value, ':');
		if (colon == NULL || strchr(colon + 1, ':') != NULL)
			return FALSE;
		*host = g_strndup(value, (gsize)(colon - value));
	}
	/* digits only, no leading zero: one spelling per port */
	if (colon[1] == '\0' || !g_ascii_isdigit(colon[1]) || colon[1] == '0')
	{
		g_clear_pointer(host, g_free);
		return FALSE;
	}
	number = g_ascii_strtoull(colon + 1, &end, 10);
	if (*end != '\0' || number == 0 || number > 65535 || strlen(colon + 1) > 5)
	{
		g_clear_pointer(host, g_free);
		return FALSE;
	}
	*port = (guint)number;
	return TRUE;
}

/**
 * lattice_net_host_is_allowed:
 * @host: (nullable): the request's `Host` header
 * @listen_address: the address the listener was bound to (an IP literal
 *   or `localhost`)
 * @port: the port it is bound to
 *
 * The DNS-rebinding guard of a local listener.  @host must carry exactly
 * @port, and its host part must be an IP literal or `localhost`, never
 * any other name:
 *
 * - a loopback listener accepts `localhost` and loopback addresses;
 * - a listener on one address accepts that address (and loopback ones
 *   when it is itself loopback);
 * - a wildcard listener (`0.0.0.0`, `::`) accepts any IP literal and
 *   `localhost`.
 *
 * A missing, malformed or overlong header is refused.
 *
 * Returns: %TRUE when the request may be served
 */
gboolean
lattice_net_host_is_allowed(
	const gchar *host,
	const gchar *listen_address,
	guint        port
){
	g_autofree gchar *name = NULL;
	g_autoptr(GInetAddress) asked = NULL;
	g_autoptr(GInetAddress) bound = NULL;
	guint asked_port;
	gboolean listen_loopback;

	if (listen_address == NULL || port == 0 || !split_host(host, &name, &asked_port))
		return FALSE;
	if (asked_port != port)
		return FALSE;
	listen_loopback = lattice_net_address_is_loopback(listen_address);

	/* the one name: localhost, for a listener that answers on loopback */
	if (g_ascii_strcasecmp(name, "localhost") == 0)
		return listen_loopback || lattice_net_address_is_wildcard(listen_address);

	/* otherwise an IP literal; a name (rebinding) is never accepted */
	asked = parse_address(name);
	if (asked == NULL)
		return FALSE;
	if (lattice_net_address_is_wildcard(listen_address))
		return TRUE;
	if (listen_loopback)
		return g_inet_address_get_is_loopback(asked);
	bound = parse_address(listen_address);
	return bound != NULL && g_inet_address_equal(asked, bound);
}

/**
 * lattice_net_format_origin:
 * @address: an IP literal or `localhost`
 * @port: a port
 *
 * The `http://` origin of a listener, with an IPv6 address in brackets:
 * `http://127.0.0.1:8765`, `http://[::1]:8765`.  A wildcard address is
 * shown as the loopback address of its family, the one that always works
 * from this host.
 *
 * Returns: (transfer full): the origin, without a trailing slash
 */
gchar *
lattice_net_format_origin(
	const gchar *address,
	guint        port
){
	g_autoptr(GInetAddress) inet = NULL;
	const gchar *shown;

	g_return_val_if_fail(address != NULL, NULL);
	shown = address;
	inet = parse_address(address);
	if (inet != NULL && g_inet_address_get_is_any(inet))
		shown = (g_inet_address_get_family(inet) == G_SOCKET_FAMILY_IPV6) ? "::1" : "127.0.0.1";
	if (strchr(shown, ':') != NULL)
		return g_strdup_printf("http://[%s]:%u", shown, port);
	return g_strdup_printf("http://%s:%u", shown, port);
}

/**
 * lattice_net_new_private_host:
 * @error: return location for an error
 *
 * A host name only this run knows: 32 hexadecimal digits from the
 * kernel's random source, then `.localhost` (which browsers and resolvers
 * answer with the loopback address, RFC 6761).
 *
 * A loopback listener that is reached through a browser serves under such
 * a name instead of `127.0.0.1`.  A browser keeps cookies by host name and
 * not by port, and counts every port of a host as the same site: a session
 * cookie set for `127.0.0.1` goes, SameSite or not, to whatever else
 * listens on another port of `127.0.0.1` as soon as the user follows a
 * link there, and another user of the computer can run that listener.
 * Nobody else can name this host, so its cookie goes nowhere else.
 *
 * Returns: (transfer full) (nullable): the name, or %NULL with @error set
 *   when the kernel gives no random bytes
 */
gchar *
lattice_net_new_private_host(
	GError **error
){
	guint8 random[16];
	GString *name;
	guint i;

	if (!matrix_secure_random(random, sizeof random, error))
		return NULL;
	name = g_string_sized_new(sizeof random * 2 + 16);
	for (i = 0; i < sizeof random; i++)
		g_string_append_printf(name, "%02x", random[i]);
	g_string_append(name, ".localhost");
	return g_string_free(name, FALSE);
}

/**
 * lattice_net_host_is_name:
 * @host: (nullable): the request's `Host` header value
 * @name: the one host name the listener answers to (see
 *   lattice_net_new_private_host())
 * @port: the port it is bound to
 *
 * The `Host` check of a listener that serves under one private name:
 * @host must be exactly @name (ASCII case ignored) with exactly @port.
 * An address, `localhost`, any other name, and a missing, malformed or
 * overlong header are refused, which is the DNS-rebinding guard as well.
 *
 * Returns: %TRUE when the request may be served
 */
gboolean
lattice_net_host_is_name(
	const gchar *host,
	const gchar *name,
	guint        port
){
	g_autofree gchar *asked = NULL;
	guint asked_port;

	if (name == NULL || *name == '\0' || port == 0 || !split_host(host, &asked, &asked_port))
		return FALSE;
	return asked_port == port && g_ascii_strcasecmp(asked, name) == 0;
}
