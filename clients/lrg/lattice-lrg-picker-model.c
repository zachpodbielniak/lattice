/* lattice-lrg-picker-model.c - what the emoji and sticker picker offers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Its items for what was typed, and where a key moves in the grid.  Which
 * key means what is the library's (lattice_keymap_feed_picker()).
 */

#include "lattice-lrg-models.h"

#include <string.h>

/* The most stickers and custom emoji offered at once */
#define PACK_ITEMS (500)

static void
pick_free(
	gpointer data
){
	LatticeLrgPick *p = data;

	g_clear_object(&p->sticker);
	g_free(p->text);
	g_free(p->name);
	g_free(p);
}

/* The images of the room's packs that serve as @usage and match @query. */
static void
add_from_packs(
	GPtrArray           *out,
	LatticeApp          *app,
	const gchar         *room_id,
	const gchar         *query,
	LatticeStickerUsage  usage
){
	g_autoptr(GListModel) packs = lattice_app_get_sticker_packs(app, room_id, usage);
	g_autoptr(GListModel) found = packs != NULL ? lattice_sticker_packs_search(packs, query, usage, PACK_ITEMS) : NULL;
	guint i;

	for (i = 0; found != NULL && i < g_list_model_get_n_items(found); i++)
	{
		LatticeLrgPick *p = g_new0(LatticeLrgPick, 1);
		const gchar *body;

		p->sticker = g_list_model_get_item(found, i);
		p->text = g_strdup_printf(":%s:", lattice_sticker_get_shortcode(p->sticker));
		body = lattice_sticker_get_body(p->sticker);
		p->name = g_strdup(body != NULL && *body != '\0' ? body : p->text);
		g_ptr_array_add(out, p);
	}
}

/*
 * lattice_lrg_picks:
 *
 * What the picker shows for @query (empty: everything).  Custom emoji come
 * before Unicode ones when a message is written; a reaction is a Unicode
 * emoji only, which every client can show.
 */
GPtrArray *
lattice_lrg_picks(
	LatticeApp        *app,
	const gchar       *room_id,
	LatticeLrgPickKind kind,
	const gchar       *query
){
	GPtrArray *out = g_ptr_array_new_with_free_func(pick_free);
	g_autofree gchar *folded = NULL;
	g_autoptr(GListModel) all = NULL;
	guint i;

	if (kind == LATTICE_LRG_PICK_STICKER)
	{
		add_from_packs(out, app, room_id, query, LATTICE_STICKER_USAGE_STICKER);
		return out;
	}
	if (kind == LATTICE_LRG_PICK_EMOJI)
		add_from_packs(out, app, room_id, query, LATTICE_STICKER_USAGE_EMOTICON);
	folded = g_ascii_strdown(query, -1);
	g_strstrip(folded);
	g_strdelimit(folded, ":", ' ');
	g_strstrip(folded);
	all = lattice_emoji_list();
	for (i = 0; i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(all, i);
		const gchar *detail = lattice_completion_item_get_detail(item);
		LatticeLrgPick *p;

		if (*folded != '\0' && (detail == NULL || strstr(detail, folded) == NULL))
			continue;
		p = g_new0(LatticeLrgPick, 1);
		p->text = g_strdup(lattice_completion_item_get_label(item));
		p->name = g_strdup(detail != NULL ? detail : p->text);
		g_ptr_array_add(out, p);
	}
	return out;
}

/* The item @action moves to from @selected, in @n items of @columns. */
gint
lattice_lrg_grid_move(
	LatticePickerAction action,
	gint                selected,
	gint                n,
	gint                columns,
	gint                rows
){
	gint by;

	if (n <= 0)
		return -1;
	columns = MAX(columns, 1);
	rows = MAX(rows, 1);
	selected = CLAMP(selected, 0, n - 1);
	switch (action)
	{
	case LATTICE_PICKER_LEFT:
		return MAX(selected - 1, 0);
	case LATTICE_PICKER_RIGHT:
		return MIN(selected + 1, n - 1);
	case LATTICE_PICKER_FIRST:
		return 0;
	case LATTICE_PICKER_LAST:
		return n - 1;
	case LATTICE_PICKER_UP:
		by = -1;
		break;
	case LATTICE_PICKER_DOWN:
		by = 1;
		break;
	case LATTICE_PICKER_HALF_PAGE_UP:
		by = -MAX(rows / 2, 1);
		break;
	case LATTICE_PICKER_HALF_PAGE_DOWN:
		by = MAX(rows / 2, 1);
		break;
	case LATTICE_PICKER_PAGE_UP:
		by = -rows;
		break;
	case LATTICE_PICKER_PAGE_DOWN:
		by = rows;
		break;
	default:
		return selected;
	}
	/* the same column where there is one, else the end that way */
	if (by < 0)
		return selected >= columns ? MAX(selected + by * columns, selected % columns) : selected;
	if (selected / columns == (n - 1) / columns)
		return selected;
	return MIN(selected + MIN(by, (n - 1) / columns - selected / columns) * columns, n - 1);
}
