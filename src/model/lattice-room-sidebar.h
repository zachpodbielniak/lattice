/* lattice-room-sidebar.h - what a room's info sidebar shows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ROOM_SIDEBAR_H
#define LATTICE_ROOM_SIDEBAR_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "widget/lattice-widget-instance.h"

G_BEGIN_DECLS

/**
 * LatticeRoomSidebarEntryKind:
 * @LATTICE_ROOM_SIDEBAR_ENTRY_INVITE: invite people (a prompt for user ids)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE: the members (a page)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_THREADS: the room's threads (a page)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_PINNED: the pinned messages (a page)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_FILES: the files sent to the room (a page:
 *   the `matrix.room-files` widget)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS: the room's widgets: its own
 *   `m.widget` links and the sidebar widgets (a page)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH: search this room's messages
 * @LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK: copy a matrix.to link to the room
 * @LATTICE_ROOM_SIDEBAR_ENTRY_POLLS: the room's polls (a page: the
 *   `matrix.room-polls` widget)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT: export the chat (the export dialog)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS: the room's settings (the settings
 *   dialog)
 * @LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE: leave the room (after asking)
 *
 * One row of the room info sidebar.  Values are append-only.
 */
typedef enum
{
	LATTICE_ROOM_SIDEBAR_ENTRY_INVITE,
	LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE,
	LATTICE_ROOM_SIDEBAR_ENTRY_THREADS,
	LATTICE_ROOM_SIDEBAR_ENTRY_PINNED,
	LATTICE_ROOM_SIDEBAR_ENTRY_FILES,
	LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS,
	LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH,
	LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK,
	LATTICE_ROOM_SIDEBAR_ENTRY_POLLS,
	LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT,
	LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS,
	LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE
} LatticeRoomSidebarEntryKind;

GType
lattice_room_sidebar_entry_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_ROOM_SIDEBAR_ENTRY_KIND (lattice_room_sidebar_entry_kind_get_type ())

/* ── LatticeRoomSidebarEntry ─────────────────────────────────────────── */

#define LATTICE_TYPE_ROOM_SIDEBAR_ENTRY (lattice_room_sidebar_entry_get_type ())
G_DECLARE_FINAL_TYPE(LatticeRoomSidebarEntry, lattice_room_sidebar_entry, LATTICE, ROOM_SIDEBAR_ENTRY, GObject)

LatticeRoomSidebarEntryKind
lattice_room_sidebar_entry_get_kind(
	LatticeRoomSidebarEntry *self
);

const gchar *
lattice_room_sidebar_entry_get_label(
	LatticeRoomSidebarEntry *self
);

const gchar *
lattice_room_sidebar_entry_get_icon(
	LatticeRoomSidebarEntry *self
);

gint
lattice_room_sidebar_entry_get_count(
	LatticeRoomSidebarEntry *self
);

gboolean
lattice_room_sidebar_entry_get_sensitive(
	LatticeRoomSidebarEntry *self
);

gboolean
lattice_room_sidebar_entry_get_destructive(
	LatticeRoomSidebarEntry *self
);

guint
lattice_room_sidebar_entry_get_section(
	LatticeRoomSidebarEntry *self
);

const gchar *
lattice_room_sidebar_entry_get_key(
	LatticeRoomSidebarEntry *self
);

/* ── LatticeRoomSidebar ──────────────────────────────────────────────── */

#define LATTICE_TYPE_ROOM_SIDEBAR (lattice_room_sidebar_get_type ())
G_DECLARE_FINAL_TYPE(LatticeRoomSidebar, lattice_room_sidebar, LATTICE, ROOM_SIDEBAR, GObject)

LatticeRoomSidebar *
lattice_room_sidebar_new(
	LatticeApp  *app,
	const gchar *room_id
);

const gchar *
lattice_room_sidebar_get_room_id(
	LatticeRoomSidebar *self
);

const gchar *
lattice_room_sidebar_get_name(
	LatticeRoomSidebar *self
);

const gchar *
lattice_room_sidebar_get_topic(
	LatticeRoomSidebar *self
);

const gchar *
lattice_room_sidebar_get_avatar_mxc(
	LatticeRoomSidebar *self
);

const gchar *
lattice_room_sidebar_get_alias(
	LatticeRoomSidebar *self
);

gboolean
lattice_room_sidebar_get_encrypted(
	LatticeRoomSidebar *self
);

const gchar *
lattice_room_sidebar_get_encryption_label(
	LatticeRoomSidebar *self
);

const gchar *
lattice_room_sidebar_get_history_label(
	LatticeRoomSidebar *self
);

const gchar *
lattice_room_sidebar_get_join_label(
	LatticeRoomSidebar *self
);

gboolean
lattice_room_sidebar_get_direct(
	LatticeRoomSidebar *self
);

gboolean
lattice_room_sidebar_get_can_set_topic(
	LatticeRoomSidebar *self
);

gboolean
lattice_room_sidebar_get_favourite(
	LatticeRoomSidebar *self
);

gboolean
lattice_room_sidebar_set_favourite(
	LatticeRoomSidebar  *self,
	gboolean             favourite,
	GError             **error
);

gchar *
lattice_room_sidebar_get_permalink(
	LatticeRoomSidebar *self
);

GListModel *
lattice_room_sidebar_get_entries(
	LatticeRoomSidebar *self
);

LatticeRoomSidebarEntry *
lattice_room_sidebar_lookup_entry(
	LatticeRoomSidebar          *self,
	LatticeRoomSidebarEntryKind  kind
);

GListModel *
lattice_room_sidebar_get_widgets(
	LatticeRoomSidebar *self
);

LatticeWidgetInstance *
lattice_room_sidebar_create_page_widget(
	LatticeRoomSidebar          *self,
	LatticeRoomSidebarEntryKind  kind
);

G_END_DECLS

#endif /* LATTICE_ROOM_SIDEBAR_H */
