/* lattice-scheduled.h - messages to be sent later
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SCHEDULED_H
#define LATTICE_SCHEDULED_H

#include <gio/gio.h>
#include "model/lattice-timeline-item.h"

G_BEGIN_DECLS

/**
 * LATTICE_SCHEDULED_MAX:
 *
 * The most messages one account keeps scheduled.
 */
#define LATTICE_SCHEDULED_MAX (200)

/**
 * LatticeScheduledState:
 * @LATTICE_SCHEDULED_STATE_WAITING: waiting for its time
 * @LATTICE_SCHEDULED_STATE_OVERDUE: its time passed while lattice was not
 *   running (kept here, not on the server): it waits for the user to send
 *   it now or cancel it, never sent by surprise
 * @LATTICE_SCHEDULED_STATE_SENDING: being handed over or sent
 * @LATTICE_SCHEDULED_STATE_FAILED: could not be sent; the error says why
 *
 * Where a scheduled message is.
 */
typedef enum
{
	LATTICE_SCHEDULED_STATE_WAITING,
	LATTICE_SCHEDULED_STATE_OVERDUE,
	LATTICE_SCHEDULED_STATE_SENDING,
	LATTICE_SCHEDULED_STATE_FAILED
} LatticeScheduledState;

GType
lattice_scheduled_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_SCHEDULED_STATE (lattice_scheduled_state_get_type ())

#define LATTICE_TYPE_SCHEDULED_MESSAGE (lattice_scheduled_message_get_type())
G_DECLARE_FINAL_TYPE(LatticeScheduledMessage, lattice_scheduled_message, LATTICE, SCHEDULED_MESSAGE, GObject)

const gchar *
lattice_scheduled_message_get_id(
	LatticeScheduledMessage *self
);

const gchar *
lattice_scheduled_message_get_room_id(
	LatticeScheduledMessage *self
);

gint64
lattice_scheduled_message_get_send_at(
	LatticeScheduledMessage *self
);

const gchar *
lattice_scheduled_message_get_body(
	LatticeScheduledMessage *self
);

const gchar *
lattice_scheduled_message_get_formatted_body(
	LatticeScheduledMessage *self
);

LatticeTimelineItemKind
lattice_scheduled_message_get_kind(
	LatticeScheduledMessage *self
);

const gchar *
lattice_scheduled_message_get_reply_to(
	LatticeScheduledMessage *self
);

const gchar *
lattice_scheduled_message_get_thread_root(
	LatticeScheduledMessage *self
);

const gchar * const *
lattice_scheduled_message_get_mentions(
	LatticeScheduledMessage *self
);

gboolean
lattice_scheduled_message_get_on_server(
	LatticeScheduledMessage *self
);

LatticeScheduledState
lattice_scheduled_message_get_state(
	LatticeScheduledMessage *self
);

const gchar *
lattice_scheduled_message_get_error(
	LatticeScheduledMessage *self
);

gchar *
lattice_scheduled_message_describe(
	LatticeScheduledMessage *self
);

G_END_DECLS

#endif /* LATTICE_SCHEDULED_H */
