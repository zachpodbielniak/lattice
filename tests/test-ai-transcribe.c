/* test-ai-transcribe.c - AI transcription: media and call notes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Media through emacsctl and whisper-cli, their errors, call notes, and
 * the owned directory a call recording lives in.
 *
 * The fake backend, the fixture and the shared helpers are in
 * lattice-test-ai.h.
 */

#include "lattice-test-ai.h"

/* a call recording handed to its request is wiped when the request goes */
static void
test_owned_dir(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = lattice_file_make_private_dir("lattice-test", &error);
	g_autofree gchar *file = NULL;
	LatticeAiRequest *request = lattice_ai_request_new(LATTICE_AI_FEATURE_CALL_NOTES);
	LatticeAiRequest *held;
	gint64 until;

	g_assert_no_error(error);
	file = g_build_filename(dir, "call.wav", NULL);
	g_assert_true(g_file_set_contents(file, "RIFF", 4, NULL));
	lattice_ai_request_set_file(request, file);
	lattice_ai_request_set_owned_dir(request, dir);
	/* still referenced (a run, a pending agreement): kept */
	held = lattice_ai_request_ref(request);
	lattice_ai_request_unref(request);
	g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));
	lattice_ai_request_unref(held);
	until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (g_file_test(dir, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
}

/* ── transcription ───────────────────────────────────────────────────── */

static void
test_media_emacsctl(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-ai-test-XXXXXX", &error);
	g_autofree gchar *log = g_build_filename(dir, "argv.log", NULL);
	g_autofree gchar *emacsctl = NULL;
	g_autofree gchar *command = NULL;
	g_autofree gchar *media = g_build_filename(dir, "voice note; rm -rf ~.ogg", NULL);
	g_autofree gchar *argv_text = NULL;
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_MEDIA_SUMMARY);
	g_autoptr(LatticeAiRequest) relative = lattice_ai_request_new(LATTICE_AI_FEATURE_MEDIA_SUMMARY);
	g_autoptr(LatticeAiResult) result = NULL;

	g_assert_no_error(error);
	emacsctl = fake_program(dir, "emacsctl", log, "echo 'we ship on friday'");
	g_assert_true(g_file_set_contents(media, "OggS", -1, NULL));
	command = g_strdup_printf("%s tool audio transcribe --audio_path {path}", emacsctl);
	set_string(f, "ai.transcribe.backend", "emacsctl");
	set_string(f, "ai.transcribe.emacsctl", command);
	set_string(f, "ai.transcribe.ffmpeg", "/nonexistent/ffmpeg");
	set_bool(f, "ai.transcribe.diarize", TRUE);
	set_string(f, "ai.transcribe.language", "en");

	lattice_ai_request_set_file(request, media);
	result = run_ok(f, request);
	g_assert_cmpstr(lattice_ai_result_get_transcript(result), ==, "we ship on friday");
	g_assert_nonnull(strstr(lattice_ai_call_get_prompt(last_call(f->fake)), "we ship on friday"));
	g_assert_nonnull(strstr(lattice_ai_call_get_system_prompt(last_call(f->fake)), "automatic transcript"));

	/* the argv: the underscore flag, the full path as ONE word, the options */
	g_assert_true(g_file_get_contents(log, &argv_text, NULL, NULL));
	{
		g_autofree gchar *expected = g_strdup_printf("tool\naudio\ntranscribe\n--audio_path\n%s\n"
		                                             "--language\nen\n--diarize\n", media);

		g_assert_cmpstr(argv_text, ==, expected);
	}

	/* a relative path is never passed on */
	lattice_ai_request_set_file(relative, "voice.ogg");
	g_clear_pointer(&result, lattice_ai_result_unref);
	result = run(f, relative, NULL, &error);
	g_assert_null(result);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	g_remove(media);
	g_remove(log);
	g_remove(emacsctl);
	g_rmdir(dir);
}

static void
test_call_notes(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-ai-test-XXXXXX", &error);
	g_autofree gchar *log = g_build_filename(dir, "argv.log", NULL);
	g_autofree gchar *emacsctl = NULL;
	g_autofree gchar *command = NULL;
	g_autofree gchar *media = g_build_filename(dir, "standup.ogg", NULL);
	g_autofree gchar *argv_text = NULL;
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_CALL_NOTES);
	g_autoptr(LatticeAiRequest) no_file = lattice_ai_request_new(LATTICE_AI_FEATURE_CALL_NOTES);
	g_autoptr(LatticeAiResult) result = NULL;

	g_assert_no_error(error);
	emacsctl = fake_program(dir, "emacsctl", log, "echo 'SPEAKER_00: ship it SPEAKER_01: agreed'");
	g_assert_true(g_file_set_contents(media, "OggS", -1, NULL));
	command = g_strdup_printf("%s tool audio transcribe --audio_path {path}", emacsctl);
	set_string(f, "ai.transcribe.backend", "emacsctl");
	set_string(f, "ai.transcribe.emacsctl", command);
	set_string(f, "ai.transcribe.ffmpeg", "/nonexistent/ffmpeg");
	set_bool(f, "ai.transcribe.diarize", FALSE);

	/* off by default */
	lattice_ai_request_set_file(request, media);
	g_assert_null(run(f, request, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	/* on: speakers are labelled even with ai.transcribe.diarize off */
	set_bool(f, "ai.features.call_notes.unencrypted", TRUE);
	result = run_ok(f, request);
	g_assert_true(g_file_get_contents(log, &argv_text, NULL, NULL));
	g_assert_nonnull(strstr(argv_text, "--diarize\n"));
	g_assert_nonnull(strstr(lattice_ai_call_get_system_prompt(last_call(f->fake)), "Decisions:"));
	g_assert_nonnull(strstr(lattice_ai_call_get_prompt(last_call(f->fake)), "SPEAKER_01: agreed"));

	/* a recording is needed */
	g_assert_null(run(f, no_file, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);

	g_remove(media);
	g_remove(log);
	g_remove(emacsctl);
	g_rmdir(dir);
}

static void
test_media_whisper(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-ai-test-XXXXXX", &error);
	g_autofree gchar *ffmpeg_log = g_build_filename(dir, "ffmpeg.log", NULL);
	g_autofree gchar *whisper_log = g_build_filename(dir, "whisper.log", NULL);
	g_autofree gchar *ffmpeg = NULL;
	g_autofree gchar *whisper = NULL;
	g_autofree gchar *command = NULL;
	g_autofree gchar *model = g_build_filename(dir, "ggml-base.en.bin", NULL);
	g_autofree gchar *media = g_build_filename(dir, "clip.mp4", NULL);
	g_autofree gchar *ffmpeg_args = NULL;
	g_autofree gchar *whisper_args = NULL;
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_MEDIA_SUMMARY);
	g_autoptr(LatticeAiResult) result = NULL;

	g_assert_no_error(error);
	/* ffmpeg "makes" the WAV (its last argument); whisper writes <out>.txt */
	ffmpeg = fake_program(dir, "ffmpeg", ffmpeg_log, "for last; do :; done; : > \"$last\"");
	whisper = fake_program(dir, "whisper-cli", whisper_log,
	                       "while [ $# -gt 0 ]; do [ \"$1\" = -of ] && out=\"$2\"; shift; done; "
	                       "echo ' the build is green ' > \"$out.txt\"");
	g_assert_true(g_file_set_contents(media, "....", -1, NULL));
	command = g_strdup_printf("%s -m {model} -f {wav} -otxt -of {out} -np", whisper);
	set_string(f, "ai.transcribe.backend", "whisper");
	set_string(f, "ai.transcribe.whisper", command);
	set_string(f, "ai.transcribe.whisper_model", model);
	set_string(f, "ai.transcribe.ffmpeg", ffmpeg);

	lattice_ai_request_set_file(request, media);
	result = run_ok(f, request);
	g_assert_cmpstr(lattice_ai_result_get_transcript(result), ==, "the build is green");

	/* ffmpeg: 16 kHz mono 16-bit, cut at max_minutes, never reading stdin */
	g_assert_true(g_file_get_contents(ffmpeg_log, &ffmpeg_args, NULL, NULL));
	g_assert_nonnull(strstr(ffmpeg_args, "-nostdin\n"));
	g_assert_nonnull(strstr(ffmpeg_args, "-ac\n1\n-ar\n16000\n-c:a\npcm_s16le\n"));
	g_assert_nonnull(strstr(ffmpeg_args, "-t\n7200\n"));
	g_assert_nonnull(strstr(ffmpeg_args, media));
	/* whisper: the model and full paths in the private directory */
	g_assert_true(g_file_get_contents(whisper_log, &whisper_args, NULL, NULL));
	g_assert_true(g_str_has_prefix(whisper_args, "-m\n"));
	g_assert_nonnull(strstr(whisper_args, model));
	g_assert_nonnull(strstr(whisper_args, "/audio.wav\n"));
	g_assert_nonnull(strstr(whisper_args, "lattice-ai"));

	g_remove(media);
	g_remove(ffmpeg_log);
	g_remove(whisper_log);
	g_remove(ffmpeg);
	g_remove(whisper);
	g_rmdir(dir);
}

static void
test_media_errors(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_MEDIA_SUMMARY);
	g_autoptr(LatticeAiRequest) text = lattice_ai_request_new(LATTICE_AI_FEATURE_MEDIA_SUMMARY);
	g_autoptr(GError) error = NULL;

	/* whisper without a model says what to set */
	set_string(f, "ai.transcribe.backend", "whisper");
	set_string(f, "ai.transcribe.whisper_model", "");
	set_string(f, "ai.transcribe.ffmpeg", "/nonexistent/ffmpeg");
	lattice_ai_request_set_file(request, "/etc/hostname");
	g_assert_null(run(f, request, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_assert_nonnull(strstr(error->message, "whisper_model"));
	g_clear_error(&error);

	/* a command backend without {path} is refused */
	set_string(f, "ai.transcribe.backend", "command");
	set_string(f, "ai.transcribe.command", "my-transcriber --stdin");
	g_assert_null(run(f, request, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);

	/* a message that is only text has nothing to transcribe */
	lattice_ai_request_set_room_id(text, DEMO_RELEASES);
	{
		g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_sync(
			lattice_app_get_query_engine(f->app),
			"messages | filter room_id == \"" DEMO_RELEASES "\" and not has_media | limit 1 | fields event_id",
			NULL, NULL);

		lattice_ai_request_set_event_id(text, lattice_query_result_get_cell(rows, 0, 0));
	}
	g_assert_null(run(f, text, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA);
	g_assert_cmpuint(f->fake->calls->len, ==, 0);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	/* nothing in the user's config or secret store is read */
	g_setenv("LATTICE_CONFIG", "/nonexistent/lattice-test-config.yaml", TRUE);

	g_test_add_func("/ai/owned-dir", test_owned_dir);
#define ADD(path, fn) g_test_add(path, Fixture, NULL, fixture_init, fn, fixture_clear)
	ADD("/ai/media/emacsctl", test_media_emacsctl);
	ADD("/ai/media/whisper", test_media_whisper);
	ADD("/ai/call-notes", test_call_notes);
	ADD("/ai/media/errors", test_media_errors);
#undef ADD
	return g_test_run();
}
