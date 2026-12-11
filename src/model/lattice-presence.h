/* lattice-presence.h - online, away, offline
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PRESENCE_H
#define LATTICE_PRESENCE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticePresence:
 * @LATTICE_PRESENCE_UNKNOWN: nothing known, not a direct chat, or
 *   `security.show_presence` is off
 * @LATTICE_PRESENCE_OFFLINE: offline
 * @LATTICE_PRESENCE_UNAVAILABLE: away (idle)
 * @LATTICE_PRESENCE_ONLINE: online
 *
 * Someone's presence: a direct chat partner's
 * (#LatticeRoomListItem:presence) or a member's (#LatticeMember:presence).
 */
typedef enum
{
	LATTICE_PRESENCE_UNKNOWN,
	LATTICE_PRESENCE_OFFLINE,
	LATTICE_PRESENCE_UNAVAILABLE,
	LATTICE_PRESENCE_ONLINE
} LatticePresence;

GType
lattice_presence_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_PRESENCE (lattice_presence_get_type ())

gchar *
lattice_presence_describe(
	LatticePresence  presence,
	const gchar     *status
);

G_END_DECLS

#endif /* LATTICE_PRESENCE_H */
