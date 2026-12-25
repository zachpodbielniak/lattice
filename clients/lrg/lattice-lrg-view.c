/* lattice-lrg-view.c - a widget made of functions, and what they draw with
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Most of this frontend is panels that draw themselves and a few places in
 * them that can be clicked.  LatticeLrgView is one container for all of
 * them: a table of functions, and a list of "hits", the rectangles its last
 * paint said were buttons.  A click counts when press and release land on
 * the same one.
 *
 * All text from rooms goes through LrgTextLayout, which draws it as it is:
 * no markup, no control characters, no bidi overrides.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

G_DEFINE_FINAL_TYPE(LatticeLrgView, lattice_lrg_view, LRG_TYPE_CONTAINER)

/* Layouts of short, often drawn text kept at most */
#define LABEL_CACHE (1500)

static void
hit_clear(
	gpointer data
){
	g_clear_pointer(&((LatticeLrgHit *)data)->data, g_free);
}

static void
view_measure(
	LrgWidget *widget,
	gfloat    *width,
	gfloat    *height
){
	LatticeLrgView *self = LATTICE_LRG_VIEW(widget);
	gfloat w = lrg_widget_get_width(widget);

	*width = w;
	*height = self->funcs->measure != NULL ? self->funcs->measure(self, w) : lrg_widget_get_height(widget);
}

static void
view_layout(
	LrgContainer *container
){
	LatticeLrgView *self = LATTICE_LRG_VIEW(container);

	if (self->funcs != NULL && self->funcs->layout != NULL && self->lattice != NULL)
		self->funcs->layout(self, lrg_widget_get_width(LRG_WIDGET(self)), lrg_widget_get_height(LRG_WIDGET(self)));
}

static void
view_paint(
	LrgWidget    *widget,
	LrgPaintList *list
){
	LatticeLrgView *self = LATTICE_LRG_VIEW(widget);
	gfloat x = lrg_widget_get_world_x(widget);
	gfloat y = lrg_widget_get_world_y(widget);
	gfloat w = lrg_widget_get_width(widget);
	gfloat h = lrg_widget_get_height(widget);

	g_array_set_size(self->hits, 0);
	self->clip_top = self->clip_bottom = 0.0f;
	if (self->funcs->paint != NULL)
		self->funcs->paint(self, list, x, y, w, h);
	LRG_WIDGET_CLASS(lattice_lrg_view_parent_class)->paint(widget, list);
	if (self->funcs->paint_over != NULL)
		self->funcs->paint_over(self, list, x, y, w, h);
}

/* A button held down keeps its widget a moment after its pane closed. */
static gboolean
is_orphan(
	LatticeLrgView *self
){
	return self->pane != NULL && (self->lattice == NULL || self->lattice->panes == NULL ||
	                              !g_ptr_array_find(self->lattice->panes, self->pane, NULL));
}

static gboolean
view_step(
	LrgWidget *widget,
	gfloat     delta
){
	LatticeLrgView *self = LATTICE_LRG_VIEW(widget);

	return self->funcs->step != NULL && !is_orphan(self) && self->funcs->step(self, delta);
}

static gboolean
view_event(
	LrgWidget        *widget,
	const LrgUIEvent *event
){
	LatticeLrgView *self = LATTICE_LRG_VIEW(widget);

	if (is_orphan(self))
		return FALSE;
	switch (lrg_ui_event_get_event_type(event))
	{
	case LRG_UI_EVENT_MOUSE_MOVE:
		self->pointer_x = lrg_ui_event_get_x(event);
		self->pointer_y = lrg_ui_event_get_y(event);
		/* one that holds the pointer hears of moves far away too */
		self->inside = lrg_widget_contains_point(widget, self->pointer_x, self->pointer_y);
		break;
	case LRG_UI_EVENT_POINTER_ENTER:
		/* a row that scrolled under a pointer at rest: no move comes */
		if (self->lattice != NULL)
		{
			self->pointer_x = self->lattice->pointer_x;
			self->pointer_y = self->lattice->pointer_y;
			self->inside = lrg_widget_contains_point(widget, self->pointer_x, self->pointer_y);
		}
		break;
	case LRG_UI_EVENT_POINTER_LEAVE:
		self->inside = FALSE;
		break;
	case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
		/* before what was pressed acts: it is about this pane */
		if (self->pane != NULL && self->lattice != NULL && self->pane != self->lattice->pane)
			lattice_lrg_pane_focus(self->pane);
		break;
	default:
		break;
	}
	return self->funcs->event != NULL && self->funcs->event(self, event);
}

static void
lattice_lrg_view_finalize(
	GObject *object
){
	LatticeLrgView *self = LATTICE_LRG_VIEW(object);

	if (self->destroy != NULL)
		self->destroy(self->data);
	g_clear_pointer(&self->hits, g_array_unref);
	g_clear_pointer(&self->pressed_data, g_free);
	G_OBJECT_CLASS(lattice_lrg_view_parent_class)->finalize(object);
}

static void
lattice_lrg_view_class_init(
	LatticeLrgViewClass *klass
){
	LrgWidgetClass *widget_class = LRG_WIDGET_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = lattice_lrg_view_finalize;
	widget_class->measure = view_measure;
	widget_class->paint = view_paint;
	widget_class->step = view_step;
	widget_class->handle_event = view_event;
	LRG_CONTAINER_CLASS(klass)->layout_children = view_layout;
	lrg_widget_class_set_handles_direction(widget_class, TRUE);
}

static void
lattice_lrg_view_init(
	LatticeLrgView *self
){
	self->hits = g_array_new(FALSE, TRUE, sizeof(LatticeLrgHit));
	g_array_set_clear_func(self->hits, hit_clear);
	self->pressed = -1;
}

/* Returns: (transfer full): a view calling @funcs, which stays valid */
LatticeLrgView *
lattice_lrg_view_new(
	LatticeLrgBackend         *self,
	const LatticeLrgViewFuncs *funcs,
	gpointer                   data,
	GDestroyNotify             destroy
){
	LatticeLrgView *view = g_object_new(LATTICE_TYPE_LRG_VIEW, NULL);

	view->lattice = self;
	view->funcs = funcs;
	view->data = data;
	view->destroy = destroy;
	return view;
}

/*
 * lattice_lrg_view_hit:
 *
 * Called while painting: this rectangle is the button @id.  Returns
 * whether the pointer is over it.
 */
gboolean
lattice_lrg_view_hit(
	LatticeLrgView *view,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	gint            id,
	const gchar    *data
){
	LatticeLrgHit hit;

	/* what is scrolled under something else is not there to be clicked */
	if (view->clip_bottom > view->clip_top)
	{
		gfloat bottom = MIN(y + height, view->clip_bottom);

		y = MAX(y, view->clip_top);
		height = MAX(0.0f, bottom - y);
	}
	hit.x = x;
	hit.y = y;
	hit.width = width;
	hit.height = height;
	hit.id = id;
	hit.data = g_strdup(data);
	g_array_append_val(view->hits, hit);
	return view->inside && view->pointer_x >= x && view->pointer_x < x + width && view->pointer_y >= y &&
	       view->pointer_y < y + height;
}

/* The button at a point, the one drawn last when they overlap. */
const LatticeLrgHit *
lattice_lrg_view_hit_at(
	LatticeLrgView *view,
	gfloat          x,
	gfloat          y
){
	guint i;

	for (i = view->hits->len; i > 0; i--)
	{
		const LatticeLrgHit *h = &g_array_index(view->hits, LatticeLrgHit, i - 1);

		if (x >= h->x && x < h->x + h->width && y >= h->y && y < h->y + h->height)
			return h;
	}
	return NULL;
}

/*
 * lattice_lrg_view_tip_at:
 *
 * What to say when the pointer rests in this place: the name of an icon, the
 * address behind a name.  The shell draws it, over everything.  Plain text.
 */
void
lattice_lrg_view_tip_at(
	LatticeLrgView *view,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	const gchar    *text
){
	LatticeLrgBackend *self = view->lattice;

	if (text == NULL || *text == '\0' || !view->inside || view->pressed >= 0 || view->pointer_x < x || view->pointer_x >= x + width ||
	    view->pointer_y < y || view->pointer_y >= y + height)
		return;
	g_free(self->tip_next);
	self->tip_next = g_strdup(text);
	self->tip_x = x + width * 0.5f;
	self->tip_y = y;
	self->tip_height = height;
}

/* The same for what was last made to be clicked. */
void
lattice_lrg_view_tip(
	LatticeLrgView *view,
	const gchar    *text
){
	const LatticeLrgHit *hit = view->hits->len > 0 ? &g_array_index(view->hits, LatticeLrgHit, view->hits->len - 1) : NULL;

	if (hit != NULL)
		lattice_lrg_view_tip_at(view, hit->x, hit->y, hit->width, hit->height, text);
}

/* The button a left click just ended on, or NULL. */
const LatticeLrgHit *
lattice_lrg_view_clicked(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	const LatticeLrgHit *hit;
	gint pressed = view->pressed;

	if (lrg_ui_event_get_button(event) != 0)
		return NULL;
	switch (lrg_ui_event_get_event_type(event))
	{
	case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
		hit = lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event));
		view->pressed = hit != NULL ? hit->id : -1;
		g_free(view->pressed_data);
		view->pressed_data = hit != NULL ? g_strdup(hit->data) : NULL;
		return NULL;
	case LRG_UI_EVENT_MOUSE_BUTTON_UP:
		view->pressed = -1;
		hit = lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event));
		return hit != NULL && hit->id == pressed && g_strcmp0(hit->data, view->pressed_data) == 0 ? hit : NULL;
	default:
		return NULL;
	}
}

/* ── text ─────────────────────────────────────────────────────────────── */

/* The laid out form of a short text, from the cache. */
static LrgTextLayout *
label_layout(
	LatticeLrgBackend *self,
	const gchar       *text,
	gfloat             width,
	gfloat             size,
	LrgFace            face
){
	g_autofree gchar *key = g_strdup_printf("%d %d %d %s", (gint)face, (gint)(size * 4.0f), (gint)width, text);
	LrgTextLayout *layout = g_hash_table_lookup(self->labels, key);

	if (layout != NULL)
		return layout;
	if (g_hash_table_size(self->labels) > LABEL_CACHE)
		g_hash_table_remove_all(self->labels);
	layout = lrg_text_layout_new(text);
	lrg_text_layout_set_fonts(layout, self->faces[LRG_FACE_REGULAR], self->faces[LRG_FACE_BOLD], NULL,
	                          self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(layout, size);
	lrg_text_layout_set_width(layout, width);
	lrg_text_layout_set_line_height(layout, 1.25f);
	if (width > 0.0f)
		lrg_text_layout_set_max_lines(layout, 1);
	if (face != LRG_FACE_REGULAR)
		lrg_text_layout_add_span(layout, 0, G_MAXSIZE,
		                         face == LRG_FACE_BOLD ? LRG_TEXT_LAYOUT_STYLE_BOLD : LRG_TEXT_LAYOUT_STYLE_MONO,
		                         NULL, NULL, 1.0f, NULL);
	g_hash_table_insert(self->labels, g_steal_pointer(&key), layout);
	return layout;
}

/*
 * lattice_lrg_paint_label:
 *
 * One line of text, cut with an ellipsis at @width (0: never).  @y is the
 * top of the line.  Returns the width drawn.
 */
gfloat
lattice_lrg_paint_label(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	const gchar       *text,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             size,
	LrgFace            face,
	const GrlColor    *color
){
	LrgTextLayout *layout;
	gfloat w = 0.0f;

	if (text == NULL || *text == '\0' || width < 0.0f)
		return 0.0f;
	layout = label_layout(self, text, width, size, face);
	lrg_text_layout_paint(layout, list, x, y, color);
	lrg_text_layout_get_size(layout, &w, NULL);
	return w;
}

/* How wide a line of text is. */
gfloat
lattice_lrg_label_width(
	LatticeLrgBackend *self,
	const gchar       *text,
	gfloat             size,
	LrgFace            face
){
	gfloat w = 0.0f;

	if (text != NULL && *text != '\0')
		lrg_text_layout_get_size(label_layout(self, text, 0.0f, size, face), &w, NULL);
	return w;
}

/* ── small parts drawn everywhere ─────────────────────────────────────── */

/* A person's or room's picture, or its initials on a colour of its own. */
void
lattice_lrg_paint_avatar(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	const gchar       *id,
	const gchar       *name,
	const gchar       *mxc,
	gfloat             x,
	gfloat             y,
	gfloat             size
){
	GrlTexture *texture = mxc != NULL && *mxc != '\0' ? lattice_lrg_media_get(self, mxc, 96) : NULL;
	gfloat radius = MIN(size * 0.5f, self->look_radius * size / 36.0f + 4.0f);
	LatticeLrgRgb own = lattice_lrg_sender_color(&self->palette, id);
	GrlColor from = lattice_lrg_color(own, 1.0);
	GrlColor to = lattice_lrg_color(lattice_lrg_mix(own, self->palette.accent, 0.55), 1.0);
	LrgPaintGradient gradient;
	LrgCornerRadii radii;

	if (texture != NULL)
	{
		lrg_paint_list_image(list, texture, NULL, x, y, size, size, radius, NULL);
		return;
	}
	lrg_corner_radii_init_uniform(&radii, radius);
	lrg_paint_gradient_init_linear(&gradient, &from, &to, 135.0f);
	lrg_paint_list_rect_ex(list, x, y, size, size, &radii, &from, &gradient, 0.0f, NULL);
	{
		g_autofree gchar *letters = lattice_lrg_initials(name);
		LatticeLrgRgb ink = { 17, 17, 27 };
		LatticeLrgRgb seen = lattice_lrg_readable(ink, lattice_lrg_mix(own, self->palette.accent, 0.3), 4.5);
		GrlColor c = lattice_lrg_color(seen, 1.0);
		gfloat fs = roundf(size * 0.38f);
		gfloat w = lattice_lrg_label_width(self, letters, fs, LRG_FACE_BOLD);

		lattice_lrg_paint_label(self, list, letters, x + (size - w) * 0.5f, y + (size - fs * 1.25f) * 0.5f, 0.0f, fs,
		                        LRG_FACE_BOLD, &c);
	}
}

/* An unread count, its right end at @right.  Returns its width. */
gfloat
lattice_lrg_paint_badge(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	guint              count,
	gboolean           highlight,
	gfloat             right,
	gfloat             middle
){
	g_autofree gchar *text = count > 999 ? g_strdup("999+") : g_strdup_printf("%u", count);
	LatticeLrgRgb ground = highlight ? self->palette.error : self->palette.accent;
	LatticeLrgRgb ink = lattice_lrg_readable(self->palette.on_accent, ground, 4.5);
	GrlColor bg = lattice_lrg_color(ground, 1.0);
	GrlColor fg = lattice_lrg_color(ink, 1.0);
	GrlColor glow = lattice_lrg_color(ground, highlight ? 0.55 : 0.30);
	gfloat w = lattice_lrg_label_width(self, text, 11.0f, LRG_FACE_BOLD);
	gfloat width = MAX(20.0f, w + 12.0f);
	gfloat x = right - width;

	if (count == 0)
		return 0.0f;
	if (self->effects.bloom)
		lrg_paint_list_shadow(list, x, middle - 10.0f, width, 20.0f, 10.0f, 10.0f, 0.0f, 0.0f, 0.0f, &glow);
	lrg_paint_list_rect(list, x, middle - 10.0f, width, 20.0f, 10.0f, &bg);
	lattice_lrg_paint_label(self, list, text, x + (width - w) * 0.5f, middle - 7.0f, 0.0f, 11.0f, LRG_FACE_BOLD, &fg);
	return width;
}

/*
 * lattice_lrg_paint_button:
 *
 * A button with an icon, a label or both, and its hit.  Returns whether the
 * pointer is over it.
 */
gboolean
lattice_lrg_paint_button(
	LatticeLrgView *view,
	LrgPaintList   *list,
	LrgIcon         icon,
	const gchar    *label,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	gboolean        primary,
	gint            id
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	gboolean over = lattice_lrg_view_hit(view, x, y, width, height, id, NULL);
	gboolean down = over && view->pressed == id;
	gfloat radius = MIN(height * 0.5f, (gfloat)lattice_scene_get_number(self->scene, "accent.radius"));
	GrlColor fg = lattice_lrg_color(primary ? p->on_accent : over ? p->text : p->dim, 1.0);
	gfloat inner = 0.0f;
	gfloat at;

	if (primary)
	{
		GrlColor from = lattice_lrg_color(p->accent, 1.0);
		GrlColor to = lattice_lrg_color(lattice_lrg_mix(p->accent, p->background[2], 0.45), 1.0);
		GrlColor glow = lattice_lrg_color(p->accent, over ? 0.65 : 0.35);
		LrgPaintGradient gradient;
		LrgCornerRadii radii;

		lrg_corner_radii_init_uniform(&radii, radius);
		lrg_paint_gradient_init_linear(&gradient, &from, &to, 100.0f);
		if (self->effects.bloom)
			lrg_paint_list_shadow(list, x, y, width, height, radius, over ? 18.0f : 11.0f, 0.0f, 0.0f, 0.0f, &glow);
		lrg_paint_list_rect_ex(list, x, y, width, height, &radii, &from, &gradient, 0.0f, NULL);
	}
	else if (over)
	{
		GrlColor bg = lattice_lrg_color(p->highlight, down ? 0.30 : 0.16);

		lrg_paint_list_rect(list, x, y, width, height, radius, &bg);
	}
	if (label != NULL)
		inner = lattice_lrg_label_width(self, label, 13.0f, LRG_FACE_BOLD);
	if (icon != LRG_ICON_NONE)
		inner += label != NULL ? 22.0f : 16.0f;
	at = x + (width - inner) * 0.5f;
	if (icon != LRG_ICON_NONE)
	{
		lrg_paint_list_icon(list, icon, at, y + (height - 16.0f) * 0.5f, 16.0f, 1.8f, &fg);
		at += 22.0f;
	}
	if (label != NULL)
		lattice_lrg_paint_label(self, list, label, at, y + (height - 16.0f) * 0.5f, 0.0f, 13.0f, LRG_FACE_BOLD, &fg);
	return over;
}

/* Our own signs, for what the icons of libregnum lack. */
void
lattice_lrg_paint_glyph(
	LrgPaintList    *list,
	LatticeLrgGlyph  glyph,
	gfloat           cx,
	gfloat           cy,
	gfloat           k,
	const GrlColor  *color
){
	guint i;

	switch (glyph)
	{
	case LATTICE_LRG_GLYPH_MICROPHONE_OFF:
	case LATTICE_LRG_GLYPH_MICROPHONE:
		lrg_paint_list_rect(list, cx - 3.0f * k, cy - 9.0f * k, 6.0f * k, 11.0f * k, 3.0f * k, color);
		for (i = 0; i < 8; i++)
		{
			gfloat a = (gfloat)i * (gfloat)G_PI / 8.0f;
			gfloat b = (gfloat)(i + 1) * (gfloat)G_PI / 8.0f;

			lrg_paint_list_line(list, cx + 6.0f * k * cosf(a), cy - 1.0f * k + 6.0f * k * sinf(a), cx + 6.0f * k * cosf(b),
			                    cy - 1.0f * k + 6.0f * k * sinf(b), 1.6f * k, color);
		}
		lrg_paint_list_line(list, cx, cy + 5.0f * k, cx, cy + 9.0f * k, 1.6f * k, color);
		lrg_paint_list_line(list, cx - 4.0f * k, cy + 9.0f * k, cx + 4.0f * k, cy + 9.0f * k, 1.6f * k, color);
		break;
	case LATTICE_LRG_GLYPH_SMILE:
		lrg_paint_list_border(list, cx - 8.5f * k, cy - 8.5f * k, 17.0f * k, 17.0f * k, 8.5f * k, 1.6f * k, color);
		lrg_paint_list_circle(list, cx - 3.0f * k, cy - 2.5f * k, 1.3f * k, color);
		lrg_paint_list_circle(list, cx + 3.0f * k, cy - 2.5f * k, 1.3f * k, color);
		for (i = 0; i < 6; i++)
		{
			gfloat a = 0.45f + (gfloat)i * 0.374f;
			gfloat b = a + 0.374f;

			lrg_paint_list_line(list, cx + 4.6f * k * cosf(a), cy + 4.6f * k * sinf(a), cx + 4.6f * k * cosf(b), cy + 4.6f * k * sinf(b), 1.5f * k,
			                    color);
		}
		break;
	case LATTICE_LRG_GLYPH_CAMERA:
	case LATTICE_LRG_GLYPH_CAMERA_OFF:
		lrg_paint_list_border(list, cx - 9.0f * k, cy - 6.0f * k, 12.0f * k, 12.0f * k, 3.0f * k, 1.7f * k, color);
		lrg_paint_list_triangle(list, cx + 4.0f * k, cy, cx + 9.0f * k, cy + 5.0f * k, cx + 9.0f * k, cy - 5.0f * k, color);
		break;
	case LATTICE_LRG_GLYPH_PHONE:
	case LATTICE_LRG_GLYPH_HANG_UP:
	{
		/* a handset: an arc with its two ends, lying down to hang up */
		gfloat turn = glyph == LATTICE_LRG_GLYPH_PHONE ? -2.36f : 0.0f;
		gfloat c = cosf(turn);
		gfloat d = sinf(turn);
		gfloat px[8];
		gfloat py[8];

		for (i = 0; i < 8; i++)
		{
			gfloat a = -2.75f + (gfloat)i * 0.337f;
			gfloat ax = 8.5f * k * cosf(a);
			gfloat ay = 6.5f * k * sinf(a) + 3.0f * k;

			px[i] = cx + ax * c - ay * d;
			py[i] = cy + ax * d + ay * c;
		}
		for (i = 0; i < 7; i++)
			lrg_paint_list_line(list, px[i], py[i], px[i + 1], py[i + 1], 3.0f * k, color);
		lrg_paint_list_circle(list, px[0], py[0], 2.9f * k, color);
		lrg_paint_list_circle(list, px[7], py[7], 2.9f * k, color);
		break;
	}
	case LATTICE_LRG_GLYPH_SCREEN:
		lrg_paint_list_border(list, cx - 9.5f * k, cy - 7.5f * k, 19.0f * k, 13.0f * k, 2.5f * k, 1.7f * k, color);
		lrg_paint_list_line(list, cx - 4.0f * k, cy + 8.5f * k, cx + 4.0f * k, cy + 8.5f * k, 1.7f * k, color);
		lrg_paint_list_line(list, cx, cy + 2.5f * k, cx, cy - 4.0f * k, 1.7f * k, color);
		lrg_paint_list_line(list, cx - 3.0f * k, cy - 1.0f * k, cx, cy - 4.0f * k, 1.7f * k, color);
		lrg_paint_list_line(list, cx + 3.0f * k, cy - 1.0f * k, cx, cy - 4.0f * k, 1.7f * k, color);
		break;
	case LATTICE_LRG_GLYPH_STICKER:
	default:
		/* a sheet with its corner turned up */
		lrg_paint_list_line(list, cx - 8.0f * k, cy - 8.0f * k, cx + 8.0f * k, cy - 8.0f * k, 1.6f * k, color);
		lrg_paint_list_line(list, cx - 8.0f * k, cy - 8.0f * k, cx - 8.0f * k, cy + 8.0f * k, 1.6f * k, color);
		lrg_paint_list_line(list, cx + 8.0f * k, cy - 8.0f * k, cx + 8.0f * k, cy + 1.0f * k, 1.6f * k, color);
		lrg_paint_list_line(list, cx - 8.0f * k, cy + 8.0f * k, cx + 1.0f * k, cy + 8.0f * k, 1.6f * k, color);
		lrg_paint_list_triangle(list, cx + 1.0f * k, cy + 8.0f * k, cx + 8.0f * k, cy + 1.0f * k, cx + 1.0f * k, cy + 1.0f * k, color);
		break;
	}
	/* off: struck through */
	if (glyph == LATTICE_LRG_GLYPH_MICROPHONE_OFF || glyph == LATTICE_LRG_GLYPH_CAMERA_OFF)
		lrg_paint_list_line(list, cx - 9.0f * k, cy - 9.0f * k, cx + 9.0f * k, cy + 9.0f * k, 2.0f * k, color);
}

/*
 * lattice_lrg_paint_tool:
 *
 * A round button with a sign of our own, and its hit.  Returns whether the
 * pointer is over it.
 */
gboolean
lattice_lrg_paint_tool(
	LatticeLrgView  *view,
	LrgPaintList    *list,
	LatticeLrgGlyph  glyph,
	gfloat           x,
	gfloat           y,
	gfloat           size,
	gint             id
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	gboolean over = lattice_lrg_paint_button(view, list, LRG_ICON_NONE, NULL, x, y, size, size, FALSE, id);
	GrlColor fg = lattice_lrg_color(over ? p->text : p->dim, 1.0);
	gfloat cx = x + size * 0.5f;
	gfloat cy = y + size * 0.5f;

	lattice_lrg_paint_glyph(list, glyph, cx, cy, 1.0f, &fg);
	return over;
}
