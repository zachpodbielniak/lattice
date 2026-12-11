/* lattice-scheduled-private.h - what the bridge does with scheduled messages
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SCHEDULED_PRIVATE_H
#define LATTICE_SCHEDULED_PRIVATE_H

#include <json-glib/json-glib.h>
#include "model/lattice-scheduled.h"

G_BEGIN_DECLS

G_GNUC_INTERNAL LatticeScheduledMessage *
lattice_scheduled_message_new_internal(
	const gchar             *room_id,
	gint64                   send_at,
	LatticeTimelineItemKind  kind,
	const gchar             *body,
	const gchar             *formatted_body,
	const gchar             *reply_to,
	const gchar             *thread_root,
	const gchar * const     *mentions
);

G_GNUC_INTERNAL void
lattice_scheduled_message_set_delay_id_internal(
	LatticeScheduledMessage *self,
	const gchar             *delay_id
);

G_GNUC_INTERNAL const gchar *
lattice_scheduled_message_get_delay_id_internal(
	LatticeScheduledMessage *self
);

G_GNUC_INTERNAL void
lattice_scheduled_message_set_state_internal(
	LatticeScheduledMessage *self,
	LatticeScheduledState    state,
	const gchar             *error
);

G_GNUC_INTERNAL JsonObject *
lattice_scheduled_message_to_json_internal(
	LatticeScheduledMessage *self
);

G_GNUC_INTERNAL LatticeScheduledMessage *
lattice_scheduled_message_from_json_internal(
	JsonObject *object
);

G_END_DECLS

#endif /* LATTICE_SCHEDULED_PRIVATE_H */
