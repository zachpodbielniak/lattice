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
 * LATTICE_DEMO_SPACE_PROJECT:
 *
 * The demo's "Lattice Project" space (it holds the "Upstream" sub-space).
 */
#define LATTICE_DEMO_SPACE_PROJECT "!space-lattice:lattice.demo"

/**
 * LATTICE_DEMO_SPACE_UPSTREAM:
 *
 * The demo's "Upstream" space, a sub-space of the project.
 */
#define LATTICE_DEMO_SPACE_UPSTREAM "!space-upstream:lattice.demo"

/**
 * LATTICE_DEMO_SPACE_FRIENDS:
 *
 * The demo's "Friends" space.
 */
#define LATTICE_DEMO_SPACE_FRIENDS "!space-friends:lattice.demo"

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
 * LATTICE_DEMO_NOTES_MXC:
 *
 * A Markdown file the demo has (lattice_file_preview_render_async()).
 *
 * Since: 0.75.0
 */
#define LATTICE_DEMO_NOTES_MXC "mxc://lattice.demo/release-notes"

/**
 * LATTICE_DEMO_PAGE_MXC:
 *
 * A web page the demo has (lattice_file_preview_render_async()).
 *
 * Since: 0.76.0
 */
#define LATTICE_DEMO_PAGE_MXC "mxc://lattice.demo/release-page"

/**
 * LATTICE_DEMO_PDF_MXC:
 *
 * A PDF of four pages the demo has, the third one turned
 * (lattice_document_open_async()).
 *
 * Since: 0.76.0
 */
#define LATTICE_DEMO_PDF_MXC "mxc://lattice.demo/release-pdf"

/**
 * LATTICE_DEMO_CALL_ROOM_ID:
 *
 * The demo room with a call in progress ("Design sync").
 */
#define LATTICE_DEMO_CALL_ROOM_ID "!design:lattice.demo"

/**
 * LATTICE_DEMO_GAMES_ROOM_ID:
 *
 * The demo room with games under way (chess, Battleship, blackjack,
 * hold'em) against the demo's people.
 */
#define LATTICE_DEMO_GAMES_ROOM_ID "!games:lattice.demo"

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

GListModel *
lattice_demo_source_get_live_locations(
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

GListModel *
lattice_demo_source_get_emote_packs(
	LatticeDemoSource *self
);

GBytes *
lattice_demo_source_get_media(
	LatticeDemoSource  *self,
	const gchar        *mxc_uri,
	GError            **error
);

GListModel *
lattice_demo_source_get_threads(
	LatticeDemoSource *self,
	const gchar       *room_id
);

LatticeTimelineModel *
lattice_demo_source_get_thread_timeline(
	LatticeDemoSource *self,
	const gchar       *room_id,
	const gchar       *root_id
);

void
lattice_demo_source_mark_read(
	LatticeDemoSource *self,
	const gchar       *room_id
);

void
lattice_demo_source_set_room_tags(
	LatticeDemoSource   *self,
	const gchar         *room_id,
	const gchar * const *tags
);

void
lattice_demo_source_mark_thread_read(
	LatticeDemoSource *self,
	const gchar       *room_id,
	const gchar       *root_id
);

void
lattice_demo_source_set_url_previews(
	LatticeDemoSource *self,
	gboolean           enabled
);

void
lattice_demo_source_add_own_previews(
	LatticeDemoSource *self
);

G_END_DECLS

#endif /* LATTICE_DEMO_SOURCE_H */
