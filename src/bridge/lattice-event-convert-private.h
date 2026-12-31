/* lattice-event-convert-private.h - MatrixEvent to LatticeEventData
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_EVENT_CONVERT_PRIVATE_H
#define LATTICE_EVENT_CONVERT_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-event-convert-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

/* The longest preview line in the room list, in characters. */
#define LATTICE_CONVERT_PREVIEW_MAX (120)

G_GNUC_INTERNAL gchar *
lattice_convert_sender_name(
	MatrixRoom  *room,
	const gchar *user_id
);

/* The address of a message's media: its mxc:// URI, and for an encrypted
 * file "#k=" and a digest of its key, so that the key this message gave is
 * used for this message's file and no other message can replace it. */
G_GNUC_INTERNAL gchar *
lattice_convert_media_address(
	MatrixMediaInfo *info
);

/* The mxc:// URI of such an address; NULL for NULL. */
G_GNUC_INTERNAL gchar *
lattice_convert_media_uri(
	const gchar *address
);

G_GNUC_INTERNAL LatticeEventData *
lattice_convert_event(
	MatrixRoom  *room,
	MatrixEvent *event,
	gboolean     show_hidden
);

G_GNUC_INTERNAL LatticeEventData *
lattice_convert_edit(
	MatrixRoom  *room,
	MatrixEvent *event
);

G_GNUC_INTERNAL gchar *
lattice_convert_state_summary(
	MatrixRoom  *room,
	MatrixEvent *event,
	gboolean     show_hidden
);

G_GNUC_INTERNAL gchar *
lattice_convert_preview(
	MatrixRoom  *room,
	MatrixEvent *event,
	const gchar *own_user_id
);

G_GNUC_INTERNAL MatrixEvent *
lattice_convert_effective_event(
	MatrixEvent *event
);

G_GNUC_INTERNAL gboolean
lattice_convert_is_message(
	MatrixEvent *event
);

/* MatrixRTC event types drawn as call rows (the same strings as
 * matrix-glib's RTC library; spelled here so a CALLS=0 build draws them). */
#define LATTICE_CALL_NOTIFICATION_TYPE "org.matrix.msc4075.rtc.notification"
#define LATTICE_CALL_DECLINE_TYPE      "org.matrix.msc4310.rtc.decline"

G_GNUC_INTERNAL gchar *
lattice_convert_call_summary(
	MatrixRoom  *room,
	MatrixEvent *event
);

G_GNUC_INTERNAL gchar *
lattice_convert_clean_line(
	const gchar *text,
	guint        max_chars
);

G_GNUC_INTERNAL void
lattice_convert_verification(
	MatrixEvent      *event,
	LatticeEventData *data
);

G_GNUC_INTERNAL gboolean
lattice_convert_may_be_cleartext(
	MatrixRoom  *room,
	MatrixEvent *event
);

G_GNUC_INTERNAL void
lattice_convert_warn_cleartext(
	LatticeEventData *data
);

G_GNUC_INTERNAL gchar *
lattice_convert_game_title(
	MatrixRoom  *room,
	MatrixEvent *effective
);

G_GNUC_INTERNAL void
lattice_convert_reaction_name(
	LatticeEventData *data,
	MatrixTimeline   *timeline,
	const gchar      *reaction_id
);

G_GNUC_INTERNAL MatrixEvent *
lattice_convert_send_reaction(
	MatrixRoom             *room,
	const LatticeEventData *data,
	GError                **error
);

G_END_DECLS

#endif /* LATTICE_EVENT_CONVERT_PRIVATE_H */
