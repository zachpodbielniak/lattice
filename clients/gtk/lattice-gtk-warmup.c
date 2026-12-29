/* lattice-gtk-warmup.c - compiles GTK's shaders before a dialog needs them (macOS)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GTK's renderer compiles a shader when something is first drawn with it.
 * Mesa finds most of them on disk; macOS keeps none, takes 0.1 to 0.3 s for
 * each, and Preferences needs a dozen: opening it froze the window for two
 * seconds after every start.  So once the window is up, a widget in its
 * corner draws one small shape per turn, each with a shader dialogs and
 * menus use, and then goes.
 *
 * It has to be this window that draws them: the driver compiles once more
 * for each window (each GL context), so a renderer of our own would save
 * only half.  The shapes are drawn at an opacity nobody can see, not at
 * none, which GTK would leave out.
 */

#include "lattice-gtk-private.h"

/* the window's own first drawing, and the rooms, go first */
#define START_MS (800)

/* between two shapes: what was clicked or typed meanwhile gets its turn */
#define STEP_MS  (120)

#define ALPHA    (0.01f)
#define SIZE     (64)

typedef enum
{
	SHAPE_BORDER,
	SHAPE_ROUNDED,
	SHAPE_TEXT,
	SHAPE_SHADOW,
	SHAPE_INSET,
	SHAPE_TEXTURE,
	SHAPE_GROUP,
	SHAPE_GRADIENT,
	SHAPE_FADE
} Shape;

/* A shader exists once per kind of clipping: none, and a rectangle that
 * does not end on whole pixels, which is what scrolled pages have. */
static const struct
{
	Shape    shape;
	gboolean clipped;
} steps[] = {
	{ SHAPE_ROUNDED, FALSE },
	{ SHAPE_TEXT, FALSE },
	{ SHAPE_BORDER, FALSE },
	{ SHAPE_ROUNDED, TRUE },
	{ SHAPE_TEXT, TRUE },
	{ SHAPE_BORDER, TRUE },
	{ SHAPE_INSET, TRUE },
	{ SHAPE_SHADOW, FALSE },
	{ SHAPE_SHADOW, TRUE },
	{ SHAPE_INSET, FALSE },
	{ SHAPE_TEXTURE, FALSE },
	{ SHAPE_GROUP, FALSE },
	{ SHAPE_GRADIENT, FALSE },
	{ SHAPE_FADE, FALSE },
};

#define LATTICE_TYPE_GTK_WARMUP (lattice_gtk_warmup_get_type())
G_DECLARE_FINAL_TYPE(LatticeGtkWarmup, lattice_gtk_warmup, LATTICE, GTK_WARMUP, GtkWidget)

struct _LatticeGtkWarmup
{
	GtkWidget parent_instance;

	guint     step;    /* what is drawn */
	gboolean  drawn;   /* @step was */
	guint     timer;
};

G_DEFINE_FINAL_TYPE(LatticeGtkWarmup, lattice_gtk_warmup, GTK_TYPE_WIDGET)

static void
draw_shape(
	GtkWidget   *widget,
	GtkSnapshot *snapshot,
	Shape        shape
){
	static const GdkRGBA one = { 0.5f, 0.5f, 0.5f, ALPHA };
	static const GdkRGBA other = { 0.4f, 0.4f, 0.4f, ALPHA };
	const graphene_rect_t box = GRAPHENE_RECT_INIT(8, 8, 40, 32);
	const graphene_rect_t second = GRAPHENE_RECT_INIT(16, 16, 40, 32);
	GskRoundedRect outline;

	gsk_rounded_rect_init_from_rect(&outline, &box, 6);
	switch (shape)
	{
	case SHAPE_BORDER:
	{
		const gfloat widths[4] = { 1, 1, 1, 1 };
		const GdkRGBA colors[4] = { one, one, one, one };

		gtk_snapshot_append_border(snapshot, &outline, widths, colors);
		break;
	}
	case SHAPE_ROUNDED:
		gtk_snapshot_append_color(snapshot, &one, &box);
		gtk_snapshot_push_rounded_clip(snapshot, &outline);
		gtk_snapshot_append_color(snapshot, &one, &box);
		gtk_snapshot_pop(snapshot);
		break;
	case SHAPE_TEXT:
	{
		g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(widget, "lattice");

		gtk_snapshot_append_layout(snapshot, layout, &one);
		break;
	}
	case SHAPE_SHADOW:
		gtk_snapshot_append_outset_shadow(snapshot, &outline, &one, 0, 1, 1, 4);
		break;
	case SHAPE_INSET:
		gtk_snapshot_append_inset_shadow(snapshot, &outline, &one, 0, 1, 0, 3);
		break;
	case SHAPE_TEXTURE:
	{
		static const guint8 pixels[4 * 4 * 4] = { 2, 2, 2, 2 };
		g_autoptr(GBytes) bytes = g_bytes_new_static(pixels, sizeof pixels);
		g_autoptr(GdkTexture) texture = gdk_memory_texture_new(4, 4, GDK_MEMORY_R8G8B8A8_PREMULTIPLIED, bytes, 16);

		gtk_snapshot_append_texture(snapshot, texture, &box);
		break;
	}
	case SHAPE_GROUP:
		/* what is see-through as a whole is drawn aside first */
		gtk_snapshot_push_opacity(snapshot, 0.5);
		gtk_snapshot_append_color(snapshot, &one, &box);
		gtk_snapshot_append_color(snapshot, &other, &second);
		gtk_snapshot_pop(snapshot);
		break;
	case SHAPE_GRADIENT:
	{
		const GskColorStop stops[2] = { { 0, one }, { 1, other } };

		gtk_snapshot_append_linear_gradient(snapshot, &box, &GRAPHENE_POINT_INIT(8, 8),
		                                    &GRAPHENE_POINT_INIT(8, 40), stops, 2);
		break;
	}
	case SHAPE_FADE:
		gtk_snapshot_push_cross_fade(snapshot, 0.5);
		gtk_snapshot_append_color(snapshot, &one, &box);
		gtk_snapshot_pop(snapshot);
		gtk_snapshot_append_color(snapshot, &other, &second);
		gtk_snapshot_pop(snapshot);
		break;
	default:
		break;
	}
}

static void
lattice_gtk_warmup_snapshot(
	GtkWidget   *widget,
	GtkSnapshot *snapshot
){
	LatticeGtkWarmup *self = LATTICE_GTK_WARMUP(widget);

	if (self->timer == 0 || self->step >= G_N_ELEMENTS(steps))
		return;
	if (steps[self->step].clipped)
		gtk_snapshot_push_clip(snapshot, &GRAPHENE_RECT_INIT(10.3f, 10.3f, 20.4f, 5.4f));
	draw_shape(widget, snapshot, steps[self->step].shape);
	if (steps[self->step].clipped)
		gtk_snapshot_pop(snapshot);
	self->drawn = TRUE;
}

/* One shape further once the last was drawn: a hidden or locked window
 * draws nothing, and goes on where it was when it is seen again. */
static gboolean
on_step(
	gpointer user_data
){
	LatticeGtkWarmup *self = user_data;
	GtkWidget *overlay;

	if (self->drawn)
	{
		self->drawn = FALSE;
		self->step++;
	}
	if (self->step < G_N_ELEMENTS(steps))
	{
		if (gtk_widget_get_mapped(GTK_WIDGET(self)))
			gtk_widget_queue_draw(GTK_WIDGET(self));
		return G_SOURCE_CONTINUE;
	}
	self->timer = 0;
	overlay = gtk_widget_get_parent(GTK_WIDGET(self));
	if (GTK_IS_OVERLAY(overlay))
		gtk_overlay_remove_overlay(GTK_OVERLAY(overlay), GTK_WIDGET(self));
	return G_SOURCE_REMOVE;
}

static gboolean
on_start(
	gpointer user_data
){
	LatticeGtkWarmup *self = user_data;

	self->timer = g_timeout_add(STEP_MS, on_step, self);
	gtk_widget_queue_draw(GTK_WIDGET(self));
	return G_SOURCE_REMOVE;
}

static void
lattice_gtk_warmup_map(
	GtkWidget *widget
){
	LatticeGtkWarmup *self = LATTICE_GTK_WARMUP(widget);

	GTK_WIDGET_CLASS(lattice_gtk_warmup_parent_class)->map(widget);
	if (self->timer == 0 && self->step == 0)
		self->timer = g_timeout_add(START_MS, on_start, self);
}

static void
lattice_gtk_warmup_dispose(
	GObject *object
){
	LatticeGtkWarmup *self = LATTICE_GTK_WARMUP(object);

	g_clear_handle_id(&self->timer, g_source_remove);
	G_OBJECT_CLASS(lattice_gtk_warmup_parent_class)->dispose(object);
}

static void
lattice_gtk_warmup_class_init(
	LatticeGtkWarmupClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_gtk_warmup_dispose;
	GTK_WIDGET_CLASS(klass)->map = lattice_gtk_warmup_map;
	GTK_WIDGET_CLASS(klass)->snapshot = lattice_gtk_warmup_snapshot;
}

static void
lattice_gtk_warmup_init(
	LatticeGtkWarmup *self
){
	gtk_widget_set_can_target(GTK_WIDGET(self), FALSE);
	gtk_widget_set_can_focus(GTK_WIDGET(self), FALSE);
	gtk_widget_set_halign(GTK_WIDGET(self), GTK_ALIGN_START);
	gtk_widget_set_valign(GTK_WIDGET(self), GTK_ALIGN_START);
	gtk_widget_set_size_request(GTK_WIDGET(self), SIZE, SIZE);
}

/*
 * lattice_gtk_warmup_attach:
 *
 * Lets the window @overlay is in compile what its dialogs are drawn with,
 * soon after it is first shown.  The widget removes itself when done.
 */
void
lattice_gtk_warmup_attach(
	GtkOverlay *overlay
){
	gtk_overlay_add_overlay(overlay, g_object_new(LATTICE_TYPE_GTK_WARMUP,
	                                              "accessible-role", GTK_ACCESSIBLE_ROLE_PRESENTATION, NULL));
}
