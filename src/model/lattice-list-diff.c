/* lattice-list-diff.c - minimal items-changed for rebuilt lists
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"
#include "model/lattice-list-diff-private.h"

static gboolean
same_item(
	gpointer    a,
	gpointer    b,
	GHashTable *dirty
){
	return a == b && (dirty == NULL || !g_hash_table_contains(dirty, b));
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

	old = *items;
	old_n = old->len;
	new_n = next->len;
	limit = MIN(old_n, new_n);

	/* common prefix, then common suffix that does not overlap it */
	prefix = 0;
	while (prefix < limit && same_item(old->pdata[prefix], next->pdata[prefix], dirty))
		prefix++;
	suffix = 0;
	while (suffix < limit - prefix &&
	       same_item(old->pdata[old_n - 1 - suffix], next->pdata[new_n - 1 - suffix], dirty))
		suffix++;

	/* the model must show the new state before anyone hears about it */
	*items = next;
	if (old_n - prefix - suffix > 0 || new_n - prefix - suffix > 0)
		g_list_model_items_changed(model, prefix, old_n - prefix - suffix, new_n - prefix - suffix);
	g_ptr_array_unref(old);
}
