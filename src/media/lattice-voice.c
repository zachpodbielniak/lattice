/* lattice-voice.c - voice messages: waveforms, durations, recordings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The toolkit- and media-stack-free half of voice messages (MSC3245):
 *
 *   - LatticeWaveformBuilder turns what a recorder hears into the
 *     waveform that is sent: raw 16-bit PCM (an RMS level per 10 ms) or
 *     levels a GStreamer `level` element reports (dB or linear); the
 *     levels are kept bounded (folded in pairs past
 *     LATTICE_VOICE_MAX_LEVELS) and finished into at most 1024 points of
 *     0..1024, peak-normalised so quiet speakers still draw a shape;
 *   - lattice_voice_waveform_resample() fits a received waveform to the
 *     width a frontend draws;
 *   - lattice_voice_format_duration() ("0:12", "1:02:03") and
 *     lattice_voice_describe() ("[voice 0:12]") are the labels both
 *     frontends show;
 *   - lattice_voice_recording_path_new() is where a recorder writes: a
 *     file in a fresh private 0700 directory, wiped with
 *     lattice_voice_recording_discard() once sent or cancelled.
 *
 * Recording and playback themselves (GStreamer) live in the binary
 * (clients/lattice-voice.c); sending is
 * lattice_chat_controller_send_voice().
 */

#include "lattice.h"

#include <math.h>
#include <string.h>

/* RMS windows for raw PCM: 10 ms */
#define PCM_WINDOW_MS (10)

struct _LatticeWaveformBuilder
{
	GObject  parent_instance;

	GArray  *levels;    /* gdouble, 0..1 */
	guint    fold;      /* raw inputs per kept level (doubles as levels fold) */
	gdouble  pending;   /* sum of inputs not yet a level */
	guint    pending_n;
	gdouble  last;
};

G_DEFINE_FINAL_TYPE(LatticeWaveformBuilder, lattice_waveform_builder, G_TYPE_OBJECT)

static void
lattice_waveform_builder_finalize(
	GObject *object
){
	g_array_unref(LATTICE_WAVEFORM_BUILDER(object)->levels);
	G_OBJECT_CLASS(lattice_waveform_builder_parent_class)->finalize(object);
}

static void
lattice_waveform_builder_class_init(
	LatticeWaveformBuilderClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_waveform_builder_finalize;
}

static void
lattice_waveform_builder_init(
	LatticeWaveformBuilder *self
){
	self->levels = g_array_new(FALSE, FALSE, sizeof(gdouble));
	self->fold = 1;
}

/**
 * lattice_waveform_builder_new:
 *
 * Returns: (transfer full): an empty waveform builder
 */
LatticeWaveformBuilder *
lattice_waveform_builder_new(void)
{
	return g_object_new(LATTICE_TYPE_WAVEFORM_BUILDER, NULL);
}

/*
 * keep_level:
 *
 * Appends one level; past LATTICE_VOICE_MAX_LEVELS neighbours are
 * averaged in pairs and every later level stands for twice as many
 * inputs, so a long recording costs no more memory than a short one.
 */
static void
keep_level(
	LatticeWaveformBuilder *self,
	gdouble                 level
){
	self->pending += level;
	self->pending_n++;
	if (self->pending_n < self->fold)
		return;
	level = self->pending / (gdouble)self->pending_n;
	self->pending = 0.0;
	self->pending_n = 0;
	g_array_append_val(self->levels, level);
	if (self->levels->len >= LATTICE_VOICE_MAX_LEVELS)
	{
		guint i;

		for (i = 0; i < self->levels->len / 2; i++)
			g_array_index(self->levels, gdouble, i) = (g_array_index(self->levels, gdouble, 2 * i) +
			                                         g_array_index(self->levels, gdouble, 2 * i + 1)) / 2.0;
		g_array_set_size(self->levels, self->levels->len / 2);
		self->fold *= 2;
	}
}

/**
 * lattice_waveform_builder_add_level:
 * @self: a #LatticeWaveformBuilder
 * @linear: a level, 0 (silence) .. 1 (full scale); out of range and
 *   not-a-number values are clamped
 *
 * Adds one level as a recorder measured it (e.g. the RMS of a window).
 */
void
lattice_waveform_builder_add_level(
	LatticeWaveformBuilder *self,
	gdouble                 linear
){
	g_return_if_fail(LATTICE_IS_WAVEFORM_BUILDER(self));
	if (isnan(linear) || linear < 0.0)
		linear = 0.0;
	if (linear > 1.0)
		linear = 1.0;
	self->last = linear;
	keep_level(self, linear);
}

/**
 * lattice_waveform_builder_add_level_db:
 * @self: a #LatticeWaveformBuilder
 * @db: a level in dBFS (GStreamer's `level` element: `rms`), 0 is full
 *   scale; -inf and anything below -100 dB are silence
 *
 * Adds one level given in decibels.
 */
void
lattice_waveform_builder_add_level_db(
	LatticeWaveformBuilder *self,
	gdouble                 db
){
	g_return_if_fail(LATTICE_IS_WAVEFORM_BUILDER(self));
	if (isnan(db) || db < -100.0)
		lattice_waveform_builder_add_level(self, 0.0);
	else
		lattice_waveform_builder_add_level(self, pow(10.0, MIN(db, 0.0) / 20.0));
}

/**
 * lattice_waveform_builder_add_level_value:
 * @self: a #LatticeWaveformBuilder
 * @rms: a GStreamer `level` message's `rms` field: a #GValueArray of
 *   doubles (dB per channel)
 *
 * Adds the first channel's level from a `level` element's report, so a
 * frontend hands the field over as it comes.  Anything else in @rms
 * (another type, no channels, not doubles) is ignored.
 *
 * Returns: %TRUE when a level was added
 */
gboolean
lattice_waveform_builder_add_level_value(
	LatticeWaveformBuilder *self,
	const GValue           *rms
){
	const GValueArray *channels;

	g_return_val_if_fail(LATTICE_IS_WAVEFORM_BUILDER(self), FALSE);
	/* by name: the GValueArray type getter is deprecated, the field type is not */
	if (rms == NULL || !G_IS_VALUE(rms) || g_strcmp0(G_VALUE_TYPE_NAME(rms), "GValueArray") != 0)
		return FALSE;
	channels = g_value_get_boxed(rms);
	if (channels == NULL || channels->n_values == 0 || !G_VALUE_HOLDS_DOUBLE(&channels->values[0]))
		return FALSE;
	lattice_waveform_builder_add_level_db(self, g_value_get_double(&channels->values[0]));
	return TRUE;
}

/**
 * lattice_waveform_builder_add_pcm_s16:
 * @self: a #LatticeWaveformBuilder
 * @samples: (array length=n_samples): mono signed 16-bit samples
 * @n_samples: the number of samples
 * @rate: the sample rate in Hz (8000..192000; 0 means 48000)
 *
 * Adds raw audio: one RMS level per 10 ms window.  A trailing partial
 * window counts as a window of its own.
 */
void
lattice_waveform_builder_add_pcm_s16(
	LatticeWaveformBuilder *self,
	const gint16           *samples,
	gsize                   n_samples,
	guint                   rate
){
	gsize window;
	gsize i;

	g_return_if_fail(LATTICE_IS_WAVEFORM_BUILDER(self));
	if (samples == NULL || n_samples == 0)
		return;
	if (rate == 0)
		rate = 48000;
	rate = CLAMP(rate, 8000u, 192000u);
	window = (gsize)rate * PCM_WINDOW_MS / 1000;
	for (i = 0; i < n_samples; i += window)
	{
		gsize n = MIN(window, n_samples - i);
		gdouble sum = 0.0;
		gsize j;

		for (j = 0; j < n; j++)
		{
			gdouble v = (gdouble)samples[i + j] / 32768.0;

			sum += v * v;
		}
		lattice_waveform_builder_add_level(self, sqrt(sum / (gdouble)n));
	}
}

/**
 * lattice_waveform_builder_get_n_levels:
 * @self: a #LatticeWaveformBuilder
 *
 * Returns: the levels kept so far
 */
guint
lattice_waveform_builder_get_n_levels(
	LatticeWaveformBuilder *self
){
	g_return_val_if_fail(LATTICE_IS_WAVEFORM_BUILDER(self), 0);
	return self->levels->len;
}

/**
 * lattice_waveform_builder_get_last_level:
 * @self: a #LatticeWaveformBuilder
 *
 * Returns: the newest level added (0..1), for a live meter
 */
gdouble
lattice_waveform_builder_get_last_level(
	LatticeWaveformBuilder *self
){
	g_return_val_if_fail(LATTICE_IS_WAVEFORM_BUILDER(self), 0.0);
	return self->last;
}

/**
 * lattice_waveform_builder_finish:
 * @self: a #LatticeWaveformBuilder
 * @points: the samples wanted (1..1024; 0 means
 *   %LATTICE_VOICE_WAVEFORM_POINTS)
 * @n_points: (out): the samples returned (fewer when fewer levels came
 *   in; 0 for none)
 *
 * The waveform to send: the levels averaged into at most @points
 * buckets and scaled so the loudest is %LATTICE_VOICE_WAVEFORM_MAX
 * (silence stays 0).  The builder keeps its levels.
 *
 * Returns: (transfer full) (array length=n_points) (nullable): the
 *   samples, or %NULL when nothing was added
 */
guint16 *
lattice_waveform_builder_finish(
	LatticeWaveformBuilder *self,
	guint                   points,
	guint                  *n_points
){
	g_autoptr(GArray) levels = NULL;
	guint16 *out;
	gdouble peak;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_WAVEFORM_BUILDER(self), NULL);
	g_return_val_if_fail(n_points != NULL, NULL);
	*n_points = 0;
	if (points == 0)
		points = LATTICE_VOICE_WAVEFORM_POINTS;
	points = MIN(points, (guint)LATTICE_VOICE_WAVEFORM_MAX);
	levels = g_array_copy(self->levels);
	if (self->pending_n > 0)
	{
		gdouble rest = self->pending / (gdouble)self->pending_n;

		g_array_append_val(levels, rest);
	}
	if (levels->len == 0)
		return NULL;
	n = MIN(points, levels->len);
	out = g_new0(guint16, n);

	/* bucket i covers levels [i*len/n, (i+1)*len/n) */
	peak = 0.0;
	for (i = 0; i < levels->len; i++)
		peak = MAX(peak, g_array_index(levels, gdouble, i));
	for (i = 0; i < n; i++)
	{
		guint from = (guint)((guint64)i * levels->len / n);
		guint to = (guint)((guint64)(i + 1) * levels->len / n);
		gdouble sum = 0.0;
		guint j;

		if (to <= from)
			to = from + 1;
		for (j = from; j < to; j++)
			sum += g_array_index(levels, gdouble, j);
		out[i] = (peak > 0.0) ? (guint16)CLAMP(lround(sum / (gdouble)(to - from) / peak *
		                                              LATTICE_VOICE_WAVEFORM_MAX), 0, LATTICE_VOICE_WAVEFORM_MAX)
		                      : 0;
	}
	*n_points = n;
	return out;
}

/**
 * lattice_waveform_builder_reset:
 * @self: a #LatticeWaveformBuilder
 *
 * Forgets every level (a new recording).
 */
void
lattice_waveform_builder_reset(
	LatticeWaveformBuilder *self
){
	g_return_if_fail(LATTICE_IS_WAVEFORM_BUILDER(self));
	g_array_set_size(self->levels, 0);
	self->fold = 1;
	self->pending = 0.0;
	self->pending_n = 0;
	self->last = 0.0;
}

/**
 * lattice_voice_waveform_resample:
 * @waveform: (array length=n_waveform) (nullable): a received waveform
 * @n_waveform: its samples
 * @points: the samples wanted (the columns a frontend draws), 1..1024
 * @n_points: (out): the samples returned
 *
 * A waveform fitted to @points columns: averaged down, or each sample
 * repeated up; values clamped to 0..1024 (a stranger's event may say
 * anything).
 *
 * Returns: (transfer full) (array length=n_points) (nullable): the
 *   samples, %NULL for an empty waveform
 */
guint16 *
lattice_voice_waveform_resample(
	const guint16 *waveform,
	guint          n_waveform,
	guint          points,
	guint         *n_points
){
	guint16 *out;
	guint i;

	g_return_val_if_fail(n_points != NULL, NULL);
	*n_points = 0;
	if (waveform == NULL || n_waveform == 0 || points == 0)
		return NULL;
	points = MIN(points, (guint)LATTICE_VOICE_WAVEFORM_MAX);
	out = g_new0(guint16, points);
	for (i = 0; i < points; i++)
	{
		guint from = (guint)((guint64)i * n_waveform / points);
		guint to = (guint)((guint64)(i + 1) * n_waveform / points);
		guint64 sum = 0;
		guint j;

		if (to <= from)
			to = from + 1;
		to = MIN(to, n_waveform);
		for (j = from; j < to; j++)
			sum += MIN(waveform[j], (guint16)LATTICE_VOICE_WAVEFORM_MAX);
		out[i] = (guint16)(sum / (to - from));
	}
	*n_points = points;
	return out;
}

/**
 * lattice_voice_format_duration:
 * @duration_ms: milliseconds (negative is 0)
 *
 * Returns: (transfer full): "m:ss", or "h:mm:ss" from an hour on
 */
gchar *
lattice_voice_format_duration(
	gint64 duration_ms
){
	gint64 seconds;

	seconds = MAX(duration_ms, 0) / 1000;
	if (seconds >= 3600)
		return g_strdup_printf("%" G_GINT64_FORMAT ":%02d:%02d", seconds / 3600, (gint)(seconds / 60 % 60),
		                       (gint)(seconds % 60));
	return g_strdup_printf("%" G_GINT64_FORMAT ":%02d", seconds / 60, (gint)(seconds % 60));
}

/**
 * lattice_voice_describe:
 * @duration_ms: milliseconds, 0 when unknown
 *
 * Returns: (transfer full): "[voice 0:12]", or "[voice]" for an
 *   unknown length: the line the terminal draws for a voice message
 */
gchar *
lattice_voice_describe(
	gint64 duration_ms
){
	g_autofree gchar *time = NULL;

	if (duration_ms <= 0)
		return g_strdup("[voice]");
	time = lattice_voice_format_duration(duration_ms);
	return g_strdup_printf("[voice %s]", time);
}

/**
 * lattice_voice_recording_path_new:
 * @error: return location for a #GError
 *
 * Where a recorder writes a voice message: `voice.ogg` in a fresh
 * private directory (lattice_file_make_private_dir(), mode 0700).  The
 * file does not exist yet.  Free the path and wipe the file with
 * lattice_voice_recording_discard().
 *
 * Returns: (transfer full) (nullable): the path
 */
gchar *
lattice_voice_recording_path_new(
	GError **error
){
	g_autofree gchar *dir = NULL;

	dir = lattice_file_make_private_dir("lattice-voice", error);
	if (dir == NULL)
		return NULL;
	return g_build_filename(dir, "voice.ogg", NULL);
}

/**
 * lattice_voice_recording_discard:
 * @path: (nullable): a path from lattice_voice_recording_path_new()
 *
 * Overwrites and removes the recording and its private directory.  A
 * path that is not inside a `lattice-voice-` directory is left alone.
 */
void
lattice_voice_recording_discard(
	const gchar *path
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *base = NULL;

	if (path == NULL)
		return;
	dir = g_path_get_dirname(path);
	base = g_path_get_basename(dir);
	if (!g_str_has_prefix(base, "lattice-voice-"))
		return;
	lattice_file_wipe_dir(dir);
}

/**
 * lattice_voice_recording_discard_in_background:
 * @path: (nullable): a path from lattice_voice_recording_path_new()
 *
 * lattice_voice_recording_discard() on lattice's I/O thread: returns at
 * once.  A path that is not inside a `lattice-voice-` directory is left
 * alone.
 */
void
lattice_voice_recording_discard_in_background(
	const gchar *path
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *base = NULL;

	if (path == NULL)
		return;
	dir = g_path_get_dirname(path);
	base = g_path_get_basename(dir);
	if (!g_str_has_prefix(base, "lattice-voice-"))
		return;
	lattice_file_wipe_dir_async(dir, NULL, NULL, NULL);
}

/**
 * lattice_voice_pipeline_description:
 * @source: the GStreamer source element and its properties
 *   (`autoaudiosrc` for the microphone; tests use `audiotestsrc ...`);
 *   only letters, digits, spaces, `-`, `_`, `=` and `.` are accepted
 * @path: where the recording goes (lattice_voice_recording_path_new())
 * @error: return location for a #GError
 *
 * The recording pipeline both frontends run with gst_parse_launch():
 * the source, converted and resampled to 48 kHz mono, through a `level`
 * element named `level` (an RMS report every 50 ms, for the waveform and
 * a live meter: feed its `rms` values to
 * lattice_waveform_builder_add_level_db()), encoded with Opus (24 kbit/s,
 * voice) into Ogg and written to @path.  Keeping the description here
 * means the tests record the very pipeline the client uses, from
 * `audiotestsrc` instead of a microphone.  %LATTICE_ERROR_INVALID for a
 * source or path that could change the pipeline's meaning.
 *
 * Returns: (transfer full) (nullable): a gst-launch description
 */
gchar *
lattice_voice_pipeline_description(
	const gchar  *source,
	const gchar  *path,
	GError      **error
){
	const gchar *p;
	g_autofree gchar *quoted = NULL;

	for (p = source; p != NULL && *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && strchr(" -_=.", *p) == NULL)
			break;
	if (source == NULL || *source == '\0' || *p != '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid audio source");
		return NULL;
	}
	if (path == NULL || !g_path_is_absolute(path) || !g_utf8_validate(path, -1, NULL) ||
	    strpbrk(path, "\"\\!\n\r\t") != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid recording path");
		return NULL;
	}
	quoted = g_strdup_printf("\"%s\"", path);
	return g_strdup_printf("%s ! audioconvert ! audioresample ! audio/x-raw,channels=1,rate=48000 ! "
	                       "level name=level interval=50000000 post-messages=true ! "
	                       "opusenc bitrate=24000 audio-type=voice ! oggmux ! filesink location=%s",
	                       source, quoted);
}
