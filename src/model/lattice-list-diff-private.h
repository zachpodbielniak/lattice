/* lattice-list-diff-private.h - minimal items-changed for rebuilt lists
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The view-models rebuild their visible array from their state after
 * every change and then report the difference as one items-changed: the
 * longest common prefix and suffix (by object identity, minus objects
 * marked dirty because their content changed in place) are left out,
 * the middle is reported as removed and added.  For a single operation
 * that is exact: an append is (n, 0, 1), an edit is (i, 1, 1).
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
