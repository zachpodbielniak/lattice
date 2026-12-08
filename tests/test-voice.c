/* test-voice.c - voice messages: waveforms, labels, recordings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   - /voice/waveform-pcm: synthetic PCM (silence, then a tone) becomes a
 *     waveform that is low then high, peak-normalised to 1024, at most
 *     the points asked for; hostile values are clamped
 *   - /voice/waveform-levels: dB and linear levels, folding past the
 *     level cap keeps memory bounded, reset, an empty builder
 *   - /voice/resample: fitting a received waveform down and up, values
 *     above 1024 clamped
 *   - /voice/labels: "0:12", "1:02:03", "[voice 0:12]"
 *   - /voice/paths: the recording path is in a private 0700 directory,
 *     discarding wipes it, foreign paths are left alone; the pipeline
 *     description refuses sources and paths that could change it
 *   - /voice/record: with GStreamer (GST=1), the very pipeline the
 *     frontends use, fed from audiotestsrc (never a microphone): an Ogg
 *     file and a waveform from the level element's reports
 */

#include <lattice.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>

#ifdef LATTICE_HAVE_GST
#include <gst/gst.h>
#endif

static void
test_waveform_pcm(void)
{
	g_autoptr(LatticeWaveformBuilder) builder = lattice_waveform_builder_new();
	g_autofree gint16 *pcm = NULL;
	g_autofree guint16 *wave = NULL;
	guint n = 0;
	guint i;

	/* one second of silence, one second of a 440 Hz tone at half scale (48 kHz) */
	pcm = g_new0(gint16, 96000);
	for (i = 48000; i < 96000; i++)
		pcm[i] = (gint16)(16000.0 * sin(2.0 * G_PI * 440.0 * (gdouble)i / 48000.0));
	lattice_waveform_builder_add_pcm_s16(builder, pcm, 96000, 48000);
	g_assert_cmpuint(lattice_waveform_builder_get_n_levels(builder), ==, 200);
	g_assert_cmpfloat(lattice_waveform_builder_get_last_level(builder), >, 0.3);

	wave = lattice_waveform_builder_finish(builder, 100, &n);
	g_assert_cmpuint(n, ==, 100);
	for (i = 0; i < 50; i++)
		g_assert_cmpuint(wave[i], ==, 0);
	for (i = 50; i < 100; i++)
	{
		g_assert_cmpuint(wave[i], >, 1000);
		g_assert_cmpuint(wave[i], <=, LATTICE_VOICE_WAVEFORM_MAX);
	}
	g_clear_pointer(&wave, g_free);

	/* more points than levels: one per level; never above 1024 points */
	wave = lattice_waveform_builder_finish(builder, 5000, &n);
	g_assert_cmpuint(n, ==, 200);
	g_clear_pointer(&wave, g_free);
	wave = lattice_waveform_builder_finish(builder, 0, &n);
	g_assert_cmpuint(n, ==, LATTICE_VOICE_WAVEFORM_POINTS);

	/* hostile input changes nothing it should not */
	lattice_waveform_builder_add_pcm_s16(builder, NULL, 10, 48000);
	lattice_waveform_builder_add_pcm_s16(builder, pcm, 0, 48000);
	g_assert_cmpuint(lattice_waveform_builder_get_n_levels(builder), ==, 200);
	lattice_waveform_builder_add_pcm_s16(builder, pcm + 48000, 10, 1);
	g_assert_cmpuint(lattice_waveform_builder_get_n_levels(builder), ==, 201);
}

static void
test_waveform_levels(void)
{
	g_autoptr(LatticeWaveformBuilder) builder = lattice_waveform_builder_new();
	g_autofree guint16 *wave = NULL;
	guint n = 99;
	guint i;

	g_assert_null(lattice_waveform_builder_finish(builder, 10, &n));
	g_assert_cmpuint(n, ==, 0);

	/* a level message's field, or anything else */
	{
		GValue wrong = G_VALUE_INIT;

		g_value_init(&wrong, G_TYPE_DOUBLE);
		g_value_set_double(&wrong, -6.0);
		g_assert_false(lattice_waveform_builder_add_level_value(builder, &wrong));
		g_assert_false(lattice_waveform_builder_add_level_value(builder, NULL));
		g_value_unset(&wrong);
		g_assert_cmpuint(lattice_waveform_builder_get_n_levels(builder), ==, 0);
	}

	lattice_waveform_builder_add_level_db(builder, 0.0);
	lattice_waveform_builder_add_level_db(builder, -20.0);
	lattice_waveform_builder_add_level_db(builder, -INFINITY);
	lattice_waveform_builder_add_level_db(builder, NAN);
	lattice_waveform_builder_add_level_db(builder, 12.0);
	lattice_waveform_builder_add_level(builder, -3.0);
	lattice_waveform_builder_add_level(builder, 7.0);
	wave = lattice_waveform_builder_finish(builder, 10, &n);
	g_assert_cmpuint(n, ==, 7);
	g_assert_cmpuint(wave[0], ==, 1024);
	g_assert_cmpuint(wave[1], ==, 102);
	g_assert_cmpuint(wave[2], ==, 0);
	g_assert_cmpuint(wave[3], ==, 0);
	g_assert_cmpuint(wave[4], ==, 1024);
	g_assert_cmpuint(wave[5], ==, 0);
	g_assert_cmpuint(wave[6], ==, 1024);
	g_clear_pointer(&wave, g_free);

	/* an hour of 50 ms reports: the kept levels stay bounded */
	lattice_waveform_builder_reset(builder);
	for (i = 0; i < 72000; i++)
		lattice_waveform_builder_add_level(builder, (i % 2 == 0) ? 0.5 : 0.25);
	g_assert_cmpuint(lattice_waveform_builder_get_n_levels(builder), <, LATTICE_VOICE_MAX_LEVELS);
	wave = lattice_waveform_builder_finish(builder, 64, &n);
	g_assert_cmpuint(n, ==, 64);
	for (i = 0; i < n; i++)
		g_assert_cmpuint(wave[i], ==, 1024);
	g_clear_pointer(&wave, g_free);

	/* silence only: all zero, not a division by zero */
	lattice_waveform_builder_reset(builder);
	for (i = 0; i < 10; i++)
		lattice_waveform_builder_add_level(builder, 0.0);
	wave = lattice_waveform_builder_finish(builder, 10, &n);
	for (i = 0; i < n; i++)
		g_assert_cmpuint(wave[i], ==, 0);
}

static void
test_resample(void)
{
	const guint16 four[] = { 0, 1024, 2048, 512 };
	g_autofree guint16 *down = NULL;
	g_autofree guint16 *up = NULL;
	guint n = 0;

	down = lattice_voice_waveform_resample(four, 4, 2, &n);
	g_assert_cmpuint(n, ==, 2);
	g_assert_cmpuint(down[0], ==, 512);
	g_assert_cmpuint(down[1], ==, 768);
	up = lattice_voice_waveform_resample(four, 4, 8, &n);
	g_assert_cmpuint(n, ==, 8);
	g_assert_cmpuint(up[0], ==, 0);
	g_assert_cmpuint(up[2], ==, 1024);
	g_assert_cmpuint(up[4], ==, 1024);
	g_assert_cmpuint(up[7], ==, 512);
	g_assert_null(lattice_voice_waveform_resample(NULL, 4, 8, &n));
	g_assert_cmpuint(n, ==, 0);
	g_assert_null(lattice_voice_waveform_resample(four, 0, 8, &n));
	g_assert_null(lattice_voice_waveform_resample(four, 4, 0, &n));
}

static void
test_labels(void)
{
	const struct { gint64 ms; const gchar *time; const gchar *line; } cases[] = {
		{ 0, "0:00", "[voice]" },
		{ -5, "0:00", "[voice]" },
		{ 999, "0:00", "[voice 0:00]" },
		{ 12000, "0:12", "[voice 0:12]" },
		{ 62500, "1:02", "[voice 1:02]" },
		{ 3723000, "1:02:03", "[voice 1:02:03]" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *time = lattice_voice_format_duration(cases[i].ms);
		g_autofree gchar *line = lattice_voice_describe(cases[i].ms);

		g_assert_cmpstr(time, ==, cases[i].time);
		g_assert_cmpstr(line, ==, cases[i].line);
	}
}

static void
test_paths(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *pipeline = NULL;
	g_autofree gchar *outside = NULL;
	struct stat st;

	path = lattice_voice_recording_path_new(&error);
	g_assert_no_error(error);
	dir = g_path_get_dirname(path);
	g_assert_cmpint(stat(dir, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_set_contents(path, "OggS recorded", -1, NULL));
	lattice_voice_recording_discard(path);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));

	/* a file anywhere else is not ours to wipe */
	outside = g_build_filename(g_get_tmp_dir(), "keep.ogg", NULL);
	g_assert_true(g_file_set_contents(outside, "x", -1, NULL));
	lattice_voice_recording_discard(outside);
	g_assert_true(g_file_test(outside, G_FILE_TEST_EXISTS));
	lattice_voice_recording_discard(NULL);

	/* the pipeline description */
	pipeline = lattice_voice_pipeline_description("autoaudiosrc", "/run/user/1/lattice-voice-x/voice.ogg", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(pipeline, "autoaudiosrc ! "));
	g_assert_nonnull(strstr(pipeline, "level name=level"));
	g_assert_nonnull(strstr(pipeline, "opusenc"));
	g_assert_nonnull(strstr(pipeline, "oggmux"));
	g_assert_nonnull(strstr(pipeline, "location=\"/run/user/1/lattice-voice-x/voice.ogg\""));
	g_assert_null(lattice_voice_pipeline_description("autoaudiosrc ! filesink location=/x", "/tmp/v.ogg", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_voice_pipeline_description("autoaudiosrc", "/tmp/a\" ! fakesink \"b", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_voice_pipeline_description("autoaudiosrc", "relative.ogg", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_voice_pipeline_description("", "/tmp/v.ogg", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

#ifdef LATTICE_HAVE_GST
/* The level element's report: the rms of each channel, in dB. */
static gboolean
on_bus(
	GstBus     *bus,
	GstMessage *message,
	gpointer    user_data
){
	LatticeWaveformBuilder *builder = user_data;

	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ELEMENT)
	{
		const GstStructure *s = gst_message_get_structure(message);

		if (gst_structure_has_name(s, "level"))
			(void)lattice_waveform_builder_add_level_value(builder, gst_structure_get_value(s, "rms"));
	}
	return TRUE;
}
#endif

static void
test_record(void)
{
#ifdef LATTICE_HAVE_GST
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *description = NULL;
	g_autofree gchar *contents = NULL;
	g_autofree guint16 *wave = NULL;
	g_autoptr(LatticeWaveformBuilder) builder = lattice_waveform_builder_new();
	GstElement *pipeline;
	GstBus *bus;
	GstMessage *done;
	gsize len = 0;
	guint n = 0;

	if (gst_element_factory_find("audiotestsrc") == NULL || gst_element_factory_find("opusenc") == NULL ||
	    gst_element_factory_find("oggmux") == NULL || gst_element_factory_find("level") == NULL)
	{
		g_test_skip("GStreamer plugins missing (audiotestsrc, opusenc, oggmux, level)");
		return;
	}
	path = lattice_voice_recording_path_new(&error);
	g_assert_no_error(error);
	/* a second of a tone instead of the microphone */
	description = lattice_voice_pipeline_description("audiotestsrc num-buffers=50 samplesperbuffer=960 wave=sine",
	                                                 path, &error);
	g_assert_no_error(error);
	pipeline = gst_parse_launch(description, &error);
	g_assert_no_error(error);
	bus = gst_element_get_bus(pipeline);
	gst_element_set_state(pipeline, GST_STATE_PLAYING);
	/* level reports, until the end of the stream */
	for (;;)
	{
		done = gst_bus_timed_pop(bus, 20 * GST_SECOND);
		g_assert_nonnull(done);
		if (GST_MESSAGE_TYPE(done) == GST_MESSAGE_EOS || GST_MESSAGE_TYPE(done) == GST_MESSAGE_ERROR)
			break;
		on_bus(bus, done, builder);
		gst_message_unref(done);
	}
	g_assert_cmpint(GST_MESSAGE_TYPE(done), ==, GST_MESSAGE_EOS);
	gst_message_unref(done);
	gst_element_set_state(pipeline, GST_STATE_NULL);
	gst_object_unref(bus);
	gst_object_unref(pipeline);

	g_assert_true(g_file_get_contents(path, &contents, &len, NULL));
	g_assert_cmpuint(len, >, 100);
	g_assert_cmpmem(contents, 4, "OggS", 4);
	g_assert_cmpuint(lattice_waveform_builder_get_n_levels(builder), >=, 10);
	wave = lattice_waveform_builder_finish(builder, 32, &n);
	g_assert_cmpuint(n, >, 0);
	g_assert_cmpuint(wave[n / 2], >, 500);
	lattice_voice_recording_discard(path);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
#else
	g_test_skip("built without GStreamer (GST=0)");
#endif
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
#ifdef LATTICE_HAVE_GST
	gst_init(&argc, &argv);
#endif
	g_test_add_func("/voice/waveform-pcm", test_waveform_pcm);
	g_test_add_func("/voice/waveform-levels", test_waveform_levels);
	g_test_add_func("/voice/resample", test_resample);
	g_test_add_func("/voice/labels", test_labels);
	g_test_add_func("/voice/paths", test_paths);
	g_test_add_func("/voice/record", test_record);
	return g_test_run();
}
