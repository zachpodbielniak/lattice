/* lattice-pinned-messages.h - a room's pinned messages, as rows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PINNED_MESSAGES_H
#define LATTICE_PINNED_MESSAGES_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_PINNED_MESSAGES (lattice_pinned_messages_get_type())
G_DECLARE_FINAL_TYPE(LatticePinnedMessages, lattice_pinned_messages, LATTICE, PINNED_MESSAGES, GObject)

LatticePinnedMessages *
lattice_pinned_messages_new(
	LatticeApp  *app,
	const gchar *room_id
);

const gchar *
lattice_pinned_messages_get_room_id(
	LatticePinnedMessages *self
);

GListModel *
lattice_pinned_messages_get_items(
	LatticePinnedMessages *self
);

guint
lattice_pinned_messages_get_n_pinned(
	LatticePinnedMessages *self
);

gboolean
lattice_pinned_messages_get_loading(
	LatticePinnedMessages *self
);

gchar *
lattice_pinned_messages_describe(
	LatticeTimelineItem *item
);

G_END_DECLS

#endif /* LATTICE_PINNED_MESSAGES_H */
