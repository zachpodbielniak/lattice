/* lattice-gtk-wheel.c - the mouse wheel: further, and gliding
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GTK moves a scrolled window by the page size to the power 2/3 per
 * wheel notch, at once: a long transcript takes many notches and every
 * one is a jump.  A view given to lattice_gtk_wheel_attach() scrolls by
 * liblattice's lattice_follow_wheel_step() instead (ui.scroll_speed),
 * further when the wheel is turned quickly
 * (lattice_follow_wheel_acceleration()), and glides there on the frame
 * clock (lattice_follow_wheel_ease()) while animations are on
 * (ui.animations and the desktop's gtk-enable-animations).
 *
 * Only a wheel is taken over (GDK_SCROLL_UNIT_WHEEL, a notch or a
 * high-resolution wheel's fraction of one).  A touchpad reports pixels
 * (GDK_SCROLL_UNIT_SURFACE) and keeps GTK's own handling, kinetic
 * deceleration included; a touchpad event stops a glide under way, so
 * the fingers are never fought.
 *
 * The controller sits on the scrolled window's child in the bubble
 * phase: a widget inside the view that scrolls itself (a slider, a code
 * block, a nested list) gets the wheel first, and lattice runs before
 * the scrolled window's own handler.  The glide is kept as a distance
 * still to go, not a target: when the list moves its rows under the
 * reader (history loaded above, rows measured), the glide goes on from
 * where the view now is instead of dragging it back.
 */

#include "lattice-gtk-private.h"

#include <math.h>

typedef struct
{
	LatticeGtkBackend  *backend;
	GtkWidget          *scroller;     /* weak: owns this state */
	LatticeGtkWheelFunc touched;      /* the reader moved the view, or NULL */
	gpointer            touched_data;
	gdouble             remaining;    /* pixels still to glide (either sign) */
	gdouble             acceleration; /* the current quick-turn multiplier */
	gint64              last_turn;    /* monotonic us of the last notch (0: none) */
	gint64              last_frame;   /* monotonic us of the last glide frame (0: none) */
	guint               tick_id;
} Wheel;

static void
wheel_free(
	gpointer data
){
	Wheel *w = data;

	if (w->scroller != NULL)
	{
		if (w->tick_id != 0)
			gtk_widget_remove_tick_callback(w->scroller, w->tick_id);
		g_object_remove_weak_pointer(G_OBJECT(w->scroller), (gpointer *)&w->scroller);
	}
	g_free(w);
}

/* whether a notch glides (ui.animations and the desktop agree) */
static gboolean
wheel_animates(
	Wheel *w
){
	gboolean desktop = TRUE;

	g_object_get(gtk_widget_get_settings(w->scroller), "gtk-enable-animations", &desktop, NULL);
	return desktop && lattice_config_get_boolean(lattice_app_get_config(w->backend->app), "ui.animations");
}

/*
 * wheel_move:
 *
 * Moves the view @delta pixels, within its range.  Returns the distance
 * it really moved (0 at an end).
 */
static gdouble
wheel_move(
	Wheel   *w,
	gdouble  delta
){
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w->scroller));
	gdouble before = gtk_adjustment_get_value(adj);

	/* the reader's own move: said before the value changes, so its
	 * value-changed already counts as theirs */
	if (w->touched != NULL)
		w->touched(w->touched_data);
	gtk_adjustment_set_value(adj, before + delta);
	return gtk_adjustment_get_value(adj) - before;
}

static void
wheel_stop(
	Wheel *w
){
	if (w->tick_id != 0 && w->scroller != NULL)
		gtk_widget_remove_tick_callback(w->scroller, w->tick_id);
	w->tick_id = 0;
	w->remaining = 0.0;
	w->last_frame = 0;
}

/* One frame of a glide: part of the way, until there is no way left. */
static gboolean
on_wheel_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	Wheel *w = user_data;
	gint64 now = gdk_frame_clock_get_frame_time(clock);
	gint64 elapsed = w->last_frame > 0 ? now - w->last_frame : G_USEC_PER_SEC / 60;
	gdouble step;
	gdouble moved;

	(void)widget;
	w->last_frame = now;
	step = lattice_follow_wheel_ease(w->remaining, elapsed);
	if (step == 0.0 && w->remaining != 0.0)
		return G_SOURCE_CONTINUE;
	moved = wheel_move(w, step);
	w->remaining -= step;
	/* an end of the view: the rest would push against it for nothing */
	if (w->remaining == 0.0 || fabs(moved) < fabs(step) - 0.5)
	{
		w->tick_id = 0;
		w->remaining = 0.0;
		w->last_frame = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/*
 * on_wheel_scroll:
 *
 * A wheel notch (or part of one): its distance, sped up by quick turns,
 * added to the glide (or moved at once without animations).  A turn
 * against the glide's way starts afresh.  Anything that is not a wheel
 * is left to GTK, and stops a glide.
 */
static gboolean
on_wheel_scroll(
	GtkEventControllerScroll *controller,
	gdouble                   dx,
	gdouble                   dy,
	gpointer                  user_data
){
	Wheel *w = user_data;
	GtkAdjustment *adj;
	gint64 now;
	gdouble distance;
	gint speed;

	(void)dx;
	if (w->scroller == NULL)
		return FALSE;
	if (gtk_event_controller_scroll_get_unit(controller) != GDK_SCROLL_UNIT_WHEEL)
	{
		/* a touchpad: GTK's own, and the fingers win over a glide */
		wheel_stop(w);
		return FALSE;
	}
	if (dy == 0.0)
		return FALSE;
	adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w->scroller));
	speed = (gint)lattice_config_get_int(lattice_app_get_config(w->backend->app), "ui.scroll_speed");
	now = g_get_monotonic_time();
	w->acceleration = lattice_follow_wheel_acceleration(w->acceleration, w->last_turn > 0 ? now - w->last_turn : -1,
	                                                    dy);
	w->last_turn = now;
	distance = dy * lattice_follow_wheel_step(gtk_adjustment_get_page_size(adj), speed) * w->acceleration;
	if (!wheel_animates(w))
	{
		wheel_stop(w);
		wheel_move(w, distance);
		return TRUE;
	}
	/* the other way: what was left of the old way is dropped */
	if ((distance > 0.0) != (w->remaining > 0.0) && w->remaining != 0.0)
	{
		w->remaining = 0.0;
		w->acceleration = 1.0;
		distance = dy * lattice_follow_wheel_step(gtk_adjustment_get_page_size(adj), speed);
	}
	w->remaining += distance;
	if (w->tick_id == 0)
	{
		w->last_frame = 0;
		w->tick_id = gtk_widget_add_tick_callback(w->scroller, on_wheel_tick, w, NULL);
	}
	if (w->touched != NULL)
		w->touched(w->touched_data);
	return TRUE;
}

/*
 * lattice_gtk_wheel_attach:
 * @self: the backend
 * @scroller: a GtkScrolledWindow whose child is already set
 * @touched: (nullable): called whenever the wheel moves the view (the
 *   transcript counts that as the reader's own scroll)
 * @touched_data: its data
 *
 * The wheel scrolls @scroller further and smoothly (see the top of this
 * file).  The state lives on @scroller's child, as long as the
 * controller it feeds.
 */
void
lattice_gtk_wheel_attach(
	LatticeGtkBackend  *self,
	GtkWidget          *scroller,
	LatticeGtkWheelFunc touched,
	gpointer            touched_data
){
	GtkEventController *controller;
	GtkWidget *child;
	Wheel *w;

	g_return_if_fail(GTK_IS_SCROLLED_WINDOW(scroller));
	child = gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(scroller));
	g_return_if_fail(child != NULL);
	w = g_new0(Wheel, 1);
	w->backend = self;
	w->scroller = scroller;
	w->touched = touched;
	w->touched_data = touched_data;
	w->acceleration = 1.0;
	g_object_add_weak_pointer(G_OBJECT(scroller), (gpointer *)&w->scroller);
	g_object_set_data_full(G_OBJECT(child), "lattice-wheel", w, wheel_free);
	controller = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
	gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_BUBBLE);
	g_signal_connect(controller, "scroll", G_CALLBACK(on_wheel_scroll), w);
	gtk_widget_add_controller(child, controller);
}

/*
 * lattice_gtk_wheel_stop:
 * @scroller: a scrolled window given to lattice_gtk_wheel_attach() (any
 *   other is ignored)
 *
 * A glide under way stops where it is: something else places the view
 * now (jump to latest, a jump to a message, the room changing).
 */
void
lattice_gtk_wheel_stop(
	GtkWidget *scroller
){
	GtkWidget *child = GTK_IS_SCROLLED_WINDOW(scroller) ? gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(scroller))
	                                                    : NULL;
	Wheel *w = child != NULL ? g_object_get_data(G_OBJECT(child), "lattice-wheel") : NULL;

	if (w != NULL)
		wheel_stop(w);
}

/*
 * lattice_gtk_wheel_remaining:
 * @scroller: a scrolled window given to lattice_gtk_wheel_attach() (any
 *   other is ignored)
 *
 * How far a wheel's glide still goes, in pixels (negative: up; 0: none).
 */
gdouble
lattice_gtk_wheel_remaining(
	GtkWidget *scroller
){
	GtkWidget *child = GTK_IS_SCROLLED_WINDOW(scroller) ? gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(scroller))
	                                                    : NULL;
	Wheel *w = child != NULL ? g_object_get_data(G_OBJECT(child), "lattice-wheel") : NULL;

	return w != NULL ? w->remaining : 0.0;
}
