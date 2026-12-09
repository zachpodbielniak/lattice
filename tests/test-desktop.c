/* test-desktop.c - tiling window manager detection and ui.window_buttons
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice_desktop_tiling_window_manager() reads an environment (never
 * this process's here: every case passes its own), and
 * lattice_window_buttons_shown() resolves `ui.window_buttons` against it.
 */

#include <lattice.h>

/* The window manager @envp names (a NULL-terminated KEY=VALUE list). */
static const gchar *
tiling(
	const gchar * const *envp
){
	return lattice_desktop_tiling_window_manager(envp);
}

/* Compositor sockets, read before any desktop name. */
static void
test_sockets(void)
{
	const gchar *gowl[] = { "GOWL_SOCKET=/run/user/1000/gowl.sock", NULL };
	const gchar *sway[] = { "SWAYSOCK=/run/user/1000/sway-ipc.sock", NULL };
	const gchar *hypr[] = { "HYPRLAND_INSTANCE_SIGNATURE=abc", NULL };
	const gchar *niri[] = { "NIRI_SOCKET=/run/niri.sock", NULL };
	const gchar *i3[] = { "I3SOCK=/run/i3/ipc", NULL };
	/* gowl nested in GNOME passes GNOME's names on: gowl still tiles */
	const gchar *nested[] = { "XDG_CURRENT_DESKTOP=GNOME", "GOWL_SOCKET=/tmp/gowl", NULL };
	/* an exported but empty socket says nothing */
	const gchar *blank[] = { "SWAYSOCK=", "XDG_CURRENT_DESKTOP=GNOME", NULL };

	g_assert_cmpstr(tiling(gowl), ==, "gowl");
	g_assert_cmpstr(tiling(sway), ==, "sway");
	g_assert_cmpstr(tiling(hypr), ==, "Hyprland");
	g_assert_cmpstr(tiling(niri), ==, "niri");
	g_assert_cmpstr(tiling(i3), ==, "i3");
	g_assert_cmpstr(tiling(nested), ==, "gowl");
	g_assert_null(tiling(blank));
}

/* Desktop names: colon lists in order, without case; floating desktops
 * that can tile are not tiling window managers. */
static void
test_desktop_names(void)
{
	const gchar *cmacs[] = { "XDG_CURRENT_DESKTOP=CMacs:gowl:GNOME", "XDG_SESSION_DESKTOP=cmacs", NULL };
	const gchar *sway[] = { "XDG_CURRENT_DESKTOP=sway:wlroots", NULL };
	const gchar *hypr[] = { "XDG_CURRENT_DESKTOP=HYPRLAND", NULL };
	const gchar *session[] = { "XDG_CURRENT_DESKTOP=", "DESKTOP_SESSION=i3", NULL };
	const gchar *spaced[] = { "XDG_CURRENT_DESKTOP= river ", NULL };
	const gchar *gnome[] = { "XDG_CURRENT_DESKTOP=GNOME", "XDG_SESSION_DESKTOP=gnome", NULL };
	const gchar *kde[] = { "XDG_CURRENT_DESKTOP=KDE", NULL };
	const gchar *cosmic[] = { "XDG_CURRENT_DESKTOP=COSMIC", NULL };
	const gchar *lookalike[] = { "XDG_CURRENT_DESKTOP=swayish:i3-gaps-ish", NULL };
	const gchar *empty[] = { NULL };

	g_assert_cmpstr(tiling(cmacs), ==, "gowl");
	g_assert_cmpstr(tiling(sway), ==, "sway");
	g_assert_cmpstr(tiling(hypr), ==, "hyprland");
	g_assert_cmpstr(tiling(session), ==, "i3");
	g_assert_cmpstr(tiling(spaced), ==, "river");
	g_assert_null(tiling(gnome));
	g_assert_null(tiling(kde));
	g_assert_null(tiling(cosmic));
	g_assert_null(tiling(lookalike));
	g_assert_null(tiling(empty));
}

/* ui.window_buttons: auto follows the session, show and hide do not. */
static void
test_window_buttons(void)
{
	const gchar *gowl[] = { "GOWL_SOCKET=/tmp/gowl", NULL };
	const gchar *gnome[] = { "XDG_CURRENT_DESKTOP=GNOME", NULL };

	g_assert_cmpint(lattice_window_buttons_from_string("auto"), ==, LATTICE_WINDOW_BUTTONS_AUTO);
	g_assert_cmpint(lattice_window_buttons_from_string("show"), ==, LATTICE_WINDOW_BUTTONS_SHOW);
	g_assert_cmpint(lattice_window_buttons_from_string("hide"), ==, LATTICE_WINDOW_BUTTONS_HIDE);
	g_assert_cmpint(lattice_window_buttons_from_string("HIDE"), ==, LATTICE_WINDOW_BUTTONS_AUTO);
	g_assert_cmpint(lattice_window_buttons_from_string(NULL), ==, LATTICE_WINDOW_BUTTONS_AUTO);
	g_assert_cmpint(lattice_window_buttons_from_string("garbage"), ==, LATTICE_WINDOW_BUTTONS_AUTO);

	g_assert_false(lattice_window_buttons_shown(LATTICE_WINDOW_BUTTONS_AUTO, gowl));
	g_assert_true(lattice_window_buttons_shown(LATTICE_WINDOW_BUTTONS_AUTO, gnome));
	g_assert_true(lattice_window_buttons_shown(LATTICE_WINDOW_BUTTONS_SHOW, gowl));
	g_assert_false(lattice_window_buttons_shown(LATTICE_WINDOW_BUTTONS_HIDE, gnome));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/desktop/sockets", test_sockets);
	g_test_add_func("/desktop/names", test_desktop_names);
	g_test_add_func("/desktop/window-buttons", test_window_buttons);
	return g_test_run();
}
