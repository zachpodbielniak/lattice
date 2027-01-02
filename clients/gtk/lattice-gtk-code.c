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
 * The text beside a piece of code is spaced out by what the pill reaches
 * over (a letter spacing on that one character), so the pill has room
 * around its text and the words beside it keep their distance.
 *
 * The colours are the structural CSS's.  A label's text and a pill have no
 * CSS node, so children that show nothing carry .lattice-code-ink,
 * .lattice-code-ground and .lattice-code-edge, and what the CSS makes of
 * their colour (the theme, light or dark) is what the text, the pill and
 * its border are drawn in.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* The most pills one label draws (a message of code wraps onto thousands
 * of lines). */
#define MAX_PILLS (2048)

/* How far a pill reaches past its text at each side, and stays within its
 * line's height (the CSS gives such a label taller lines), in pixels. */
#define PILL_OUTSET (5)
#define PILL_INSET  (1)
#define PILL_RADIUS (5)

/* how long the copy button shows that it copied, in milliseconds */
#define COPIED_MS (1500)

static const gchar *
style_class(void)
{
	switch (lattice_render_style_get_code_style(lattice_render_style_get_default()))
	{
	case LATTICE_CODE_STYLE_SLACK:
		return "slack";
	case LATTICE_CODE_STYLE_CLAUDE_CODE:
		return "claude-code";
	case LATTICE_CODE_STYLE_PLAIN:
	case LATTICE_CODE_STYLE_THEME:
	default:
		return "theme";
	}
}

/* .dark on a widget whose colours differ between light and dark in more
 * than the theme's own */
static void
follow_dark(
	GtkWidget *widget
){
	if (adw_style_manager_get_dark(adw_style_manager_get_default()))
		gtk_widget_add_css_class(widget, "dark");
	else
		gtk_widget_remove_css_class(widget, "dark");
}

static void
watch_dark(
	GtkWidget *widget
){
	follow_dark(widget);
	g_signal_connect_object(adw_style_manager_get_default(), "notify::dark", G_CALLBACK(follow_dark), widget,
	                        G_CONNECT_SWAPPED);
}

/* ── the ink: nodes for the CSS to colour ────────────────────────────── */

/* what each of a label's nodes is the colour of */
typedef enum
{
	INK_TEXT = 0,
	INK_GROUND,
	INK_EDGE,
	N_INKS
} InkKind;

static const gchar * const ink_classes[N_INKS] = {
	"lattice-code-ink", "lattice-code-ground", "lattice-code-edge"
};

#define LATTICE_TYPE_GTK_CODE_INK (lattice_gtk_code_ink_get_type())
G_DECLARE_FINAL_TYPE(LatticeGtkCodeInk, lattice_gtk_code_ink, LATTICE, GTK_CODE_INK, GtkWidget)

struct _LatticeGtkCodeInk
{
	GtkWidget parent_instance;
};

G_DEFINE_FINAL_TYPE(LatticeGtkCodeInk, lattice_gtk_code_ink, GTK_TYPE_WIDGET)

static void code_label_take_ink(GtkWidget *label);

/* another theme, light or dark: the code takes the new colours */
static void
lattice_gtk_code_ink_css_changed(
	GtkWidget         *widget,
	GtkCssStyleChange *change
){
	GtkWidget *parent = gtk_widget_get_parent(widget);

	GTK_WIDGET_CLASS(lattice_gtk_code_ink_parent_class)->css_changed(widget, change);
	if (parent != NULL)
	{
		code_label_take_ink(parent);
		gtk_widget_queue_draw(parent);
	}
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
	GtkWidget *inks[N_INKS];
	GArray    *ranges;    /* CodeRange, in order */
	GArray    *pills;     /* graphene_rect_t, of the last allocation */
	GdkRGBA    color;     /* the ink the ranges have */
	gboolean   has_color;
};

G_DEFINE_FINAL_TYPE(LatticeGtkCodeLabel, lattice_gtk_code_label, GTK_TYPE_WIDGET)

/*
 * add_room:
 *
 * Spaces out the character at @at (a byte offset into @text) by what a
 * pill beside it reaches over.  Pango puts half of a letter's spacing on
 * each side of it: a space needs no more, a letter or a bracket twice as
 * much.  @pills: how many pills touch it (a space between two of them: 2).
 */
static void
add_room(
	PangoAttrList *attrs,
	const gchar   *text,
	gsize          at,
	gint           pills
){
	gunichar ch = g_utf8_get_char(text + at);
	PangoAttribute *attr;

	if (ch == 0 || ch == '\n' || ch == '\t')
		return;
	attr = pango_attr_letter_spacing_new(PILL_OUTSET * PANGO_SCALE * ((ch == ' ') ? pills : 2));
	attr->start_index = (guint)at;
	attr->end_index = (guint)(at + (gsize)g_unichar_to_utf8(ch, NULL));
	pango_attr_list_insert(attrs, attr);
}

/* The room every pill needs beside it. */
static void
add_rooms(
	LatticeGtkCodeLabel *self,
	PangoAttrList       *attrs
){
	const gchar *text = gtk_label_get_text(GTK_LABEL(self->label));
	gsize length = strlen(text);
	gsize done = G_MAXSIZE;   /* the character the last pill spaced out after it */
	guint i;

	for (i = 0; i < self->ranges->len; i++)
	{
		const CodeRange *range = &g_array_index(self->ranges, CodeRange, i);
		const CodeRange *next = (i + 1 < self->ranges->len) ? &g_array_index(self->ranges, CodeRange, i + 1) : NULL;
		gsize start = (gsize)range->start;
		gsize end = (gsize)range->end;

		if (start > 0 && (i == 0 || (gsize)g_array_index(self->ranges, CodeRange, i - 1).end < start))
		{
			gsize before = (gsize)(g_utf8_find_prev_char(text, text + start) - text);

			if (before != done)
				add_room(attrs, text, before, 1);
		}
		if (end < length && (next == NULL || (gsize)next->start > end))
		{
			gsize after = (gsize)(g_utf8_next_char(text + end) - text);

			add_room(attrs, text, end, (next != NULL && (gsize)next->start == after) ? 2 : 1);
			done = end;
		}
	}
}

/* Gives the ranges the ink's colour, when it is another one. */
static void
code_label_take_ink(
	GtkWidget *label
){
	LatticeGtkCodeLabel *self = LATTICE_GTK_CODE_LABEL(label);
	PangoAttrList *attrs;
	GdkRGBA color;
	guint i;

	if (self->label == NULL || self->inks[INK_TEXT] == NULL)
		return;
	gtk_widget_get_color(self->inks[INK_TEXT], &color);
	if (self->has_color && gdk_rgba_equal(&color, &self->color))
		return;
	self->color = color;
	self->has_color = TRUE;
	attrs = pango_attr_list_new();
	add_rooms(self, attrs);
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
	guint i;

	for (i = 0; i < N_INKS; i++)
		g_clear_pointer(&self->inks[i], gtk_widget_unparent);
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
	guint i;

	if (self->label == NULL)
		return;
	gtk_widget_allocate(self->label, width, height, baseline, NULL);
	for (i = 0; i < N_INKS; i++)
		gtk_widget_allocate(self->inks[i], 0, 0, -1, NULL);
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
	gtk_widget_get_color(self->inks[INK_GROUND], &fill);
	gtk_widget_get_color(self->inks[INK_EDGE], &edge);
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
	self->label = lattice_gtk_markup_label(markup, "");
	gtk_widget_add_css_class(GTK_WIDGET(self), "lattice-code-text");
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
	for (i = 0; i < N_INKS; i++)
	{
		GtkWidget *ink = g_object_new(LATTICE_TYPE_GTK_CODE_INK, NULL);

		gtk_widget_add_css_class(ink, ink_classes[i]);
		gtk_widget_add_css_class(ink, style_class());
		watch_dark(ink);
		self->inks[i] = ink;
		gtk_widget_set_parent(ink, GTK_WIDGET(self));
	}
	code_label_take_ink(GTK_WIDGET(self));
	return GTK_WIDGET(self);
}

/* ── a block ─────────────────────────────────────────────────────────── */

/* the button's own icon again */
static gboolean
on_copied_shown(
	gpointer user_data
){
	gtk_button_set_icon_name(GTK_BUTTON(user_data), "edit-copy-symbolic");
	return G_SOURCE_REMOVE;
}

static void
on_copy_clicked(
	GtkButton *button,
	gpointer   user_data
){
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)), gtk_label_get_text(GTK_LABEL(user_data)));
	gtk_button_set_icon_name(button, "object-select-symbolic");
	g_timeout_add_full(G_PRIORITY_DEFAULT, COPIED_MS, on_copied_shown, g_object_ref(button), g_object_unref);
}

/*
 * lattice_gtk_code_block:
 *
 * A code block: its label (which wraps, as every message does: a long
 * line never makes the conversation scroll sideways) in a box the
 * structural CSS draws, as wide as the column, with a button beside the
 * code that copies it.  Claude Code's look has the language the block names
 * over it, in small dim letters (nullable; text, never markup).
 */
GtkWidget *
lattice_gtk_code_block(
	const gchar *markup,
	const gchar *language
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *label = lattice_gtk_markup_label(markup, "");
	GtkWidget *copy = gtk_button_new_from_icon_name("edit-copy-symbolic");
	gboolean claude = lattice_render_style_get_code_style(lattice_render_style_get_default()) ==
	                  LATTICE_CODE_STYLE_CLAUDE_CODE;

	gtk_widget_add_css_class(box, "lattice-code-block");
	gtk_widget_add_css_class(box, style_class());
	watch_dark(box);
	gtk_widget_set_hexpand(column, TRUE);
	gtk_box_append(GTK_BOX(box), column);
	if (language != NULL && claude)
	{
		GtkWidget *tag = gtk_label_new(language);

		gtk_label_set_xalign(GTK_LABEL(tag), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(tag), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(tag, "lattice-code-language");
		gtk_box_append(GTK_BOX(column), tag);
	}
	gtk_box_append(GTK_BOX(column), label);
	gtk_widget_add_css_class(copy, "flat");
	gtk_widget_add_css_class(copy, "lattice-code-copy");
	gtk_widget_set_valign(copy, GTK_ALIGN_START);
	gtk_widget_set_tooltip_text(copy, "Copy the code");
	gtk_accessible_update_property(GTK_ACCESSIBLE(copy), GTK_ACCESSIBLE_PROPERTY_LABEL, "Copy the code", -1);
	/* the label is in the same box: it lives as long as the button */
	g_signal_connect_object(copy, "clicked", G_CALLBACK(on_copy_clicked), label, 0);
	gtk_box_append(GTK_BOX(box), copy);
	return box;
}
