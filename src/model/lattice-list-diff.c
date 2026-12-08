/* lattice-list-diff.c - minimal items-changed for rebuilt lists
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"
#include "model/lattice-list-diff-private.h"

/*
 * The structure (which objects, in which order) and the content (objects
 * marked dirty) are reported separately:
 *
 *   1. the structural change, by object identity: nothing, one object
 *      moved (a room with new activity going to the top), or else the
 *      span between the common prefix and suffix;
 *   2. then every dirty object that was not already inside a reported
 *      span, as its own (i, 1, 1).
 *
 * A move is reported as a removal and an insertion, with the model
 * showing the intermediate list between the two, so a list widget keeps
 * its scroll anchor.  One span from the top of the list down to where the
 * room was would replace the rows the user is looking at, and a list view
 * then loses its place: on a busy account every sync snapped the GTK room
 * list back.
 *
 * Content changes keep the same object at the same position.  GtkListView
 * keeps a row's widgets in that case, so its rows also follow their
 * items' notify; the (i, 1, 1) is for every other consumer.
 */

/* Emits (@position, 1, 1) for each dirty object of @items in [@from, @to). */
static void
emit_dirty(
	GListModel *model,
	GPtrArray  *items,
	GHashTable *dirty,
	guint       from,
	guint       to
){
	guint i;

	if (dirty == NULL || g_hash_table_size(dirty) == 0)
		return;
	for (i = from; i < to; i++)
		if (g_hash_table_contains(dirty, items->pdata[i]))
			g_list_model_items_changed(model, i, 1, 1);
}

/*
 * moved_one:
 *
 * Whether @next is @old with exactly one object moved inside the window
 * [@lo, @hi) (the part outside it is identical).  On success *@from is
 * where the object was and *@to where it is now.
 */
static gboolean
moved_one(
	GPtrArray *old,
	GPtrArray *next,
	guint      lo,
	guint      hi,
	guint     *from,
	guint     *to
){
	guint i;

	if (hi - lo < 2)
		return FALSE;

	/* moved up: old[hi-1] is next[lo], the rest shifted down by one */
	if (old->pdata[hi - 1] == next->pdata[lo])
	{
		for (i = lo; i < hi - 1; i++)
			if (old->pdata[i] != next->pdata[i + 1])
				break;
		if (i == hi - 1)
		{
			*from = hi - 1;
			*to = lo;
			return TRUE;
		}
	}

	/* moved down: old[lo] is next[hi-1], the rest shifted up by one */
	if (old->pdata[lo] == next->pdata[hi - 1])
	{
		for (i = lo; i < hi - 1; i++)
			if (old->pdata[i + 1] != next->pdata[i])
				break;
		if (i == hi - 1)
		{
			*from = lo;
			*to = hi - 1;
			return TRUE;
		}
	}
	return FALSE;
}

void
lattice_list_diff_apply(
	GListModel  *model,
	GPtrArray  **items,
	GPtrArray   *next,
	GHashTable  *dirty
){
	GPtrArray *old;
	guint old_n;
	guint new_n;
	guint prefix;
	guint suffix;
	guint limit;
	guint from;
	guint to;

	old = *items;
	old_n = old->len;
	new_n = next->len;
	limit = MIN(old_n, new_n);

	/* common prefix, then common suffix that does not overlap it, by identity */
	prefix = 0;
	while (prefix < limit && old->pdata[prefix] == next->pdata[prefix])
		prefix++;
	suffix = 0;
	while (suffix < limit - prefix && old->pdata[old_n - 1 - suffix] == next->pdata[new_n - 1 - suffix])
		suffix++;

	/* the same objects in the same order: only content changed */
	if (prefix == old_n && old_n == new_n)
	{
		*items = next;
		emit_dirty(model, next, dirty, 0, new_n);
		g_ptr_array_unref(old);
		return;
	}

	/* one object moved: remove it, then insert it where it belongs */
	if (old_n == new_n && moved_one(old, next, prefix, old_n - suffix, &from, &to))
	{
		GPtrArray *between;
		gpointer moved;

		moved = old->pdata[from];
		between = g_ptr_array_new_full(old_n, g_object_unref);
		{
			guint i;

			for (i = 0; i < old_n; i++)
				if (i != from)
					g_ptr_array_add(between, g_object_ref(old->pdata[i]));
		}

		/* the model must show each state before anyone hears about it */
		*items = between;
		g_list_model_items_changed(model, from, 1, 0);
		*items = next;
		g_list_model_items_changed(model, to, 0, 1);
		g_ptr_array_unref(between);

		/* the moved row was re-inserted whole; the others changed in place */
		if (dirty != NULL)
			g_hash_table_remove(dirty, moved);
		emit_dirty(model, next, dirty, 0, new_n);
		g_ptr_array_unref(old);
		return;
	}

	/* anything else: the middle span, then content changes around it */
	*items = next;
	g_list_model_items_changed(model, prefix, old_n - prefix - suffix, new_n - prefix - suffix);
	emit_dirty(model, next, dirty, 0, prefix);
	emit_dirty(model, next, dirty, new_n - suffix, new_n);
	g_ptr_array_unref(old);
}
