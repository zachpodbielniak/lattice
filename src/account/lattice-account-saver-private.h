/* lattice-account-saver-private.h - a document of lattice's, kept with an account
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The dashboards and the smart folders are one JSON document each in the
 * account data.  This stores one after edits and reads it when another
 * device wrote it:
 *
 *   - half a second after the last edit it is sent, one write at a time,
 *     so an older one never lands after a newer one;
 *   - until the server has it, it is kept on this computer as well, with
 *     what the server had when it was made.  A write that fails is tried
 *     again; one lattice quit before is sent at the next start, unless
 *     another device wrote meanwhile;
 *   - what comes back of our own writes, however late, is not read again.
 */

#ifndef LATTICE_ACCOUNT_SAVER_PRIVATE_H
#define LATTICE_ACCOUNT_SAVER_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-account-saver-private.h is internal to liblattice."
#endif

#include "account/lattice-account-data-private.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_ACCOUNT_SAVER (lattice_account_saver_get_type ())
G_DECLARE_FINAL_TYPE(LatticeAccountSaver, lattice_account_saver, LATTICE, ACCOUNT_SAVER, GObject)

/* The owner's side; called on the main loop, never after close(). */
typedef struct
{
	/* the document as it is now; NULL: it may not be stored */
	gchar *(*dup_content) (gpointer owner);
	/* another one is stored (another device's, or an unsent edit of an
	 * earlier run) */
	void   (*load)        (gpointer owner, const gchar *json);
	/* it could not be stored; said once until it could */
	void   (*failed)      (gpointer owner, const gchar *message);
} LatticeAccountSaverFuncs;

/* @type: the account data's; @what: "the dashboards", for messages;
 * @max: its most bytes.  @funcs is static. */
G_GNUC_INTERNAL LatticeAccountSaver *
lattice_account_saver_new(
	LatticeAccountData             *data,
	const gchar                    *type,
	const gchar                    *what,
	gsize                           max,
	const LatticeAccountSaverFuncs *funcs,
	gpointer                        owner
);

/* What is stored now, or NULL. */
G_GNUC_INTERNAL gchar *
lattice_account_saver_dup_stored(
	LatticeAccountSaver *self
);

/* The owner edited the document. */
G_GNUC_INTERNAL void
lattice_account_saver_edited(
	LatticeAccountSaver *self
);

/* Whether an edit is not with the server yet. */
G_GNUC_INTERNAL gboolean
lattice_account_saver_get_unsaved(
	LatticeAccountSaver *self
);

/* The owner lets go: an edit still waiting goes out now, and the saver
 * lives on until that ended. */
G_GNUC_INTERNAL void
lattice_account_saver_close(
	LatticeAccountSaver *self
);

G_END_DECLS

#endif /* LATTICE_ACCOUNT_SAVER_PRIVATE_H */
