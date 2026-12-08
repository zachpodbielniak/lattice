/* lattice-demo-source.h - an offline demo account with sample rooms
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DEMO_SOURCE_H
#define LATTICE_DEMO_SOURCE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "model/lattice-room-list-model.h"
#include "model/lattice-timeline-model.h"
#include "model/lattice-chat-controller.h"

G_BEGIN_DECLS

/**
 * LATTICE_DEMO_OWN_USER_ID:
 *
 * The user id of the demo account.
 */
#define LATTICE_DEMO_OWN_USER_ID "@you:lattice.demo"

/**
 * LATTICE_DEMO_ROOM_ID:
 *
 * The demo's showcase room, first in its room list.
 */
#define LATTICE_DEMO_ROOM_ID "!lattice-dev:lattice.demo"

/**
 * LATTICE_DEMO_ACK_DELAY_MS:
 *
 * How long the demo "server" takes to confirm a message.
 */
#define LATTICE_DEMO_ACK_DELAY_MS (350)

#define LATTICE_TYPE_DEMO_SOURCE (lattice_demo_source_get_type ())

G_DECLARE_FINAL_TYPE(LatticeDemoSource, lattice_demo_source, LATTICE, DEMO_SOURCE, GObject)

LatticeDemoSource *
lattice_demo_source_new(
	gint64 now_ms
);

const gchar *
lattice_demo_source_get_own_user_id(
	LatticeDemoSource *self
);

LatticeRoomListModel *
lattice_demo_source_get_rooms(
	LatticeDemoSource *self
);

LatticeTimelineModel *
lattice_demo_source_get_timeline(
	LatticeDemoSource *self,
	const gchar       *room_id
);

GListModel *
lattice_demo_source_get_members(
	LatticeDemoSource *self,
	const gchar       *room_id
);

LatticeRoom *
lattice_demo_source_get_room(
	LatticeDemoSource *self,
	const gchar       *room_id
);

void
lattice_demo_source_attach(
	LatticeDemoSource     *self,
	LatticeChatController *controller
);

GBytes *
lattice_demo_source_get_media(
	LatticeDemoSource  *self,
	const gchar        *mxc_uri,
	GError            **error
);

G_END_DECLS

#endif /* LATTICE_DEMO_SOURCE_H */
