/* lattice-desktop.h - what the desktop session is: tiling window managers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DESKTOP_H
#define LATTICE_DESKTOP_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * LatticeWindowButtons:
 * @LATTICE_WINDOW_BUTTONS_AUTO: hidden under a tiling window manager,
 *   shown everywhere else
 * @LATTICE_WINDOW_BUTTONS_SHOW: always drawn
 * @LATTICE_WINDOW_BUTTONS_HIDE: never drawn
 *
 * Whether a graphical frontend draws the window's minimize, maximize and
 * close buttons (`ui.window_buttons`).
 *
 * A tiling window manager (gowl, standalone or `cmacs --gowl`, sway,
 * Hyprland, niri, river, i3 and the rest) places and closes windows from
 * the keyboard; buttons that minimize into nothing and maximize into the
 * tile the window already fills are clutter there, so the default hides
 * them when lattice_desktop_tiling_window_manager() finds one.
 */
typedef enum
{
	LATTICE_WINDOW_BUTTONS_AUTO = 0,
	LATTICE_WINDOW_BUTTONS_SHOW,
	LATTICE_WINDOW_BUTTONS_HIDE
} LatticeWindowButtons;

LatticeWindowButtons
lattice_window_buttons_from_string(
	const gchar *value
);

const gchar *
lattice_desktop_tiling_window_manager(
	const gchar * const *envp
);

gboolean
lattice_window_buttons_shown(
	LatticeWindowButtons  buttons,
	const gchar * const  *envp
);

G_END_DECLS

#endif /* LATTICE_DESKTOP_H */
