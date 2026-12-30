/* lattice-lrg-picker.c - emoji, stickers and reactions to choose from
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A grid with a search over it, opened from the composer, /sticker, or a
 * message's reaction button.  Its keys are the profile's
 * (lattice_keymap_feed_picker()): typing filters at once, except in doom
 * and vim, which start on the grid.
 *
 * Only the cells on screen are drawn, so only their pictures are loaded.
 * It belongs to the conversation it was opened in and closes with it.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define PICKER_WIDTH  (432.0f)
#define PICKER_HEIGHT (420.0f)
#define HEAD          (54.0f)
#define FOOT          (30.0f)
#define PAD           (12.0f)

typedef struct
{
	LatticeLrgPickKind  kind;
	gchar              *event_id;   /* what a reaction is for */
	GPtrArray          *picks;      /* LatticeLrgPick */
	gint                selected;
	gfloat              scroll;
	gfloat              pointer_x;  /* the pointer chooses only once it moved */
	gfloat              pointer_y;
	LrgSpring           open;
} Picker;

static void
picker_free(
	gpointer data
){
	Picker *p = data;

	g_free(p->event_id);
	g_clear_pointer(&p->picks, g_ptr_array_unref);
	g_free(p);
}

static Picker *
picker_of(
	LatticeLrgBackend *self
){
	return self->picker_view != NULL ? self->picker_view->data : NULL;
}

/* ── where things are ─────────────────────────────────────────────────── */

static gfloat
cell_size(
	Picker *p
){
	return p->kind == LATTICE_LRG_PICK_STICKER ? 92.0f : 40.0f;
}

/* The sheet, over the composer's right end or as large as fits. */
static void
place(
	LatticeLrgBackend *self,
	gfloat             width,
	gfloat             height,
	gfloat            *x,
	gfloat            *y,
	gfloat            *w,
	gfloat            *h
){
	LrgWidget *bar = LRG_WIDGET(self->pane->bar);
	gfloat over = lattice_lrg_frame_height(self) + 8.0f;
	gfloat bottom = lrg_widget_get_world_y(bar) - lrg_widget_get_world_y(LRG_WIDGET(self->shell));
	gfloat right = lrg_widget_get_world_x(bar) - lrg_widget_get_world_x(LRG_WIDGET(self->shell)) + lrg_widget_get_width(bar);

	/* never under the title bar, which takes what is pressed there */
	*w = MIN(PICKER_WIDTH, width - 16.0f);
	*h = CLAMP(bottom - over - 8.0f, MIN(200.0f, height - over - 8.0f), PICKER_HEIGHT);
	*x = CLAMP(right - *w - 14.0f, 8.0f, MAX(8.0f, width - *w - 8.0f));
	*y = CLAMP(bottom - *h - 6.0f, over, MAX(over, height - *h - 8.0f));
}

static gint
columns_of(
	Picker *p,
	gfloat  w
){
	return MAX(1, (gint)floorf((w - PAD * 2.0f) / cell_size(p)));
}

/* Keeps the grid within its ends, and with @reveal the selection in sight. */
static void
settle(
	Picker   *p,
	gfloat    w,
	gfloat    h,
	gboolean  reveal
){
	gfloat cell = cell_size(p);
	gint columns = columns_of(p, w);
	gfloat view = MAX(cell, h - HEAD - FOOT);
	gfloat all = (gfloat)((p->picks->len + (guint)columns - 1) / (guint)columns) * cell;

	if (reveal && p->selected >= 0)
	{
		gfloat top = (gfloat)(p->selected / columns) * cell;

		p->scroll = CLAMP(p->scroll, top + cell - view, top);
	}
	p->scroll = CLAMP(p->scroll, 0.0f, MAX(0.0f, all - view));
}

/* ── opening and closing ──────────────────────────────────────────────── */

static void
fill(
	LatticeLrgBackend *self
){
	Picker *p = picker_of(self);

	g_clear_pointer(&p->picks, g_ptr_array_unref);
	p->picks = lattice_lrg_picks(self->app, self->pane->room_id, p->kind, lrg_text_input_get_text(self->picker_entry));
	p->selected = p->picks->len > 0 ? 0 : -1;
	p->scroll = 0.0f;
	lattice_lrg_wake(self);
}

static void
on_search(
	LrgTextInput *entry,
	gpointer      user_data
){
	(void)entry;
	if (picker_of(user_data) != NULL)
		fill(user_data);
}

/* Local packs are read from the disk after the start. */
static void
on_packs_loaded(
	LatticeStickerStore *store,
	gpointer             user_data
){
	(void)store;
	if (picker_of(user_data) != NULL)
		fill(user_data);
}

gboolean
lattice_lrg_picker_is_open(
	LatticeLrgBackend *self
){
	return picker_of(self) != NULL;
}

void
lattice_lrg_close_picker(
	LatticeLrgBackend *self
){
	if (!lattice_lrg_picker_is_open(self))
		return;
	picker_free(g_steal_pointer(&self->picker_view->data));
	lrg_widget_set_visible(LRG_WIDGET(self->picker_view), FALSE);
	if (self->canvas != NULL && lrg_canvas_get_focused_widget(self->canvas) == LRG_WIDGET(self->picker_entry))
		lrg_canvas_set_focused_widget(self->canvas, NULL);
	lattice_lrg_wake(self);
}

/* @event_id: the message to react to, with LATTICE_LRG_PICK_REACTION. */
void
lattice_lrg_open_picker(
	LatticeLrgBackend  *self,
	LatticeLrgPickKind  kind,
	const gchar        *event_id
){
	LatticeStickerStore *store;
	Picker *p;

	lattice_lrg_close_picker(self);
	if (self->pane->controller == NULL || lattice_lrg_is_locked(self) || lattice_lrg_is_covered(self))
		return;
	lattice_lrg_close_menu(self);
	p = g_new0(Picker, 1);
	p->kind = kind;
	p->event_id = g_strdup(event_id);
	p->picks = g_ptr_array_new();
	p->pointer_x = self->pointer_x;
	p->pointer_y = self->pointer_y;
	lrg_spring_init_full(&p->open, 0.0f, 0.18f, 1.0f);
	lrg_spring_set_target(&p->open, 1.0f);
	self->picker_view->data = p;
	store = lattice_app_get_stickers(self->app);
	if (!lattice_sticker_store_is_loaded(store) && !lattice_sticker_store_is_loading(store))
		lattice_sticker_store_load_async(store, NULL, NULL, NULL);
	g_signal_handlers_disconnect_by_func(store, on_packs_loaded, self);
	g_signal_connect_object(store, "loaded", G_CALLBACK(on_packs_loaded), self, 0);
	lrg_text_input_set_text(self->picker_entry, "");
	fill(self);
	lrg_widget_set_visible(LRG_WIDGET(self->picker_view), TRUE);
	lrg_canvas_set_focused_widget(self->canvas,
	                              lattice_keymap_is_modal(self->keymap) ? NULL : LRG_WIDGET(self->picker_entry));
	lattice_lrg_shell_relayout(self);
}

/* ── choosing ─────────────────────────────────────────────────────────── */

static void
choose(
	LatticeLrgBackend *self,
	gint               index
){
	Picker *p = picker_of(self);
	g_autoptr(LatticeSticker) sticker = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *event_id = NULL;
	LatticeLrgPick *pick;
	LatticeLrgPickKind kind;

	if (p == NULL || index < 0 || (guint)index >= p->picks->len)
		return;
	pick = g_ptr_array_index(p->picks, index);
	kind = p->kind;
	text = g_strdup(pick->text);
	event_id = g_strdup(p->event_id);
	if (pick->sticker != NULL)
		sticker = g_object_ref(pick->sticker);
	lattice_lrg_close_picker(self);
	switch (kind)
	{
	case LATTICE_LRG_PICK_STICKER:
		lattice_lrg_send_sticker(self->pane, sticker);
		break;
	case LATTICE_LRG_PICK_REACTION:
		/* a custom emoji is reacted with by its picture */
		(void)lattice_chat_controller_toggle_reaction(self->pane->controller, event_id,
		                                              sticker != NULL ? lattice_sticker_get_url(sticker) : text, &error);
		break;
	case LATTICE_LRG_PICK_EMOJI:
	default:
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
		lrg_text_area_insert(self->pane->entry, text);
		break;
	}
	if (error != NULL)
		lattice_lrg_set_status(self, error->message);
}

/* Keys while the picker is open. */
gboolean
lattice_lrg_picker_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	Picker *p = picker_of(self);
	gboolean typing;
	LatticePickerAction action;
	gfloat x;
	gfloat y;
	gfloat w;
	gfloat h;

	if (p == NULL)
		return FALSE;
	typing = lrg_canvas_get_focused_widget(self->canvas) == LRG_WIDGET(self->picker_entry);
	action = lattice_keymap_feed_picker(self->keymap, key, typing);
	lattice_lrg_wake(self);
	switch (action)
	{
	case LATTICE_PICKER_PASS:
		/* typed into the search; on the grid no key falls through to the room */
		return !typing;
	case LATTICE_PICKER_PENDING:
		return TRUE;
	case LATTICE_PICKER_CLOSE:
		lattice_lrg_close_picker(self);
		return TRUE;
	case LATTICE_PICKER_SEARCH:
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->picker_entry));
		return TRUE;
	case LATTICE_PICKER_BROWSE:
		lrg_canvas_set_focused_widget(self->canvas, NULL);
		return TRUE;
	case LATTICE_PICKER_CHOOSE:
		choose(self, p->selected);
		return TRUE;
	default:
		break;
	}
	place(self, (gfloat)self->width, (gfloat)self->height, &x, &y, &w, &h);
	p->selected = lattice_lrg_grid_move(action, p->selected, (gint)p->picks->len, columns_of(p, w),
	                                    (gint)((h - HEAD - FOOT) / cell_size(p)));
	settle(p, w, h, TRUE);
	/* the pointer resting on a cell must not take it back */
	p->pointer_x = self->pointer_x;
	p->pointer_y = self->pointer_y;
	return TRUE;
}

/* ── the view ─────────────────────────────────────────────────────────── */

static void
picker_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	gfloat x;
	gfloat y;
	gfloat w;
	gfloat h;

	if (view->data == NULL || view->lattice->picker_entry == NULL)
		return;
	place(view->lattice, width, height, &x, &y, &w, &h);
	lrg_widget_allocate(LRG_WIDGET(view->lattice->picker_entry), x + PAD, y + PAD, w - PAD * 2.0f, 34.0f);
}

static void
paint_pick(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	LatticeLrgPick    *pick,
	gfloat             x,
	gfloat             y,
	gfloat             size
){
	GrlTexture *texture = NULL;
	gfloat inner = size - 12.0f;

	if (pick->sticker == NULL)
	{
		GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
		gfloat w = lattice_lrg_label_width(self, pick->text, 24.0f, LRG_FACE_REGULAR);

		lattice_lrg_paint_label(self, list, pick->text, x + (size - w) * 0.5f, y + 5.0f, 0.0f, 24.0f, LRG_FACE_REGULAR, &fg);
		return;
	}
	if (lattice_sticker_get_url(pick->sticker) != NULL)
		texture = lattice_lrg_media_get(self, lattice_sticker_get_url(pick->sticker), 160);
	if (texture == NULL && lattice_sticker_get_path(pick->sticker) != NULL)
		texture = lattice_lrg_media_get_file(self, lattice_sticker_get_path(pick->sticker), 160);
	if (texture != NULL)
	{
		gdouble w = 0.0;
		gdouble h = 0.0;

		lattice_lrg_fit_size((guint)grl_texture_get_width(texture), (guint)grl_texture_get_height(texture), inner, inner, &w, &h);
		w = MIN(w, inner);
		h = MIN(h, inner);
		lrg_paint_list_image(list, texture, NULL, x + (size - (gfloat)w) * 0.5f, y + (size - (gfloat)h) * 0.5f, (gfloat)w,
		                     (gfloat)h, 4.0f, NULL);
	}
	else
	{
		GrlColor bg = lattice_lrg_color(self->palette.dim, 0.18);

		lrg_paint_list_rect(list, x + 6.0f, y + 6.0f, inner, inner, 8.0f, &bg);
	}
}

static void
picker_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	Picker *p = view->data;
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	gboolean moved;
	gfloat left;
	gfloat top;
	gfloat w;
	gfloat h;
	gfloat cell;
	gint columns;
	guint i;

	if (p == NULL)
		return;
	place(self, width, height, &left, &top, &w, &h);
	left += x;
	top += y;
	settle(p, w, h, FALSE);
	cell = cell_size(p);
	columns = columns_of(p, w);
	moved = self->pointer_x != p->pointer_x || self->pointer_y != p->pointer_y;
	lattice_lrg_paint_sheet(self, list, left, top, w, h);
	/* a press on the sheet is not one beside it */
	(void)lattice_lrg_view_hit(view, left, top, w, h, -2, NULL);
	lrg_paint_list_push_clip(list, left, top + HEAD, w, h - HEAD - FOOT);
	for (i = (guint)MAX(0, (gint)(p->scroll / cell)) * (guint)columns; i < p->picks->len; i++)
	{
		gfloat cx = left + PAD + (gfloat)(i % (guint)columns) * cell;
		gfloat cy = top + HEAD + (gfloat)(i / (guint)columns) * cell - p->scroll;
		gfloat from = MAX(cy, top + HEAD);
		gfloat to = MIN(cy + cell, top + h - FOOT);

		if (cy >= top + h - FOOT)
			break;
		if (to > from && lattice_lrg_view_hit(view, cx, from, cell, to - from, (gint)i, NULL) && moved)
			p->selected = (gint)i;
		if ((gint)i == p->selected)
			lattice_lrg_paint_selection(self, list, cx, cy, cell, cell, 1.0);
		paint_pick(self, list, g_ptr_array_index(p->picks, i), cx, cy, cell);
	}
	lrg_paint_list_pop_clip(list);
	if (p->selected >= 0 && (guint)p->selected < p->picks->len)
		lattice_lrg_paint_label(self, list, ((LatticeLrgPick *)g_ptr_array_index(p->picks, p->selected))->name, left + PAD + 4.0f,
		                        top + h - FOOT + 7.0f, w - PAD * 2.0f, 12.5f, LRG_FACE_REGULAR, &dim);
	else
	{
		LatticeStickerStore *store = lattice_app_get_stickers(self->app);
		const gchar *text = !lattice_sticker_store_is_loaded(store) ? "Loading sticker packs\xe2\x80\xa6"
		                    : *lrg_text_input_get_text(self->picker_entry) != '\0' ? "Nothing found"
		                    : "No stickers in this room or in ~/.local/share/lattice/stickers";

		lattice_lrg_paint_label(self, list, text, left + PAD + 4.0f, top + HEAD + 10.0f, w - PAD * 2.0f, 13.0f, LRG_FACE_REGULAR,
		                        &dim);
	}
}

static gboolean
picker_step(
	LatticeLrgView *view,
	gfloat          delta
){
	Picker *p = view->data;

	if (p == NULL)
		return FALSE;
	if (!view->lattice->effects.animations)
	{
		lrg_spring_snap(&p->open, 1.0f);
		return FALSE;
	}
	return lrg_spring_step(&p->open, delta);
}

static gboolean
picker_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	Picker *p = view->data;
	const LatticeLrgHit *hit;
	gfloat x;
	gfloat y;
	gfloat w;
	gfloat h;

	if (p == NULL)
		return FALSE;
	if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_SCROLL)
	{
		place(self, (gfloat)self->width, (gfloat)self->height, &x, &y, &w, &h);
		p->scroll -= lrg_ui_event_get_scroll_y(event) * 56.0f;
		settle(p, w, h, FALSE);
		lattice_lrg_wake(self);
		return TRUE;
	}
	if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN &&
	    lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event)) == NULL)
	{
		lattice_lrg_close_picker(self);
		return TRUE;
	}
	hit = lattice_lrg_view_clicked(view, event);
	if (hit != NULL && hit->id >= 0)
		choose(self, hit->id);
	return TRUE;
}

static const LatticeLrgViewFuncs picker_funcs = { NULL, picker_layout, picker_paint, NULL, picker_step, picker_event };

void
lattice_lrg_picker_build(
	LatticeLrgBackend *self
){
	self->picker_view = lattice_lrg_view_new(self, &picker_funcs, NULL, NULL);
	self->picker_entry = lrg_text_input_new_with_placeholder("Search");
	g_signal_connect(self->picker_entry, "text-changed", G_CALLBACK(on_search), self);
	lrg_container_add_child(LRG_CONTAINER(self->picker_view), LRG_WIDGET(self->picker_entry));
	g_object_unref(self->picker_entry);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->picker_view));
	g_object_unref(self->picker_view);
	lrg_widget_set_visible(LRG_WIDGET(self->picker_view), FALSE);
}
