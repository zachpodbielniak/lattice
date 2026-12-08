/* lattice-call-participant.h - one person (device) in a call
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CALL_PARTICIPANT_H
#define LATTICE_CALL_PARTICIPANT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "model/lattice-event-data.h"

G_BEGIN_DECLS

/* The largest video frame handed to a frontend, per side, in pixels;
 * bigger frames (a hostile or broken sender) are dropped, not scaled. */
#define LATTICE_CALL_MAX_FRAME_SIDE (4096)

#define LATTICE_TYPE_CALL_PARTICIPANT (lattice_call_participant_get_type ())

G_DECLARE_FINAL_TYPE(LatticeCallParticipant, lattice_call_participant, LATTICE, CALL_PARTICIPANT, GObject)

const gchar *
lattice_call_participant_get_user_id(
	LatticeCallParticipant *self
);

const gchar *
lattice_call_participant_get_device_id(
	LatticeCallParticipant *self
);

const gchar *
lattice_call_participant_get_display_name(
	LatticeCallParticipant *self
);

const gchar *
lattice_call_participant_get_avatar_mxc(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_is_local(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_has_audio(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_has_video(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_audio_muted(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_video_muted(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_speaking(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_encrypted(
	LatticeCallParticipant *self
);

LatticeTrustLevel
lattice_call_participant_get_trust(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_has_frame(
	LatticeCallParticipant *self
);

GBytes *
lattice_call_participant_get_frame(
	LatticeCallParticipant *self,
	guint                  *width,
	guint                  *height,
	guint                  *stride
);

gboolean
lattice_call_participant_get_has_screen_share(
	LatticeCallParticipant *self
);

gboolean
lattice_call_participant_get_has_screen_frame(
	LatticeCallParticipant *self
);

GBytes *
lattice_call_participant_get_screen_frame(
	LatticeCallParticipant *self,
	guint                  *width,
	guint                  *height,
	guint                  *stride
);

gchar *
lattice_call_participant_dup_status(
	LatticeCallParticipant *self
);

G_END_DECLS

#endif /* LATTICE_CALL_PARTICIPANT_H */
