/* lattice-account-threads.h - an account's threads (m.thread)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ACCOUNT_THREADS_H
#define LATTICE_ACCOUNT_THREADS_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "account/lattice-account.h"
#include "model/lattice-thread.h"
#include "model/lattice-timeline-model.h"

G_BEGIN_DECLS

GListModel *
lattice_account_get_threads(
	LatticeAccount *self,
	const gchar    *room_id
);

LatticeThread *
lattice_account_get_thread(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
);

LatticeTimelineModel *
lattice_account_get_thread_timeline(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
);

void
lattice_account_refresh_threads(
	LatticeAccount *self,
	const gchar    *room_id
);

gboolean
lattice_account_can_load_older_thread(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
);

void
lattice_account_load_older_thread(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
);

void
lattice_account_mark_thread_read(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
);

G_END_DECLS

#endif /* LATTICE_ACCOUNT_THREADS_H */
