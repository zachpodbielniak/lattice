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

G_BEGIN_DECLS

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

G_END_DECLS

#endif /* LATTICE_MEMBER_H */
