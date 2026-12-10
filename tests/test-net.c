/* test-net.c - loopback and Host checks for local listeners
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice_net_*() decide whether the web frontend's listen address is
 * loopback and whether a request's Host names the listener (the DNS
 * rebinding guard).  Mostly negative cases: malformed, oversized,
 * binary and look-alike values.
 */

#include <lattice.h>
#include <string.h>

static void
test_loopback(void)
{
	static const gchar *const yes[] = { "127.0.0.1", "127.1.2.3", "::1", "localhost", NULL };
	static const gchar *const no[] = { "0.0.0.0", "::", "192.168.1.10", "10.0.0.1", "fe80::1", "8.8.8.8",
	                                   "localhost.", "LOCALHOST.evil", "127.0.0.1.nip.io", "", "127.0.0.1 ",
	                                   "[::1]", "0x7f000001", "2130706433", NULL };
	guint i;

	for (i = 0; yes[i] != NULL; i++)
		g_assert_true(lattice_net_address_is_loopback(yes[i]));
	for (i = 0; no[i] != NULL; i++)
		g_assert_false(lattice_net_address_is_loopback(no[i]));
	g_assert_false(lattice_net_address_is_loopback(NULL));
	g_assert_true(lattice_net_address_is_wildcard("0.0.0.0"));
	g_assert_true(lattice_net_address_is_wildcard("::"));
	g_assert_false(lattice_net_address_is_wildcard("127.0.0.1"));
	g_assert_false(lattice_net_address_is_wildcard(NULL));
	g_assert_false(lattice_net_address_is_wildcard("everything"));
}

/* A loopback listener: loopback literals and localhost, exact port. */
static void
test_host_loopback(void)
{
	static const gchar *const ok[] = { "127.0.0.1:8765", "localhost:8765", "LocalHost:8765", "[::1]:8765",
	                                   "127.0.0.2:8765", NULL };
	static const gchar *const bad[] = {
		"evil.example:8765", "evil.example", "127.0.0.1", "127.0.0.1:8766", "127.0.0.1:08765",
		"127.0.0.1:8765x", "127.0.0.1:+8765", "127.0.0.1:-1", "127.0.0.1:99999999999", "127.0.0.1:0",
		"localhost.:8765", "localhost.evil.example:8765", "127.0.0.1.nip.io:8765", "user@127.0.0.1:8765",
		"127.0.0.1:8765/path", "127.0.0.1 :8765", " 127.0.0.1:8765", "127.0.0.1:8765\r\nX: y",
		"192.168.1.10:8765", "[::1]8765", "[::1:8765", "::1:8765", "[127.0.0.1]:8765", "0x7f000001:8765",
		"2130706433:8765", "%31%32%37.0.0.1:8765", "", ":8765", "[]:8765", "\xc3\xa9:8765", NULL
	};
	g_autofree gchar *huge = NULL;
	guint i;

	for (i = 0; ok[i] != NULL; i++)
		g_assert_true(lattice_net_host_is_allowed(ok[i], "127.0.0.1", 8765));
	for (i = 0; bad[i] != NULL; i++)
	{
		if (lattice_net_host_is_allowed(bad[i], "127.0.0.1", 8765))
			g_error("Host \"%s\" was accepted", bad[i]);
	}
	g_assert_false(lattice_net_host_is_allowed(NULL, "127.0.0.1", 8765));
	g_assert_false(lattice_net_host_is_allowed("127.0.0.1:8765", NULL, 8765));
	g_assert_false(lattice_net_host_is_allowed("127.0.0.1:0", "127.0.0.1", 0));
	/* oversized */
	huge = g_strnfill(4096, '1');
	g_assert_false(lattice_net_host_is_allowed(huge, "127.0.0.1", 8765));
	/* a "localhost" listener is loopback too */
	g_assert_true(lattice_net_host_is_allowed("127.0.0.1:80", "localhost", 80));
	g_assert_true(lattice_net_host_is_allowed("[::1]:80", "::1", 80));
}

/* A listener on one network address: that address only, never a name. */
static void
test_host_network(void)
{
	g_assert_true(lattice_net_host_is_allowed("192.168.1.10:8765", "192.168.1.10", 8765));
	g_assert_false(lattice_net_host_is_allowed("192.168.1.11:8765", "192.168.1.10", 8765));
	g_assert_false(lattice_net_host_is_allowed("127.0.0.1:8765", "192.168.1.10", 8765));
	g_assert_false(lattice_net_host_is_allowed("localhost:8765", "192.168.1.10", 8765));
	g_assert_false(lattice_net_host_is_allowed("myhost.lan:8765", "192.168.1.10", 8765));
	/* a wildcard listener: any IP literal, localhost; still no names */
	g_assert_true(lattice_net_host_is_allowed("10.1.2.3:8765", "0.0.0.0", 8765));
	g_assert_true(lattice_net_host_is_allowed("localhost:8765", "0.0.0.0", 8765));
	g_assert_true(lattice_net_host_is_allowed("[fe80::1]:8765", "::", 8765));
	g_assert_false(lattice_net_host_is_allowed("rebind.evil.example:8765", "0.0.0.0", 8765));
	g_assert_false(lattice_net_host_is_allowed("10.1.2.3:8766", "0.0.0.0", 8765));
}

/*
 * A loopback listener's private name: new at every call, 128 bits of
 * hexadecimal under .localhost, and the only Host its check accepts.  The
 * addresses and `localhost` are refused: a cookie for them would go to
 * every other port of this computer.
 */
static void
test_private_host(void)
{
	static const gchar *const bad_shapes[] = {
		"127.0.0.1:8765", "localhost:8765", "[::1]:8765", "evil.example:8765", "x.localhost:8765", "", NULL
	};
	g_autoptr(GError) error = NULL;
	g_autofree gchar *a = lattice_net_new_private_host(&error);
	g_autofree gchar *b = lattice_net_new_private_host(&error);
	g_autofree gchar *right = NULL;
	g_autofree gchar *upper = NULL;
	g_autofree gchar *upper_host = NULL;
	g_autofree gchar *other_port = NULL;
	g_autofree gchar *no_port = NULL;
	g_autofree gchar *sub = NULL;
	g_autofree gchar *suffixed = NULL;
	g_autofree gchar *userinfo = NULL;
	g_autofree gchar *other = NULL;
	guint i;

	g_assert_no_error(error);
	g_assert_nonnull(a);
	g_assert_nonnull(b);
	g_assert_cmpstr(a, !=, b);
	g_assert_cmpuint(strlen(a), ==, 32 + strlen(".localhost"));
	g_assert_true(g_str_has_suffix(a, ".localhost"));
	for (i = 0; i < 32; i++)
		g_assert_true(g_ascii_isdigit(a[i]) || (a[i] >= 'a' && a[i] <= 'f'));

	right = g_strdup_printf("%s:8765", a);
	upper = g_ascii_strup(a, -1);
	upper_host = g_strdup_printf("%s:8765", upper);
	other_port = g_strdup_printf("%s:8766", a);
	no_port = g_strdup(a);
	sub = g_strdup_printf("www.%s:8765", a);
	suffixed = g_strdup_printf("%s.evil.example:8765", a);
	userinfo = g_strdup_printf("%s@127.0.0.1:8765", a);
	other = g_strdup_printf("%s:8765", b);
	g_assert_true(lattice_net_host_is_name(right, a, 8765));
	g_assert_true(lattice_net_host_is_name(upper_host, a, 8765));
	g_assert_false(lattice_net_host_is_name(other_port, a, 8765));
	g_assert_false(lattice_net_host_is_name(no_port, a, 8765));
	g_assert_false(lattice_net_host_is_name(sub, a, 8765));
	g_assert_false(lattice_net_host_is_name(suffixed, a, 8765));
	g_assert_false(lattice_net_host_is_name(userinfo, a, 8765));
	g_assert_false(lattice_net_host_is_name(other, a, 8765));
	for (i = 0; bad_shapes[i] != NULL; i++)
		g_assert_false(lattice_net_host_is_name(bad_shapes[i], a, 8765));
	g_assert_false(lattice_net_host_is_name(NULL, a, 8765));
	g_assert_false(lattice_net_host_is_name(right, NULL, 8765));
	g_assert_false(lattice_net_host_is_name(right, "", 8765));
	g_assert_false(lattice_net_host_is_name(right, a, 0));
}

static void
test_origin(void)
{
	g_autofree gchar *v4 = lattice_net_format_origin("127.0.0.1", 8765);
	g_autofree gchar *v6 = lattice_net_format_origin("::1", 8765);
	g_autofree gchar *any4 = lattice_net_format_origin("0.0.0.0", 1);
	g_autofree gchar *any6 = lattice_net_format_origin("::", 2);
	g_autofree gchar *name = lattice_net_format_origin("localhost", 3);

	g_assert_cmpstr(v4, ==, "http://127.0.0.1:8765");
	g_assert_cmpstr(v6, ==, "http://[::1]:8765");
	g_assert_cmpstr(any4, ==, "http://127.0.0.1:1");
	g_assert_cmpstr(any6, ==, "http://[::1]:2");
	g_assert_cmpstr(name, ==, "http://localhost:3");
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/net/loopback", test_loopback);
	g_test_add_func("/net/host-loopback", test_host_loopback);
	g_test_add_func("/net/host-network", test_host_network);
	g_test_add_func("/net/private-host", test_private_host);
	g_test_add_func("/net/origin", test_origin);
	return g_test_run();
}
