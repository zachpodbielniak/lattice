/* lattice-tray.h - the icon in the desktop's tray and its menu
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_TRAY_H
#define LATTICE_TRAY_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

#include "core/lattice-app.h"

G_BEGIN_DECLS

/* how long the window stays hidden after the tray went away, in
 * milliseconds: a tray that restarts is back before that */
#define LATTICE_TRAY_GRACE_MS       (5000)

/* what lattice_tray_set_icon() takes at most */
#define LATTICE_TRAY_MAX_PIXMAPS    (16)
#define LATTICE_TRAY_MAX_PIXMAP_PX  (512)

#define LATTICE_TYPE_TRAY (lattice_tray_get_type ())

G_DECLARE_FINAL_TYPE(LatticeTray, lattice_tray, LATTICE, TRAY, GObject)

LatticeTray *
lattice_tray_new(
	LatticeApp      *app,
	GDBusConnection *bus
);

LatticeTray *
lattice_tray_new_for_frontend(
	LatticeApp *app
);

LatticeTray *
lattice_tray_new_for_daemon(
	LatticeApp      *app,
	GDBusConnection *bus
);

GVariant *
lattice_tray_draw_icon(
	gboolean unread
);

gboolean
lattice_tray_get_available(
	LatticeTray *self
);

gboolean
lattice_tray_get_shown(
	LatticeTray *self
);

const gchar *
lattice_tray_get_count_label(
	LatticeTray *self
);

const gchar *
lattice_tray_get_tooltip(
	LatticeTray *self
);

gboolean
lattice_tray_get_close_hides(
	LatticeTray *self
);

const gchar *
lattice_tray_get_option_notice(
	LatticeTray *self,
	const gchar *key
);

void
lattice_tray_set_window_state(
	LatticeTray *self,
	gboolean     visible,
	gboolean     active
);

gboolean
lattice_tray_set_icon(
	LatticeTray *self,
	GVariant    *pixmaps
);

void
lattice_tray_set_grace(
	LatticeTray *self,
	guint        grace_ms
);

gchar *
lattice_tray_format_count(
	guint unread
);

GVariant *
lattice_tray_make_pixmap(
	const guint8 *data,
	gsize         length,
	gint          width,
	gint          height,
	gint          stride
);

G_END_DECLS

#endif /* LATTICE_TRAY_H */
