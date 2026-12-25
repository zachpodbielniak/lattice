/* lattice-lrg-pane.c - the conversations beside each other
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A pane is one conversation with all that belongs to it (LatticeLrgPane).
 * self->pane is the one with the focus: commands, keys, the room list and
 * the daemon are about that one.  A pane's own views (its header, banner,
 * transcript, composer) are about their pane, whichever has the focus.
 */

#include "lattice-lrg-private.h"

/* What a pane holds besides its widgets, which are the canvas's. */
void
lattice_lrg_pane_clear(
	LatticeLrgPane *pane
){
	pane->header = pane->chat = pane->banner = pane->bar = pane->popup = NULL;
	pane->timeline_list = NULL;
	pane->entry = NULL;
	g_clear_object(&pane->completion);
	g_clear_object(&pane->matches);
	g_clear_pointer(&pane->seen_reactions, g_hash_table_unref);
	g_clear_pointer(&pane->reveal_id, g_free);
}

static void
pane_free(
	gpointer data
){
	LatticeLrgPane *pane = data;

	lattice_lrg_pane_clear(pane);
	g_free(pane);
}

/* The panes of a backend; there is one from the start to the end. */
void
lattice_lrg_panes_init(
	LatticeLrgBackend *self
){
	self->panes = g_ptr_array_new_with_free_func(pane_free);
	self->pane = g_new0(LatticeLrgPane, 1);
	self->pane->self = self;
	g_ptr_array_add(self->panes, self->pane);
}

void
lattice_lrg_panes_finalize(
	LatticeLrgBackend *self
){
	self->pane = NULL;
	g_clear_pointer(&self->panes, g_ptr_array_unref);
}
