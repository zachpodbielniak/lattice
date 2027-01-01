/* lattice-gtk-document.c - the pages of a PDF, one below the other
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The pages of a #LatticeDocument as pictures in a scrolled window.  Every
 * page has its place from the start (its shape is known), and only those on
 * the screen and next to it are drawn, one after the other; pages that are
 * far away give their pixels back.  The buttons in the dialog's header, a
 * pinch, and Ctrl with the wheel make them larger, which scrolls sideways
 * too.
 */

#include "lattice-gtk-private.h"

#define PAGE_WIDTH   (900)   /* the widest at 100 % */
#define PAGE_GAP     (12)
#define ZOOM_MIN     (0.5)
#define ZOOM_MAX     (4.0)
#define KEEP_PAGES   (4)     /* drawn pages kept on each side */

typedef struct
{
	GtkWidget *bin;
	GtkWidget *picture;
	guint      drawn;      /* the width asked for, 0: not drawn */
	gboolean   failed;
} Page;

typedef struct
{
	LatticeDocument *document;
	GtkWidget       *scroller;
	GtkWidget       *box;
	GArray          *pages;
	GCancellable    *cancellable;
	gdouble          zoom;
	gdouble          pinch;      /* the zoom a pinch began at */
	gdouble          place;      /* where the middle was before a zoom, or -1 */
	gint             fit;        /* the width of a page at 100 % */
	gboolean         drawing;
	guint            update_id;
} View;

static void update(View *view);

static void
view_free(
	gpointer data
){
	View *view = data;

	g_cancellable_cancel(view->cancellable);
	g_object_unref(view->cancellable);
	g_clear_handle_id(&view->update_id, g_source_remove);
	g_object_unref(view->document);
	g_array_unref(view->pages);
	g_free(view);
}

static gboolean
on_update(
	gpointer user_data
){
	View *view = user_data;

	view->update_id = 0;
	update(view);
	return G_SOURCE_REMOVE;
}

/* Not from inside an allocation, and once for many changes. */
static void
update_soon(
	View *view
){
	if (view->update_id == 0)
		view->update_id = g_idle_add(on_update, view);
}

/* Every page's shape at the width and zoom there is. */
static void
shape_pages(
	View *view
){
	guint i;

	for (i = 0; i < view->pages->len; i++)
	{
		gint width = MAX(40, (gint)(view->fit * view->zoom));

		lattice_gtk_size_bin_set_shape(LATTICE_GTK_SIZE_BIN(g_array_index(view->pages, Page, i).bin), width, width,
		                               lattice_document_get_page_ratio(view->document, i));
	}
}

typedef struct
{
	GtkWidget *scroller; /* ref: the view belongs to it */
	guint      page;
} Drawing;

static void
on_drawn(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Drawing *drawing = user_data;
	g_autoptr(GtkWidget) scroller = drawing->scroller;
	guint n = drawing->page;
	View *view = g_object_get_data(G_OBJECT(scroller), "lattice-document");
	g_autoptr(GBytes) pixels = NULL;
	g_autoptr(GError) error = NULL;
	Page *page;
	guint width;
	guint height;

	g_free(drawing);
	pixels = lattice_document_render_page_finish(LATTICE_DOCUMENT(source), result, &width, &height, &error);
	if (view == NULL || g_cancellable_is_cancelled(view->cancellable))
		return;
	view->drawing = FALSE;
	page = &g_array_index(view->pages, Page, n);
	if (pixels != NULL)
	{
		g_autoptr(GdkTexture) texture = gdk_memory_texture_new((gint)width, (gint)height, GDK_MEMORY_R8G8B8A8, pixels,
		                                                       (gsize)width * 4);

		gtk_picture_set_paintable(GTK_PICTURE(page->picture), GDK_PAINTABLE(texture));
	}
	else
	{
		/* not asked for again */
		page->failed = TRUE;
		gtk_widget_set_tooltip_text(page->picture, error->message);
	}
	update_soon(view);
}

/*
 * update:
 *
 * Draws the first page on the screen that is not drawn at its size, else
 * one next to it, and forgets those far away.
 */
static void
update(
	View *view
){
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(view->scroller));
	gdouble top = gtk_adjustment_get_value(adj);
	gdouble bottom = top + gtk_adjustment_get_page_size(adj);
	gint room = gtk_widget_get_width(view->scroller) - 2 * PAGE_GAP;
	gint first = -1;
	gint last = -1;
	gint next = -1;
	gint i;

	if (room <= 0 || !gtk_widget_get_mapped(view->scroller))
		return;
	if (view->fit != MIN(room, PAGE_WIDTH))
	{
		view->fit = MIN(room, PAGE_WIDTH);
		shape_pages(view);
		update_soon(view);
		return;
	}
	/* a zoom keeps what is in the middle there */
	if (view->place >= 0.0)
	{
		gdouble want = view->place * gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj) / 2;

		view->place = -1.0;
		gtk_adjustment_set_value(adj, want);
		update_soon(view);
		return;
	}
	for (i = 0; i < (gint)view->pages->len; i++)
	{
		graphene_rect_t at;

		if (!gtk_widget_compute_bounds(g_array_index(view->pages, Page, i).bin, view->box, &at))
			continue;
		if (at.origin.y + at.size.height < top)
			continue;
		if (at.origin.y > bottom)
			break;
		if (first < 0)
			first = i;
		last = i;
	}
	if (first < 0)
		return;
	for (i = 0; i < (gint)view->pages->len; i++)
	{
		Page *page = &g_array_index(view->pages, Page, i);

		if (page->drawn != 0 && (i < first - KEEP_PAGES || i > last + KEEP_PAGES))
		{
			gtk_picture_set_paintable(GTK_PICTURE(page->picture), NULL);
			page->drawn = 0;
		}
	}
	if (view->drawing)
		return;
	for (i = first; i <= last + 2 && next < 0; i++)
	{
		/* the page before the first one comes last */
		gint n = i <= last + 1 ? i : first - 1;
		Page *page;
		guint want;

		if (n < 0 || n >= (gint)view->pages->len)
			continue;
		page = &g_array_index(view->pages, Page, n);
		want = MIN((guint)(gtk_widget_get_width(page->bin) * gtk_widget_get_scale_factor(view->scroller)),
		           LATTICE_DOCUMENT_MAX_WIDTH);
		if (page->failed || want == 0 || page->drawn == want)
			continue;
		page->drawn = want;
		next = n;
	}
	if (next >= 0)
	{
		Drawing *drawing = g_new0(Drawing, 1);

		drawing->scroller = g_object_ref(view->scroller);
		drawing->page = (guint)next;
		view->drawing = TRUE;
		lattice_document_render_page_async(view->document, (guint)next, g_array_index(view->pages, Page, next).drawn,
		                                   view->cancellable, on_drawn, drawing);
	}
}

static void
on_moved(
	GtkAdjustment *adj,
	gpointer       user_data
){
	(void)adj;
	update_soon(user_data);
}

static void
set_zoom(
	View    *view,
	gdouble  zoom
){
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(view->scroller));

	zoom = CLAMP(zoom, ZOOM_MIN, ZOOM_MAX);
	if (ABS(zoom - view->zoom) < 0.01)
		return;
	view->place = (gtk_adjustment_get_value(adj) + gtk_adjustment_get_page_size(adj) / 2) /
	              MAX(gtk_adjustment_get_upper(adj), 1.0);
	view->zoom = zoom;
	shape_pages(view);
}

/**
 * lattice_gtk_document_zoom:
 * @widget: a widget from lattice_gtk_document_new()
 * @factor: how much larger to show the pages
 */
void
lattice_gtk_document_zoom(
	GtkWidget *widget,
	gdouble    factor
){
	View *view = g_object_get_data(G_OBJECT(widget), "lattice-document");

	g_return_if_fail(view != NULL);
	set_zoom(view, view->zoom * factor);
}

static void
on_pinch_begin(
	GtkGesture       *gesture,
	GdkEventSequence *sequence,
	gpointer          user_data
){
	View *view = user_data;

	(void)sequence;
	view->pinch = view->zoom;
	/* two fingers: no scrolling meanwhile */
	gtk_gesture_set_state(gesture, GTK_EVENT_SEQUENCE_CLAIMED);
}

static void
on_pinch(
	GtkGestureZoom *gesture,
	gdouble         scale,
	gpointer        user_data
){
	View *view = user_data;

	(void)gesture;
	set_zoom(view, view->pinch * scale);
}

static gboolean
on_wheel(
	GtkEventControllerScroll *controller,
	gdouble                   dx,
	gdouble                   dy,
	gpointer                  user_data
){
	View *view = user_data;

	(void)dx;
	if ((gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(controller)) & GDK_CONTROL_MASK) == 0)
		return GDK_EVENT_PROPAGATE;
	set_zoom(view, view->zoom * (dy > 0 ? 0.9 : 1.1));
	return GDK_EVENT_STOP;
}

/**
 * lattice_gtk_document_new:
 * @document: an opened PDF
 *
 * Returns: (transfer floating): its pages, scrolling
 */
GtkWidget *
lattice_gtk_document_new(
	LatticeDocument *document
){
	View *view = g_new0(View, 1);
	GtkEventController *wheel;
	GtkGesture *pinch;
	GtkAdjustment *adj;
	guint i;

	view->document = g_object_ref(document);
	view->cancellable = g_cancellable_new();
	view->pages = g_array_new(FALSE, TRUE, sizeof(Page));
	view->zoom = 1.0;
	view->place = -1.0;
	view->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, PAGE_GAP);
	gtk_widget_set_margin_top(view->box, PAGE_GAP);
	gtk_widget_set_margin_bottom(view->box, PAGE_GAP);
	gtk_widget_set_margin_start(view->box, PAGE_GAP);
	gtk_widget_set_margin_end(view->box, PAGE_GAP);
	for (i = 0; i < lattice_document_get_n_pages(document); i++)
	{
		g_autofree gchar *name = g_strdup_printf("Page %u", i + 1);
		Page page = { NULL, NULL, 0, FALSE };

		page.picture = gtk_picture_new();
		gtk_picture_set_can_shrink(GTK_PICTURE(page.picture), TRUE);
		gtk_picture_set_content_fit(GTK_PICTURE(page.picture), GTK_CONTENT_FIT_FILL);
		gtk_picture_set_alternative_text(GTK_PICTURE(page.picture), name);
		gtk_widget_add_css_class(page.picture, "lattice-page");
		page.bin = lattice_gtk_size_bin_new(page.picture, 40, 40, lattice_document_get_page_ratio(document, i));
		gtk_widget_set_halign(page.bin, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(view->box), page.bin);
		g_array_append_val(view->pages, page);
	}
	if (lattice_document_get_truncated(document))
	{
		GtkWidget *note = gtk_label_new("There are more pages than are shown here.");

		gtk_widget_add_css_class(note, "lattice-meta");
		gtk_label_set_wrap(GTK_LABEL(note), TRUE);
		gtk_box_append(GTK_BOX(view->box), note);
	}
	view->scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(view->scroller), view->box);
	g_object_set_data_full(G_OBJECT(view->scroller), "lattice-document", view, view_free);

	adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(view->scroller));
	g_signal_connect(adj, "value-changed", G_CALLBACK(on_moved), view);
	g_signal_connect(adj, "changed", G_CALLBACK(on_moved), view);
	adj = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(view->scroller));
	g_signal_connect(adj, "changed", G_CALLBACK(on_moved), view);
	pinch = gtk_gesture_zoom_new();
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(pinch), GTK_PHASE_CAPTURE);
	g_signal_connect(pinch, "begin", G_CALLBACK(on_pinch_begin), view);
	g_signal_connect(pinch, "scale-changed", G_CALLBACK(on_pinch), view);
	gtk_widget_add_controller(view->scroller, GTK_EVENT_CONTROLLER(pinch));
	wheel = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
	gtk_event_controller_set_propagation_phase(wheel, GTK_PHASE_CAPTURE);
	g_signal_connect(wheel, "scroll", G_CALLBACK(on_wheel), view);
	gtk_widget_add_controller(view->scroller, wheel);
	g_signal_connect_swapped(view->scroller, "map", G_CALLBACK(update_soon), view);
	return view->scroller;
}
