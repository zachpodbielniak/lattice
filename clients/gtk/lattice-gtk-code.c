/* lattice-gtk-code.c - inline code and code blocks in messages (ui.code_style)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * With ui.code_style at anything but "plain" the library gives a message
 * with code in blocks (lattice_rich_text_get_n_blocks()): each code block
 * on its own, and the inline code in the others as ranges of their text.
 *
 * A code block is a label in a styled box.  Inline code cannot be: Pango
 * draws a run's background as a bare rectangle, and a widget in the
 * middle of a line would break its wrapping and its selection.  So
 * LatticeGtkCodeLabel is an ordinary wrapping, selectable label, and the
 * pills are drawn behind its text, around where Pango laid the ranges
 * out: one per line a piece of code wraps onto.  They are worked out when
 * the label is allocated and only drawn afterwards.
 *
 * The colours are the structural CSS's.  A label's text has no CSS node,
 * so a child that shows nothing carries .lattice-code-ink, and what the
 * CSS makes of it (the theme, light or dark, an own bubble) is given to
 * the ranges.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* The most pills one label draws (a message of code wraps onto thousands
 * of lines). */
#define MAX_PILLS (2048)

/* How far a pill reaches past its text at each side, and stays within its
 * line's height, in pixels. */
#define PILL_OUTSET (2)
#define PILL_INSET  (1)
#define PILL_RADIUS (4)

/* The pill's ground and border: the text's colour, so thin. */
#define PILL_FILL_ALPHA   (0.08f)
#define PILL_BORDER_ALPHA (0.22f)

static const gchar *
style_class(void)
{
	return lattice_render_style_get_code_style(lattice_render_style_get_default()) == LATTICE_CODE_STYLE_SLACK
	       ? "slack" : "claude-code";
}

/* ── the ink: a node for the CSS to colour ───────────────────────────── */

#define LATTICE_TYPE_GTK_CODE_INK (lattice_gtk_code_ink_get_type())
G_DECLARE_FINAL_TYPE(LatticeGtkCodeInk, lattice_gtk_code_ink, LATTICE, GTK_CODE_INK, GtkWidget)

struct _LatticeGtkCodeInk
{
	GtkWidget parent_instance;
};

G_DEFINE_FINAL_TYPE(LatticeGtkCodeInk, lattice_gtk_code_ink, GTK_TYPE_WIDGET)

static void code_label_take_ink(GtkWidget *label);

/* another theme, light or dark: the ranges take the new colour */
static void
lattice_gtk_code_ink_css_changed(
	GtkWidget         *widget,
	GtkCssStyleChange *change
){
	GtkWidget *parent = gtk_widget_get_parent(widget);

	GTK_WIDGET_CLASS(lattice_gtk_code_ink_parent_class)->css_changed(widget, change);
	if (parent != NULL)
		code_label_take_ink(parent);
}

static void
lattice_gtk_code_ink_class_init(
	LatticeGtkCodeInkClass *klass
){
	GTK_WIDGET_CLASS(klass)->css_changed = lattice_gtk_code_ink_css_changed;
}

static void
lattice_gtk_code_ink_init(
	LatticeGtkCodeInk *self
){
	(void)self;
}

/* ── the label ───────────────────────────────────────────────────────── */

/* A piece of inline code: [start, end) in bytes of the label's text. */
typedef struct
{
	gint     start;
	gint     end;
	gboolean inked;  /* takes the ink (a link, or a colour of the sender's, keeps its own) */
} CodeRange;

#define LATTICE_TYPE_GTK_CODE_LABEL (lattice_gtk_code_label_get_type())
G_DECLARE_FINAL_TYPE(LatticeGtkCodeLabel, lattice_gtk_code_label, LATTICE, GTK_CODE_LABEL, GtkWidget)

struct _LatticeGtkCodeLabel
{
	GtkWidget  parent_instance;

	GtkWidget *label;
	GtkWidget *ink;
	GArray    *ranges;    /* CodeRange, in order */
	gboolean   boxed;     /* draw the pills */
	GArray    *pills;     /* graphene_rect_t, of the last allocation */
	GdkRGBA    color;     /* the ink the ranges have */
	gboolean   has_color;
};

G_DEFINE_FINAL_TYPE(LatticeGtkCodeLabel, lattice_gtk_code_label, GTK_TYPE_WIDGET)

/* Gives the ranges the ink's colour, when it is another one. */
static void
code_label_take_ink(
	GtkWidget *label
){
	LatticeGtkCodeLabel *self = LATTICE_GTK_CODE_LABEL(label);
	PangoAttrList *attrs;
	GdkRGBA color;
	guint i;

	if (self->label == NULL || self->ink == NULL)
		return;
	gtk_widget_get_color(self->ink, &color);
	if (self->has_color && gdk_rgba_equal(&color, &self->color))
		return;
	self->color = color;
	self->has_color = TRUE;
	attrs = pango_attr_list_new();
	for (i = 0; i < self->ranges->len; i++)
	{
		const CodeRange *range = &g_array_index(self->ranges, CodeRange, i);
		PangoAttribute *attr;

		if (!range->inked)
			continue;
		attr = pango_attr_foreground_new((guint16)(color.red * 65535.0f), (guint16)(color.green * 65535.0f),
		                                 (guint16)(color.blue * 65535.0f));
		attr->start_index = (guint)range->start;
		attr->end_index = (guint)range->end;
		pango_attr_list_insert(attrs, attr);
	}
	gtk_label_set_attributes(GTK_LABEL(self->label), attrs);
	pango_attr_list_unref(attrs);
}

/*
 * find_pills:
 *
 * Where the ranges are now: the lines and the ranges are both in order,
 * so they are walked side by side; a range that wraps gets a pill on each
 * of its lines.
 */
static void
find_pills(
	LatticeGtkCodeLabel *self
){
	PangoLayout *layout = gtk_label_get_layout(GTK_LABEL(self->label));
	PangoLayoutIter *iter;
	guint r = 0;
	gint ox;
	gint oy;

	g_array_set_size(self->pills, 0);
	gtk_label_get_layout_offsets(GTK_LABEL(self->label), &ox, &oy);
	iter = pango_layout_get_iter(layout);
	do
	{
		PangoLayoutLine *line = pango_layout_iter_get_line_readonly(iter);
		gint from = pango_layout_line_get_start_index(line);
		gint to = from + pango_layout_line_get_length(line);
		PangoRectangle extents;
		guint k;

		while (r < self->ranges->len && g_array_index(self->ranges, CodeRange, r).end <= from)
			r++;
		if (r >= self->ranges->len)
			break;
		pango_layout_iter_get_line_extents(iter, NULL, &extents);
		for (k = r; k < self->ranges->len && self->pills->len < MAX_PILLS; k++)
		{
			const CodeRange *range = &g_array_index(self->ranges, CodeRange, k);
			g_autofree gint *x = NULL;
			gint n = 0;
			gint end = G_MININT;   /* where this piece's last pill ends */
			gint i;

			if (range->start >= to)
				break;
			/* one stretch, but for text of two directions: from left to
			 * right, and those that touch are one pill */
			pango_layout_line_get_x_ranges(line, MAX(range->start, from), MIN(range->end, to), &x, &n);
			for (i = 0; i < n; i++)
			{
				graphene_rect_t pill;
				gint left = PANGO_PIXELS(MIN(x[2 * i], x[2 * i + 1]));
				gint right = PANGO_PIXELS(MAX(x[2 * i], x[2 * i + 1]));

				if (right <= left)
					continue;
				if (left <= end + 1 && end != G_MININT)
				{
					graphene_rect_t *last = &g_array_index(self->pills, graphene_rect_t, self->pills->len - 1);

					last->size.width += (gfloat)MAX(0, right - end);
					end = MAX(end, right);
					continue;
				}
				end = right;
				graphene_rect_init(&pill, (gfloat)(ox + left - PILL_OUTSET),
				                   (gfloat)(oy + PANGO_PIXELS(extents.y) + PILL_INSET),
				                   (gfloat)(right - left + 2 * PILL_OUTSET),
				                   (gfloat)MAX(1, PANGO_PIXELS(extents.height) - 2 * PILL_INSET));
				g_array_append_val(self->pills, pill);
			}
		}
	}
	while (self->pills->len < MAX_PILLS && pango_layout_iter_next_line(iter));
	pango_layout_iter_free(iter);
}

static void
lattice_gtk_code_label_dispose(
	GObject *object
){
	LatticeGtkCodeLabel *self = LATTICE_GTK_CODE_LABEL(object);

	g_clear_pointer(&self->ink, gtk_widget_unparent);
	g_clear_pointer(&self->label, gtk_widget_unparent);
	g_clear_pointer(&self->ranges, g_array_unref);
	g_clear_pointer(&self->pills, g_array_unref);
	G_OBJECT_CLASS(lattice_gtk_code_label_parent_class)->dispose(object);
}

static GtkSizeRequestMode
lattice_gtk_code_label_get_request_mode(
	GtkWidget *widget
){
	LatticeGtkCodeLabel *self = LATTICE_GTK_CODE_LABEL(widget);

	return (self->label != NULL) ? gtk_widget_get_request_mode(self->label) : GTK_SIZE_REQUEST_CONSTANT_SIZE;
}

static void
lattice_gtk_code_label_measure(
	GtkWidget      *widget,
	GtkOrientation  orientation,
	int             for_size,
	int            *minimum,
	int            *natural,
	int            *minimum_baseline,
	int            *natural_baseline
){
	LatticeGtkCodeLabel *self = LATTICE_GTK_CODE_LABEL(widget);

	*minimum = *natural = 0;
	if (self->label != NULL)
		gtk_widget_measure(self->label, orientation, for_size, minimum, natural, minimum_baseline,
		                   natural_baseline);
}

static void
lattice_gtk_code_label_size_allocate(
	GtkWidget *widget,
	int        width,
	int        height,
	int        baseline
){
	LatticeGtkCodeLabel *self = LATTICE_GTK_CODE_LABEL(widget);

	if (self->label == NULL)
		return;
	gtk_widget_allocate(self->label, width, height, baseline, NULL);
	gtk_widget_allocate(self->ink, 0, 0, -1, NULL);
	if (self->boxed)
		find_pills(self);
}

static void
lattice_gtk_code_label_snapshot(
	GtkWidget   *widget,
	GtkSnapshot *snapshot
){
	LatticeGtkCodeLabel *self = LATTICE_GTK_CODE_LABEL(widget);
	GdkRGBA fill;
	GdkRGBA edge;
	guint i;

	if (self->label == NULL)
		return;
	gtk_widget_get_color(self->label, &fill);
	edge = fill;
	fill.alpha *= PILL_FILL_ALPHA;
	edge.alpha *= PILL_BORDER_ALPHA;
	for (i = 0; i < self->pills->len; i++)
	{
		const gfloat widths[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		const GdkRGBA edges[4] = { edge, edge, edge, edge };
		GskRoundedRect outline;

		gsk_rounded_rect_init_from_rect(&outline, &g_array_index(self->pills, graphene_rect_t, i), PILL_RADIUS);
		gtk_snapshot_push_rounded_clip(snapshot, &outline);
		gtk_snapshot_append_color(snapshot, &fill, &outline.bounds);
		gtk_snapshot_pop(snapshot);
		gtk_snapshot_append_border(snapshot, &outline, widths, edges);
	}
	gtk_widget_snapshot_child(widget, self->label, snapshot);
}

static void
lattice_gtk_code_label_class_init(
	LatticeGtkCodeLabelClass *klass
){
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = lattice_gtk_code_label_dispose;
	widget_class->get_request_mode = lattice_gtk_code_label_get_request_mode;
	widget_class->measure = lattice_gtk_code_label_measure;
	widget_class->size_allocate = lattice_gtk_code_label_size_allocate;
	widget_class->snapshot = lattice_gtk_code_label_snapshot;
}

static void
lattice_gtk_code_label_init(
	LatticeGtkCodeLabel *self
){
	self->ranges = g_array_new(FALSE, FALSE, sizeof(CodeRange));
	self->pills = g_array_new(FALSE, FALSE, sizeof(graphene_rect_t));
}

/*
 * lattice_gtk_code_text:
 *
 * A block of text with inline code in it (@inline_code:
 * lattice_rich_text_get_block_inline_code(), ranges of what @markup
 * shows), as lattice_gtk_markup_label() with the code in the look of
 * ui.code_style.
 */
GtkWidget *
lattice_gtk_code_text(
	const gchar *markup,
	GListModel  *inline_code
){
	LatticeGtkCodeLabel *self;
	gint length;
	guint n = g_list_model_get_n_items(inline_code);
	guint i;

	self = g_object_new(LATTICE_TYPE_GTK_CODE_LABEL, NULL);
	self->boxed = lattice_render_style_get_code_style(lattice_render_style_get_default()) == LATTICE_CODE_STYLE_SLACK;
	self->label = lattice_gtk_markup_label(markup, "");
	gtk_widget_set_halign(GTK_WIDGET(self), GTK_ALIGN_START);
	length = (gint)strlen(gtk_label_get_text(GTK_LABEL(self->label)));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(inline_code, i);
		CodeRange range;

		range.start = (gint)lattice_text_span_get_start(span);
		range.end = (gint)lattice_text_span_get_end(span);
		range.inked = (lattice_text_span_get_style(span) & LATTICE_TEXT_STYLE_LINK) == 0 &&
		              lattice_text_span_get_foreground(span) == NULL;
		/* a label that could not parse its markup shows nothing */
		if (range.end > length)
			break;
		g_array_append_val(self->ranges, range);
	}
	gtk_widget_set_parent(self->label, GTK_WIDGET(self));
	self->ink = g_object_new(LATTICE_TYPE_GTK_CODE_INK, NULL);
	gtk_widget_add_css_class(self->ink, "lattice-code-ink");
	gtk_widget_add_css_class(self->ink, style_class());
	gtk_widget_set_parent(self->ink, GTK_WIDGET(self));
	return GTK_WIDGET(self);
}

/*
 * lattice_gtk_code_block:
 *
 * A code block: its label (which wraps, as every message does: a long
 * line never makes the conversation scroll sideways) in a box the
 * structural CSS draws, as wide as the column.  Claude Code's look has
 * the language it names over it, in small dim letters (nullable; text,
 * never markup).
 */
GtkWidget *
lattice_gtk_code_block(
	const gchar *markup,
	const gchar *language
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);

	gtk_widget_add_css_class(box, "lattice-code-block");
	gtk_widget_add_css_class(box, style_class());
	if (language != NULL && lattice_render_style_get_code_style(lattice_render_style_get_default()) ==
	                        LATTICE_CODE_STYLE_CLAUDE_CODE)
	{
		GtkWidget *tag = gtk_label_new(language);

		gtk_label_set_xalign(GTK_LABEL(tag), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(tag), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(tag, "lattice-code-language");
		gtk_box_append(GTK_BOX(box), tag);
	}
	gtk_box_append(GTK_BOX(box), lattice_gtk_markup_label(markup, ""));
	return box;
}
