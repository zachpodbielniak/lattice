/* lattice-lrg-gif.c - a plugin's wall of pictures (a GIF search)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeApp::plugin-media-picker gives a LatticeMediaPicker: groups (a
 * provider each) of pictures.  The library fetches the previews from the
 * plugin's approved sites, checks them, and sends the one that is chosen to
 * the room the command was typed in; this file only draws and points.  Only
 * what is on screen is fetched, and it plays as ui.gif_autoplay says.
 *
 * A plugin's cards (films to ask for) are taller, with their title and note
 * under the poster; one that is chosen opens a form over the wall with its
 * description and a button per action (lattice_media_picker_act()).
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define CELL_W (168.0f)
#define CELL_H (126.0f)
#define GAP    (10.0f)

/* a card: its poster, and two lines under it */
#define POSTER_H (224.0f)
#define CARD_H   (POSTER_H + 42.0f)

typedef struct
{
	LatticeLrgForm     *form;       /* the owner; not counted */
	LatticeMediaPicker *picker;
	gulong              group_id;
	gulong              closed_id;
	gint                chosen;     /* a picture, or -1 */
	gboolean            sending;
	gboolean            below;      /* the keys are at "More", under the pictures */
	GHashTable         *asked;      /* pictures whose preview was asked for */
	guint               columns;    /* as it was drawn */
	gfloat              pointer_x;  /* where the pointer was: one that rests chooses nothing */
	gfloat              pointer_y;
} Gif;

static void
gif_free(
	gpointer data
){
	Gif *g = data;

	g_hash_table_unref(g->asked);
	g_object_unref(g->picker);
	g_free(g);
}

static void
gif_closed(
	LatticeLrgForm *form
){
	Gif *g = form->data;

	g_clear_signal_handler(&g->group_id, g->picker);
	g_clear_signal_handler(&g->closed_id, g->picker);
	/* its fetches stop */
	lattice_media_picker_close(g->picker);
	lattice_lrg_media_forget(form->self, "pick:");
}

static void
on_group(
	LatticeMediaPicker *picker,
	const gchar        *group,
	gpointer            user_data
){
	(void)picker;
	(void)group;
	lattice_lrg_form_update(user_data);
}

static void
on_closed(
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	LatticeLrgForm *form = user_data;

	(void)picker;
	lattice_lrg_close_form(form);
}

/* how high a cell of @items is, all of it and its picture: a group holds
 * pictures or cards */
static gfloat
cell_height(
	GListModel *items,
	gfloat     *picture
){
	g_autoptr(LatticeMediaPickerItem) first = items != NULL ? g_list_model_get_item(items, 0) : NULL;
	gboolean cards = first != NULL && lattice_media_picker_item_get_is_card(first);

	if (picture != NULL)
		*picture = cards ? POSTER_H : CELL_H;
	return cards ? CARD_H : CELL_H;
}

static GListModel *
items_of(
	LatticeLrgForm *form
){
	return form->section != NULL ? lattice_media_picker_get_items(((Gif *)form->data)->picker, form->section) : NULL;
}

static void
gif_fill(
	LatticeLrgForm *form
){
	Gif *g = form->data;
	g_auto(GStrv) groups = lattice_media_picker_dup_groups(g->picker);
	LatticeLrgFormRow *row;
	guint i;

	for (i = 0; groups != NULL && groups[i] != NULL; i++)
		lattice_lrg_form_section(form, groups[i], groups[i]);
	for (i = 0; groups != NULL && groups[i] != NULL; i++)
	{
		const gchar *status = lattice_media_picker_get_group_status(g->picker, groups[i]);
		gboolean loading = lattice_media_picker_get_group_loading(g->picker, groups[i]);
		GListModel *items = lattice_media_picker_get_items(g->picker, groups[i]);
		guint n = items != NULL ? g_list_model_get_n_items(items) : 0;
		guint columns = MAX(1u, g->columns);

		if (loading || status != NULL || n == 0)
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, groups[i], NULL, loading ? "Searching\xe2\x80\xa6"
			                           : status != NULL ? status : "Nothing was found.", NULL);
		if (n > 0)
		{
			row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, groups[i], "wall", NULL, NULL);
			row->height = (gdouble)((n + columns - 1) / columns) * (cell_height(items, NULL) + GAP);
		}
		if (lattice_media_picker_get_group_has_more(g->picker, groups[i]))
			lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, groups[i], "more", "There are more", NULL, "More")->enabled = !loading;
	}
}

typedef struct
{
	LatticeLrgBackend *self;
	gchar             *key;
} Preview;

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Preview *p = user_data;
	g_autoptr(GBytes) bytes = lattice_media_picker_load_preview_finish(LATTICE_MEDIA_PICKER(source), result, NULL, NULL);

	if (bytes != NULL && !lattice_media_picker_get_closed(LATTICE_MEDIA_PICKER(source)))
		lattice_lrg_media_adopt(p->self, lattice_media_picker_get_room_id(LATTICE_MEDIA_PICKER(source)), p->key, bytes, (guint)(CELL_W * 2.0f));
	g_object_unref(p->self);
	g_free(p->key);
	g_free(p);
}

static gchar *
key_of(
	LatticeMediaPickerItem *item
){
	return g_strdup_printf("pick:%p", (gpointer)item);
}

static void
gif_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	Gif *g = form->data;
	GListModel *items = items_of(form);
	guint n = items != NULL ? g_list_model_get_n_items(items) : 0;
	guint columns = MAX(1u, (guint)((width + GAP) / (CELL_W + GAP)));
	LatticeGifAutoplay mode = lattice_media_gif_autoplay_effective(self->config, !self->effects.animations);
	GrlColor empty = lattice_lrg_color(p->dim, 0.18);
	GrlColor hot = lattice_lrg_color(p->highlight, 1.0);
	GrlColor ink = lattice_lrg_color(p->text, 1.0);
	GrlColor faint = lattice_lrg_color(p->dim, 1.0);
	gfloat picture_h;
	gfloat cell_h = cell_height(items, &picture_h);
	gfloat clip_x;
	gfloat clip_y;
	gfloat clip_w;
	gfloat clip_h;
	gboolean moved = view->pointer_x != g->pointer_x || view->pointer_y != g->pointer_y;
	guint i;

	(void)id;
	g->pointer_x = view->pointer_x;
	g->pointer_y = view->pointer_y;
	if (columns != g->columns)
	{
		/* the row is as tall as this many columns make it */
		g->columns = columns;
		lattice_lrg_form_update_later(form);
	}
	lrg_paint_list_get_clip(list, &clip_x, &clip_y, &clip_w, &clip_h);
	for (i = 0; i < n; i++)
	{
		gfloat cx = x + (gfloat)(i % columns) * (CELL_W + GAP);
		gfloat cy = y + (gfloat)(i / columns) * (cell_h + GAP);
		g_autoptr(LatticeMediaPickerItem) item = NULL;
		g_autofree gchar *key = NULL;
		GrlTexture *texture;
		gboolean over;

		if (cy + cell_h < clip_y || cy > clip_y + clip_h)
			continue;
		item = g_list_model_get_item(items, i);
		key = key_of(item);
		if (lattice_media_picker_item_get_has_preview(item) && g_hash_table_add(g->asked, g_strdup(key)))
		{
			Preview *preview = g_new0(Preview, 1);

			preview->self = g_object_ref(self);
			preview->key = g_strdup(key);
			lattice_media_picker_load_preview_async(g->picker, item, form->cancel, on_preview, preview);
		}
		over = lattice_lrg_view_hit(view, cx, MAX(cy, clip_y), CELL_W, MIN(cy + cell_h, clip_y + clip_h) - MAX(cy, clip_y),
		                            LATTICE_LRG_FORM_HIT + (gint)i, NULL);
		if (over && moved)
		{
			g->chosen = (gint)i;
			g->below = FALSE;
		}
		lrg_paint_list_rect(list, cx, cy, CELL_W, picture_h, 10.0f, &empty);
		texture = lattice_lrg_media_adopted(self, key, mode == LATTICE_GIF_AUTOPLAY_ALWAYS || (mode == LATTICE_GIF_AUTOPLAY_HOVER && over));
		if (texture != NULL)
		{
			gfloat w = (gfloat)grl_texture_get_width(texture);
			gfloat h = (gfloat)grl_texture_get_height(texture);
			gfloat fit = MIN(CELL_W / MAX(1.0f, w), picture_h / MAX(1.0f, h));

			lrg_paint_list_image(list, texture, NULL, cx + (CELL_W - w * fit) * 0.5f, cy + (picture_h - h * fit) * 0.5f, w * fit, h * fit,
			                     8.0f, NULL);
		}
		if (lattice_media_picker_item_get_is_card(item))
		{
			const gchar *note = lattice_media_picker_item_get_busy(item) ? "Asking\xe2\x80\xa6" : lattice_media_picker_item_get_note(item);

			(void)lattice_lrg_paint_label(self, list, lattice_media_picker_item_get_title(item), cx + 4.0f,
			                              cy + picture_h + 5.0f, CELL_W - 8.0f, 13.0f, LRG_FACE_BOLD, &ink);
			(void)lattice_lrg_paint_label(self, list, note, cx + 4.0f, cy + picture_h + 23.0f, CELL_W - 8.0f, 12.0f,
			                              LRG_FACE_REGULAR, &faint);
		}
		if ((gint)i == g->chosen)
			lrg_paint_list_border(list, cx, cy, CELL_W, cell_h, 10.0f, 2.5f, &hot);
	}
}

static void
on_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_media_picker_choose_finish(LATTICE_MEDIA_PICKER(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		/* the wall stays: another one may do */
		((Gif *)form->data)->sending = FALSE;
		lattice_lrg_form_say(form, error->message);
	}
	lattice_lrg_form_unref(form);
}

/* ── a card ──────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeMediaPicker     *picker;
	LatticeMediaPickerItem *item;
	gulong                  changed_id;
	gulong                  closed_id;
} Card;

static void
card_free(
	gpointer data
){
	Card *c = data;

	g_object_unref(c->picker);
	g_object_unref(c->item);
	g_free(c);
}

static void
card_closed(
	LatticeLrgForm *form
){
	Card *c = form->data;

	g_clear_signal_handler(&c->changed_id, c->item);
	g_clear_signal_handler(&c->closed_id, c->picker);
}

static void
card_fill(
	LatticeLrgForm *form
){
	Card *c = form->data;
	const gchar * const *actions = lattice_media_picker_item_get_actions(c->item);
	gboolean busy = lattice_media_picker_item_get_busy(c->item);
	const gchar *note = busy ? "Asking\xe2\x80\xa6" : lattice_media_picker_item_get_note(c->item);
	const gchar *detail = lattice_media_picker_item_get_detail(c->item);
	guint i;

	if (note != NULL || detail != NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, note != NULL ? note : "", detail);
	for (i = 0; actions != NULL && actions[i] != NULL; i++)
	{
		/* the row is named after the action: what is done is what it says */
		g_autofree gchar *id = g_strconcat("act:", actions[i], NULL);

		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, id, actions[i], NULL, "Do it")->enabled = !busy;
	}
}

static void
card_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Card *c = form->data;
	const gchar * const *actions = lattice_media_picker_item_get_actions(c->item);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; g_str_has_prefix(id, "act:") && actions != NULL && actions[i] != NULL; i++)
	{
		if (strcmp(actions[i], id + strlen("act:")) != 0)
			continue;
		if (!lattice_media_picker_act(c->picker, c->item, i, &error))
			lattice_lrg_form_say(form, error->message);
		return;
	}
}

static void
on_card_changed(
	LatticeMediaPickerItem *item,
	gpointer                user_data
){
	(void)item;
	/* not at once: it may be one of its rows that did it */
	lattice_lrg_form_update_later(user_data);
}

static const LatticeLrgFormFuncs card_funcs = {
	.name = "card", .fill = card_fill, .act = card_act, .closed = card_closed
};

static void
card_open(
	LatticeLrgForm         *wall,
	LatticeMediaPickerItem *item
){
	LatticeMediaPicker *picker = ((Gif *)wall->data)->picker;
	Card *c = g_new0(Card, 1);
	LatticeLrgForm *form;

	c->picker = g_object_ref(picker);
	c->item = g_object_ref(item);
	form = lattice_lrg_open_form(wall->self, &card_funcs, lattice_media_picker_item_get_title(item), c, card_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	c->changed_id = g_signal_connect(item, "changed", G_CALLBACK(on_card_changed), form);
	c->closed_id = g_signal_connect(picker, "closed", G_CALLBACK(on_closed), form);
}

static void
gif_hit(
	LatticeLrgForm *form,
	gint            index
){
	Gif *g = form->data;
	GListModel *items = items_of(form);
	g_autoptr(LatticeMediaPickerItem) item = NULL;

	if (g->sending || items == NULL || index < 0 || (guint)index >= g_list_model_get_n_items(items) ||
	    lattice_media_picker_get_closed(g->picker))
		return;
	item = g_list_model_get_item(items, (guint)index);
	if (lattice_media_picker_item_get_is_card(item))
	{
		card_open(form, item);
		return;
	}
	g->sending = TRUE;
	lattice_lrg_form_say(form, "Sending\xe2\x80\xa6");
	lattice_media_picker_choose_async(g->picker, item, NULL, on_chosen, lattice_lrg_form_ref(form));
}

static gboolean
gif_key(
	LatticeLrgForm *form,
	const gchar    *key
){
	Gif *g = form->data;
	GListModel *items = items_of(form);
	gint n = items != NULL ? (gint)g_list_model_get_n_items(items) : 0;
	gint columns = (gint)MAX(1u, g->columns);
	gint step = strcmp(key, "Left") == 0 || strcmp(key, "h") == 0 ? -1 : strcmp(key, "Right") == 0 || strcmp(key, "l") == 0 ? 1
	            : strcmp(key, "Up") == 0 || strcmp(key, "k") == 0 ? -columns
	            : strcmp(key, "Down") == 0 || strcmp(key, "j") == 0 ? columns : 0;

	/* under the last row is "More" */
	if (step == columns && n > 0 && lattice_lrg_form_find(form->rows, "more") != NULL && (g->below || g->chosen + columns >= n))
	{
		g->below = TRUE;
		g->chosen = -1;
		lattice_lrg_form_select(form, "more");
		return TRUE;
	}
	if (g->below && step == -columns && n > 0)
	{
		g->below = FALSE;
		g->chosen = n - 1;
		lattice_lrg_wake(form->self);
		return TRUE;
	}
	if (step != 0 && n > 0)
	{
		g->chosen = CLAMP(g->chosen < 0 ? 0 : g->chosen + step, 0, n - 1);
		form->scroll = MAX(0.0f, (gfloat)(g->chosen / columns) * (cell_height(items, NULL) + GAP) - CELL_H);
		lattice_lrg_wake(form->self);
		return TRUE;
	}
	if (strcmp(key, "RET") == 0 && !g->below && g->chosen >= 0 && g->chosen < n)
	{
		gif_hit(form, g->chosen);
		return TRUE;
	}
	return FALSE;
}

static void
gif_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Gif *g = form->data;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "more") == 0 && !lattice_media_picker_load_more(g->picker, form->section, &error))
		lattice_lrg_form_say(form, error->message);
}

static const LatticeLrgFormFuncs gif_funcs = {
	.name = "gif", .fill = gif_fill, .act = gif_act, .draw = gif_draw, .closed = gif_closed, .key = gif_key, .hit = gif_hit
};

void
lattice_lrg_open_media_picker(
	LatticeLrgBackend  *self,
	LatticeMediaPicker *picker
){
	Gif *g = g_new0(Gif, 1);
	LatticeLrgForm *form;

	g->picker = g_object_ref(picker);
	g->chosen = -1;
	g->asked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	form = lattice_lrg_open_form(self, &gif_funcs, lattice_media_picker_get_title(picker), g, gif_free);
	if (form == NULL)
	{
		lattice_media_picker_close(picker);
		return;
	}
	g->form = form;
	form->small = TRUE;
	g->group_id = g_signal_connect(picker, "group-changed", G_CALLBACK(on_group), form);
	g->closed_id = g_signal_connect(picker, "closed", G_CALLBACK(on_closed), form);
}
