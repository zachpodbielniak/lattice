/* lattice-gtk-size-bin.c - a preferred size that may shrink
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Messages carry things with a size of their own: an image 340 x 213, a
 * video card 480 x 270, an audio card 420 wide.  Given as size requests
 * those are minimums, and minimums add up across the panes side by
 * side (room list, conversation, thread): on a 1280 x 720 screen the
 * window needed more than the screen ("GtkStack exceeds
 * AdwApplicationWindow width") as soon as a thread was open.
 *
 * LatticeGtkSizeBin holds one child at a preferred width (its natural
 * width) that may shrink down to a small minimum when the pane is
 * narrower, and, with a ratio, a height that follows the width (an
 * image keeps its shape: height-for-width).  Without a ratio the child
 * decides its height for the width it gets.  The bin never goes below
 * its child's own minimum width.
 */

#include "lattice-gtk-private.h"

#include <math.h>

struct _LatticeGtkSizeBin
{
	GtkWidget  parent_instance;

	GtkWidget *child;
	GtkWidget *content;        /* a scroller's content, whose height the bin wants, or NULL */
	gint       min_width;
	gint       natural_width;
	gdouble    ratio;          /* height / width, or 0: the child's height */
	gint       wanted;         /* the height last asked for the dialog */
	guint      wanted_id;
	gboolean   squeeze;        /* never asks for its child's width (see below) */
	gboolean   squeezed;       /* it had to draw its child smaller */
};

G_DEFINE_FINAL_TYPE(LatticeGtkSizeBin, lattice_gtk_size_bin, GTK_TYPE_WIDGET)

static void
lattice_gtk_size_bin_dispose(
	GObject *object
){
	LatticeGtkSizeBin *self = LATTICE_GTK_SIZE_BIN(object);

	g_clear_handle_id(&self->wanted_id, g_source_remove);
	g_clear_pointer(&self->child, gtk_widget_unparent);
	G_OBJECT_CLASS(lattice_gtk_size_bin_parent_class)->dispose(object);
}

static GtkSizeRequestMode
lattice_gtk_size_bin_get_request_mode(
	GtkWidget *widget
){
	(void)widget;
	return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

static void
lattice_gtk_size_bin_measure(
	GtkWidget      *widget,
	GtkOrientation  orientation,
	gint            for_size,
	gint           *minimum,
	gint           *natural,
	gint           *minimum_baseline,
	gint           *natural_baseline
){
	LatticeGtkSizeBin *self = LATTICE_GTK_SIZE_BIN(widget);
	gint child_min = 0;
	gint child_nat = 0;

	*minimum_baseline = -1;
	*natural_baseline = -1;
	if (self->squeeze)
	{
		gtk_widget_measure(self->child, GTK_ORIENTATION_HORIZONTAL, -1, &child_min, &child_nat, NULL, NULL);
		if (orientation == GTK_ORIENTATION_HORIZONTAL)
		{
			*minimum = MIN(self->min_width, child_min);
			*natural = child_nat;
			return;
		}
		/* too narrow for it: its height at its own minimum, drawn smaller */
		if (for_size > 0 && for_size < child_min)
		{
			gdouble scale = (gdouble)for_size / child_min;

			gtk_widget_measure(self->child, orientation, child_min, &child_min, &child_nat, NULL, NULL);
			*minimum = (gint)ceil(child_min * scale);
			*natural = MAX(*minimum, (gint)ceil(child_nat * scale));
			return;
		}
		gtk_widget_measure(self->child, orientation, for_size, minimum, natural, NULL, NULL);
		return;
	}
	if (orientation == GTK_ORIENTATION_HORIZONTAL)
	{
		/* a ratio's child (a picture) has no say in the width */
		if (self->child != NULL && self->ratio <= 0.0)
			gtk_widget_measure(self->child, orientation, -1, &child_min, &child_nat, NULL, NULL);
		*minimum = MAX(self->min_width, child_min);
		*natural = MAX(*minimum, self->natural_width > 0 ? self->natural_width : child_nat);
		return;
	}
	if (self->ratio > 0.0)
	{
		gint width;

		/* no width given (a box asking for a height in general): the
		 * minimum is the shape at the narrowest width, the natural the
		 * shape at the natural width, as GTK's height-for-width contract
		 * says.  Answering the natural shape for both made a box's
		 * minimum (from this answer) exceed its natural height (from the
		 * answer at its real, narrower width): GTK warned, and gui-drive
		 * failed, on every video card in a narrow pane */
		if (for_size < 0)
		{
			*minimum = MAX(1, (gint)(self->min_width * self->ratio + 0.5));
			*natural = MAX(*minimum, (gint)(MAX(self->natural_width, 1) * self->ratio + 0.5));
			return;
		}
		width = CLAMP(for_size, self->min_width, MAX(self->natural_width, 1));
		/* at a given width the shape at that width, minimum and natural
		 * alike: a list view (the timeline) gives a row its minimum
		 * height for its width, so a minimum of the shape at the
		 * narrowest drew a 340 px wide image only as tall as a 160 px
		 * wide one, and the picture, covering its frame, was cut off */
		*natural = MAX(1, (gint)(width * self->ratio + 0.5));
		*minimum = *natural;
		return;
	}
	if (self->child != NULL)
		gtk_widget_measure(self->child, orientation, for_size, &child_min, &child_nat, NULL, NULL);
	*minimum = child_min;
	*natural = child_nat;
	/* a GtkScrolledWindow tells its content's height for the content's
	 * natural width; what wraps at the real width is higher */
	if (self->content != NULL)
	{
		gtk_widget_measure(self->content, orientation, for_size, NULL, &child_nat, NULL, NULL);
		*natural = MAX(child_min, child_nat);
	}
}

static gboolean
ask_for_height(
	gpointer user_data
){
	LatticeGtkSizeBin *self = user_data;
	GtkWidget *dialog = gtk_widget_get_ancestor(GTK_WIDGET(self), ADW_TYPE_DIALOG);

	self->wanted_id = 0;
	if (dialog != NULL)
		adw_dialog_set_content_height(ADW_DIALOG(dialog), self->wanted);
	return G_SOURCE_REMOVE;
}

static void
lattice_gtk_size_bin_size_allocate(
	GtkWidget *widget,
	gint       width,
	gint       height,
	gint       baseline
){
	LatticeGtkSizeBin *self = LATTICE_GTK_SIZE_BIN(widget);

	if (self->squeeze)
	{
		gint need = 0;
		gint tall = 0;

		gtk_widget_measure(self->child, GTK_ORIENTATION_HORIZONTAL, -1, &need, NULL, NULL, NULL);
		self->squeezed = width > 0 && need > width;
		if (self->squeezed)
		{
			gfloat scale = (gfloat)width / (gfloat)need;

			gtk_widget_measure(self->child, GTK_ORIENTATION_VERTICAL, need, &tall, NULL, NULL, NULL);
			gtk_widget_allocate(self->child, need, MAX(tall, (gint)((gfloat)height / scale)), -1,
			                    gsk_transform_scale(NULL, scale, scale));
			return;
		}
	}
	if (self->child != NULL && gtk_widget_should_layout(self->child))
	{
		/* a ratio never asks its child for a size, and GTK warns about a
		 * widget that gets one unasked */
		if (self->ratio > 0.0)
			gtk_widget_measure(self->child, GTK_ORIENTATION_HORIZONTAL, -1, NULL, NULL, NULL, NULL);
		gtk_widget_allocate(self->child, width, height, baseline, NULL);
	}
	/* AdwDialog takes the height its content has at the content's natural
	 * width: on a phone, where text and tiles wrap, a sheet that is too
	 * low.  Ask for the height at the width it really got; it follows
	 * when the phone is turned.  Never from inside an allocation. */
	if (self->content != NULL)
	{
		GtkWidget *dialog = gtk_widget_get_ancestor(widget, ADW_TYPE_DIALOG);
		gint want = 0;

		if (dialog != NULL && adw_dialog_get_child(ADW_DIALOG(dialog)) != NULL)
			gtk_widget_measure(adw_dialog_get_child(ADW_DIALOG(dialog)), GTK_ORIENTATION_VERTICAL, width, NULL,
			                   &want, NULL, NULL);
		if (want > 0 && want != self->wanted)
		{
			self->wanted = want;
			if (self->wanted_id == 0)
				self->wanted_id = g_idle_add(ask_for_height, self);
		}
	}
}

static void
lattice_gtk_size_bin_class_init(
	LatticeGtkSizeBinClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	object_class->dispose = lattice_gtk_size_bin_dispose;
	widget_class->get_request_mode = lattice_gtk_size_bin_get_request_mode;
	widget_class->measure = lattice_gtk_size_bin_measure;
	widget_class->size_allocate = lattice_gtk_size_bin_size_allocate;
}

static void
lattice_gtk_size_bin_init(
	LatticeGtkSizeBin *self
){
	(void)self;
}

/*
 * lattice_gtk_size_bin_new:
 * @child: (transfer floating): what it holds
 * @min_width: the narrowest it goes
 * @natural_width: the width it takes when there is room (0: the child's)
 * @ratio: height / width, the height following the width; 0: the
 *   child's own height for the width it gets
 *
 * Returns: (transfer floating): the bin
 */
GtkWidget *
lattice_gtk_size_bin_new(
	GtkWidget *child,
	gint       min_width,
	gint       natural_width,
	gdouble    ratio
){
	LatticeGtkSizeBin *self = g_object_new(LATTICE_TYPE_GTK_SIZE_BIN, NULL);

	self->min_width = MAX(min_width, 0);
	self->natural_width = MAX(natural_width, 0);
	self->ratio = MAX(ratio, 0.0);
	self->child = child;
	gtk_widget_set_parent(child, GTK_WIDGET(self));
	return GTK_WIDGET(self);
}

/*
 * lattice_gtk_squeeze_bin_new:
 * @child: (transfer floating): what it holds
 *
 * A bin that never widens what it is in.  A list view is as wide as its
 * widest row's minimum, so one message with something in it that cannot
 * get narrower pushed every message, the header and the text bar past the
 * edge of a phone.  In this bin such a message is drawn smaller, whole,
 * and all the others stay where they are.
 *
 * It is the last resort: what a message holds should wrap or shorten its
 * text (lattice_gtk_size_bin_get_squeezed(), make gui-smoke).
 *
 * Returns: (transfer floating): the bin
 */
GtkWidget *
lattice_gtk_squeeze_bin_new(
	GtkWidget *child
){
	GtkWidget *bin = lattice_gtk_size_bin_new(child, 1, 0, 0.0);

	LATTICE_GTK_SIZE_BIN(bin)->squeeze = TRUE;
	return bin;
}

/*
 * lattice_gtk_size_bin_get_squeezed:
 * @self: the bin
 *
 * Returns: whether its child needed more width than there was and is drawn
 *   smaller (lattice_gtk_squeeze_bin_new())
 */
gboolean
lattice_gtk_size_bin_get_squeezed(
	LatticeGtkSizeBin *self
){
	g_return_val_if_fail(LATTICE_IS_GTK_SIZE_BIN(self), FALSE);
	return self->squeezed;
}

/*
 * lattice_gtk_size_bin_set_shape:
 * @self: the bin
 * @min_width: the narrowest it goes
 * @natural_width: the width it takes when there is room (0: the child's)
 * @ratio: height / width, the height following the width; 0: the
 *   child's own height for the width it gets
 *
 * Reshapes the bin after it was made: an image whose event gave no size
 * (or a wrong one) takes its real shape once its pixels arrive.
 */
void
lattice_gtk_size_bin_set_shape(
	LatticeGtkSizeBin *self,
	gint               min_width,
	gint               natural_width,
	gdouble            ratio
){
	g_return_if_fail(LATTICE_IS_GTK_SIZE_BIN(self));

	min_width = MAX(min_width, 0);
	natural_width = MAX(natural_width, 0);
	ratio = MAX(ratio, 0.0);
	if (self->min_width == min_width && self->natural_width == natural_width && self->ratio == ratio)
		return;
	self->min_width = min_width;
	self->natural_width = natural_width;
	self->ratio = ratio;
	gtk_widget_queue_resize(GTK_WIDGET(self));
}

/**
 * lattice_gtk_dialog_scroller_new:
 * @child: a dialog's content
 *
 * Holds @child at its own height while the screen has it, and scrolls it
 * when not: a phone on its side, or with its keyboard up.  Buttons that
 * must stay in reach go into the dialog's bottom bar, not into @child.
 *
 * Returns: (transfer floating): the scroller
 */
GtkWidget *
lattice_gtk_dialog_scroller_new(
	GtkWidget *child
){
	GtkWidget *scroller = gtk_scrolled_window_new();
	GtkWidget *bin;

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), child);
	/* it opens at its start: focus on something low must not scroll there */
	gtk_viewport_set_scroll_to_focus(GTK_VIEWPORT(gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(scroller))), FALSE);
	bin = lattice_gtk_size_bin_new(scroller, 0, 0, 0.0);
	LATTICE_GTK_SIZE_BIN(bin)->content = child;
	return bin;
}

/* Lowers every request over 300 px under @widget to that. */
static void
lower_requests(
	GtkWidget *widget
){
	GtkWidget *child;
	gint width;
	gint height;

	gtk_widget_get_size_request(widget, &width, &height);
	if (width > 300)
		gtk_widget_set_size_request(widget, 300, height);
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		lower_requests(child);
}

/**
 * lattice_gtk_dialog_allow_narrow:
 * @dialog: one of libadwaita's own dialogs (preferences, about)
 *
 * Those ask for 360 px, and the cover screen of a folding phone has 344:
 * their edge, with the close button, was off the screen.  Call it before
 * the dialog gets pages of its own.
 */
void
lattice_gtk_dialog_allow_narrow(
	AdwDialog *dialog
){
	/* its content is its child only once it is presented */
	lower_requests(GTK_WIDGET(dialog));
	if (adw_dialog_get_child(dialog) != NULL)
		lower_requests(adw_dialog_get_child(dialog));
}

/**
 * lattice_gtk_wrap_row_new:
 * @spacing: between the widgets, and between the lines
 *
 * A centred row (#AdwWrapBox) of buttons or tiles that goes on in a new
 * line where a plain box would push the dialog past the screen's edge.
 *
 * Returns: (transfer floating): the row
 */
GtkWidget *
lattice_gtk_wrap_row_new(
	gint spacing
){
	GtkWidget *row = adw_wrap_box_new();

	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(row), spacing);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(row), spacing);
	adw_wrap_box_set_align(ADW_WRAP_BOX(row), 0.5f);
	return row;
}
