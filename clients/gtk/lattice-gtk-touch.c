/* lattice-gtk-touch.c - fingers: scrolling, holding, the text bar, Back
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GTK treats a finger mostly as a mouse button that is held down.  On a
 * phone that is wrong in four places, and all four are put right here, for
 * touch events only (a mouse and a keyboard never come near this file):
 *
 *   - a selectable label takes the finger as it lands and selects text, so
 *     a transcript could not be scrolled by its messages, and a message
 *     held never opened its menu.  A finger passes a label by: it scrolls,
 *     a tap opens a link, and holding a label that is not in a message
 *     (a recovery key, an address) selects it and offers Copy;
 *   - a text field has no menu a finger can open.  Holding one selects the
 *     word there and shows Cut, Copy, Paste and Select all over it.  A tap
 *     types there, and a drag scrolls the page the field is on (or the
 *     text, in a field of several lines);
 *   - what a button does stands in its tooltip, which waits for a pointer
 *     to rest: holding the button shows it;
 *   - every scroll that is the reader's own is told apart from the ones
 *     lattice makes by its wheel or scrollbar: a finger is followed too
 *     (lattice_gtk_touch_follow_scroll()).
 *
 * How: each window gets a controller that sees every event first and
 * changes nothing itself.  As a finger lands, it looks up what is under it
 * and makes that widget ready (its own gestures off, ours added once), so
 * no widget has to be told about touch as it is made; a mouse button turns
 * the label's or field's own gestures back on before it gets there.
 *
 * The touch layout (lattice_gtk_is_touch()) is the second half: larger
 * targets, no hints about keys, no keyboard sliding up unasked, and
 * Android's Back.  It is on where there is nothing but a touchscreen, so a
 * laptop with one keeps its layout and still gets the four above.
 */

#include "lattice-gtk-private.h"
#include "lattice-gtk-markup.h"

#include <math.h>
#include <string.h>

/* how long a held button's explanation stays */
#define TIP_MS (3500)
/* two frames: a page that was told to scroll has done so */
#define BAR_PLACE_MS (50)
/* a number counts this often while its button is held */
#define SPIN_REPEAT_MS (90)
/* the view still moves by itself after the finger left (a fling) while its
 * steps come at least this often, and at most for so long */
#define FLING_STEP_US (250 * 1000)
#define FLING_MAX_US  (8 * G_USEC_PER_SEC)
/* a window that grew by this much with nothing else changed: the on-screen
 * keyboard went */
#define KEYBOARD_MIN_PX (120)

#define DATA_PHASE "lattice-touch-phase"
#define DATA_READY "lattice-touch-ready"
#define DATA_FOCUS "lattice-touch-focus"
#define DATA_OURS  "lattice-touch-ours"
#define DATA_TYPED "lattice-touch-typed"
#define DATA_PREEDIT "lattice-touch-preedit"

typedef struct
{
	LatticeGtkBackend *backend;
	GtkWidget         *window;       /* owns this */
	GtkWidget         *bar;          /* weak: the text bar on show (a popover) */
	GtkWidget         *bar_text;     /* weak: the label or field it is for */
	GtkWidget         *tip;          /* weak: a held button's explanation */
	guint              tip_id;
	GtkWidget         *handle_text;  /* weak: the field whose handle the finger let go of */
	guint              bar_id;       /* the bar for it, once GTK is done with the touch */
	guint              held_id;      /* the finger is held on a handle */
	guint              free_id;      /* the handles there are now, made to work in dialogs */
	gdouble            down_x;       /* where the finger came down in the window */
	gdouble            down_y;
	gint64             down_us;      /* when, and when before that */
	gint64             before_us;
	GdkEventSequence  *sequence;     /* only compared */
	GtkWidget         *unfocused;    /* weak: a field pressed, focused only once it is let go */
	GtkWidget         *text;         /* weak: the field that had the focus last, where the keyboard types */
	guint              return_id;    /* the keyboard is back: so is the focus */
	guint              place_id;     /* the bar follows its text once the window is laid out */
	gboolean           had_bar;      /* the bar was open when it came down */
	gboolean           on_handle;    /* on a handle of GTK's */
	gboolean           moved;        /* past the threshold since */
	gboolean           held;
	gint               width;        /* the window's size, for the keyboard */
	gint               height;
	gint               full_height;  /* the most it had at this width */
	gint               pretended;    /* tests: what a keyboard that is not there takes */
} Touch;

/* ── is it a phone, is it a finger ───────────────────────────────────── */

/**
 * lattice_gtk_is_touch:
 *
 * The touch layout: on Android, on a display whose only pointing device is
 * a touchscreen, and with LATTICE_GTK_TOUCH=1 (the tests; 0 turns it off).
 * Decided once, at the first call with a display.
 *
 * Returns: whether lattice is laid out for a finger
 */
gboolean
lattice_gtk_is_touch(void)
{
	static gint decided = -1;
	const gchar *forced;

	if (decided >= 0)
		return decided > 0;
	forced = g_getenv("LATTICE_GTK_TOUCH");
	if (forced != NULL)
	{
		decided = g_strcmp0(forced, "1") == 0 ? 1 : 0;
		return decided > 0;
	}
#if defined(__ANDROID__) || defined(LATTICE_GTK_IOS)
	decided = 1;
#else
	{
		GdkDisplay *display = gdk_display_get_default();
		GdkSeat *seat = display != NULL ? gdk_display_get_default_seat(display) : NULL;
		GdkSeatCapabilities caps;

		if (seat == NULL)
			return FALSE;
		caps = gdk_seat_get_capabilities(seat);
		decided = (caps & GDK_SEAT_CAPABILITY_TOUCH) != 0 && (caps & GDK_SEAT_CAPABILITY_POINTER) == 0 ? 1 : 0;
	}
#endif
	return decided > 0;
}

static gboolean
event_is_touch(
	GdkEvent *event
){
	if (event == NULL)
		return FALSE;
	switch (gdk_event_get_event_type(event))
	{
	case GDK_TOUCH_BEGIN:
	case GDK_TOUCH_UPDATE:
	case GDK_TOUCH_END:
	case GDK_TOUCH_CANCEL:
		return TRUE;
	default:
		return FALSE;
	}
}

/**
 * lattice_gtk_gesture_is_touch:
 * @gesture: a gesture with one point (a click, a drag, a drag source)
 *
 * For a handler of "pressed": a finger that lands may be about to scroll,
 * so what a mouse does on the press a finger does on "released", if
 * lattice_gtk_gesture_is_tap().
 *
 * Returns: whether a finger is what @gesture follows
 */
gboolean
lattice_gtk_gesture_is_touch(
	GtkGesture *gesture
){
	GdkEventSequence *sequence = gtk_gesture_single_get_current_sequence(GTK_GESTURE_SINGLE(gesture));

	return event_is_touch(gtk_gesture_get_last_event(gesture, sequence));
}

/* where and when a finger landed */
typedef struct
{
	gdouble x;
	gdouble y;
	gint64  time;
} Landed;

/**
 * lattice_gtk_gesture_landed:
 * @gesture: a click gesture, in its "pressed"
 * @x: from the signal
 * @y: from the signal
 *
 * Remembers the press for lattice_gtk_gesture_is_tap().
 */
void
lattice_gtk_gesture_landed(
	GtkGesture *gesture,
	gdouble     x,
	gdouble     y
){
	Landed *landed = g_new(Landed, 1);

	landed->x = x;
	landed->y = y;
	landed->time = g_get_monotonic_time();
	g_object_set_data_full(G_OBJECT(gesture), "lattice-landed", landed, g_free);
}

static guint
hold_time(
	GtkWidget *widget
){
	guint ms = 500;

	g_object_get(gtk_widget_get_settings(widget), "gtk-long-press-time", &ms, NULL);
	return ms;
}

/**
 * lattice_gtk_gesture_is_tap:
 * @gesture: a click gesture, in its "released"
 * @x: from the signal
 * @y: from the signal
 *
 * GTK tells of a release also when the finger had moved away or was held.
 *
 * Returns: whether a finger touched and left again, at one place
 */
gboolean
lattice_gtk_gesture_is_tap(
	GtkGesture *gesture,
	gdouble     x,
	gdouble     y
){
	Landed *landed = g_object_get_data(G_OBJECT(gesture), "lattice-landed");
	GtkWidget *widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));

	return landed != NULL && lattice_gtk_gesture_is_touch(gesture) &&
	       !gtk_drag_check_threshold(widget, (gint)landed->x, (gint)landed->y, (gint)x, (gint)y) &&
	       g_get_monotonic_time() - landed->time < (gint64)hold_time(widget) * 1000;
}

/* ── holding a message ───────────────────────────────────────────────── */

/* how far a finger that holds may wander: GtkGestureLongPress gives up after
 * half of it, and a thumb that presses rolls further */
#define HOLD_WANDER_PX (16)

typedef struct
{
	GtkGesture         *gesture;   /* not owned: it owns this */
	LatticeGtkHoldFunc  func;
	gpointer            user_data;
	guint               timeout_id;
} Hold;

static void
hold_stop(
	Hold *hold
){
	g_clear_handle_id(&hold->timeout_id, g_source_remove);
}

static void
hold_free(
	gpointer data,
	GClosure *closure
){
	(void)closure;
	hold_stop(data);
	g_free(data);
}

static gboolean
on_hold_time(
	gpointer user_data
){
	Hold *hold = user_data;
	GtkWidget *widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(hold->gesture));
	gdouble x;
	gdouble y;

	hold->timeout_id = 0;
	if (widget != NULL && gtk_gesture_drag_get_start_point(GTK_GESTURE_DRAG(hold->gesture), &x, &y) &&
	    hold->func(widget, x, y, hold->user_data))
		gtk_gesture_set_state(hold->gesture, GTK_EVENT_SEQUENCE_CLAIMED);
	return G_SOURCE_REMOVE;
}

static void
on_hold_begin(
	GtkGestureDrag *gesture,
	gdouble         x,
	gdouble         y,
	gpointer        user_data
){
	Hold *hold = user_data;

	(void)x;
	(void)y;
	hold_stop(hold);
	hold->timeout_id = g_timeout_add(hold_time(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture))),
	                                 on_hold_time, hold);
}

static void
on_hold_update(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	(void)gesture;
	if (dx * dx + dy * dy > HOLD_WANDER_PX * HOLD_WANDER_PX)
		hold_stop(user_data);
}

/* lifted, or something else has the finger, as the list that scrolls */
static void
on_hold_end(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	(void)gesture;
	(void)dx;
	(void)dy;
	hold_stop(user_data);
}

/**
 * lattice_gtk_touch_add_hold:
 * @widget: a widget
 * @func: called when a finger rested on @widget
 * @user_data: data for @func
 *
 * As a #GtkGestureLongPress for fingers alone, that lets them wander a
 * little.  When @func returns %TRUE, letting go neither presses a button nor
 * opens a picture.
 */
void
lattice_gtk_touch_add_hold(
	GtkWidget          *widget,
	LatticeGtkHoldFunc  func,
	gpointer            user_data
){
	Hold *hold = g_new0(Hold, 1);

	hold->gesture = gtk_gesture_drag_new();
	hold->func = func;
	hold->user_data = user_data;
	gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(hold->gesture), TRUE);
	g_signal_connect(hold->gesture, "drag-update", G_CALLBACK(on_hold_update), hold);
	g_signal_connect(hold->gesture, "drag-end", G_CALLBACK(on_hold_end), hold);
	g_signal_connect_data(hold->gesture, "drag-begin", G_CALLBACK(on_hold_begin), hold, hold_free, G_CONNECT_DEFAULT);
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(hold->gesture));
}

/* ── finding widgets ─────────────────────────────────────────────────── */

/* What is under the finger (or the pointer) of @event. */
static GtkWidget *
widget_at(
	GdkEvent *event
){
	GdkSurface *surface = gdk_event_get_surface(event);
	GtkNative *native = surface != NULL ? gtk_native_get_for_surface(surface) : NULL;
	gdouble x;
	gdouble y;
	gdouble nx;
	gdouble ny;

	if (native == NULL || !gdk_event_get_position(event, &x, &y))
		return NULL;
	gtk_native_get_surface_transform(native, &nx, &ny);
	return gtk_widget_pick(GTK_WIDGET(native), x - nx, y - ny, GTK_PICK_DEFAULT);
}

/* Whether @widget belongs to a message of a transcript (its row, or a
 * picture's frame, holds the message). */
static gboolean
in_message(
	GtkWidget *widget
){
	GtkWidget *w;

	for (w = widget; w != NULL; w = gtk_widget_get_parent(w))
		if (g_object_get_data(G_OBJECT(w), "lattice-item") != NULL)
			return TRUE;
	return FALSE;
}

/*
 * popover_host:
 *
 * The widget a popover about @widget is parented to: the outermost one of
 * the same surface that lays its children out with a layout manager (those
 * leave popovers alone).  Never @widget itself nor a list's row: they go,
 * and the focus of a closing popover would land on them.
 */
static GtkWidget *
popover_host(
	GtkWidget *widget
){
	GtkWidget *native = GTK_WIDGET(gtk_widget_get_native(widget));
	GtkWidget *host = NULL;
	GtkWidget *w;

	for (w = gtk_widget_get_parent(widget); w != NULL && w != native; w = gtk_widget_get_parent(w))
		if (gtk_widget_get_layout_manager(w) != NULL)
			host = w;
	return host;
}

static gboolean
unparent_idle(
	gpointer data
){
	GtkWidget *popover = data;

	if (gtk_widget_get_parent(popover) != NULL)
		gtk_widget_unparent(popover);
	g_object_unref(popover);
	return G_SOURCE_REMOVE;
}

static void
on_popover_closed(
	GtkPopover *popover,
	gpointer    user_data
){
	(void)user_data;
	g_idle_add(unparent_idle, g_object_ref(popover));
}

/* A popover over @area of @widget that takes neither the focus nor the
 * next touch, with @child in it.  NULL when @widget is not on screen. */
static GtkWidget *
popover_over(
	GtkWidget          *widget,
	const GdkRectangle *area,
	GtkWidget          *child
){
	GtkWidget *host = popover_host(widget);
	GtkWidget *popover;
	graphene_point_t in = GRAPHENE_POINT_INIT((gfloat)area->x, (gfloat)area->y);
	graphene_point_t out;
	GdkRectangle at = *area;

	if (host == NULL || !gtk_widget_compute_point(widget, host, &in, &out))
	{
		g_object_ref_sink(child);
		g_object_unref(child);
		return NULL;
	}
	at.x = (gint)out.x;
	at.y = (gint)out.y;
	popover = gtk_popover_new();
	gtk_popover_set_child(GTK_POPOVER(popover), child);
	gtk_popover_set_autohide(GTK_POPOVER(popover), FALSE);
	gtk_popover_set_pointing_to(GTK_POPOVER(popover), &at);
	gtk_popover_set_position(GTK_POPOVER(popover), GTK_POS_TOP);
	gtk_widget_set_parent(popover, host);
	g_signal_connect(popover, "closed", G_CALLBACK(on_popover_closed), NULL);
	return popover;
}

static void
bar_close(
	Touch *t
){
	GtkWidget *bar = t->bar;

	if (t->bar_text != NULL)
		g_clear_weak_pointer(&t->bar_text);
	if (bar == NULL)
		return;
	g_clear_weak_pointer(&t->bar);
	gtk_popover_popdown(GTK_POPOVER(bar));
}

static void
tip_close(
	Touch *t
){
	GtkWidget *tip = t->tip;

	g_clear_handle_id(&t->tip_id, g_source_remove);
	if (tip == NULL)
		return;
	g_clear_weak_pointer(&t->tip);
	gtk_popover_popdown(GTK_POPOVER(tip));
}

static Touch *
touch_of(
	GtkWidget *widget
){
	GtkRoot *root = gtk_widget_get_root(widget);

	return root != NULL ? g_object_get_data(G_OBJECT(root), "lattice-touch") : NULL;
}

/* ── the text bar: Cut, Copy, Paste, Select all ──────────────────────── */

static void bar_show(Touch *t, GtkWidget *text);

/* Whether @text has a selection; *@any: whether it has text at all. */
static gboolean
has_selection(
	GtkWidget *text,
	gboolean  *any,
	gboolean  *all
){
	gint start = 0;
	gint end = 0;
	gint length = 0;
	gboolean selected = FALSE;

	if (GTK_IS_TEXT_VIEW(text))
	{
		GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(text));
		GtkTextIter a;
		GtkTextIter b;

		selected = gtk_text_buffer_get_selection_bounds(buffer, &a, &b);
		start = gtk_text_iter_get_offset(&a);
		end = gtk_text_iter_get_offset(&b);
		length = gtk_text_buffer_get_char_count(buffer);
	}
	else if (GTK_IS_TEXT(text))
	{
		selected = gtk_editable_get_selection_bounds(GTK_EDITABLE(text), &start, &end);
		length = (gint)gtk_entry_buffer_get_length(gtk_text_get_buffer(GTK_TEXT(text)));
	}
	else
	{
		selected = gtk_label_get_selection_bounds(GTK_LABEL(text), &start, &end);
		length = (gint)g_utf8_strlen(gtk_label_get_text(GTK_LABEL(text)), -1);
	}
	*any = length > 0;
	*all = selected && end - start >= length;
	return selected;
}

/* Where the selection (or the cursor) of @text is, in its coordinates. */
static void
selection_area(
	GtkWidget    *text,
	GdkRectangle *area
){
	gint height = gtk_widget_get_height(text);

	area->x = 0;
	area->y = 0;
	area->width = MAX(gtk_widget_get_width(text), 1);
	area->height = MAX(height, 1);
	if (GTK_IS_TEXT_VIEW(text))
	{
		GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(text));
		GtkTextIter start;
		GtkTextIter end;
		GdkRectangle first;
		GdkRectangle last;
		gint x;
		gint y;

		gtk_text_buffer_get_selection_bounds(buffer, &start, &end);
		gtk_text_view_get_iter_location(GTK_TEXT_VIEW(text), &start, &first);
		gtk_text_view_get_iter_location(GTK_TEXT_VIEW(text), &end, &last);
		gtk_text_view_buffer_to_window_coords(GTK_TEXT_VIEW(text), GTK_TEXT_WINDOW_WIDGET, first.x, first.y, &x, &y);
		/* what is scrolled out of sight is pointed at from its edge */
		area->y = CLAMP(y, 0, MAX(height - 1, 0));
		area->height = CLAMP(last.y + last.height - first.y, 1, MAX(height - area->y, 1));
		/* on one line: over the words; else over the whole field */
		if (first.y == last.y)
		{
			area->x = CLAMP(x, 0, area->width - 1);
			area->width = MAX(last.x - first.x, 1);
		}
	}
	else if (GTK_IS_TEXT(text))
	{
		gint start;
		gint end;
		graphene_rect_t a;
		graphene_rect_t b;

		gtk_editable_get_selection_bounds(GTK_EDITABLE(text), &start, &end);
		gtk_text_compute_cursor_extents(GTK_TEXT(text), (gsize)start, &a, NULL);
		gtk_text_compute_cursor_extents(GTK_TEXT(text), (gsize)end, &b, NULL);
		start = CLAMP((gint)MIN(a.origin.x, b.origin.x), 0, area->width - 1);
		end = CLAMP((gint)MAX(a.origin.x, b.origin.x), start + 1, area->width);
		area->x = start;
		area->width = end - start;
	}
}

/*
 * bar_do:
 *
 * Does @action to @text, without asking GTK's action of that name: GTK
 * turns those off by what it found when its own menu last came up (no
 * selection, no text, a clipboard that offers HTML alone, as text copied
 * from a web page does on Android) and looks again only for that menu.
 * A tap on a button of the bar then did nothing.
 */
static void
bar_do(
	GtkWidget   *text,
	const gchar *action
){
	if (strcmp(action, "clipboard.cut") == 0)
		g_signal_emit_by_name(text, "cut-clipboard");
	else if (strcmp(action, "clipboard.copy") == 0)
		g_signal_emit_by_name(text, "copy-clipboard");
	else if (strcmp(action, "clipboard.paste") == 0)
		g_signal_emit_by_name(text, "paste-clipboard");
	else if (GTK_IS_TEXT_VIEW(text))
	{
		GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(text));
		GtkTextIter start;
		GtkTextIter end;

		gtk_text_buffer_get_bounds(buffer, &start, &end);
		gtk_text_buffer_select_range(buffer, &start, &end);
	}
	else if (GTK_IS_TEXT(text))
		gtk_editable_select_region(GTK_EDITABLE(text), 0, -1);
	else
		gtk_label_select_region(GTK_LABEL(text), 0, -1);
}

static void
on_bar_button(
	GtkButton *button,
	gpointer   user_data
){
	const gchar *action = g_object_get_data(G_OBJECT(button), "lattice-action");
	Touch *t = user_data;
	GtkWidget *text = t->bar_text;

	if (text == NULL)
	{
		bar_close(t);
		return;
	}
	bar_do(text, action);
	if (strcmp(action, "selection.select-all") == 0)
	{
		/* the bar again, over all of it */
		bar_show(t, text);
		return;
	}
	/* a label has no cursor to fall back to: nothing stays marked */
	if (GTK_IS_LABEL(text))
		gtk_label_select_region(GTK_LABEL(text), 0, 0);
	bar_close(t);
}

static void
bar_button(
	Touch       *t,
	GtkWidget   *box,
	const gchar *label,
	const gchar *action
){
	GtkWidget *button = gtk_button_new_with_label(label);

	gtk_widget_add_css_class(button, "flat");
	/* the field keeps the focus, and the keyboard with it */
	gtk_widget_set_focusable(button, FALSE);
	gtk_widget_set_focus_on_click(button, FALSE);
	g_object_set_data(G_OBJECT(button), "lattice-action", (gpointer)action);
	g_signal_connect(button, "clicked", G_CALLBACK(on_bar_button), t);
	gtk_box_append(GTK_BOX(box), button);
}

/*
 * bar_show:
 *
 * The bar for @text over its selection or cursor, with what can be done:
 * Cut and Copy with a selection (never of a password), Paste where text
 * can be typed, Select all while not all is.
 */
static void
bar_show(
	Touch     *t,
	GtkWidget *text
){
	GtkWidget *box;
	GtkWidget *bar;
	GdkRectangle area;
	gboolean editable = FALSE;
	gboolean secret = FALSE;
	gboolean any = FALSE;
	gboolean all = FALSE;
	gboolean selected;

	bar_close(t);
	if (GTK_IS_TEXT_VIEW(text))
		editable = gtk_text_view_get_editable(GTK_TEXT_VIEW(text));
	else if (GTK_IS_TEXT(text))
	{
		editable = gtk_editable_get_editable(GTK_EDITABLE(text));
		secret = !gtk_text_get_visibility(GTK_TEXT(text));
	}
	selected = has_selection(text, &any, &all);
	box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	if (selected && editable && !secret)
		bar_button(t, box, "Cut", "clipboard.cut");
	if (selected && !secret)
		bar_button(t, box, "Copy", "clipboard.copy");
	if (editable)
		bar_button(t, box, "Paste", "clipboard.paste");
	if (any && !all)
		bar_button(t, box, "Select all", "selection.select-all");
	if (gtk_widget_get_first_child(box) == NULL)
	{
		g_object_ref_sink(box);
		g_object_unref(box);
		return;
	}
	selection_area(text, &area);
	bar = popover_over(text, &area, box);
	if (bar == NULL)
		return;
	gtk_widget_add_css_class(bar, "lattice-text-bar");
	gtk_accessible_update_property(GTK_ACCESSIBLE(bar), GTK_ACCESSIBLE_PROPERTY_LABEL, "Edit text", -1);
	g_set_weak_pointer(&t->bar, bar);
	g_set_weak_pointer(&t->bar_text, text);
	gtk_popover_popup(GTK_POPOVER(bar));
}

/*
 * field_in_sight:
 *
 * The on-screen keyboard took the lower half of the window, and may have
 * covered the very field it is for: the page scrolls up to it, with the
 * whole of its row.
 */
static void
field_in_sight(
	Touch *t
){
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(t->window));
	GtkWidget *row;
	GtkWidget *page;

	if (focus == NULL || (!GTK_IS_TEXT(focus) && !GTK_IS_TEXT_VIEW(focus)))
		return;
	page = gtk_widget_get_ancestor(focus, GTK_TYPE_VIEWPORT);
	if (page == NULL)
		return;
	row = gtk_widget_get_ancestor(focus, GTK_TYPE_LIST_BOX_ROW);
	if (row == NULL || !gtk_widget_is_ancestor(row, page))
		row = focus;
	gtk_viewport_scroll_to(GTK_VIEWPORT(page), row, NULL);
}

/*
 * on_bar_place:
 *
 * The on-screen keyboard slid up and took the field along (holding one
 * does that): the bar goes where its text is now.
 */
static gboolean
on_bar_place(
	gpointer user_data
){
	Touch *t = user_data;
	GtkWidget *host = t->bar != NULL ? gtk_widget_get_parent(t->bar) : NULL;
	graphene_point_t in;
	graphene_point_t out;
	GdkRectangle area;

	t->place_id = 0;
	if (host == NULL || t->bar_text == NULL)
		return G_SOURCE_REMOVE;
	selection_area(t->bar_text, &area);
	in = GRAPHENE_POINT_INIT((gfloat)area.x, (gfloat)area.y);
	if (gtk_widget_compute_point(t->bar_text, host, &in, &out))
	{
		area.x = (gint)out.x;
		area.y = (gint)out.y;
		gtk_popover_set_pointing_to(GTK_POPOVER(t->bar), &area);
	}
	else
		bar_close(t);
	return G_SOURCE_REMOVE;
}

/* The window has its new size: first the field, then the bar over it, once
 * the page has moved. */
static gboolean
on_window_settled(
	gpointer user_data
){
	Touch *t = user_data;

	field_in_sight(t);
	t->place_id = t->bar != NULL ? g_timeout_add(BAR_PLACE_MS, on_bar_place, t) : 0;
	return G_SOURCE_REMOVE;
}

/* Typing, or a change from elsewhere: the bar is about text that moved. */
static void
on_text_changed(
	gpointer data,
	GObject *text
){
	Touch *t = touch_of(GTK_WIDGET(text));

	(void)data;
	if (t != NULL && t->bar != NULL && t->bar_text == GTK_WIDGET(text))
		bar_close(t);
}

/* ── labels ──────────────────────────────────────────────────────────── */

/*
 * link_at:
 *
 * The link of @label at (@x, @y), from its markup and its layout: GTK
 * itself knows only the one under the pointer.
 */
static gchar *
link_at(
	GtkLabel *label,
	gdouble   x,
	gdouble   y
){
	PangoLayout *layout;
	gint lx;
	gint ly;
	gint index;
	gint trailing;

	if (!gtk_label_get_use_markup(label))
		return NULL;
	layout = gtk_label_get_layout(label);
	gtk_label_get_layout_offsets(label, &lx, &ly);
	if (!pango_layout_xy_to_index(layout, (gint)((x - lx) * PANGO_SCALE), (gint)((y - ly) * PANGO_SCALE), &index,
	                              &trailing))
		return NULL;
	return lattice_gtk_markup_link_at(gtk_label_get_label(label), (gsize)index);
}

/**
 * lattice_gtk_touch_link_at:
 * @widget: a widget with labels in it (a message's row)
 * @x: where, in @widget
 * @y: where, in @widget
 *
 * Returns: (transfer full) (nullable): the link there
 */
gchar *
lattice_gtk_touch_link_at(
	GtkWidget *widget,
	gdouble    x,
	gdouble    y
){
	GtkWidget *found = gtk_widget_pick(widget, x, y, GTK_PICK_DEFAULT);
	graphene_point_t in = GRAPHENE_POINT_INIT((gfloat)x, (gfloat)y);
	graphene_point_t out;

	if (!GTK_IS_LABEL(found) || !gtk_widget_compute_point(widget, found, &in, &out))
		return NULL;
	return link_at(GTK_LABEL(found), out.x, out.y);
}

/* Where the finger landed, to tell a tap from a drag nobody scrolled by. */
static void
on_tap_pressed(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	graphene_point_t *start = user_data;

	(void)gesture;
	(void)n_press;
	start->x = (gfloat)x;
	start->y = (gfloat)y;
}

static gboolean
is_tap(
	GtkGestureClick *gesture,
	gdouble          x,
	gdouble          y
){
	graphene_point_t *start = g_object_get_data(G_OBJECT(gesture), "lattice-start");

	return !gtk_drag_check_threshold(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)),
	                                 (gint)start->x, (gint)start->y, (gint)x, (gint)y);
}

/* A tap on a label: its link, as a click opens it. */
static void
on_label_tap(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	GtkWidget *label = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	g_autofree gchar *uri = NULL;
	gboolean handled = FALSE;

	(void)user_data;
	if (n_press != 1 || !is_tap(gesture, x, y))
		return;
	uri = link_at(GTK_LABEL(label), x, y);
	if (uri == NULL)
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	g_signal_emit_by_name(label, "activate-link", uri, &handled);
}

/* A selectable label held, outside of messages (theirs have a menu): all
 * of it, to copy. */
static void
on_label_hold(
	GtkGestureLongPress *gesture,
	gdouble              x,
	gdouble              y,
	gpointer             user_data
){
	GtkWidget *label = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	Touch *t = touch_of(label);

	(void)x;
	(void)y;
	(void)user_data;
	if (t == NULL || !gtk_label_get_selectable(GTK_LABEL(label)) || in_message(label))
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	gtk_label_select_region(GTK_LABEL(label), 0, -1);
	bar_show(t, label);
}

/* ── one-line fields ─────────────────────────────────────────────────── */

/* The cursor position nearest to @x in @text (by halves; a line that
 * mixes directions gets a near one). */
static gint
text_position_at(
	GtkText *text,
	gdouble  x
){
	gint low = 0;
	gint high = (gint)gtk_entry_buffer_get_length(gtk_text_get_buffer(text));
	graphene_rect_t a;
	graphene_rect_t b;
	gboolean backwards;

	gtk_text_compute_cursor_extents(text, 0, &a, NULL);
	gtk_text_compute_cursor_extents(text, (gsize)high, &b, NULL);
	backwards = b.origin.x < a.origin.x;
	while (high - low > 1)
	{
		gint middle = low + (high - low) / 2;

		gtk_text_compute_cursor_extents(text, (gsize)middle, &a, NULL);
		if ((a.origin.x <= x) != backwards)
			low = middle;
		else
			high = middle;
	}
	gtk_text_compute_cursor_extents(text, (gsize)low, &a, NULL);
	gtk_text_compute_cursor_extents(text, (gsize)high, &b, NULL);
	return fabs(a.origin.x - x) <= fabs(b.origin.x - x) ? low : high;
}

/* Selects the word at @position of a one-line field, if there is one
 * (a password is one word). */
static void
text_select_word(
	GtkText *text,
	gint     position
){
	g_autofree gchar *all = gtk_editable_get_chars(GTK_EDITABLE(text), 0, -1);
	gint start = 0;
	gint end = (gint)g_utf8_strlen(all, -1);

	if (gtk_text_get_visibility(text))
		lattice_gtk_text_word_at(all, position, &start, &end);
	if (end > start)
		gtk_editable_select_region(GTK_EDITABLE(text), start, end);
	else
		gtk_editable_set_position(GTK_EDITABLE(text), position);
}

/* A tap in a one-line field: the cursor there, and the keyboard. */
static void
on_text_tap(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	GtkWidget *text = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	Touch *t = touch_of(text);
	gint position;

	(void)user_data;
	if (!is_tap(gesture, x, y))
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	position = text_position_at(GTK_TEXT(text), x);
	gtk_text_grab_focus_without_selecting(GTK_TEXT(text));
	if (n_press == 2)
	{
		text_select_word(GTK_TEXT(text), position);
		if (t != NULL)
			bar_show(t, text);
		return;
	}
	gtk_editable_set_position(GTK_EDITABLE(text), position);
}

/* Held: the word there, and what can be done with it. */
static void
on_text_hold(
	GtkGestureLongPress *gesture,
	gdouble              x,
	gdouble              y,
	gpointer             user_data
){
	GtkWidget *text = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	Touch *t = touch_of(text);

	(void)y;
	(void)user_data;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	gtk_text_grab_focus_without_selecting(GTK_TEXT(text));
	text_select_word(GTK_TEXT(text), text_position_at(GTK_TEXT(text), x));
	if (t != NULL)
		bar_show(t, text);
}

/*
 * on_text_slide:
 *
 * A finger moving sideways in the field being typed in takes the cursor
 * along, and past an end of it a character at a time, so text wider than
 * the field can be reached.  Up or down it scrolls what the field is on.
 */
static void
on_text_slide(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	GtkWidget *text = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	GdkEventSequence *sequence = gtk_gesture_single_get_current_sequence(GTK_GESTURE_SINGLE(gesture));
	gdouble start = 0.0;
	gdouble x;
	gint position;

	(void)user_data;
	if (gtk_gesture_get_sequence_state(GTK_GESTURE(gesture), sequence) != GTK_EVENT_SEQUENCE_CLAIMED)
	{
		if (!gtk_drag_check_threshold(text, 0, 0, (gint)dx, (gint)dy))
			return;
		if (!gtk_widget_has_focus(text) || fabs(dx) < fabs(dy))
		{
			gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
			return;
		}
		gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	}
	gtk_gesture_drag_get_start_point(gesture, &start, NULL);
	x = start + dx;
	if (x < 0.0)
		position = MAX(gtk_editable_get_position(GTK_EDITABLE(text)) - 1, 0);
	else if (x > gtk_widget_get_width(text))
		position = gtk_editable_get_position(GTK_EDITABLE(text)) + 1;
	else
		position = text_position_at(GTK_TEXT(text), x);
	position = MIN(position, (gint)gtk_entry_buffer_get_length(gtk_text_get_buffer(GTK_TEXT(text))));
	gtk_editable_set_position(GTK_EDITABLE(text), position);
}

/* ── fields of several lines (the composer) ──────────────────────────── */

/*
 * on_view_drag:
 *
 * GtkTextView starts to select words when a finger moves, so a long
 * message could not be scrolled in the composer.  Past the threshold its
 * drag is refused, and the scrolled window around it goes on with it.
 * (Before the class handler: this is the gesture's "update".)
 */
static void
on_view_drag(
	GtkGesture       *gesture,
	GdkEventSequence *sequence,
	gpointer          user_data
){
	GtkWidget *view = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	gdouble dx = 0.0;
	gdouble dy = 0.0;

	(void)user_data;
	if (!event_is_touch(gtk_gesture_get_last_event(gesture, sequence)))
		return;
	/* the class handler has not run: the offset from the points */
	{
		gdouble sx = 0.0;
		gdouble sy = 0.0;
		gdouble x = 0.0;
		gdouble y = 0.0;

		if (!gtk_gesture_drag_get_start_point(GTK_GESTURE_DRAG(gesture), &sx, &sy) ||
		    !gtk_gesture_get_point(gesture, sequence, &x, &y))
			return;
		dx = x - sx;
		dy = y - sy;
	}
	if (!gtk_drag_check_threshold(view, 0, 0, (gint)dx, (gint)dy))
		return;
	g_signal_stop_emission_by_name(gesture, "update");
	gtk_gesture_set_state(gesture, GTK_EVENT_SEQUENCE_DENIED);
}

/*
 * focus_later, focus_now:
 *
 * GtkTextView takes the focus when it is pressed.  On a phone that brings
 * the keyboard at once, which moved the composer away from under the
 * finger: the hold was over before it was one, and a finger that only
 * meant to scroll had the keyboard up.  So a field to type in cannot have
 * the focus while a finger is down on it, and takes it when tapped or held.
 */
static void
focus_later(
	Touch     *t,
	GtkWidget *view
){
	if (!gtk_text_view_get_editable(GTK_TEXT_VIEW(view)) || gtk_widget_has_focus(view) ||
	    !gtk_widget_get_can_focus(view))
		return;
	gtk_widget_set_can_focus(view, FALSE);
	g_set_weak_pointer(&t->unfocused, view);
}

static void
focus_now(
	Touch *t
){
	if (t->unfocused == NULL)
		return;
	gtk_widget_set_can_focus(t->unfocused, TRUE);
	g_clear_weak_pointer(&t->unfocused);
}

/* Held at (@x, @y): the word there, and what can be done with it. */
static void
view_hold(
	GtkTextView *view,
	gdouble      x,
	gdouble      y
){
	Touch *t = touch_of(GTK_WIDGET(view));
	GtkTextIter start;
	GtkTextIter end;
	gint bx;
	gint by;

	if (t != NULL)
		focus_now(t);
	gtk_widget_grab_focus(GTK_WIDGET(view));
	gtk_text_view_window_to_buffer_coords(view, GTK_TEXT_WINDOW_WIDGET, (gint)x, (gint)y, &bx, &by);
	/* FALSE beside the text: the nearest place in it, and no word */
	if (gtk_text_view_get_iter_at_location(view, &start, bx, by) &&
	    (gtk_text_iter_inside_word(&start) || gtk_text_iter_ends_word(&start)))
	{
		end = start;
		if (!gtk_text_iter_starts_word(&start))
			gtk_text_iter_backward_word_start(&start);
		if (!gtk_text_iter_ends_word(&end))
			gtk_text_iter_forward_word_end(&end);
		/* the cursor first: GTK hangs its handle to the left, the
		 * other to the right, and on a short word they would cover
		 * each other the other way round */
		gtk_text_buffer_select_range(gtk_text_view_get_buffer(view), &start, &end);
	}
	else
		gtk_text_buffer_place_cursor(gtk_text_view_get_buffer(view), &start);
	if (t != NULL)
		bar_show(t, GTK_WIDGET(view));
}

static void
on_view_hold(
	GtkGestureLongPress *gesture,
	gdouble              x,
	gdouble              y,
	gpointer             user_data
){
	(void)user_data;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	view_hold(GTK_TEXT_VIEW(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture))), x, y);
}

/* A tap placed the cursor (GTK's own): the focus, and the keyboard.  A
 * double tap selected a word: the bar for it. */
static void
on_view_tap(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	GtkWidget *view = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	Touch *t = touch_of(view);
	gboolean any;
	gboolean all;

	(void)user_data;
	if (!is_tap(gesture, x, y))
		return;
	if (!gtk_widget_has_focus(view))
		gtk_widget_grab_focus(view);
	if (n_press == 2 && t != NULL && has_selection(view, &any, &all))
		bar_show(t, view);
}

/* ── GTK's own menu for fingers ──────────────────────────────────────── */

/*
 * on_popover_show, on_text_children, no_gtk_menu:
 *
 * GtkText and GtkTextView have a small menu of icons for fingers, which
 * comes up a moment after one of their handles was touched: right over the
 * bar, so that a tap meant for Paste met that menu, or nothing.  It is a
 * new popover each time, a child of the text, and is closed as it opens.
 */
static void
on_popover_show(
	GtkWidget *popover,
	gpointer   user_data
){
	(void)user_data;
	/* the magnifier and the menu of a mouse are popovers there too */
	if (gtk_widget_has_css_class(popover, "touch-selection"))
		gtk_widget_set_visible(popover, FALSE);
}

static void
on_text_children(
	GListModel *children,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	guint i;

	(void)removed;
	(void)user_data;
	for (i = position; i < position + added; i++)
	{
		g_autoptr(GObject) child = g_list_model_get_item(children, i);

		/* it gets its style class only after this */
		if (GTK_IS_POPOVER(child))
			g_signal_connect_after(child, "show", G_CALLBACK(on_popover_show), NULL);
	}
}

static void
no_gtk_menu(
	GtkWidget *text
){
	GListModel *children = gtk_widget_observe_children(text);

	g_signal_connect(children, "items-changed", G_CALLBACK(on_text_children), NULL);
	g_object_set_data_full(G_OBJECT(text), "lattice-touch-children", children, g_object_unref);
}

/* ── making what is under the finger ready ───────────────────────────── */

/* A gesture of ours on @widget: fingers only. */
static void
add_ours(
	GtkWidget  *widget,
	GtkGesture *gesture
){
	gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(gesture), TRUE);
	g_object_set_data(G_OBJECT(gesture), DATA_OURS, GINT_TO_POINTER(1));
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(gesture));
}

static void
add_tap(
	GtkWidget *widget,
	GCallback  released
){
	GtkGesture *tap = gtk_gesture_click_new();
	graphene_point_t *start = g_new0(graphene_point_t, 1);

	g_object_set_data_full(G_OBJECT(tap), "lattice-start", start, g_free);
	g_signal_connect(tap, "pressed", G_CALLBACK(on_tap_pressed), start);
	g_signal_connect(tap, "released", released, NULL);
	add_ours(widget, tap);
}

static void
add_hold(
	GtkWidget *widget,
	GCallback  pressed
){
	GtkGesture *hold = gtk_gesture_long_press_new();

	g_signal_connect(hold, "pressed", pressed, NULL);
	add_ours(widget, hold);
}

/*
 * A row of Preferences that is a field (AdwEntryRow, AdwSpinRow) takes
 * every press on it for its text at once: the keyboard slid up under a
 * finger that had come to scroll.  With a finger it waits for a tap.
 */
static void
on_row_tap(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	GtkEditable *text = GTK_EDITABLE(row);

	(void)n_press;
	(void)user_data;
	if (!is_tap(gesture, x, y))
		return;
	/* the row's is a spin button's, whose is a GtkText */
	while (text != NULL && !GTK_IS_TEXT(text))
		text = gtk_editable_get_delegate(text);
	if (text == NULL)
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	gtk_text_grab_focus_without_selecting(GTK_TEXT(text));
}

/* ── numbers ─────────────────────────────────────────────────────────── */

/*
 * A GtkSpinButton takes a finger wherever it lands: its text turns the
 * number with an up or down swipe, its two buttons count at once, and all
 * of it asks for the keyboard.  Scrolling Preferences changed what was
 * under the finger.  With a finger its gestures are off: a tap on a button
 * counts one, a hold goes on counting, and the rest scrolls.
 */

/* One step of the number @button belongs to. */
static void
spin_step(
	GtkWidget *button
){
	GtkSpinButton *spin = GTK_SPIN_BUTTON(gtk_widget_get_parent(button));
	const gchar *icon = gtk_button_get_icon_name(GTK_BUTTON(button));

	/* what was typed counts first */
	gtk_spin_button_update(spin);
	gtk_spin_button_spin(spin, icon != NULL && strstr(icon, "increase") != NULL ? GTK_SPIN_STEP_FORWARD
	                                                                           : GTK_SPIN_STEP_BACKWARD, 0.0);
}

static void
on_spin_tap(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)n_press;
	(void)user_data;
	if (!is_tap(gesture, x, y))
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	spin_step(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)));
}

static gboolean
on_spin_repeat(
	gpointer gesture
){
	GtkWidget *button = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));

	/* let go, or at the end of the range (GTK greys the button then) */
	if (button == NULL || !gtk_gesture_is_active(GTK_GESTURE(gesture)) || !gtk_widget_is_sensitive(button))
		return G_SOURCE_REMOVE;
	spin_step(button);
	return G_SOURCE_CONTINUE;
}

static void
on_spin_hold(
	GtkGestureLongPress *gesture,
	gdouble              x,
	gdouble              y,
	gpointer             user_data
){
	(void)x;
	(void)y;
	(void)user_data;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	g_timeout_add_full(G_PRIORITY_DEFAULT, SPIN_REPEAT_MS, on_spin_repeat, g_object_ref(gesture), g_object_unref);
}

/*
 * own_gestures:
 *
 * @widget's own gestures (GTK's) off while a finger is on it, on again for
 * a mouse.  A controller with no phase gets no events.  For the
 * widgets make_ready() names only: the rest of GTK's take fingers well.
 */
static void
own_gestures(
	GtkWidget *widget,
	gboolean   on
){
	g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(widget);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(controllers); i++)
	{
		g_autoptr(GObject) controller = g_list_model_get_item(controllers, i);
		gpointer was = g_object_get_data(controller, DATA_PHASE);

		if (!GTK_IS_GESTURE(controller) || g_object_get_data(controller, DATA_OURS) != NULL)
			continue;
		if (!on && was == NULL)
		{
			/* + 1: the phase "none" is 0 */
			g_object_set_data(controller, DATA_PHASE, GINT_TO_POINTER(
			                      (gint)gtk_event_controller_get_propagation_phase(GTK_EVENT_CONTROLLER(controller)) + 1));
			gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(controller), GTK_PHASE_NONE);
		}
		else if (on && was != NULL)
		{
			gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(controller),
			                                           (GtkPropagationPhase)(GPOINTER_TO_INT(was) - 1));
			g_object_set_data(controller, DATA_PHASE, NULL);
		}
	}
}

/* GtkTextView keeps its gestures (they place the cursor, and show the
 * handles); only its drag is watched. */
static void
watch_view_drag(
	GtkWidget *view
){
	g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(view);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(controllers); i++)
	{
		g_autoptr(GObject) controller = g_list_model_get_item(controllers, i);

		if (GTK_IS_GESTURE_DRAG(controller) && g_object_get_data(controller, DATA_OURS) == NULL)
			g_signal_connect(controller, "update", G_CALLBACK(on_view_drag), NULL);
	}
}

/* The first finger on @widget adds what it needs. */
static void
make_ready(
	Touch     *t,
	GtkWidget *widget
){
	gboolean ready = g_object_get_data(G_OBJECT(widget), DATA_READY) != NULL;

	if (GTK_IS_LABEL(widget))
	{
		own_gestures(widget, FALSE);
		if (ready)
			return;
		add_tap(widget, G_CALLBACK(on_label_tap));
		add_hold(widget, G_CALLBACK(on_label_hold));
	}
	else if (GTK_IS_TEXT(widget))
	{
		GtkGesture *slide;

		own_gestures(widget, FALSE);
		if (ready)
			return;
		no_gtk_menu(widget);
		add_tap(widget, G_CALLBACK(on_text_tap));
		add_hold(widget, G_CALLBACK(on_text_hold));
		slide = gtk_gesture_drag_new();
		g_signal_connect(slide, "drag-update", G_CALLBACK(on_text_slide), NULL);
		add_ours(widget, slide);
		g_signal_connect_object(widget, "changed", G_CALLBACK(on_text_changed), widget, G_CONNECT_SWAPPED);
	}
	else if (GTK_IS_TEXT_VIEW(widget))
	{
		focus_later(t, widget);
		if (ready)
			return;
		watch_view_drag(widget);
		no_gtk_menu(widget);
		add_tap(widget, G_CALLBACK(on_view_tap));
		add_hold(widget, G_CALLBACK(on_view_hold));
		g_signal_connect_object(gtk_text_view_get_buffer(GTK_TEXT_VIEW(widget)), "changed",
		                        G_CALLBACK(on_text_changed), widget, 0);
	}
	else if (GTK_IS_SPIN_BUTTON(widget))
	{
		own_gestures(widget, FALSE);
		return;
	}
	else if (ADW_IS_PREFERENCES_ROW(widget) && GTK_IS_EDITABLE(widget))
	{
		own_gestures(widget, FALSE);
		if (ready)
			return;
		add_tap(widget, G_CALLBACK(on_row_tap));
	}
	else if (GTK_IS_BUTTON(widget) && GTK_IS_SPIN_BUTTON(gtk_widget_get_parent(widget)))
	{
		own_gestures(widget, FALSE);
		if (ready)
			return;
		add_tap(widget, G_CALLBACK(on_spin_tap));
		add_hold(widget, G_CALLBACK(on_spin_hold));
	}
	else
		return;
	g_object_set_data(G_OBJECT(widget), DATA_READY, GINT_TO_POINTER(1));
}

/*
 * keeps_focus, takes_focus:
 *
 * A pressed button takes the focus, and a list scrolls until the whole
 * row with the focus is in sight: the first tap on a button of a long
 * message moved the button away from under the finger, and did nothing
 * else.  So in a list a finger leaves the focus where it is, as on
 * Android everywhere; what is being typed keeps its keyboard as well.
 * (GtkRange asks nobody: it cannot have the focus at all.)  A mouse gets
 * each widget back as it was.
 */
static void
keeps_focus(
	GtkWidget *widget
){
	if (g_object_get_data(G_OBJECT(widget), DATA_FOCUS) != NULL || GTK_IS_TEXT(widget) || GTK_IS_TEXT_VIEW(widget))
		return;
	if (GTK_IS_RANGE(widget))
	{
		if (!gtk_widget_get_can_focus(widget))
			return;
		gtk_widget_set_can_focus(widget, FALSE);
	}
	else if (gtk_widget_get_focus_on_click(widget))
		gtk_widget_set_focus_on_click(widget, FALSE);
	else
		return;
	g_object_set_data(G_OBJECT(widget), DATA_FOCUS, GINT_TO_POINTER(1));
}

static void
takes_focus(
	GtkWidget *widget
){
	if (g_object_get_data(G_OBJECT(widget), DATA_FOCUS) == NULL)
		return;
	if (GTK_IS_RANGE(widget))
		gtk_widget_set_can_focus(widget, TRUE);
	else
		gtk_widget_set_focus_on_click(widget, TRUE);
	g_object_set_data(G_OBJECT(widget), DATA_FOCUS, NULL);
}

/* ── what a held button does ─────────────────────────────────────────── */

static gboolean
on_tip_done(
	gpointer user_data
){
	Touch *t = user_data;

	t->tip_id = 0;
	tip_close(t);
	return G_SOURCE_REMOVE;
}

/* @widget's tooltip, over it, without what is said for a mouse or a
 * keyboard.  FALSE without one. */
static gboolean
tip_show(
	Touch     *t,
	GtkWidget *widget
){
	const gchar *text = gtk_widget_get_tooltip_text(widget);
	g_autofree gchar *said = NULL;
	GdkRectangle area = { 0, 0, 1, 1 };
	GtkWidget *label;
	GtkWidget *tip;

	if (text == NULL || *text == '\0')
		return FALSE;
	said = lattice_gtk_text_for_touch(text);
	tip_close(t);
	label = gtk_label_new(said);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 32);
	area.width = MAX(gtk_widget_get_width(widget), 1);
	area.height = MAX(gtk_widget_get_height(widget), 1);
	tip = popover_over(widget, &area, label);
	if (tip == NULL)
		return FALSE;
	gtk_widget_add_css_class(tip, "lattice-touch-tip");
	/* the next touch is for what is behind it */
	gtk_widget_set_can_target(tip, FALSE);
	g_set_weak_pointer(&t->tip, tip);
	gtk_popover_popup(GTK_POPOVER(tip));
	t->tip_id = g_timeout_add(TIP_MS, on_tip_done, t);
	return TRUE;
}

/**
 * lattice_gtk_touch_tip_at:
 * @row: a message's row
 * @x: where it is held, in @row
 * @y: where it is held, in @row
 *
 * The small things of a message explain themselves in a tooltip: a
 * reaction, who read it, a lock.  Holding one says that; holding anything
 * else opens the message's menu.
 *
 * Returns: whether something was explained
 */
gboolean
lattice_gtk_touch_tip_at(
	GtkWidget *row,
	gdouble    x,
	gdouble    y
){
	Touch *t = touch_of(row);
	GtkWidget *w;

	if (t == NULL)
		return FALSE;
	for (w = gtk_widget_pick(row, x, y, GTK_PICK_DEFAULT); w != NULL && w != row; w = gtk_widget_get_parent(w))
		if (gtk_widget_get_tooltip_text(w) != NULL &&
		    (GTK_IS_IMAGE(w) || gtk_widget_has_css_class(w, "lattice-reaction") ||
		     gtk_widget_has_css_class(w, "lattice-receipts")))
		{
			lattice_gtk_emote_refresh_tip(w);
			return tip_show(t, w);
		}
	return FALSE;
}

/* Something held anywhere in the window that did nothing with it. */
static void
on_window_hold(
	GtkGestureLongPress *gesture,
	gdouble              x,
	gdouble              y,
	gpointer             user_data
){
	Touch *t = user_data;
	GdkEventSequence *sequence = gtk_gesture_single_get_current_sequence(GTK_GESTURE_SINGLE(gesture));
	GdkEvent *event = gtk_gesture_get_last_event(GTK_GESTURE(gesture), sequence);
	GtkWidget *w;

	(void)x;
	(void)y;
	/* from the event: a menu's button is on the menu's surface */
	for (w = event != NULL ? widget_at(event) : NULL; w != NULL; w = gtk_widget_get_parent(w))
		if (tip_show(t, w))
		{
			/* explained, not done: letting go presses nothing */
			gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
			return;
		}
}

/* ── the window sees every event first ───────────────────────────────── */

/*
 * The handles GTK draws under the cursor and at the ends of a selection
 * take every touch near them, wherever the field's own gestures are: its
 * window has a gesture for each, which claims what comes down on one.  So
 * holding a field where one types met the handle, and nothing came up.
 *
 *   tapped     the bar (Paste), or it goes if it was open
 *   again      the word there, as a double tap in the text does
 *   held       the same
 *   dragged    GTK moves the cursor or the selection; the bar for what is
 *              selected then
 */

/*
 * handles_look:
 *
 * With @sequence, whether a handle has that finger.  Without, the handles
 * are made to work in a dialog as well: an AdwDialog keeps its events from
 * whatever listens on the window with the usual limit, and so the handles
 * of a text in one were drawn and could not be moved.
 */
static gboolean
handles_look(
	Touch            *t,
	GdkEventSequence *sequence
){
	g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(t->window);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(controllers); i++)
	{
		g_autoptr(GObject) controller = g_list_model_get_item(controllers, i);

		if (!GTK_IS_GESTURE_DRAG(controller) ||
		    gtk_event_controller_get_propagation_phase(GTK_EVENT_CONTROLLER(controller)) != GTK_PHASE_CAPTURE)
			continue;
		if (sequence == NULL)
			gtk_event_controller_set_propagation_limit(GTK_EVENT_CONTROLLER(controller), GTK_LIMIT_NONE);
		else if (gtk_gesture_get_sequence_state(GTK_GESTURE(controller), sequence) == GTK_EVENT_SEQUENCE_CLAIMED)
			return TRUE;
	}
	return FALSE;
}

static gboolean
handle_has(
	Touch *t
){
	return t->sequence != NULL && handles_look(t, t->sequence);
}

/* The field of several lines being typed in (only those have handles: a
 * one-line field's gestures are ours), or NULL. */
static GtkWidget *
handled_field(
	Touch *t
){
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(t->window));

	return focus != NULL && GTK_IS_TEXT_VIEW(focus) ? focus : NULL;
}

/* The word where the finger came down in @view. */
static void
handle_hold(
	Touch     *t,
	GtkWidget *view
){
	graphene_point_t in = GRAPHENE_POINT_INIT((gfloat)t->down_x, (gfloat)t->down_y);
	graphene_point_t out;

	if (gtk_widget_compute_point(t->window, view, &in, &out))
		view_hold(GTK_TEXT_VIEW(view), out.x, out.y);
}

/* GTK puts the handles up when a finger lands, and again whenever they
 * were out of sight: looked at after each touch. */
static gboolean
on_handles_free(
	gpointer user_data
){
	Touch *t = user_data;

	t->free_id = 0;
	if (handled_field(t) != NULL)
		handles_look(t, NULL);
	return G_SOURCE_REMOVE;
}

static gboolean
on_handle_held(
	gpointer user_data
){
	Touch *t = user_data;
	GtkWidget *view = handled_field(t);

	t->held_id = 0;
	if (view == NULL || t->moved || !(t->on_handle || handle_has(t)))
		return G_SOURCE_REMOVE;
	t->held = TRUE;
	handle_hold(t, view);
	return G_SOURCE_REMOVE;
}

static gboolean
on_handle_done(
	gpointer user_data
){
	Touch *t = user_data;
	GtkWidget *view = t->handle_text;
	gint twice = 0;
	gboolean any;
	gboolean all;

	t->bar_id = 0;
	if (view == NULL)
		return G_SOURCE_REMOVE;
	g_clear_weak_pointer(&t->handle_text);
	g_object_get(gtk_widget_get_settings(view), "gtk-double-click-time", &twice, NULL);
	if (t->moved)
	{
		if (has_selection(view, &any, &all))
		{
			GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
			GtkTextIter start;
			GtkTextIter end;

			/* dragged past the other one: the cursor first again */
			(void)gtk_text_buffer_get_selection_bounds(buffer, &start, &end);
			gtk_text_buffer_select_range(buffer, &start, &end);
			bar_show(t, view);
		}
	}
	else if (t->down_us - t->before_us < (gint64)twice * 1000)
		handle_hold(t, view);
	else if (!t->had_bar)
		bar_show(t, view);
	return G_SOURCE_REMOVE;
}

/* The finger that came down, moved or left, for on_handle_held() and
 * on_handle_done(). */
static void
follow_finger(
	Touch    *t,
	GdkEvent *event
){
	GdkEventType type = gdk_event_get_event_type(event);
	GdkEventSequence *sequence = gdk_event_get_event_sequence(event);
	gint hold = 0;
	gdouble x = 0.0;
	gdouble y = 0.0;
	gdouble nx = 0.0;
	gdouble ny = 0.0;

	if ((type == GDK_TOUCH_END || type == GDK_TOUCH_CANCEL) && t->free_id == 0)
		t->free_id = g_idle_add(on_handles_free, t);
	if (!gdk_event_get_position(event, &x, &y))
		return;
	gtk_native_get_surface_transform(GTK_NATIVE(t->window), &nx, &ny);
	x -= nx;
	y -= ny;
	if (type == GDK_TOUCH_BEGIN)
	{
		g_clear_handle_id(&t->held_id, g_source_remove);
		t->before_us = t->down_us;
		t->down_us = g_get_monotonic_time();
		t->sequence = sequence;
		t->down_x = x;
		t->down_y = y;
		t->had_bar = t->bar != NULL;
		t->moved = FALSE;
		t->held = FALSE;
		/* the handle's gesture runs before this or after it */
		t->on_handle = handle_has(t);
		/* on a menu, a menu's: the handles are the window's */
		if (gdk_event_get_surface(event) != gtk_native_get_surface(GTK_NATIVE(t->window)) || handled_field(t) == NULL)
			return;
		g_object_get(gtk_widget_get_settings(t->window), "gtk-long-press-time", &hold, NULL);
		t->held_id = g_timeout_add((guint)MAX(hold, 1), on_handle_held, t);
	}
	else if (sequence != t->sequence)
		return;
	else if (type == GDK_TOUCH_UPDATE)
	{
		t->on_handle = t->on_handle || handle_has(t);
		if (gtk_drag_check_threshold(t->window, (gint)t->down_x, (gint)t->down_y, (gint)x, (gint)y))
			t->moved = TRUE;
	}
	else
	{
		g_clear_handle_id(&t->held_id, g_source_remove);
		if (type == GDK_TOUCH_END && !t->held && handled_field(t) != NULL && t->bar_id == 0 &&
		    (t->on_handle || handle_has(t)))
		{
			g_set_weak_pointer(&t->handle_text, handled_field(t));
			t->bar_id = g_idle_add(on_handle_done, t);
		}
	}
}

/* ── typing on the on-screen keyboard ────────────────────────────────── */

/*
 * Android's keyboard types into the field that asked for it last, whatever
 * has the focus now; only its Backspace is a key, and goes to the focus.
 *
 * GTK's fields start the keyboard's input anew after every Backspace, and
 * a keyboard whose key is held then lets go of it: one character went, not
 * the word.  Nothing has to start anew when no text is being composed, so
 * the two handlers below delete what GTK would have and leave the keyboard
 * alone; what is not that simple they leave to GTK.
 */
static void
on_preedit(
	GtkWidget   *field,
	const gchar *preedit,
	gpointer     user_data
){
	(void)user_data;
	g_object_set_data(G_OBJECT(field), DATA_PREEDIT, GINT_TO_POINTER(preedit != NULL && *preedit != '\0'));
}

static void
on_view_backspace(
	GtkTextView *view,
	gpointer     user_data
){
	GtkTextBuffer *buffer = gtk_text_view_get_buffer(view);
	GtkTextMark *cursor = gtk_text_buffer_get_insert(buffer);
	gboolean editable = gtk_text_view_get_editable(view);
	GtkTextIter at;

	(void)user_data;
	if (g_object_get_data(G_OBJECT(view), DATA_PREEDIT) != NULL)
		return;
	if (!gtk_text_buffer_delete_selection(buffer, TRUE, editable))
	{
		gtk_text_buffer_get_iter_at_mark(buffer, &at, cursor);
		if (!gtk_text_buffer_backspace(buffer, &at, TRUE, editable))
			return;
		gtk_text_view_scroll_mark_onscreen(view, cursor);
	}
	g_signal_stop_emission_by_name(view, "backspace");
}

/* Where the character (all that is drawn as one) before @at begins, or -1:
 * only a part of it is to go. */
static gint
before(
	GtkText *text,
	gint     at
){
	const gchar *all = gtk_editable_get_text(GTK_EDITABLE(text));
	g_autofree PangoLogAttr *attrs = NULL;
	glong n = g_utf8_strlen(all, -1);
	gint from = at - 1;

	/* dots are deleted one by one */
	if (!gtk_text_get_visibility(text))
		return from;
	attrs = g_new0(PangoLogAttr, (gsize)n + 1);
	pango_get_log_attrs(all, -1, -1, NULL, attrs, (gint)n + 1);
	while (from > 0 && !attrs[from].is_cursor_position)
		from--;
	if (attrs[at].backspace_deletes_character)
	{
		g_autofree gchar *cluster = g_utf8_substring(all, from, at);
		g_autofree gchar *parts = g_utf8_normalize(cluster, -1, G_NORMALIZE_NFD);

		if (parts == NULL || g_utf8_strlen(parts, -1) > 1)
			return -1;
	}
	return from;
}

static void
on_text_backspace(
	GtkText  *text,
	gpointer  user_data
){
	GtkEditable *field = GTK_EDITABLE(text);
	gint at = gtk_editable_get_position(field);
	gint from;

	(void)user_data;
	if (!gtk_editable_get_editable(field) || g_object_get_data(G_OBJECT(text), DATA_PREEDIT) != NULL)
		return;
	if (gtk_editable_get_selection_bounds(field, NULL, NULL))
		gtk_editable_delete_selection(field);
	else
	{
		from = at > 0 ? before(text, at) : -1;
		if (from < 0)
			return;
		gtk_editable_delete_text(field, from, at);
	}
	g_signal_stop_emission_by_name(text, "backspace");
}

/* The focus moved: a field that has it is where the keyboard types. */
static void
on_focus_moved(
	GtkWidget  *window,
	GParamSpec *pspec,
	gpointer    user_data
){
	Touch *t = user_data;
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(window));

	(void)pspec;
	if (focus == NULL || !(GTK_IS_TEXT_VIEW(focus) || GTK_IS_TEXT(focus)))
		return;
	g_set_weak_pointer(&t->text, focus);
	if (g_object_get_data(G_OBJECT(focus), DATA_TYPED) != NULL)
		return;
	g_object_set_data(G_OBJECT(focus), DATA_TYPED, GINT_TO_POINTER(1));
	g_signal_connect(focus, "preedit-changed", G_CALLBACK(on_preedit), NULL);
	g_signal_connect(focus, "backspace",
	                 GTK_IS_TEXT(focus) ? G_CALLBACK(on_text_backspace) : G_CALLBACK(on_view_backspace), NULL);
}

static gboolean
keyboard_is_up(
	Touch *t
){
	return t->full_height > 0 && t->height <= t->full_height - KEYBOARD_MIN_PX;
}

/*
 * focus_back:
 *
 * The keyboard is up and types into a field that has lost the focus: to a
 * button, or because the keyboard was away (on_window_layout()).  Without
 * this there was no cursor, and Backspace did nothing.  Not while a menu or
 * a dialog has the focus.
 *
 * Returns: whether the field got it back
 */
static gboolean
focus_back(
	Touch *t
){
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(t->window));

	if (t->text == NULL || !keyboard_is_up(t) || !gtk_widget_get_mapped(t->text) ||
	    !gtk_widget_is_sensitive(t->text) || gtk_widget_get_root(t->text) != GTK_ROOT(t->window))
		return FALSE;
	if (focus != NULL &&
	    (GTK_IS_TEXT_VIEW(focus) || GTK_IS_TEXT(focus) ||
	     gtk_widget_get_ancestor(focus, GTK_TYPE_POPOVER) != gtk_widget_get_ancestor(t->text, GTK_TYPE_POPOVER) ||
	     gtk_widget_get_ancestor(focus, ADW_TYPE_DIALOG) != gtk_widget_get_ancestor(t->text, ADW_TYPE_DIALOG)))
		return FALSE;
	/* a field of one line would select all it has */
	return GTK_IS_TEXT(t->text) ? gtk_text_grab_focus_without_selecting(GTK_TEXT(t->text))
	                            : gtk_widget_grab_focus(t->text);
}

static gboolean
on_keyboard_back(
	gpointer user_data
){
	Touch *t = user_data;

	t->return_id = 0;
	focus_back(t);
	return G_SOURCE_REMOVE;
}

static gboolean
on_window_event(
	GtkEventControllerLegacy *controller,
	GdkEvent                 *event,
	gpointer                  user_data
){
	Touch *t = user_data;
	GdkEventType type = gdk_event_get_event_type(event);
	GtkWidget *found;
	GtkWidget *list;
	GtkWidget *frame = NULL;
	GtkWidget *w;

	(void)controller;
	if (type != GDK_TOUCH_UPDATE)
		focus_now(t);
	if (type == GDK_TOUCH_BEGIN || type == GDK_TOUCH_UPDATE || type == GDK_TOUCH_END || type == GDK_TOUCH_CANCEL)
		follow_finger(t, event);
	if (type == GDK_TOUCH_BEGIN)
	{
		found = widget_at(event);
		tip_close(t);
		/* touched anywhere else, the bar goes */
		if (t->bar != NULL && (found == NULL || (found != t->bar && !gtk_widget_is_ancestor(found, t->bar))))
		{
			GtkWidget *text = t->bar_text;

			if (text != NULL && GTK_IS_LABEL(text))
				gtk_label_select_region(GTK_LABEL(text), 0, 0);
			bar_close(t);
		}
		list = found != NULL ? gtk_widget_get_ancestor(found, GTK_TYPE_LIST_BASE) : NULL;
		for (w = found; w != NULL; w = gtk_widget_get_parent(w))
		{
			make_ready(t, w);
			if (list != NULL && gtk_widget_is_ancestor(w, list))
				keeps_focus(w);
			/* the frame of a field takes every press that is left, and
			 * its text is asked after it only when that let go of it */
			if (GTK_IS_TEXT(w))
				frame = gtk_widget_get_parent(w);
			if (frame != NULL && w == frame && (GTK_IS_ENTRY(w) || GTK_IS_SEARCH_ENTRY(w) || GTK_IS_PASSWORD_ENTRY(w)))
				own_gestures(w, FALSE);
		}
	}
	else if (type == GDK_BUTTON_PRESS)
	{
		/* a mouse: the label or the field as GTK made it */
		tip_close(t);
		found = widget_at(event);
		if (t->bar != NULL && (found == NULL || (found != t->bar && !gtk_widget_is_ancestor(found, t->bar))))
			bar_close(t);
		for (w = found; w != NULL; w = gtk_widget_get_parent(w))
		{
			own_gestures(w, TRUE);
			takes_focus(w);
		}
	}
	else if (type == GDK_KEY_PRESS && gdk_key_event_get_keyval(event) == GDK_KEY_Back && lattice_gtk_is_touch() &&
	         t->window == t->backend->window)
		return lattice_gtk_touch_back(t->backend);
	else if (type == GDK_KEY_PRESS && gdk_key_event_get_keyval(event) == GDK_KEY_BackSpace && lattice_gtk_is_touch() &&
	         focus_back(t))
	{
		/* this one was on its way to what had the focus */
		g_signal_emit_by_name(t->text, "backspace");
		return GDK_EVENT_STOP;
	}
	return GDK_EVENT_PROPAGATE;
}

/* ── the on-screen keyboard ──────────────────────────────────────────── */

/* The first list or button in @widget that can have the focus. */
static GtkWidget *
find_scroller(
	GtkWidget *widget
){
	GtkWidget *child;

	if (GTK_IS_SCROLLED_WINDOW(widget))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = find_scroller(child);

		if (found != NULL)
			return found;
	}
	return NULL;
}

static void
on_chooser_shown(
	GtkWidget *chooser,
	gpointer   user_data
){
	GtkWidget *scroller = find_scroller(chooser);

	(void)user_data;
	if (scroller != NULL)
		gtk_widget_child_focus(scroller, GTK_DIR_TAB_FORWARD);
}

/**
 * lattice_gtk_touch_browse_first:
 * @chooser: a popover with a search field over something to pick from (the
 *   emoji chooser)
 *
 * In the touch layout @chooser opens on what there is to pick, not in its
 * search: the keyboard would cover half of it.  A tap in the search types.
 */
void
lattice_gtk_touch_browse_first(
	GtkWidget *chooser
){
	if (lattice_gtk_is_touch())
		g_signal_connect_after(chooser, "show", G_CALLBACK(on_chooser_shown), NULL);
}

/*
 * on_window_layout:
 *
 * The keyboard went (the window is as high again as it was, and as wide):
 * the reader put it away, so the field gives up the focus.  It would
 * otherwise get it back from every menu and dialog that closes, and the
 * keyboard would slide up with it.  When the keyboard comes up without
 * being asked, as Android brings it back with the app, so does the focus.
 */
static void
on_window_layout(
	GdkSurface *surface,
	gint        width,
	gint        height,
	gpointer    user_data
){
	Touch *t = user_data;
	GtkWidget *focus;

	(void)surface;
	height -= t->pretended;
	if (width != t->width)
	{
		t->width = width;
		t->full_height = height;
	}
	else if (height != t->height)
	{
		/* what the bar and the explanation point at moved */
		tip_close(t);
		if (t->place_id == 0 && (t->bar != NULL || height < t->height))
			t->place_id = g_idle_add(on_window_settled, t);
		if (height >= t->full_height && t->height <= height - KEYBOARD_MIN_PX)
		{
			focus = gtk_root_get_focus(GTK_ROOT(t->window));
			bar_close(t);
			if (focus != NULL && (GTK_IS_TEXT_VIEW(focus) || GTK_IS_TEXT(focus)))
				gtk_root_set_focus(GTK_ROOT(t->window), NULL);
		}
		t->full_height = MAX(t->full_height, height);
	}
	t->height = height;
	if (t->text != NULL && t->return_id == 0 && keyboard_is_up(t))
		t->return_id = g_idle_add(on_keyboard_back, t);
}

/**
 * lattice_gtk_touch_pretend_keyboard:
 * @self: the backend, its window on show
 * @height: what the keyboard takes of the window, in pixels; 0: it goes
 *
 * For tests: what the window does when the on-screen keyboard comes and
 * goes.  Nothing is drawn or laid out differently.
 */
void
lattice_gtk_touch_pretend_keyboard(
	LatticeGtkBackend *self,
	gint               height
){
	Touch *t = g_object_get_data(G_OBJECT(self->window), "lattice-touch");
	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(self->window));

	if (t == NULL || surface == NULL)
		return;
	t->pretended = height;
	on_window_layout(surface, gdk_surface_get_width(surface), gdk_surface_get_height(surface), t);
}

/**
 * lattice_gtk_touch_keyboard_up:
 * @self: the backend
 *
 * Whether the on-screen keyboard takes part of the window's height.  Known
 * in the touch layout only; a keyboard that is plugged in, or any on a
 * desktop, leaves the window as it is.
 *
 * Returns: whether it is up
 */
gboolean
lattice_gtk_touch_keyboard_up(
	LatticeGtkBackend *self
){
	Touch *t = self->window != NULL ? g_object_get_data(G_OBJECT(self->window), "lattice-touch") : NULL;

	return t != NULL && keyboard_is_up(t);
}

/* ── each window ─────────────────────────────────────────────────────── */

static void
touch_free(
	gpointer data
){
	Touch *t = data;

	g_clear_handle_id(&t->tip_id, g_source_remove);
	g_clear_handle_id(&t->bar_id, g_source_remove);
	g_clear_handle_id(&t->held_id, g_source_remove);
	g_clear_handle_id(&t->place_id, g_source_remove);
	g_clear_handle_id(&t->free_id, g_source_remove);
	g_clear_handle_id(&t->return_id, g_source_remove);
	g_clear_weak_pointer(&t->bar);
	g_clear_weak_pointer(&t->bar_text);
	g_clear_weak_pointer(&t->tip);
	g_clear_weak_pointer(&t->handle_text);
	g_clear_weak_pointer(&t->unfocused);
	g_clear_weak_pointer(&t->text);
	g_free(t);
}

/* The window goes: its popovers first, their parents warn otherwise. */
static void
on_window_destroy(
	GtkWidget *window,
	gpointer   user_data
){
	Touch *t = user_data;
	GtkWidget *bar = t->bar;
	GtkWidget *tip = t->tip;

	(void)window;
	g_clear_handle_id(&t->tip_id, g_source_remove);
	g_clear_handle_id(&t->bar_id, g_source_remove);
	g_clear_handle_id(&t->held_id, g_source_remove);
	g_clear_handle_id(&t->place_id, g_source_remove);
	g_clear_handle_id(&t->free_id, g_source_remove);
	g_clear_handle_id(&t->return_id, g_source_remove);
	if (bar != NULL && gtk_widget_get_parent(bar) != NULL)
		gtk_widget_unparent(bar);
	if (tip != NULL && gtk_widget_get_parent(tip) != NULL)
		gtk_widget_unparent(tip);
}

static void
on_window_realize(
	GtkWidget *window,
	gpointer   user_data
){
	g_signal_connect(gtk_native_get_surface(GTK_NATIVE(window)), "layout", G_CALLBACK(on_window_layout), user_data);
}

static void
on_window_unrealize(
	GtkWidget *window,
	gpointer   user_data
){
	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(window));

	if (surface != NULL)
		g_signal_handlers_disconnect_by_func(surface, G_CALLBACK(on_window_layout), user_data);
}

static void
attach(
	LatticeGtkBackend *self,
	GtkWidget         *window
){
	GtkEventController *events;
	GtkGesture *hold;
	Touch *t;

	if (g_object_get_data(G_OBJECT(window), "lattice-touch") != NULL)
		return;
	t = g_new0(Touch, 1);
	t->backend = self;
	t->window = window;
	g_object_set_data_full(G_OBJECT(window), "lattice-touch", t, touch_free);
	events = gtk_event_controller_legacy_new();
	gtk_event_controller_set_propagation_phase(events, GTK_PHASE_CAPTURE);
	/* what is in a dialog and in a menu as well */
	gtk_event_controller_set_propagation_limit(events, GTK_LIMIT_NONE);
	g_signal_connect(events, "event", G_CALLBACK(on_window_event), t);
	gtk_widget_add_controller(window, events);
	hold = gtk_gesture_long_press_new();
	gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(hold), TRUE);
	gtk_event_controller_set_propagation_limit(GTK_EVENT_CONTROLLER(hold), GTK_LIMIT_NONE);
	g_signal_connect(hold, "pressed", G_CALLBACK(on_window_hold), t);
	gtk_widget_add_controller(window, GTK_EVENT_CONTROLLER(hold));
	g_signal_connect(window, "destroy", G_CALLBACK(on_window_destroy), t);
	if (lattice_gtk_is_touch())
	{
		gtk_widget_add_css_class(window, "lattice-touch");
		g_signal_connect(window, "realize", G_CALLBACK(on_window_realize), t);
		g_signal_connect(window, "unrealize", G_CALLBACK(on_window_unrealize), t);
		g_signal_connect(window, "notify::focus-widget", G_CALLBACK(on_focus_moved), t);
		if (gtk_widget_get_realized(window))
			on_window_realize(window, t);
	}
}

static void
on_toplevels_changed(
	GListModel *toplevels,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	guint i;

	(void)removed;
	for (i = position; i < position + added; i++)
	{
		g_autoptr(GtkWidget) window = g_list_model_get_item(toplevels, i);

		if (GTK_IS_WINDOW(window))
			attach(user_data, window);
	}
}

/**
 * lattice_gtk_touch_init:
 * @self: the backend, before its window is made
 *
 * Every window from now on (the main one, a game's, a video's) takes
 * fingers as this file says.
 */
void
lattice_gtk_touch_init(
	LatticeGtkBackend *self
){
	GListModel *toplevels = gtk_window_get_toplevels();

	self->touch_windows_id = g_signal_connect(toplevels, "items-changed", G_CALLBACK(on_toplevels_changed), self);
	on_toplevels_changed(toplevels, 0, 0, g_list_model_get_n_items(toplevels), self);
}

/**
 * lattice_gtk_touch_stop:
 * @self: the backend
 */
void
lattice_gtk_touch_stop(
	LatticeGtkBackend *self
){
	g_clear_signal_handler(&self->touch_windows_id, gtk_window_get_toplevels());
}

/* ── the reader's own scrolling ──────────────────────────────────────── */

typedef struct
{
	LatticeGtkTouchScrollFunc func;
	gpointer                  data;
	gdouble                   start;       /* where the finger landed */
	gboolean                  down;        /* it is on the view */
	gint64                    fling_step;  /* until when the next step still belongs to it */
	gint64                    fling_end;
} Follow;

static gboolean
on_follow_event(
	GtkEventControllerLegacy *controller,
	GdkEvent                 *event,
	gpointer                  user_data
){
	Follow *f = user_data;
	gdouble x;
	gdouble y;
	gint64 now;

	(void)controller;
	if (!event_is_touch(event))
		return GDK_EVENT_PROPAGATE;
	now = g_get_monotonic_time();
	switch (gdk_event_get_event_type(event))
	{
	case GDK_TOUCH_BEGIN:
		if (gdk_event_get_position(event, &x, &y))
			f->start = y;
		f->down = TRUE;
		f->fling_end = 0;
		break;
	case GDK_TOUCH_UPDATE:
		if (f->down && gdk_event_get_position(event, &x, &y))
			f->func(y - f->start, f->data);
		break;
	default:
		if (!f->down)
			break;
		f->down = FALSE;
		f->fling_step = now + FLING_STEP_US;
		f->fling_end = now + FLING_MAX_US;
		break;
	}
	return GDK_EVENT_PROPAGATE;
}

/* The view moves on after the finger left: still the reader's. */
static void
on_follow_value(
	GtkAdjustment *adj,
	gpointer       user_data
){
	Follow *f = g_object_get_data(G_OBJECT(user_data), "lattice-follow");
	gint64 now;

	(void)adj;
	if (f == NULL || f->down || f->fling_end == 0)
		return;
	now = g_get_monotonic_time();
	if (now > f->fling_step || now > f->fling_end)
	{
		f->fling_end = 0;
		return;
	}
	f->fling_step = now + FLING_STEP_US;
	f->func(0.0, f->data);
}

/**
 * lattice_gtk_touch_follow_scroll:
 * @scroller: a scrolled window that tells the reader's scrolling from its
 *   own
 * @func: called as a finger moves on it, and for as long as it goes on
 *   moving afterwards; before the value changes, if this is called before
 *   "value-changed" of its adjustment is connected
 * @data: for @func
 */
void
lattice_gtk_touch_follow_scroll(
	GtkWidget                 *scroller,
	LatticeGtkTouchScrollFunc  func,
	gpointer                   data
){
	GtkEventController *events = gtk_event_controller_legacy_new();
	Follow *f = g_new0(Follow, 1);

	f->func = func;
	f->data = data;
	g_object_set_data_full(G_OBJECT(events), "lattice-follow", f, g_free);
	g_object_set_data(G_OBJECT(scroller), "lattice-touch-follow", f);   /* it lives as long as @events */
	gtk_event_controller_set_propagation_phase(events, GTK_PHASE_CAPTURE);
	g_signal_connect(events, "event", G_CALLBACK(on_follow_event), f);
	g_signal_connect_object(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), "value-changed",
	                        G_CALLBACK(on_follow_value), events, 0);
	gtk_widget_add_controller(scroller, events);
}

/**
 * lattice_gtk_touch_stop_glide:
 * @scroller: a scrolled window given to lattice_gtk_touch_follow_scroll()
 *
 * Something else places the view now (jump to latest, a message that was
 * searched for): GTK's own glide after a flick ends.  It sets the value at
 * every frame, for two seconds and more, from where the finger left it: a
 * jump meanwhile was undone at the next frame.  Not while a finger is on
 * the view.
 *
 * Returns: whether the view was gliding after a finger
 */
gboolean
lattice_gtk_touch_stop_glide(
	GtkWidget *scroller
){
	Follow *f = g_object_get_data(G_OBJECT(scroller), "lattice-touch-follow");
	GtkScrolledWindow *window = GTK_SCROLLED_WINDOW(scroller);
	gboolean gliding;

	if (f == NULL || f->down)
		return FALSE;
	gliding = f->fling_end != 0;
	/* what comes next is not the reader's scrolling */
	f->fling_end = 0;
	if (gtk_scrolled_window_get_kinetic_scrolling(window))
	{
		/* GTK has no call for it: switched off, it lets go of the glide */
		gtk_scrolled_window_set_kinetic_scrolling(window, FALSE);
		gtk_scrolled_window_set_kinetic_scrolling(window, TRUE);
	}
	return gliding;
}

/* ── menus on a small screen ─────────────────────────────────────────── */

/**
 * lattice_gtk_touch_menu_child:
 * @window: the window the menu opens in
 * @menu: (transfer floating): a popover menu's content
 *
 * Fingers need higher entries, and a phone on its side (or with its
 * keyboard up) has little height: in the touch layout a long menu scrolls.
 * Elsewhere one scrolls that is higher than the screen (a room's, for who
 * has many spaces or groups).
 * In every layout the items keep the usual 6 px from the menu's edge.
 *
 * Returns: (transfer floating): what to give the popover: @menu, or a
 *   scrolled window with it
 */
GtkWidget *
lattice_gtk_touch_menu_child(
	GtkWidget *window,
	GtkWidget *menu
){
	GtkWidget *scroller;
	gint height;

	/* libadwaita keeps the items of its own menus off the edge, not those
	 * of a plain box: the CSS does it for this class */
	gtk_widget_add_css_class(menu, "lattice-menu-box");
	if (window == NULL)
		return menu;
	if (lattice_gtk_is_touch())
		height = gtk_widget_get_height(window);
	else
	{
		GdkSurface *surface = gtk_widget_get_mapped(window) ? gtk_native_get_surface(GTK_NATIVE(window)) : NULL;
		GdkMonitor *monitor = surface != NULL
		                      ? gdk_display_get_monitor_at_surface(gtk_widget_get_display(window), surface) : NULL;
		GdkRectangle screen;
		gint natural = 0;

		if (monitor == NULL)
			return menu;
		gdk_monitor_get_geometry(monitor, &screen);
		height = screen.height;
		gtk_widget_measure(menu, GTK_ORIENTATION_VERTICAL, -1, NULL, &natural, NULL, NULL);
		if (natural <= height - 48)
			return menu;
	}
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), MAX(height - 48, 160));
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), menu);
	return scroller;
}

/* ── Back ────────────────────────────────────────────────────────────── */

/* The innermost open menu (any popover but the explanation of a button). */
static GtkWidget *
open_menu(
	GtkWidget *widget
){
	GtkWidget *child;
	GtkWidget *found;

	for (child = gtk_widget_get_last_child(widget); child != NULL; child = gtk_widget_get_prev_sibling(child))
	{
		if (!gtk_widget_get_mapped(child))
			continue;
		found = open_menu(child);
		if (found != NULL)
			return found;
	}
	return GTK_IS_POPOVER(widget) && !gtk_widget_has_css_class(widget, "lattice-touch-tip") ? widget : NULL;
}

/* The navigation view in @widget that shows a page to go back from. */
static AdwNavigationView *
open_subpage(
	GtkWidget *widget
){
	GtkWidget *child;

	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		AdwNavigationView *found = gtk_widget_get_mapped(child) ? open_subpage(child) : NULL;

		if (found != NULL)
			return found;
	}
	if (!ADW_IS_NAVIGATION_VIEW(widget))
		return NULL;
	return adw_navigation_view_get_previous_page(ADW_NAVIGATION_VIEW(widget),
	                                             adw_navigation_view_get_visible_page(ADW_NAVIGATION_VIEW(widget))) != NULL
	       ? ADW_NAVIGATION_VIEW(widget) : NULL;
}

/**
 * lattice_gtk_touch_back:
 * @self: the backend
 *
 * One step back: the text bar, a menu, a prompt, a dialog's page, a dialog, the pane
 * beside the conversation, then from the conversation to the room list.
 *
 * Returns: %FALSE when there is nothing to go back from (the app then goes
 *   to the background)
 */
gboolean
lattice_gtk_touch_back(
	LatticeGtkBackend *self
){
	Touch *t = g_object_get_data(G_OBJECT(self->window), "lattice-touch");
	AdwDialog *dialog;
	GtkWidget *menu;

	if (t != NULL && t->bar != NULL)
	{
		bar_close(t);
		return TRUE;
	}
	menu = open_menu(self->window);
	if (menu != NULL)
	{
		gtk_popover_popdown(GTK_POPOVER(menu));
		return TRUE;
	}
	if (self->minibuffer != NULL && lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
	{
		lattice_minibuffer_cancel(self->minibuffer);
		return TRUE;
	}
	dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
	if (dialog != NULL)
	{
		AdwNavigationView *pages = open_subpage(GTK_WIDGET(dialog));

		if (pages == NULL || !adw_navigation_view_pop(pages))
			adw_dialog_close(dialog);
		return TRUE;
	}
	/* behind the lock there is nothing to go back to */
	if (lattice_gtk_is_locked(self))
		return FALSE;
	if (lattice_gtk_threads_showing(self))
	{
		lattice_gtk_threads_close(self);
		return TRUE;
	}
	if (adw_overlay_split_view_get_collapsed(self->split) && !adw_overlay_split_view_get_show_sidebar(self->split))
	{
		adw_overlay_split_view_set_show_sidebar(self->split, TRUE);
		return TRUE;
	}
	return FALSE;
}
