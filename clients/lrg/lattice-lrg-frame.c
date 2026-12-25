/* lattice-lrg-frame.c - the window's title bar, where the desktop draws none
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GNOME leaves the frame of a window to the program.  GTK programs have a
 * header bar; this one draws a bar of its own, in the theme's colours over
 * the scene: dragged, double-clicked, with the desktop's menu on a right
 * click, and with the buttons where the desktop has them.  The edges of the
 * window resize it.
 *
 * Under a tiling window manager there is no bar (ui.window_buttons, the same
 * rule as in GTK), and where the desktop draws frames itself (gowl, KDE, X11)
 * that is left to it.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <raylib.h>

#define BAR_HEIGHT  (38.0f)
#define BUTTON_SIZE (24.0f)
#define BUTTON_GAP  (10.0f)
#define BAR_MARGIN  (14.0f)

/* A press that goes this far carries the window */
#define MOVE_AFTER (4.0f)

/* Two presses in this time are a double click */
#define DOUBLE_US (400 * G_TIME_SPAN_MILLISECOND)

static void
toggle_maximized(void)
{
	if (IsWindowMaximized())
		RestoreWindow();
	else
		MaximizeWindow();
}

/* ── the bar ──────────────────────────────────────────────────────────── */

static void
paint_button(
	LatticeLrgView        *view,
	LrgPaintList          *list,
	LatticeLrgFrameButton  button,
	gfloat                 x,
	gfloat                 y
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	gboolean over = lattice_lrg_view_hit(view, x, y, BUTTON_SIZE, BUTTON_SIZE, (gint)button + 1, NULL);
	GrlColor ground = lattice_lrg_color(button == LATTICE_LRG_FRAME_CLOSE && over ? p->error : p->text, over ? 0.32 : 0.10);
	GrlColor sign = lattice_lrg_color(p->text, self->focused ? 0.95 : 0.5);
	gfloat cx = x + BUTTON_SIZE * 0.5f;
	gfloat cy = y + BUTTON_SIZE * 0.5f;

	lrg_paint_list_circle(list, cx, cy, BUTTON_SIZE * 0.5f, &ground);
	switch (button)
	{
	case LATTICE_LRG_FRAME_MINIMIZE:
		lrg_paint_list_line(list, cx - 4.5f, cy + 4.0f, cx + 4.5f, cy + 4.0f, 1.6f, &sign);
		break;
	case LATTICE_LRG_FRAME_MAXIMIZE:
		if (IsWindowMaximized())
		{
			lrg_paint_list_border(list, cx - 5.0f, cy - 2.5f, 7.5f, 7.5f, 1.5f, 1.5f, &sign);
			lrg_paint_list_line(list, cx - 2.0f, cy - 5.0f, cx + 5.0f, cy - 5.0f, 1.5f, &sign);
			lrg_paint_list_line(list, cx + 5.0f, cy - 5.0f, cx + 5.0f, cy + 2.0f, 1.5f, &sign);
		}
		else
			lrg_paint_list_border(list, cx - 4.5f, cy - 4.5f, 9.0f, 9.0f, 1.5f, 1.6f, &sign);
		break;
	case LATTICE_LRG_FRAME_CLOSE:
	default:
		lrg_paint_list_line(list, cx - 4.0f, cy - 4.0f, cx + 4.0f, cy + 4.0f, 1.7f, &sign);
		lrg_paint_list_line(list, cx + 4.0f, cy - 4.0f, cx - 4.0f, cy + 4.0f, 1.7f, &sign);
		break;
	}
}

static void
bar_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	GrlColor text = lattice_lrg_color(self->palette.text, self->focused ? 0.85 : 0.45);
	gfloat top = y + (height - BUTTON_SIZE) * 0.5f;
	gfloat w = lattice_lrg_label_width(self, "lattice", 13.5f, LRG_FACE_BOLD);
	guint i;

	lattice_lrg_paint_label(self, list, "lattice", x + (width - w) * 0.5f, y + (height - 17.0f) * 0.5f, w + 4.0f, 13.5f, LRG_FACE_BOLD, &text);
	for (i = 0; i < self->frame_layout.n_left; i++)
		paint_button(view, list, self->frame_layout.left[i], x + BAR_MARGIN + (gfloat)i * (BUTTON_SIZE + BUTTON_GAP), top);
	for (i = 0; i < self->frame_layout.n_right; i++)
		paint_button(view, list, self->frame_layout.right[i],
		             x + width - BAR_MARGIN - (gfloat)(self->frame_layout.n_right - i) * (BUTTON_SIZE + BUTTON_GAP) + BUTTON_GAP, top);
}

/* What the pointer does to the bar; lattice_lrg_frame_input() has it. */
static void
bar_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	gfloat x = lrg_ui_event_get_x(event);
	gfloat y = lrg_ui_event_get_y(event);
	/* it has to see the press as well as the release */
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	switch (lrg_ui_event_get_event_type(event))
	{
	case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
		if (lattice_lrg_view_hit_at(view, x, y) != NULL)
			return;
		if (lrg_ui_event_get_button(event) == 1)
			(void)lrg_window_frame_show_menu((gint)lroundf(x * self->scale), (gint)lroundf(y * self->scale));
		if (lrg_ui_event_get_button(event) != 0)
			return;
		if (g_get_monotonic_time() - self->frame_pressed_at < DOUBLE_US && hypotf(x - self->frame_x, y - self->frame_y) < MOVE_AFTER * 2.0f)
		{
			self->frame_pressed_at = 0;
			self->frame_held = FALSE;
			toggle_maximized();
			return;
		}
		self->frame_pressed_at = g_get_monotonic_time();
		self->frame_x = x;
		self->frame_y = y;
		self->frame_held = TRUE;
		return;
	case LRG_UI_EVENT_MOUSE_MOVE:
		if (self->frame_held && hypotf(x - self->frame_x, y - self->frame_y) >= MOVE_AFTER)
		{
			self->frame_held = FALSE;
			self->frame_pressed_at = 0;
			(void)lrg_window_frame_start_move();
		}
		return;
	case LRG_UI_EVENT_MOUSE_BUTTON_UP:
		self->frame_held = FALSE;
		if (hit == NULL)
			return;
		if (hit->id - 1 == LATTICE_LRG_FRAME_MINIMIZE)
			MinimizeWindow();
		else if (hit->id - 1 == LATTICE_LRG_FRAME_MAXIMIZE)
			toggle_maximized();
		else
			self->close_asked = TRUE;
		return;
	default:
		return;
	}
}

static const LatticeLrgViewFuncs bar_funcs = { NULL, NULL, bar_paint, NULL, NULL, NULL };

/* The bar's view, over everything else in the shell; seen when there is one. */
void
lattice_lrg_frame_build(
	LatticeLrgBackend *self
){
	self->frame_view = lattice_lrg_view_new(self, &bar_funcs, NULL, NULL);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->frame_view));
	g_object_unref(self->frame_view);
}

/* How much of the window's top the bar takes. */
gfloat
lattice_lrg_frame_height(
	LatticeLrgBackend *self
){
	return self->frame_bar ? BAR_HEIGHT : 0.0f;
}

/* ── the edges ────────────────────────────────────────────────────────── */

static void
tell_bar(
	LatticeLrgBackend *self,
	LrgUIEventType     type,
	gint               button,
	gfloat             x,
	gfloat             y
){
	g_autoptr(LrgUIEvent) event = type == LRG_UI_EVENT_MOUSE_MOVE ? lrg_ui_event_new_mouse_move(x, y)
	                                                              : lrg_ui_event_new_mouse_button(type, button, x, y);

	bar_event(self->frame_view, event);
}

/*
 * lattice_lrg_frame_input:
 *
 * The bar and the window's edges, before anything in the window sees the
 * pointer: the arrows of the direction, a press that takes the edge along,
 * and what is pressed on the bar.  A button pressed here is this file's until
 * it is let go, so nothing else hears of it: no entry loses the keyboard and
 * no prompt is given up because the window was moved.
 */
void
lattice_lrg_frame_input(
	LatticeLrgBackend *self,
	LrgCanvasInput    *input
){
	static const MouseCursor cursors[] = {
		MOUSE_CURSOR_DEFAULT, MOUSE_CURSOR_RESIZE_NS, MOUSE_CURSOR_RESIZE_NS, MOUSE_CURSOR_DEFAULT, MOUSE_CURSOR_RESIZE_EW,
		MOUSE_CURSOR_RESIZE_NWSE, MOUSE_CURSOR_RESIZE_NESW, MOUSE_CURSOR_DEFAULT, MOUSE_CURSOR_RESIZE_EW,
		MOUSE_CURSOR_RESIZE_NESW, MOUSE_CURSOR_RESIZE_NWSE
	};
	guint left = LRG_CANVAS_BUTTON_MASK(GRL_MOUSE_BUTTON_LEFT);
	gfloat x = input->pointer_x / self->scale;
	gfloat y = input->pointer_y / self->scale;
	gboolean pressed = (input->buttons_pressed & left) != 0;
	gboolean on_bar = self->frame_bar && y >= 0.0f && y < BAR_HEIGHT && x >= 0.0f && x < (gfloat)self->width;
	guint edges = 0;
	gint button;

	if (self->frame_bar && !IsWindowMaximized() && !IsWindowFullscreen() && (pressed || (input->buttons_down & left) == 0))
		edges = lattice_lrg_frame_edge(input->pointer_x, input->pointer_y, GetScreenWidth(), GetScreenHeight());
	/* pressed on the edge where the arrow said so, and off already */
	if (pressed && edges == 0)
		edges = self->frame_edges;
	if (edges != self->frame_edges)
	{
		self->frame_edges = edges;
		SetMouseCursor(edges < G_N_ELEMENTS(cursors) ? cursors[edges] : MOUSE_CURSOR_DEFAULT);
	}

	if (edges != 0 && pressed && lrg_window_frame_start_resize((LrgWindowEdges)edges))
		self->frame_buttons |= left;
	else if (on_bar)
		for (button = GRL_MOUSE_BUTTON_LEFT; button <= GRL_MOUSE_BUTTON_MIDDLE; button++)
			if ((input->buttons_pressed & LRG_CANVAS_BUTTON_MASK(button)) != 0)
			{
				self->frame_buttons |= LRG_CANVAS_BUTTON_MASK(button);
				tell_bar(self, LRG_UI_EVENT_MOUSE_BUTTON_DOWN, button, x, y);
			}
	if (self->frame_buttons == 0)
		return;
	if (self->frame_held)
		tell_bar(self, LRG_UI_EVENT_MOUSE_MOVE, 0, x, y);
	if ((self->frame_buttons & left) != 0 && (input->buttons_down & left) == 0)
		tell_bar(self, LRG_UI_EVENT_MOUSE_BUTTON_UP, 0, x, y);
	input->buttons_pressed &= ~self->frame_buttons;
	input->buttons_released &= ~self->frame_buttons;
	/* the ones that are up again are anybody's */
	{
		guint held = self->frame_buttons & input->buttons_down;

		input->buttons_down &= ~self->frame_buttons;
		self->frame_buttons = held;
	}
	lattice_lrg_wake(self);
}

/* ── which it is ──────────────────────────────────────────────────────── */

/*
 * lattice_lrg_frame_refresh:
 *
 * Who draws the frame, by the desktop and ui.window_buttons.  The window is
 * opened without one; where the desktop has frames it gets one here.
 */
void
lattice_lrg_frame_refresh(
	LatticeLrgBackend *self
){
	g_autofree gchar *buttons = NULL;
	gboolean bar;

	/* hidden, it has no frame to ask about: lattice_lrg_raise() asks again */
	if (!self->has_window || IsWindowHidden())
		return;
	if (!lrg_window_frame_is_ours())
	{
		if (IsWindowState(FLAG_WINDOW_UNDECORATED))
			ClearWindowState(FLAG_WINDOW_UNDECORATED);
		return;
	}
	buttons = lattice_config_get_string(self->config, "ui.window_buttons");
	bar = lattice_window_buttons_shown(lattice_window_buttons_from_string(buttons), NULL);
	if (bar == self->frame_bar)
		return;
	self->frame_bar = bar;
	if (self->shell != NULL)
		lattice_lrg_shell_relayout(self);
	lattice_lrg_wake(self);
}

/* The desktop's settings are on disk. */
static void
layout_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
	g_autoptr(GSettingsSchema) schema = NULL;
	g_autoptr(GSettings) settings = NULL;

	(void)source;
	(void)task_data;
	(void)cancellable;
	if (schemas != NULL)
		schema = g_settings_schema_source_lookup(schemas, "org.gnome.desktop.wm.preferences", TRUE);
	if (schema == NULL || !g_settings_schema_has_key(schema, "button-layout"))
	{
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	settings = g_settings_new_full(schema, NULL, NULL);
	g_task_return_pointer(task, g_settings_get_string(settings, "button-layout"), g_free);
}

static void
on_layout(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = LATTICE_LRG_BACKEND(source);
	g_autofree gchar *layout = g_task_propagate_pointer(G_TASK(result), NULL);

	(void)user_data;
	lattice_lrg_frame_layout(layout, &self->frame_layout);
	if (self->has_window)
		lattice_lrg_wake(self);
}

/* Once the window is there. */
void
lattice_lrg_frame_start(
	LatticeLrgBackend *self
){
	g_autoptr(GTask) task = g_task_new(self, NULL, on_layout, NULL);

	lattice_lrg_frame_layout(NULL, &self->frame_layout);
	g_task_run_in_thread(task, layout_in_thread);
	lattice_lrg_frame_refresh(self);
}
