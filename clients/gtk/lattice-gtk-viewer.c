/* lattice-gtk-viewer.c - the image viewer: zoom and pan
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Clicking an image opens it in a dialog, first fitted to the window
 * (never enlarged).  From there:
 *
 *   - zoom: Ctrl + the scroll wheel (around the pointer), a pinch on a
 *     touchpad or a touchscreen, + and - (keys or the header's buttons), up to
 *     LATTICE_GTK_VIEWER_MAX_ZOOM times the image's own size;
 *   - 0 or the zoom label fits it again, 1 or "1:1" shows it at its own
 *     size, a double click switches between the fit and 100 % (200 % for
 *     an image smaller than the window);
 *   - pan: drag it, or scroll (without Ctrl) as in any scrolled view.
 *
 * A sender's or member's avatar opens here too
 * (lattice_gtk_media_view_avatar(), lattice_gtk_avatar_make_viewable()).
 *
 * The image is the original, not a server thumbnail, decoded at most
 * LATTICE_GTK_VIEWER_MAX_PX on a side (lattice_gtk_media_load_original()); an
 * animated GIF, WebP or APNG plays here whatever ui.gif_autoplay says.
 *
 * Layout: a GtkScrolledWindow around a GtkPicture.  Fitted, the picture
 * scales itself down into the view (GTK_CONTENT_FIT_SCALE_DOWN, no
 * scrollbars).  Zoomed, its minimum size is the image at the zoom and it
 * fills that size; the viewport scrolls over it.  A zoom around a point
 * keeps that point of the image under it: the new scroll position is set
 * once the picture has its new size (a tick callback).
 */

#include "lattice-gtk-private.h"

#include <math.h>

#define ZOOM_STEP (1.25)
/* touchpads and high-resolution wheels scroll in pixels: this many make
 * one wheel step */
#define SCROLL_PX_PER_STEP (50.0)

typedef struct
{
	LatticeGtkBackend *backend;
	GtkWidget         *scroller;
	GtkWidget         *picture;
	GtkWidget         *label;      /* the zoom, "Fit" or "150 %" */
	gboolean           fit;
	gdouble            scale;      /* when not fitted: image pixels -> view pixels */
	gdouble            pointer_x;  /* the last pointer position in the scroller */
	gdouble            pointer_y;
	gdouble            drag_h;     /* the scroll position a drag started at */
	gdouble            drag_v;
	gdouble            pinch_scale;
	gboolean           pending;    /* a scroll position waits for the new size */
	gdouble            pending_h;
	gdouble            pending_v;
	gchar             *mxc;        /* the image: Copy image before the original is in, Save as */
	gchar             *filename;   /* Save as's suggestion (a stranger's: only its basename is used), or NULL */
	GtkWidget         *menu;       /* the right-click popover, or NULL */
	AdwDialog         *dialog;     /* weak: cleared when the dialog goes */
} Viewer;

/*
 * The scroller owns the Viewer, not the dialog: libadwaita finalizes a
 * closed dialog before its sheet (and so the scroller, its gestures and
 * its destroy handler) is disposed at the end of the closing animation.
 * Freed with the dialog, the Viewer was read after free by
 * on_scroller_destroy().  The dialog only points at it, and that pointer
 * is dropped here if the dialog is still alive.
 */
static void
viewer_free(
	Viewer *v
){
	if (v->dialog != NULL)
	{
		g_object_remove_weak_pointer(G_OBJECT(v->dialog), (gpointer *)&v->dialog);
		g_object_set_data(G_OBJECT(v->dialog), "lattice-viewer", NULL);
	}
	g_free(v->mxc);
	g_free(v->filename);
	g_free(v);
}

/* The image's own size, or FALSE before it arrived. */
static gboolean
image_size(
	Viewer *v,
	gint   *width,
	gint   *height
){
	GdkPaintable *paintable = gtk_picture_get_paintable(GTK_PICTURE(v->picture));

	*width = paintable != NULL ? gdk_paintable_get_intrinsic_width(paintable) : 0;
	*height = paintable != NULL ? gdk_paintable_get_intrinsic_height(paintable) : 0;
	return *width > 0 && *height > 0;
}

/* The scale that fits the image into the view, never above 1. */
static gdouble
fit_scale(
	Viewer *v
){
	gint iw;
	gint ih;
	gint vw = gtk_widget_get_width(v->scroller);
	gint vh = gtk_widget_get_height(v->scroller);

	if (!image_size(v, &iw, &ih) || vw <= 0 || vh <= 0)
		return 1.0;
	return MIN(1.0, MIN((gdouble)vw / iw, (gdouble)vh / ih));
}

/* The scale the image is drawn at now. */
static gdouble
current_scale(
	Viewer *v
){
	return v->fit ? fit_scale(v) : v->scale;
}

/* Sets the picture and the scroller for the fit or the zoom. */
static void
apply(
	Viewer *v
){
	gint iw;
	gint ih;

	if (v->fit || !image_size(v, &iw, &ih))
	{
		gtk_picture_set_content_fit(GTK_PICTURE(v->picture), GTK_CONTENT_FIT_SCALE_DOWN);
		gtk_widget_set_size_request(v->picture, -1, -1);
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(v->scroller), GTK_POLICY_NEVER, GTK_POLICY_NEVER);
		gtk_button_set_label(GTK_BUTTON(v->label), "Fit");
		gtk_widget_remove_css_class(v->scroller, "lattice-viewer-zoomed");
		return;
	}
	{
		g_autofree gchar *text = g_strdup_printf("%d %%", (gint)(v->scale * 100.0 + 0.5));

		gtk_picture_set_content_fit(GTK_PICTURE(v->picture), GTK_CONTENT_FIT_FILL);
		gtk_widget_set_size_request(v->picture, MAX(1, (gint)(iw * v->scale + 0.5)),
		                            MAX(1, (gint)(ih * v->scale + 0.5)));
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(v->scroller), GTK_POLICY_AUTOMATIC,
		                               GTK_POLICY_AUTOMATIC);
		gtk_button_set_label(GTK_BUTTON(v->label), text);
		gtk_widget_add_css_class(v->scroller, "lattice-viewer-zoomed");
	}
}

/* Once the picture has its new size: the scroll position waiting for it. */
static gboolean
on_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	Viewer *v = user_data;
	GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW(widget);

	(void)clock;
	if (v->pending)
	{
		gtk_adjustment_set_value(gtk_scrolled_window_get_hadjustment(scroller), v->pending_h);
		gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(scroller), v->pending_v);
		v->pending = FALSE;
	}
	return G_SOURCE_REMOVE;
}

/*
 * zoom_to:
 *
 * Draws the image at @scale (clamped: from the fit, or 1 % for a small
 * fit, up to LATTICE_GTK_VIEWER_MAX_ZOOM), keeping the image point under
 * (@x, @y) of the view where it is; a scale at or below the fit fits.
 */
static void
zoom_to(
	Viewer *v,
	gdouble scale,
	gdouble x,
	gdouble y
){
	GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(v->scroller));
	GtkAdjustment *vv = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(v->scroller));
	gdouble fit = fit_scale(v);
	gdouble before = current_scale(v);
	gdouble ratio;
	gint iw;
	gint ih;
	gint vw = gtk_widget_get_width(v->scroller);
	gint vh = gtk_widget_get_height(v->scroller);
	gdouble content_x;
	gdouble content_y;

	if (!image_size(v, &iw, &ih))
		return;
	scale = CLAMP(scale, MIN(fit, 0.01), LATTICE_GTK_VIEWER_MAX_ZOOM);
	if (scale <= fit * 1.001)
	{
		v->fit = TRUE;
		v->pending = FALSE;
		apply(v);
		return;
	}
	/* the image point under (x, y): where it is in the scrolled content
	 * (a picture narrower than the view is centred in it) */
	content_x = v->fit ? x - MAX(0.0, (vw - iw * before) / 2.0) : gtk_adjustment_get_value(h) + x -
	                                                                 MAX(0.0, (vw - iw * before) / 2.0);
	content_y = v->fit ? y - MAX(0.0, (vh - ih * before) / 2.0) : gtk_adjustment_get_value(vv) + y -
	                                                                 MAX(0.0, (vh - ih * before) / 2.0);
	ratio = scale / before;
	v->fit = FALSE;
	v->scale = scale;
	apply(v);
	v->pending = TRUE;
	v->pending_h = MAX(0.0, content_x * ratio - x);
	v->pending_v = MAX(0.0, content_y * ratio - y);
	gtk_widget_add_tick_callback(v->scroller, on_tick, v, NULL);
}

/* Zooms by @factor around the view's centre. */
static void
zoom_by(
	Viewer *v,
	gdouble factor
){
	zoom_to(v, current_scale(v) * factor, gtk_widget_get_width(v->scroller) / 2.0,
	        gtk_widget_get_height(v->scroller) / 2.0);
}

/* Fits the image again. */
static void
fit(
	Viewer *v
){
	v->fit = TRUE;
	v->pending = FALSE;
	apply(v);
}

/* ── input ───────────────────────────────────────────────────────────── */

static void
on_motion(
	GtkEventControllerMotion *controller,
	gdouble                   x,
	gdouble                   y,
	gpointer                  user_data
){
	Viewer *v = user_data;

	(void)controller;
	v->pointer_x = x;
	v->pointer_y = y;
}

/*
 * on_scroll:
 *
 * Ctrl + the wheel zooms around the pointer, one ZOOM_STEP per wheel
 * step; without Ctrl it scrolls.  Deltas in pixels (touchpads,
 * high-resolution wheels) count SCROLL_PX_PER_STEP to a step, and one
 * event never zooms more than a step: a delta read as steps once took
 * the image from the fit to the 800 % limit in one flick.
 */
static gboolean
on_scroll(
	GtkEventControllerScroll *controller,
	gdouble                   dx,
	gdouble                   dy,
	gpointer                  user_data
){
	Viewer *v = user_data;
	GdkModifierType state;

	(void)dx;
	state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(controller));
	if ((state & GDK_CONTROL_MASK) == 0 || dy == 0.0)
		return FALSE;
	zoom_to(v, current_scale(v) * lattice_gtk_viewer_scroll_factor(gtk_event_controller_scroll_get_unit(controller), dy),
	        v->pointer_x, v->pointer_y);
	return TRUE;
}

/**
 * lattice_gtk_viewer_scroll_factor:
 * @unit: the scroll's unit (wheel steps, or surface pixels)
 * @dy: the vertical delta (negative: away from the user, zoom in)
 *
 * Returns: the zoom factor for one Ctrl+scroll event: ZOOM_STEP per
 *   wheel step, SCROLL_PX_PER_STEP pixels to a step, at most one step
 */
gdouble
lattice_gtk_viewer_scroll_factor(
	GdkScrollUnit unit,
	gdouble       dy
){
	gdouble steps = unit == GDK_SCROLL_UNIT_SURFACE ? dy / SCROLL_PX_PER_STEP : dy;

	return pow(ZOOM_STEP, -CLAMP(steps, -1.0, 1.0));
}

static void
on_pinch_begin(
	GtkGesture       *gesture,
	GdkEventSequence *sequence,
	gpointer          user_data
){
	Viewer *v = user_data;

	(void)sequence;
	/* two fingers are for the image: not for the scroller, nor for the
	 * sheet the dialog is on a phone, which one finger drags away */
	gtk_gesture_set_state(gesture, GTK_EVENT_SEQUENCE_CLAIMED);
	v->pinch_scale = current_scale(v);
}

/* A touchpad or touchscreen pinch: the scale relative to its start. */
static void
on_pinch(
	GtkGestureZoom *gesture,
	gdouble         scale,
	gpointer        user_data
){
	Viewer *v = user_data;
	gdouble x = gtk_widget_get_width(v->scroller) / 2.0;
	gdouble y = gtk_widget_get_height(v->scroller) / 2.0;

	gtk_gesture_get_bounding_box_center(GTK_GESTURE(gesture), &x, &y);
	zoom_to(v, v->pinch_scale * scale, x, y);
}

static void
on_drag_begin(
	GtkGestureDrag *gesture,
	gdouble         x,
	gdouble         y,
	gpointer        user_data
){
	Viewer *v = user_data;

	(void)x;
	(void)y;
	if (v->fit)
	{
		gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
		return;
	}
	v->drag_h = gtk_adjustment_get_value(gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(v->scroller)));
	v->drag_v = gtk_adjustment_get_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(v->scroller)));
	gtk_widget_set_cursor_from_name(v->scroller, "grabbing");
}

/* Dragging moves the image with the pointer. */
static void
on_drag_update(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	Viewer *v = user_data;

	(void)gesture;
	gtk_adjustment_set_value(gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(v->scroller)), v->drag_h - dx);
	gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(v->scroller)), v->drag_v - dy);
}

static void
on_drag_end(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	Viewer *v = user_data;

	(void)gesture;
	(void)dx;
	(void)dy;
	gtk_widget_set_cursor_from_name(v->scroller, v->fit ? NULL : "grab");
}

/* A double click: the fit <-> 100 % (200 % for a small image). */
static void
on_click(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	Viewer *v = user_data;

	(void)gesture;
	if (n_press != 2)
		return;
	if (v->fit)
		zoom_to(v, fit_scale(v) >= 1.0 ? 2.0 : 1.0, x, y);
	else
		fit(v);
}

/* ── the right-click menu: Copy image, Save as ─────────────────────────── */

/* the original once it is shown, else fetched for the clipboard */
static void
copy_shown(
	Viewer *v
){
	GdkPaintable *paintable = gtk_picture_get_paintable(GTK_PICTURE(v->picture));

	if (GDK_IS_TEXTURE(paintable))
		lattice_gtk_media_copy_texture(v->backend, GDK_TEXTURE(paintable));
	else if (LATTICE_IS_GTK_ANIMATION(paintable))
		lattice_gtk_media_copy_texture(v->backend,
		                               lattice_gtk_animation_get_current_texture(LATTICE_GTK_ANIMATION(paintable)));
	else
		lattice_gtk_media_copy_image(v->backend, v->mxc);
}

static void
on_menu_copy(
	GtkButton *button,
	gpointer   user_data
){
	Viewer *v = user_data;

	(void)button;
	gtk_popover_popdown(GTK_POPOVER(v->menu));
	copy_shown(v);
}

static void
on_menu_save(
	GtkButton *button,
	gpointer   user_data
){
	Viewer *v = user_data;

	(void)button;
	gtk_popover_popdown(GTK_POPOVER(v->menu));
	lattice_gtk_media_save_mxc(v->backend, v->mxc, v->filename);
}

static GtkWidget *
menu_button(
	const gchar *label,
	const gchar *icon,
	GCallback    callback,
	Viewer      *v
){
	GtkWidget *button = gtk_button_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

	gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name(icon));
	gtk_box_append(GTK_BOX(box), gtk_label_new(label));
	gtk_button_set_child(GTK_BUTTON(button), box);
	gtk_widget_add_css_class(button, "flat");
	g_signal_connect(button, "clicked", callback, v);
	return button;
}

/* The menu, at (@x, @y). */
static void
menu_show(
	Viewer  *v,
	gdouble  x,
	gdouble  y
){
	GdkRectangle at = { (gint)x, (gint)y, 1, 1 };

	if (v->menu == NULL)
	{
		GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

		gtk_box_append(GTK_BOX(box), menu_button("Copy image", "edit-copy-symbolic", G_CALLBACK(on_menu_copy), v));
		gtk_box_append(GTK_BOX(box), menu_button("Save as\xe2\x80\xa6", "folder-download-symbolic",
		                                         G_CALLBACK(on_menu_save), v));
		v->menu = gtk_popover_new();
		gtk_popover_set_has_arrow(GTK_POPOVER(v->menu), FALSE);
		gtk_popover_set_child(GTK_POPOVER(v->menu), box);
		gtk_widget_set_parent(v->menu, v->scroller);
		gtk_widget_set_halign(v->menu, GTK_ALIGN_START);
	}
	gtk_popover_set_pointing_to(GTK_POPOVER(v->menu), &at);
	gtk_popover_popup(GTK_POPOVER(v->menu));
}

static void
on_secondary_click(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)gesture;
	(void)n_press;
	menu_show(user_data, x, y);
}

/* Held with a finger: the same (claimed, so it does not pan as well). */
static void
on_long_press(
	GtkGestureLongPress *gesture,
	gdouble              x,
	gdouble              y,
	gpointer             user_data
){
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	menu_show(user_data, x, y);
}

/**
 * lattice_gtk_viewer_open_menu:
 * @dialog: a dialog from lattice_gtk_media_view()
 *
 * Pops up the right-click menu (Copy image, Save as) at the view's
 * corner, as a right click would; for make gui-smoke.
 */
void
lattice_gtk_viewer_open_menu(
	AdwDialog *dialog
){
	Viewer *v = g_object_get_data(G_OBJECT(dialog), "lattice-viewer");

	if (v != NULL)
		menu_show(v, 10.0, 10.0);
}

/* the popover is parented to the scroller: unparented before it goes */
static void
on_scroller_destroy(
	GtkWidget *widget,
	gpointer   user_data
){
	Viewer *v = user_data;

	(void)widget;
	if (v->menu != NULL)
	{
		gtk_widget_unparent(v->menu);
		v->menu = NULL;
	}
}

/* + - 0 1, and Ctrl+C (copy the image), as in image viewers. */
static gboolean
on_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	Viewer *v = user_data;

	(void)controller;
	(void)keycode;
	if ((state & (GDK_ALT_MASK | GDK_SUPER_MASK)) != 0)
		return FALSE;
	if ((state & GDK_CONTROL_MASK) != 0 && (keyval == GDK_KEY_c || keyval == GDK_KEY_C))
	{
		copy_shown(v);
		return TRUE;
	}
	switch (keyval)
	{
	case GDK_KEY_plus:
	case GDK_KEY_equal:
	case GDK_KEY_KP_Add:
		zoom_by(v, ZOOM_STEP);
		return TRUE;
	case GDK_KEY_minus:
	case GDK_KEY_KP_Subtract:
		zoom_by(v, 1.0 / ZOOM_STEP);
		return TRUE;
	case GDK_KEY_0:
	case GDK_KEY_KP_0:
		fit(v);
		return TRUE;
	case GDK_KEY_1:
	case GDK_KEY_KP_1:
		zoom_by(v, 1.0 / current_scale(v));
		return TRUE;
	default:
		return FALSE;
	}
}

static void
on_zoom_in(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	zoom_by(user_data, ZOOM_STEP);
}

static void
on_zoom_out(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	zoom_by(user_data, 1.0 / ZOOM_STEP);
}

static void
on_fit(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	fit(user_data);
}

static void
on_actual(
	GtkButton *button,
	gpointer   user_data
){
	Viewer *v = user_data;

	(void)button;
	zoom_by(v, 1.0 / current_scale(v));
}

/* The original arrived: start fitted. */
static void
on_loaded(
	GtkWidget *picture,
	gpointer   data
){
	(void)picture;
	fit(data);
}

/* There is nothing to draw: why, under the empty view.  A file that arrived
 * and cannot be drawn here can still be kept. */
static void
on_unshowable(
	GtkWidget   *picture,
	gboolean     arrived,
	const gchar *why,
	gpointer     data
){
	GtkWidget *view = gtk_widget_get_ancestor(picture, ADW_TYPE_TOOLBAR_VIEW);
	g_autofree gchar *text = g_strdup_printf(arrived ? "Cannot show it: %s. Save as\xe2\x80\xa6 keeps the file."
	                                                 : "Cannot fetch it: %s. Close it and open it again to retry.", why);
	GtkWidget *label;

	(void)data;
	if (view == NULL)
		return;
	label = gtk_label_new(text);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
	gtk_widget_set_margin_top(label, 12);
	gtk_widget_set_margin_bottom(label, 12);
	gtk_widget_set_margin_start(label, 12);
	gtk_widget_set_margin_end(label, 12);
	adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(view), label);
}

/* A flat header button with an icon and a tooltip. */
/* the header's Save as */
static void
on_save(
	GtkButton *button,
	gpointer   user_data
){
	Viewer *v = user_data;

	(void)button;
	lattice_gtk_media_save_mxc(v->backend, v->mxc, v->filename);
}

static GtkWidget *
tool(
	const gchar *icon,
	const gchar *tip,
	GCallback    callback,
	Viewer      *v
){
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_set_tooltip_text(button, tip);
	g_signal_connect(button, "clicked", callback, v);
	return button;
}

/*
 * viewer_open:
 *
 * The image viewer (see the top of this file) for @mxc, titled @title,
 * with Save as… in the header (@filename the suggested name).  @animate
 * tries its frames first.
 */
static AdwDialog *
viewer_open(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *title,
	const gchar       *filename,
	gboolean           animate
){
	AdwDialog *dialog;
	GtkWidget *view;
	GtkWidget *header;
	GtkWidget *save;
	GtkWidget *zoom;
	GtkEventController *controller;
	GtkGesture *gesture;
	GtkWidget *bin;
	Viewer *v;

	v = g_new0(Viewer, 1);
	v->backend = self;
	v->fit = TRUE;
	v->scale = 1.0;
	v->mxc = g_strdup(mxc);
	v->filename = g_strdup(filename);
	dialog = adw_dialog_new();
	adw_dialog_set_title(dialog, title);
	/* most of the window (a dialog never grows past it): the image has
	 * room; a small window still gets the old 960 x 720 at least */
	{
		gint win_w = gtk_widget_get_width(GTK_WIDGET(self->window));
		gint win_h = gtk_widget_get_height(GTK_WIDGET(self->window));

		adw_dialog_set_content_width(dialog, win_w > 0 ? MAX(960, win_w * 92 / 100) : 1280);
		adw_dialog_set_content_height(dialog, win_h > 0 ? MAX(720, win_h * 92 / 100) : 900);
	}
	v->dialog = dialog;
	g_object_add_weak_pointer(G_OBJECT(dialog), (gpointer *)&v->dialog);
	g_object_set_data(G_OBJECT(dialog), "lattice-viewer", v);
	view = adw_toolbar_view_new();
	header = adw_header_bar_new();

	save = tool("folder-download-symbolic", "Save as\xe2\x80\xa6", G_CALLBACK(on_save), v);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), save);

	/* the zoom: out, the level (fits again), in, the image's own size */
	zoom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(zoom, "linked");
	gtk_box_append(GTK_BOX(zoom), tool("zoom-out-symbolic", "Zoom out (-)", G_CALLBACK(on_zoom_out), v));
	v->label = gtk_button_new_with_label("Fit");
	gtk_widget_set_tooltip_text(v->label, "Fit to the window (0)");
	gtk_widget_set_size_request(v->label, 48, -1);
	g_signal_connect(v->label, "clicked", G_CALLBACK(on_fit), v);
	gtk_box_append(GTK_BOX(zoom), v->label);
	gtk_box_append(GTK_BOX(zoom), tool("zoom-in-symbolic", "Zoom in (+, Ctrl+scroll, pinch)", G_CALLBACK(on_zoom_in), v));
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), tool("zoom-original-symbolic", "Actual size (1)",
	                                                     G_CALLBACK(on_actual), v));
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), zoom);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);

	v->picture = gtk_picture_new();
	gtk_picture_set_can_shrink(GTK_PICTURE(v->picture), TRUE);
	gtk_widget_set_halign(v->picture, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(v->picture, GTK_ALIGN_CENTER);
	v->scroller = gtk_scrolled_window_new();
	gtk_widget_add_css_class(v->scroller, "lattice-viewer");
	/* the Viewer lives as long as the scroller (see viewer_free()) */
	g_object_set_data_full(G_OBJECT(v->scroller), "lattice-viewer", v, (GDestroyNotify)viewer_free);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(v->scroller), v->picture);
	gtk_widget_set_hexpand(v->scroller, TRUE);
	gtk_widget_set_vexpand(v->scroller, TRUE);

	/* input on the scroller: Ctrl+wheel and the pointer it zooms
	 * around, drag to pan, double click */
	controller = gtk_event_controller_motion_new();
	g_signal_connect(controller, "motion", G_CALLBACK(on_motion), v);
	gtk_widget_add_controller(v->scroller, controller);
	controller = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
	gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_CAPTURE);
	g_signal_connect(controller, "scroll", G_CALLBACK(on_scroll), v);
	gtk_widget_add_controller(v->scroller, controller);
	gesture = gtk_gesture_zoom_new();
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(gesture), GTK_PHASE_CAPTURE);
	g_signal_connect(gesture, "begin", G_CALLBACK(on_pinch_begin), v);
	g_signal_connect(gesture, "scale-changed", G_CALLBACK(on_pinch), v);
	/* around the scroller, not on it: the scroller's own drag took the second
	 * finger there, after the pinch had claimed it, and ended the pinch */
	bin = adw_bin_new();
	adw_bin_set_child(ADW_BIN(bin), v->scroller);
	gtk_widget_add_controller(bin, GTK_EVENT_CONTROLLER(gesture));
	gesture = gtk_gesture_drag_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), GDK_BUTTON_PRIMARY);
	g_signal_connect(gesture, "drag-begin", G_CALLBACK(on_drag_begin), v);
	g_signal_connect(gesture, "drag-update", G_CALLBACK(on_drag_update), v);
	g_signal_connect(gesture, "drag-end", G_CALLBACK(on_drag_end), v);
	gtk_widget_add_controller(v->scroller, GTK_EVENT_CONTROLLER(gesture));
	gesture = gtk_gesture_click_new();
	g_signal_connect(gesture, "pressed", G_CALLBACK(on_click), v);
	gtk_widget_add_controller(v->scroller, GTK_EVENT_CONTROLLER(gesture));
	/* right click: Copy image, Save as */
	gesture = gtk_gesture_click_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), GDK_BUTTON_SECONDARY);
	g_signal_connect(gesture, "pressed", G_CALLBACK(on_secondary_click), v);
	gtk_widget_add_controller(v->scroller, GTK_EVENT_CONTROLLER(gesture));
	gesture = gtk_gesture_long_press_new();
	gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(gesture), TRUE);
	g_signal_connect(gesture, "pressed", G_CALLBACK(on_long_press), v);
	gtk_widget_add_controller(v->scroller, GTK_EVENT_CONTROLLER(gesture));
	g_signal_connect(v->scroller, "destroy", G_CALLBACK(on_scroller_destroy), v);
	controller = gtk_event_controller_key_new();
	g_signal_connect(controller, "key-pressed", G_CALLBACK(on_key), v);
	gtk_widget_add_controller(GTK_WIDGET(dialog), controller);

	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), bin);
	adw_dialog_set_child(dialog, view);
	apply(v);
	/* any image may be animated (WebP and PNG too): the viewer tries frames */
	lattice_gtk_media_load_original(self, v->picture, mxc, animate, on_loaded, on_unshowable, v);
	adw_dialog_present(dialog, self->window);
	return dialog;
}

/**
 * lattice_gtk_media_view:
 * @self: the backend
 * @room_id: (nullable): the room it is shown in
 * @item: an image or sticker row
 *
 * The image viewer for a message's image (its file name as the title and
 * the download name).  An animation plays where @room_id lets it
 * (lattice_gtk_media_can_animate()).
 *
 * Returns: (transfer none): the dialog
 */
AdwDialog *
lattice_gtk_media_view(
	LatticeGtkBackend   *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
){
	const gchar *name = lattice_timeline_item_get_media_filename(item);

	return viewer_open(self, lattice_timeline_item_get_media_mxc(item), name != NULL ? name : "Image", name,
	                   lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_IMAGE &&
	                   lattice_gtk_media_can_animate(self, room_id));
}

/**
 * lattice_gtk_media_view_avatar:
 * @self: the backend
 * @mxc: the avatar (mxc:// only)
 * @name: (nullable): whose it is (the title; set as plain text)
 *
 * The image viewer for a profile picture: the original, through the
 * authenticated media path like any image; an animated avatar plays.
 *
 * Returns: (transfer none) (nullable): the dialog, or NULL for no
 *   mxc:// avatar
 */
AdwDialog *
lattice_gtk_media_view_avatar(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *name
){
	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://"))
		return NULL;
	return viewer_open(self, mxc, name != NULL && *name != '\0' ? name : "Profile picture", "avatar",
	                   lattice_gtk_media_can_animate(self, NULL));
}

/* a click on a viewable avatar: claimed, so the row under it does nothing */
static void
avatar_open(
	GtkGestureClick   *gesture,
	LatticeGtkBackend *self
){
	GtkWidget *avatar = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	const gchar *mxc = g_object_get_data(G_OBJECT(avatar), "lattice-avatar-mxc");

	if (mxc == NULL)
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	lattice_gtk_media_view_avatar(self, mxc, g_object_get_data(G_OBJECT(avatar), "lattice-avatar-name"));
}

static void
on_avatar_pressed(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)n_press;
	/* a finger may be about to scroll: on_avatar_released() */
	if (lattice_gtk_gesture_is_touch(GTK_GESTURE(gesture)))
		lattice_gtk_gesture_landed(GTK_GESTURE(gesture), x, y);
	else
		avatar_open(gesture, user_data);
}

static void
on_avatar_released(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)n_press;
	if (lattice_gtk_gesture_is_tap(GTK_GESTURE(gesture), x, y))
		avatar_open(gesture, user_data);
}

/**
 * lattice_gtk_avatar_make_viewable:
 * @self: the backend
 * @avatar: an AdwAvatar
 * @mxc: (nullable): its picture; NULL (or not mxc://) makes it a plain
 *   avatar again
 * @name: (nullable): whose it is, for the viewer's title
 *
 * A primary click on @avatar opens its picture in the viewer.  Safe to
 * call again on a recycled list row: the gesture is added once, the
 * picture and name are replaced.
 */
void
lattice_gtk_avatar_make_viewable(
	LatticeGtkBackend *self,
	GtkWidget         *avatar,
	const gchar       *mxc,
	const gchar       *name
){
	gboolean viewable = mxc != NULL && g_str_has_prefix(mxc, "mxc://");

	if (g_object_get_data(G_OBJECT(avatar), "lattice-avatar-click") == NULL)
	{
		GtkGesture *click = gtk_gesture_click_new();

		gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_PRIMARY);
		g_signal_connect(click, "pressed", G_CALLBACK(on_avatar_pressed), self);
		g_signal_connect(click, "released", G_CALLBACK(on_avatar_released), self);
		gtk_widget_add_controller(avatar, GTK_EVENT_CONTROLLER(click));
		g_object_set_data(G_OBJECT(avatar), "lattice-avatar-click", click);
	}
	g_object_set_data_full(G_OBJECT(avatar), "lattice-avatar-mxc", viewable ? g_strdup(mxc) : NULL, g_free);
	g_object_set_data_full(G_OBJECT(avatar), "lattice-avatar-name", viewable ? g_strdup(name) : NULL, g_free);
	gtk_widget_set_cursor_from_name(avatar, viewable ? "pointer" : NULL);
	gtk_widget_set_tooltip_text(avatar, viewable ? "View profile picture" : NULL);
}

/* ── for make gui-smoke ──────────────────────────────────────────────── */

/**
 * lattice_gtk_viewer_describe:
 * @dialog: a dialog from lattice_gtk_media_view()
 *
 * Returns: (transfer full): "loaded WxH, fit|N %, pannable yes|no"
 */
gchar *
lattice_gtk_viewer_describe(
	AdwDialog *dialog
){
	Viewer *v = g_object_get_data(G_OBJECT(dialog), "lattice-viewer");
	GtkAdjustment *h;
	GtkAdjustment *vv;
	gboolean pannable;
	gint iw;
	gint ih;

	if (v == NULL || !image_size(v, &iw, &ih))
		return g_strdup("not loaded");
	h = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(v->scroller));
	vv = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(v->scroller));
	pannable = gtk_adjustment_get_upper(h) > gtk_adjustment_get_page_size(h) + 1.0 ||
	           gtk_adjustment_get_upper(vv) > gtk_adjustment_get_page_size(vv) + 1.0;
	if (v->fit)
		return g_strdup_printf("loaded %dx%d, fit, pannable %s", iw, ih, pannable ? "yes" : "no");
	return g_strdup_printf("loaded %dx%d, %d %%, pannable %s", iw, ih, (gint)(v->scale * 100.0 + 0.5),
	                       pannable ? "yes" : "no");
}

/**
 * lattice_gtk_viewer_copy:
 * @dialog: a dialog from lattice_gtk_media_view()
 *
 * What Copy image (the right-click menu) and Ctrl+C do.
 */
void
lattice_gtk_viewer_copy(
	AdwDialog *dialog
){
	Viewer *v = g_object_get_data(G_OBJECT(dialog), "lattice-viewer");

	if (v != NULL)
		copy_shown(v);
}

/**
 * lattice_gtk_viewer_zoom:
 * @dialog: a dialog from lattice_gtk_media_view()
 * @factor: the zoom, relative to now (<= 0 fits)
 *
 * What + and - do (around the view's centre).
 */
void
lattice_gtk_viewer_zoom(
	AdwDialog *dialog,
	gdouble    factor
){
	Viewer *v = g_object_get_data(G_OBJECT(dialog), "lattice-viewer");

	if (v == NULL)
		return;
	if (factor <= 0.0)
		fit(v);
	else
		zoom_by(v, factor);
}
