/* lattice-lrg-tray.c - the icon of a window that runs by itself
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * With a daemon the icon is the daemon's, and closing the window leaves
 * lattice running there.  Only a --standalone window has its own:
 * LatticeTray (liblattice) speaks to the desktop, counts what is unread and
 * decides whether closing hides the window; this file hides and shows it.
 *
 * Nobody looks at a hidden window: its draft is on disk, nothing records or
 * plays there, and messages stay unread and notify.
 */

#include "lattice-lrg-private.h"

static void
draw_icon(
	LatticeLrgBackend *self
){
	if (lattice_tray_get_shown(self->tray))
		(void)lattice_tray_set_icon(self->tray, lattice_tray_draw_icon(lattice_tray_get_count_label(self->tray) != NULL));
}

static void
on_changed(
	GObject    *tray,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)tray;
	(void)pspec;
	draw_icon(user_data);
}

static void
on_show(
	LatticeTray *tray,
	const gchar *token,
	gpointer     user_data
){
	(void)tray;
	(void)token;
	lattice_lrg_raise(user_data);
}

static void
on_hide(
	LatticeTray *tray,
	gpointer     user_data
){
	(void)tray;
	lattice_lrg_hide(user_data);
}

static void
on_quit(
	LatticeTray *tray,
	gpointer     user_data
){
	LatticeLrgBackend *self = user_data;

	(void)tray;
	self->quit = TRUE;
	lattice_lrg_wake(self);
}

static void
on_bus(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GDBusConnection) bus = g_bus_get_finish(result, NULL);

	(void)source;
	/* no bus, no icon; or the window closed meanwhile */
	if (bus == NULL || !self->has_window || self->app == NULL || self->quit)
		return;
	self->tray = lattice_tray_new(self->app, bus);
	g_signal_connect(self->tray, "show-window", G_CALLBACK(on_show), self);
	g_signal_connect(self->tray, "hide-window", G_CALLBACK(on_hide), self);
	g_signal_connect(self->tray, "quit", G_CALLBACK(on_quit), self);
	g_signal_connect(self->tray, "notify::shown", G_CALLBACK(on_changed), self);
	g_signal_connect(self->tray, "notify::count-label", G_CALLBACK(on_changed), self);
	lattice_tray_set_window_state(self->tray, TRUE, self->focused);
}

/* Once there is a window. */
void
lattice_lrg_tray_start(
	LatticeLrgBackend *self
){
	if (lattice_app_get_daemon_client(self->app) == NULL && self->shot_path == NULL)
		g_bus_get(G_BUS_TYPE_SESSION, NULL, on_bus, g_object_ref(self));
}

void
lattice_lrg_tray_stop(
	LatticeLrgBackend *self
){
	if (self->tray != NULL)
		g_signal_handlers_disconnect_by_data(self->tray, self);
	g_clear_object(&self->tray);
}

/* Whether closing the window hides it now. */
gboolean
lattice_lrg_tray_close_hides(
	LatticeLrgBackend *self
){
	return self->tray != NULL && lattice_tray_get_close_hides(self->tray);
}
