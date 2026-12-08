/* lattice-list-diff-private.h - minimal items-changed for rebuilt lists
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The view-models rebuild their visible array from their state after
 * every change and then report the difference.  Structure first, by
 * object identity: nothing, one object moved (reported as a removal and
 * an insertion, the model showing the list in between), or else the span
 * between the common prefix and suffix.  Then each object marked dirty
 * (content changed in place) outside that span, as its own (i, 1, 1).
 * An append is (n, 0, 1); an edit is (i, 1, 1); a room going to the top
 * is (from, 1, 0) then (0, 0, 1), never one span over the rows on screen.
 */

#ifndef LATTICE_LIST_DIFF_PRIVATE_H
#define LATTICE_LIST_DIFF_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-list-diff-private.h is internal to liblattice."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/* Replaces *@items with @next (taking ownership; both hold references)
 * and emits items-changed on @model for the difference.  @dirty is a
 * set of objects whose content changed (may be NULL). */
void
lattice_list_diff_apply(
	GListModel  *model,
	GPtrArray  **items,
	GPtrArray   *next,
	GHashTable  *dirty
);

G_END_DECLS

#endif /* LATTICE_LIST_DIFF_PRIVATE_H */
