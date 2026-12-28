/* lattice-gtk-sidebar-width.c - the room list's width, dragged by its edge
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * AdwOverlaySplitView has no divider to drag, so a narrow strip over the
 * conversation's first pixels, beside the room list's edge, is one.  It
 * sits on the conversation's side so that it never covers the room list's
 * scrollbar.  A drag resizes the list as the pointer moves and is saved
 * when it ends; a double click goes back to the default.
 *
 * The width is ui.sidebar_width, in pixels at 100 % text size (the split
 * view's "sp"), so the list grows with the text and with ui.zoom.  0 is the
 * default: a quarter of the window, 300 to 400.
 *
 * The split view takes a fraction of the window, a minimum and a maximum.
 * A chosen width is the maximum of a fraction of 1: the list then has that
 * width while the conversation keeps its own minimum beside it, and gives
 * way in a smaller window.  Were it the minimum instead, the window could
 * not be made narrower.  While the list slides over the conversation (a
 * narrow window) it has the default width and no handle.
 */

#include "lattice-gtk-private.h"

/* the default: a quarter of the window, within these (sp) */
#define DEFAULT_FRACTION (0.25)
#define DEFAULT_MIN      (300)
#define DEFAULT_MAX      (400)

/* how wide the strip that can be grabbed is (px) */
#define HANDLE_WIDTH     (8)

/* The width in the configuration: 0 for the default. */
static gint
configured_width(
	LatticeGtkBackend *self
){
	return (gint)lattice_config_get_int(lattice_app_get_config(self->app), "ui.sidebar_width");
}

/*
 * lattice_gtk_split_set_min_sidebar_width:
 * @split: a split view
 * @width: the narrowest its sidebar goes, in sp
 *
 * The width grows with the text, but never past DEFAULT_MIN px: a split
 * view asks for it even while its sidebar is hidden, and at 130 % text the
 * whole window was wider than a phone.
 */
void
lattice_gtk_split_set_min_sidebar_width(
	AdwOverlaySplitView *split,
	gdouble              width
){
	gdouble most = adw_length_unit_from_px(ADW_LENGTH_UNIT_SP, DEFAULT_MIN, gtk_widget_get_settings(GTK_WIDGET(split)));

	adw_overlay_split_view_set_min_sidebar_width(split, MIN(width, most));
}

/* The text is larger or smaller now: @user_data's sidebar follows. */
static void
on_text_size(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	/* its width is in sp: no less than now, no more than DEFAULT_MIN px */
	lattice_gtk_split_set_min_sidebar_width(ADW_OVERLAY_SPLIT_VIEW(user_data), DEFAULT_MIN);
}

/*
 * lattice_gtk_split_follow_text:
 * @split: a split view
 *
 * Gives its sidebar the default minimum width, now and whenever the size
 * of the text changes (the zoom, the desktop's setting).
 */
void
lattice_gtk_split_follow_text(
	AdwOverlaySplitView *split
){
	lattice_gtk_split_set_min_sidebar_width(split, DEFAULT_MIN);
	g_signal_connect_object(gtk_widget_get_settings(GTK_WIDGET(split)), "notify::gtk-xft-dpi",
	                        G_CALLBACK(on_text_size), split, 0);
}

/* Gives the room list @width (sp); 0, or a list sliding over the
 * conversation, has the default. */
static void
apply_width(
	LatticeGtkBackend *self,
	gint               width
){
	gboolean chosen = width > 0 && !adw_overlay_split_view_get_collapsed(self->split);

	adw_overlay_split_view_set_sidebar_width_fraction(self->split, chosen ? 1.0 : DEFAULT_FRACTION);
	lattice_gtk_split_set_min_sidebar_width(self->split, chosen ? MIN(width, DEFAULT_MIN) : DEFAULT_MIN);
	adw_overlay_split_view_set_max_sidebar_width(self->split, chosen ? width : DEFAULT_MAX);
}

static void
on_width_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;

	(void)config;
	(void)key;
	apply_width(self, configured_width(self));
}

/* The list went beside the conversation, over it, or away. */
static void
on_split_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;

	(void)object;
	(void)pspec;
	gtk_widget_set_visible(self->sidebar_handle, adw_overlay_split_view_get_show_sidebar(self->split) &&
	                                             !adw_overlay_split_view_get_collapsed(self->split));
	apply_width(self, configured_width(self));
}

/* Saves a new width; ui.sidebar_width's ::changed applies it. */
static void
set_width(
	LatticeGtkBackend *self,
	gint               width
){
	g_autoptr(GError) error = NULL;
	LatticeConfig *config = lattice_app_get_config(self->app);
	const LatticeConfigOption *option = lattice_config_schema_lookup("ui.sidebar_width");

	/* within what the option takes: a wide window, or text smaller than
	 * 100 %, can drag past its maximum, which is clamped, not refused
	 * (0 stays "the default") */
	if (option != NULL && width != 0)
		width = (gint)CLAMP((gint64)width, MAX(option->min, 1), option->max);
	if (width == configured_width(self))
		return;
	if (!lattice_config_set_int(config, "ui.sidebar_width", width, &error))
	{
		/* back to the width that is kept */
		apply_width(self, configured_width(self));
		lattice_gtk_toast(self, error->message);
		return;
	}
	/* a configuration with no file yet (the demo, a first start) keeps
	 * it in memory, as the zoom does */
	if (lattice_config_get_path(config) != NULL)
		lattice_gtk_save_config(self, NULL);
}

/*
 * dragged_width:
 *
 * The width (sp) that puts the list's edge under the pointer, between the
 * list's own minimum and what leaves the conversation its own.  Measured
 * in the split view: the handle moves along with the edge, so the
 * gesture's offset alone says nothing about where the pointer is.
 */
static gint
dragged_width(
	LatticeGtkBackend *self,
	GtkGestureDrag    *gesture,
	gdouble            offset_x
){
	GtkWidget *split = GTK_WIDGET(self->split);
	graphene_point_t at;
	gdouble start_x = 0;
	gint list_min = 0;
	gint chat_min = 0;
	gint width;

	if (!gtk_gesture_drag_get_start_point(gesture, &start_x, NULL) ||
	    !gtk_widget_compute_point(self->sidebar_handle, split, &GRAPHENE_POINT_INIT((gfloat)(start_x + offset_x), 0), &at))
		return configured_width(self);
	/* from the split view's start edge to the pointer, less where on the
	 * handle it was grabbed */
	if (gtk_widget_get_direction(split) == GTK_TEXT_DIR_RTL)
		width = (gint)(gtk_widget_get_width(split) - at.x - (gtk_widget_get_width(self->sidebar_handle) - start_x));
	else
		width = (gint)(at.x - start_x);
	gtk_widget_measure(adw_overlay_split_view_get_sidebar(self->split), GTK_ORIENTATION_HORIZONTAL, -1, &list_min,
	                   NULL, NULL, NULL);
	gtk_widget_measure(adw_overlay_split_view_get_content(self->split), GTK_ORIENTATION_HORIZONTAL, -1, &chat_min,
	                   NULL, NULL, NULL);
	width = MAX(MIN(width, gtk_widget_get_width(split) - chat_min), list_min);
	return (gint)(adw_length_unit_from_px(ADW_LENGTH_UNIT_SP, width, gtk_widget_get_settings(split)) + 0.5);
}

static void
on_drag_begin(
	GtkGestureDrag *gesture,
	gdouble         start_x,
	gdouble         start_y,
	gpointer        user_data
){
	LatticeGtkBackend *self = user_data;

	(void)gesture;
	(void)start_x;
	(void)start_y;
	self->sidebar_dragged = FALSE;
}

static void
on_drag_update(
	GtkGestureDrag *gesture,
	gdouble         offset_x,
	gdouble         offset_y,
	gpointer        user_data
){
	LatticeGtkBackend *self = user_data;

	(void)offset_y;
	/* a click, or the first of two, is not a drag */
	if (!self->sidebar_dragged && !gtk_drag_check_threshold(self->sidebar_handle, 0, 0, (gint)offset_x, 0))
		return;
	self->sidebar_dragged = TRUE;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	self->sidebar_drag_width = dragged_width(self, gesture, offset_x);
	apply_width(self, self->sidebar_drag_width);
}

static void
on_drag_end(
	GtkGestureDrag *gesture,
	gdouble         offset_x,
	gdouble         offset_y,
	gpointer        user_data
){
	LatticeGtkBackend *self = user_data;

	(void)gesture;
	(void)offset_x;
	(void)offset_y;
	if (self->sidebar_dragged)
		set_width(self, self->sidebar_drag_width);
}

/* A double click, once the button is up: reset while it is down, the edge
 * would leave the pointer behind, which looks like a drag back. */
static void
on_handle_released(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;

	(void)gesture;
	(void)x;
	(void)y;
	if (n_press == 2 && !self->sidebar_dragged)
		set_width(self, 0);
}

/**
 * lattice_gtk_sidebar_width_wrap:
 * @self: the backend
 * @content: what stands beside the room list
 *
 * Returns: (transfer floating): @content with the room list's resize
 *   handle over its start edge
 */
GtkWidget *
lattice_gtk_sidebar_width_wrap(
	LatticeGtkBackend *self,
	GtkWidget         *content
){
	GtkWidget *overlay = gtk_overlay_new();
	GtkWidget *grip = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkGesture *drag = gtk_gesture_drag_new();
	GtkGesture *click = gtk_gesture_click_new();

	/* the strip that is grabbed, and the line in it that lights up */
	self->sidebar_handle = adw_bin_new();
	gtk_widget_add_css_class(self->sidebar_handle, "lattice-sidebar-handle");
	gtk_widget_set_size_request(self->sidebar_handle, HANDLE_WIDTH, -1);
	gtk_widget_set_halign(self->sidebar_handle, GTK_ALIGN_START);
	gtk_widget_set_cursor_from_name(self->sidebar_handle, "col-resize");
	gtk_widget_set_halign(grip, GTK_ALIGN_START);
	adw_bin_set_child(ADW_BIN(self->sidebar_handle), grip);

	g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), self);
	g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), self);
	g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), self);
	g_signal_connect(click, "released", G_CALLBACK(on_handle_released), self);
	gtk_widget_add_controller(self->sidebar_handle, GTK_EVENT_CONTROLLER(drag));
	gtk_widget_add_controller(self->sidebar_handle, GTK_EVENT_CONTROLLER(click));
	/* one sequence for both: claiming the drag does not end the click */
	gtk_gesture_group(drag, click);

	gtk_overlay_set_child(GTK_OVERLAY(overlay), content);
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), self->sidebar_handle);
	return overlay;
}

/**
 * lattice_gtk_sidebar_width_init:
 * @self: the backend, its split view made
 *
 * Gives the room list its width (ui.sidebar_width) and follows the option
 * and the split view.
 */
void
lattice_gtk_sidebar_width_init(
	LatticeGtkBackend *self
){
	lattice_gtk_split_follow_text(self->split);
	g_signal_connect(self->split, "notify::collapsed", G_CALLBACK(on_split_changed), self);
	g_signal_connect(self->split, "notify::show-sidebar", G_CALLBACK(on_split_changed), self);
	g_signal_connect_object(lattice_app_get_config(self->app), "changed::ui.sidebar_width",
	                        G_CALLBACK(on_width_changed), self, 0);
	on_split_changed(NULL, NULL, self);
}
