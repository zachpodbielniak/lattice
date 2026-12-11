/* lattice-member.h - one member of a room
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MEMBER_H
#define LATTICE_MEMBER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "model/lattice-event-data.h"
#include "model/lattice-presence.h"

G_BEGIN_DECLS

/**
 * LatticeMembership:
 * @LATTICE_MEMBERSHIP_NONE: not a member (or unknown)
 * @LATTICE_MEMBERSHIP_JOIN: joined
 * @LATTICE_MEMBERSHIP_INVITE: invited
 * @LATTICE_MEMBERSHIP_LEAVE: left (or was kicked)
 * @LATTICE_MEMBERSHIP_BAN: banned
 * @LATTICE_MEMBERSHIP_KNOCK: asked to join
 *
 * A user's membership in a room.  Append-only.
 */
typedef enum
{
	LATTICE_MEMBERSHIP_NONE,
	LATTICE_MEMBERSHIP_JOIN,
	LATTICE_MEMBERSHIP_INVITE,
	LATTICE_MEMBERSHIP_LEAVE,
	LATTICE_MEMBERSHIP_BAN,
	LATTICE_MEMBERSHIP_KNOCK
} LatticeMembership;

GType
lattice_membership_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_MEMBERSHIP (lattice_membership_get_type ())

#define LATTICE_TYPE_MEMBER (lattice_member_get_type ())

G_DECLARE_FINAL_TYPE(LatticeMember, lattice_member, LATTICE, MEMBER, GObject)

LatticeMember *
lattice_member_new(
	const gchar *user_id,
	const gchar *display_name,
	const gchar *avatar_mxc
);

const gchar *
lattice_member_get_user_id(
	LatticeMember *self
);

const gchar *
lattice_member_get_display_name(
	LatticeMember *self
);

const gchar *
lattice_member_get_avatar_mxc(
	LatticeMember *self
);

LatticeMembership
lattice_member_get_membership(
	LatticeMember *self
);

gint64
lattice_member_get_power_level(
	LatticeMember *self
);

void
lattice_member_set_room_state(
	LatticeMember     *self,
	LatticeMembership  membership,
	gint64             power_level
);

LatticeTrustLevel
lattice_member_get_trust(
	LatticeMember *self
);

void
lattice_member_set_trust(
	LatticeMember     *self,
	LatticeTrustLevel  trust
);

LatticePresence
lattice_member_get_presence(
	LatticeMember *self
);

gint64
lattice_member_get_last_active(
	LatticeMember *self
);

const gchar *
lattice_member_get_status_message(
	LatticeMember *self
);

void
lattice_member_set_presence(
	LatticeMember   *self,
	LatticePresence  presence,
	gint64           last_active,
	const gchar     *status
);

G_END_DECLS

#endif /* LATTICE_MEMBER_H */
