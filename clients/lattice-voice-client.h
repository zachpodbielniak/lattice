/* lattice-voice-client.h - recording and playing voice messages (GStreamer)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Shared by the GTK and terminal frontends; built with GST=1 only.  The
 * decisions (pipeline, waveform, paths, sending) are liblattice's.
 */

#ifndef LATTICE_VOICE_CLIENT_H
#define LATTICE_VOICE_CLIENT_H

#include <lattice.h>

G_BEGIN_DECLS

typedef struct _LatticeVoiceRecorder LatticeVoiceRecorder;

/* Called on every level report (for a live meter) and once when the
 * recording ended by itself: the maximum duration, a source that did not
 * open, one that went away (lattice_voice_recorder_get_broken()).  The stop
 * then tells what there is. */
typedef void (*LatticeVoiceRecorderFunc)(LatticeVoiceRecorder *recorder, gboolean finished, gpointer user_data);

LatticeVoiceRecorder *
lattice_voice_recorder_start(
	const gchar              *source,
	LatticeVoiceRecorderFunc  func,
	gpointer                  user_data
);

/* What a stop or a send came to: @error is NULL on success. */
typedef void (*LatticeVoiceRecorderDone)(LatticeVoiceRecorder *recorder, const GError *error, gpointer user_data);

void
lattice_voice_recorder_stop_async(
	LatticeVoiceRecorder     *self,
	LatticeVoiceRecorderDone  done,
	gpointer                  user_data
);

/* why it ended by itself, or NULL */
const gchar *
lattice_voice_recorder_get_broken(
	LatticeVoiceRecorder *self
);

const gchar *
lattice_voice_recorder_get_path(
	LatticeVoiceRecorder *self
);

gint64
lattice_voice_recorder_get_duration(
	LatticeVoiceRecorder *self
);

gdouble
lattice_voice_recorder_get_level(
	LatticeVoiceRecorder *self
);

guint16 *
lattice_voice_recorder_get_waveform(
	LatticeVoiceRecorder *self,
	guint                *n_points
);

void
lattice_voice_recorder_send_async(
	LatticeVoiceRecorder     *self,
	LatticeChatController    *controller,
	LatticeVoiceRecorderDone  done,
	gpointer                  user_data
);

void
lattice_voice_recorder_free(
	LatticeVoiceRecorder *self
);

/* Played to its end (@error is NULL), or why it could not be. */
typedef void (*LatticeVoicePlayEnded)(const GError *error, gpointer user_data);

/* playback of a local file (the terminal and libregnum; GTK uses
 * GtkMediaFile); @ended is told when it stops by itself, never from here and
 * not after lattice_voice_play_stop() */
void
lattice_voice_play_file(
	const gchar           *path,
	LatticeVoicePlayEnded  ended,
	gpointer               user_data
);

void
lattice_voice_play_stop(void);

void
lattice_voice_play_set_volume(
	gdouble volume
);

gdouble
lattice_voice_play_get_volume(void);

/* whether a recorder that was freed still stops, sends or closes its
 * source: its end needs the main context (@main_context) or a worker */
gboolean
lattice_voice_client_is_busy(
	gboolean *main_context
);

/* waits (five seconds at most) for the workers that close the microphone
 * and wipe recordings; for the end of the program */
void
lattice_voice_client_flush(void);

gboolean
lattice_voice_is_playing(void);

/* where it is, in ms; FALSE while nothing plays or it cannot say yet */
gboolean
lattice_voice_play_get_position(
	gint64 *position_ms,
	gint64 *duration_ms
);

/* goes to a share (0..1) of what plays */
void
lattice_voice_play_seek(
	gdouble fraction
);

G_END_DECLS

#endif /* LATTICE_VOICE_CLIENT_H */
