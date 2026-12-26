/* lattice-held.h - messages an earlier run did not send
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_HELD_H
#define LATTICE_HELD_H

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LatticeHeldState:
 * @LATTICE_HELD_STATE_NONE: not held
 * @LATTICE_HELD_STATE_UNSENT: lattice ended before the message was sent
 * @LATTICE_HELD_STATE_MAYBE_SENT: lattice ended while the message was
 *   being sent: the homeserver may have it already.  Sent again from the
 *   same session it does not appear twice; after a new sign-in it may
 *
 * Whether a message of the user's waits since an earlier run.  Such a
 * message never goes out by itself: the room, and what was said there
 * since, may have changed.
 */
typedef enum
{
	LATTICE_HELD_STATE_NONE,
	LATTICE_HELD_STATE_UNSENT,
	LATTICE_HELD_STATE_MAYBE_SENT
} LatticeHeldState;

GType
lattice_held_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_HELD_STATE (lattice_held_state_get_type ())

#define LATTICE_TYPE_HELD_ROOM (lattice_held_room_get_type())
G_DECLARE_FINAL_TYPE(LatticeHeldRoom, lattice_held_room, LATTICE, HELD_ROOM, GObject)

const gchar *
lattice_held_room_get_room_id(
	LatticeHeldRoom *self
);

guint
lattice_held_room_get_n_messages(
	LatticeHeldRoom *self
);

guint
lattice_held_room_get_n_maybe_sent(
	LatticeHeldRoom *self
);

gchar *
lattice_held_room_describe(
	LatticeHeldRoom *self
);

G_END_DECLS

#endif /* LATTICE_HELD_H */
