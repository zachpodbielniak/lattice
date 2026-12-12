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

struct _LatticeGtkSizeBin
{
	GtkWidget  parent_instance;

	GtkWidget *child;
	gint       min_width;
	gint       natural_width;
	gdouble    ratio;          /* height / width, or 0: the child's height */
};

G_DEFINE_FINAL_TYPE(LatticeGtkSizeBin, lattice_gtk_size_bin, GTK_TYPE_WIDGET)

static void
lattice_gtk_size_bin_dispose(
	GObject *object
){
	LatticeGtkSizeBin *self = LATTICE_GTK_SIZE_BIN(object);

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
}

static void
lattice_gtk_size_bin_size_allocate(
	GtkWidget *widget,
	gint       width,
	gint       height,
	gint       baseline
){
	LatticeGtkSizeBin *self = LATTICE_GTK_SIZE_BIN(widget);

	if (self->child != NULL && gtk_widget_should_layout(self->child))
		gtk_widget_allocate(self->child, width, height, baseline, NULL);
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
