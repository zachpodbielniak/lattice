/* lattice-voice.h - voice messages: waveforms, durations, recordings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_VOICE_H
#define LATTICE_VOICE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_VOICE_MAX_DURATION_MS:
 *
 * The longest voice message lattice records or sends (15 minutes).
 */
#define LATTICE_VOICE_MAX_DURATION_MS (G_GINT64_CONSTANT(900000))

/**
 * LATTICE_VOICE_WAVEFORM_POINTS:
 *
 * The waveform lattice sends: this many samples (at most 1024 are
 * allowed), each 0..%LATTICE_VOICE_WAVEFORM_MAX.
 */
#define LATTICE_VOICE_WAVEFORM_POINTS (128)

/**
 * LATTICE_VOICE_WAVEFORM_MAX:
 *
 * The largest waveform sample (MSC1767: 0..1024).
 */
#define LATTICE_VOICE_WAVEFORM_MAX (1024)

/**
 * LATTICE_VOICE_MAX_LEVELS:
 *
 * The most raw levels a #LatticeWaveformBuilder keeps (older ones are
 * folded together, so memory stays bounded however long the input).
 */
#define LATTICE_VOICE_MAX_LEVELS (8192)

#define LATTICE_TYPE_WAVEFORM_BUILDER (lattice_waveform_builder_get_type ())

G_DECLARE_FINAL_TYPE(LatticeWaveformBuilder, lattice_waveform_builder, LATTICE, WAVEFORM_BUILDER, GObject)

LatticeWaveformBuilder *
lattice_waveform_builder_new(void);

void
lattice_waveform_builder_add_pcm_s16(
	LatticeWaveformBuilder *self,
	const gint16           *samples,
	gsize                   n_samples,
	guint                   rate
);

void
lattice_waveform_builder_add_level(
	LatticeWaveformBuilder *self,
	gdouble                 linear
);

void
lattice_waveform_builder_add_level_db(
	LatticeWaveformBuilder *self,
	gdouble                 db
);

gboolean
lattice_waveform_builder_add_level_value(
	LatticeWaveformBuilder *self,
	const GValue           *rms
);

guint
lattice_waveform_builder_get_n_levels(
	LatticeWaveformBuilder *self
);

gdouble
lattice_waveform_builder_get_last_level(
	LatticeWaveformBuilder *self
);

guint16 *
lattice_waveform_builder_finish(
	LatticeWaveformBuilder *self,
	guint                   points,
	guint                  *n_points
);

void
lattice_waveform_builder_reset(
	LatticeWaveformBuilder *self
);

guint16 *
lattice_voice_waveform_resample(
	const guint16 *waveform,
	guint          n_waveform,
	guint          points,
	guint         *n_points
);

gchar *
lattice_voice_format_duration(
	gint64 duration_ms
);

gchar *
lattice_voice_describe(
	gint64 duration_ms
);

gchar *
lattice_voice_recording_path_new(
	GError **error
);

void
lattice_voice_recording_discard_in_background(
	const gchar *path
);

void
lattice_voice_recording_discard(
	const gchar *path
);

gchar *
lattice_voice_pipeline_description(
	const gchar  *source,
	const gchar  *path,
	GError      **error
);

G_END_DECLS

#endif /* LATTICE_VOICE_H */
