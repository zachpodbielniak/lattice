/* lattice-gtk-zoom.c - zooming the whole window
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Ctrl+= (and Ctrl+Shift+=, Ctrl++ on the keypad) zooms in, Ctrl+- out,
 * Ctrl+0 back to 100 %, like a browser or an editor.  The zoom is
 * ui.zoom (percent, 50..300), saved with the configuration, and it scales
 * the whole window, the room list and the headers as well as the
 * messages:
 *
 *   - text: GtkSettings:gtk-xft-dpi, the resolution every font is drawn
 *     at, is the desktop's own (read at start) times the zoom, so the
 *     desktop's text scaling still counts and every label follows;
 *   - icons: a CSS provider sets -gtk-icon-size on images (16 px at
 *     100 %); an image with a size of its own keeps it;
 *   - avatars and the transcript's gutter: lattice_gtk_zoom_px(), read
 *     when a row is drawn; a change redraws the room list and the
 *     transcript.
 */

#include "lattice-gtk-private.h"

#define ZOOM_MIN  (50)
#define ZOOM_MAX  (300)
#define ZOOM_STEP (10)

/**
 * lattice_gtk_zoom_px:
 * @self: the backend
 * @px: a size at 100 %
 *
 * Returns: @px at the current zoom (ui.zoom), rounded
 */
gint
lattice_gtk_zoom_px(
	LatticeGtkBackend *self,
	gint               px
){
	return (gint)((px * self->zoom + 50) / 100);
}

/* The zoom in the configuration, within its limits. */
static gint
configured_zoom(
	LatticeGtkBackend *self
){
	return (gint)CLAMP(lattice_config_get_int(lattice_app_get_config(self->app), "ui.zoom"), ZOOM_MIN, ZOOM_MAX);
}

/* A transcript and the emoji in its composer, at the new zoom. */
static void
redraw_chat(
	LatticeGtkChat *chat
){
	lattice_gtk_chat_reload(chat);
	lattice_gtk_composer_emoji_update(chat);
}

/*
 * apply_zoom:
 *
 * Text resolution, icon size, then a redraw of what sizes itself from
 * lattice_gtk_zoom_px() (the room list's rows, the open transcripts).
 */
static void
apply_zoom(
	LatticeGtkBackend *self
){
	GtkSettings *settings = gtk_settings_get_default();
	g_autofree gchar *css = NULL;
	gint zoom = configured_zoom(self);
	gboolean changed = zoom != self->zoom;

	self->zoom = zoom;
	if (settings != NULL && self->base_dpi > 0)
		g_object_set(settings, "gtk-xft-dpi", (gint)((gint64)self->base_dpi * zoom / 100), NULL);
	css = g_strdup_printf("image { -gtk-icon-size: %dpx; }\n", lattice_gtk_zoom_px(self, 16));
	gtk_css_provider_load_from_string(self->zoom_css, css);
	if (!changed)
		return;
	/* rows draw their avatars at the new size: rebind the list, redraw
	 * the transcripts */
	if (self->room_sections != NULL)
		lattice_gtk_sidebar_bind(self);
	lattice_gtk_tiles_foreach(self, redraw_chat);
}

static void
on_zoom_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	(void)key;
	apply_zoom(user_data);
}

static void
on_zoom_toast_dismissed(
	AdwToast *toast,
	gpointer  user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->zoom_toast == toast)
		g_clear_object(&self->zoom_toast);
}

/*
 * show_zoom:
 *
 * One toast that follows the zoom.  A toast per step would queue, each for
 * its five seconds, and keys pressed quickly would show zooms long gone.
 */
static void
show_zoom(
	LatticeGtkBackend *self,
	gint               zoom
){
	g_autofree gchar *line = g_strdup_printf("Zoom %d %%", zoom);

	if (self->zoom_toast == NULL)
	{
		self->zoom_toast = adw_toast_new(line);
		adw_toast_set_timeout(self->zoom_toast, 2);
		/* before what waits: it answers a key */
		adw_toast_set_priority(self->zoom_toast, ADW_TOAST_PRIORITY_HIGH);
		g_signal_connect_object(self->zoom_toast, "dismissed", G_CALLBACK(on_zoom_toast_dismissed), self, 0);
	}
	else
		adw_toast_set_title(self->zoom_toast, line);
	/* one that is up already starts its time again */
	adw_toast_overlay_add_toast(self->toasts, g_object_ref(self->zoom_toast));
}

/* Saves a new zoom; ui.zoom's ::changed applies it. */
static void
set_zoom(
	LatticeGtkBackend *self,
	gint               zoom
){
	g_autoptr(GError) error = NULL;
	LatticeConfig *config = lattice_app_get_config(self->app);

	zoom = CLAMP(zoom, ZOOM_MIN, ZOOM_MAX);
	if (zoom == configured_zoom(self))
	{
		/* at the end of the range, or 100 % already: say so */
		show_zoom(self, zoom);
		return;
	}
	if (!lattice_config_set_int(config, "ui.zoom", zoom, &error))
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	/* the demo makes no file; an error saving is shown, the zoom still
	 * applies */
	if (lattice_config_get_path(config) != NULL || !lattice_app_get_demo(self->app))
		lattice_gtk_save_config(self, NULL);
	show_zoom(self, zoom);
}

static void
on_zoom_in(
	GSimpleAction *action,
	GVariant      *parameter,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;

	(void)action;
	(void)parameter;
	set_zoom(self, (configured_zoom(self) / ZOOM_STEP + 1) * ZOOM_STEP);
}

static void
on_zoom_out(
	GSimpleAction *action,
	GVariant      *parameter,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	gint zoom = configured_zoom(self);

	(void)action;
	(void)parameter;
	set_zoom(self, (zoom % ZOOM_STEP != 0) ? zoom / ZOOM_STEP * ZOOM_STEP : zoom - ZOOM_STEP);
}

static void
on_zoom_reset(
	GSimpleAction *action,
	GVariant      *parameter,
	gpointer       user_data
){
	(void)action;
	(void)parameter;
	set_zoom(user_data, 100);
}

/**
 * lattice_gtk_zoom_init:
 * @self: the backend
 *
 * Reads the desktop's text resolution, installs the icon-size provider,
 * the actions (app.zoom-in, app.zoom-out, app.zoom-reset) and their keys,
 * and applies ui.zoom.
 */
void
lattice_gtk_zoom_init(
	LatticeGtkBackend *self
){
	static const GActionEntry actions[] = {
		{ "zoom-in", on_zoom_in, NULL, NULL, NULL, { 0 } },
		{ "zoom-out", on_zoom_out, NULL, NULL, NULL, { 0 } },
		{ "zoom-reset", on_zoom_reset, NULL, NULL, NULL, { 0 } },
	};
	static const gchar *in_accels[] = { "<Control>equal", "<Control>plus", "<Control><Shift>equal",
	                                    "<Control>KP_Add", NULL };
	static const gchar *out_accels[] = { "<Control>minus", "<Control>KP_Subtract", NULL };
	static const gchar *reset_accels[] = { "<Control>0", "<Control>KP_0", NULL };
	GtkSettings *settings = gtk_settings_get_default();
	gint dpi = -1;

	/* the desktop's resolution (-1: GTK's default, 96 dpi) */
	if (settings != NULL)
		g_object_get(settings, "gtk-xft-dpi", &dpi, NULL);
	self->base_dpi = dpi > 0 ? dpi : 96 * 1024;
	self->zoom = 100;
	self->zoom_css = gtk_css_provider_new();
	gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(self->zoom_css),
	                                           GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 2);
	g_action_map_add_action_entries(G_ACTION_MAP(self->adw_app), actions, G_N_ELEMENTS(actions), self);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.zoom-in", in_accels);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.zoom-out", out_accels);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.zoom-reset", reset_accels);
	g_signal_connect_object(lattice_app_get_config(self->app), "changed::ui.zoom", G_CALLBACK(on_zoom_changed),
	                        self, 0);
	apply_zoom(self);
}
