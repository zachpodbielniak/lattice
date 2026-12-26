/* lattice-draft-store-private.h - the drafts of an account that is deleted here
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DRAFT_STORE_PRIVATE_H
#define LATTICE_DRAFT_STORE_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-draft-store-private.h is internal to liblattice."
#endif

#include "model/lattice-draft-store.h"

G_BEGIN_DECLS

/* Drops the drafts of the account @user_id and those of no account in @rooms
 * (with @everything: all there are) from memory and, in the background, from
 * the file.  A composer that is still open cannot put its text back. */
G_GNUC_INTERNAL void
lattice_draft_store_forget_internal(
	LatticeDraftStore   *self,
	const gchar         *user_id,
	const gchar * const *rooms,
	gboolean             everything
);

/* Drafts of forgotten rooms are kept again (somebody signs in). */
G_GNUC_INTERNAL void
lattice_draft_store_remember_internal(
	LatticeDraftStore *self
);

G_END_DECLS

#endif /* LATTICE_DRAFT_STORE_PRIVATE_H */
