/* lattice-desktop.c - what the desktop session is: tiling window managers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Toolkit-free: it reads the environment only.  The GTK frontend uses it
 * to hide the window's minimize, maximize and close buttons under a
 * tiling window manager (`ui.window_buttons`, default auto), the same
 * rule clawtilla's GTK client follows.
 */

#include "lattice.h"

/*
 * The variables a tiling compositor sets for the processes it starts,
 * and the name each one stands for.  Read before the desktop names: a
 * nested session (gowl inside GNOME) passes on GNOME's
 * XDG_CURRENT_DESKTOP, yet the windows it starts are tiled by gowl.
 */
static const struct
{
	const gchar *variable;
	const gchar *name;
} tiling_sockets[] = {
	{ "GOWL_SOCKET",                 "gowl" },
	{ "SWAYSOCK",                    "sway" },
	{ "HYPRLAND_INSTANCE_SIGNATURE", "Hyprland" },
	{ "NIRI_SOCKET",                 "niri" },
	{ "I3SOCK",                      "i3" },
};

/*
 * Desktop names that are tiling window managers, as XDG_CURRENT_DESKTOP,
 * XDG_SESSION_DESKTOP or DESKTOP_SESSION spell them (compared without
 * case).  The session's names are read in its order, so gowl's own
 * "gowl:wlroots:GNOME" finds gowl before GNOME.
 *
 * Only managers that tile by default: GNOME, KDE and COSMIC can tile but
 * float unless asked, and a window there that lost its close button
 * would have no other way to close with the mouse.
 */
static const gchar * const tiling_names[] = {
	"gowl", "sway", "swayfx", "hyprland", "niri", "river", "dwl", "mango", "miracle-wm", "i3", "dwm", "qtile",
	"bspwm", "awesome", "xmonad", "herbstluftwm", "leftwm", "spectrwm", "ratpoison", "stumpwm", "exwm", "notion",
	"wmii", "instantwm", "cagebreak",
};

/* A variable from @envp, or from this process when @envp is NULL; an
 * empty value is unset (a blank SWAYSOCK says nothing). */
static const gchar *
desktop_getenv(
	const gchar * const *envp,
	const gchar         *variable
){
	const gchar *value = envp != NULL ? g_environ_getenv((gchar **)envp, variable) : g_getenv(variable);

	return (value != NULL && *value != '\0') ? value : NULL;
}

/* The entry of tiling_names[] that @value (a colon-separated list, as
 * XDG_CURRENT_DESKTOP is: "sway:wlroots") names first, or NULL. */
static const gchar *
tiling_name_in(
	const gchar *value
){
	g_auto(GStrv) parts = NULL;
	guint i;
	gsize n;

	if (value == NULL)
		return NULL;
	parts = g_strsplit(value, ":", -1);
	for (i = 0; parts[i] != NULL; i++)
	{
		g_strstrip(parts[i]);
		for (n = 0; n < G_N_ELEMENTS(tiling_names); n++)
			if (g_ascii_strcasecmp(parts[i], tiling_names[n]) == 0)
				return tiling_names[n];
	}
	return NULL;
}

/**
 * lattice_window_buttons_from_string:
 * @value: (nullable): "auto", "show" or "hide" (`ui.window_buttons`)
 *
 * Returns: the value; %LATTICE_WINDOW_BUTTONS_AUTO for anything else
 */
LatticeWindowButtons
lattice_window_buttons_from_string(
	const gchar *value
){
	if (g_strcmp0(value, "show") == 0)
		return LATTICE_WINDOW_BUTTONS_SHOW;
	if (g_strcmp0(value, "hide") == 0)
		return LATTICE_WINDOW_BUTTONS_HIDE;
	return LATTICE_WINDOW_BUTTONS_AUTO;
}

/**
 * lattice_desktop_tiling_window_manager:
 * @envp: (nullable) (array zero-terminated=1): an environment to read,
 *   or %NULL for this process's own
 *
 * Which tiling window manager this session runs under, if any.  First
 * the compositors' own IPC variables (set by the compositor alone and
 * inherited by everything it starts): `GOWL_SOCKET` (gowl and
 * `cmacs --gowl`), `SWAYSOCK`, `HYPRLAND_INSTANCE_SIGNATURE`,
 * `NIRI_SOCKET`, `I3SOCK`; then every name in `XDG_CURRENT_DESKTOP`,
 * `XDG_SESSION_DESKTOP` and `DESKTOP_SESSION` against a list of window
 * managers that tile by default.
 *
 * Returns: (transfer none) (nullable): the window manager's name, or
 *   %NULL when none was found
 */
const gchar *
lattice_desktop_tiling_window_manager(
	const gchar * const *envp
){
	static const gchar * const desktop_variables[] = { "XDG_CURRENT_DESKTOP", "XDG_SESSION_DESKTOP",
	                                                   "DESKTOP_SESSION" };
	gsize i;

	/* 1. the compositor's own socket */
	for (i = 0; i < G_N_ELEMENTS(tiling_sockets); i++)
		if (desktop_getenv(envp, tiling_sockets[i].variable) != NULL)
			return tiling_sockets[i].name;
	/* 2. what the session calls itself */
	for (i = 0; i < G_N_ELEMENTS(desktop_variables); i++)
	{
		const gchar *name = tiling_name_in(desktop_getenv(envp, desktop_variables[i]));

		if (name != NULL)
			return name;
	}
	return NULL;
}

/**
 * lattice_window_buttons_shown:
 * @buttons: the chosen #LatticeWindowButtons
 * @envp: (nullable) (array zero-terminated=1): an environment to read,
 *   or %NULL for this process's own
 *
 * Resolves %LATTICE_WINDOW_BUTTONS_AUTO against
 * lattice_desktop_tiling_window_manager(); the other two answer
 * themselves.
 *
 * Returns: %TRUE when the window should draw its buttons
 */
gboolean
lattice_window_buttons_shown(
	LatticeWindowButtons  buttons,
	const gchar * const  *envp
){
	switch (buttons)
	{
	case LATTICE_WINDOW_BUTTONS_SHOW:
		return TRUE;
	case LATTICE_WINDOW_BUTTONS_HIDE:
		return FALSE;
	case LATTICE_WINDOW_BUTTONS_AUTO:
	default:
		return lattice_desktop_tiling_window_manager(envp) == NULL;
	}
}
