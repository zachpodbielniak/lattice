/* lattice-ai-transcribe.c - local speech-to-text for media summaries
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Audio and video are never sent to a model: they are transcribed on this
 * computer and only the transcript goes on.  Three backends, chosen by
 * ai.transcribe.backend:
 *
 *   emacsctl   cmacs' speech engine (whisper.cpp or sherpa-onnx), which
 *              reads anything ffmpeg reads:
 *                emacsctl tool audio transcribe --audio_path {path}
 *   whisper    whisper.cpp itself, after ffmpeg has made a 16 kHz mono
 *              WAV of the file:
 *                whisper-cli -m {model} -f {wav} -otxt -of {out} -np
 *   command    a program of the user's; the transcript is its stdout.
 *
 * `auto` picks emacsctl when it is on PATH, else whisper.
 *
 * Every command is a template split the way a shell would split it, but
 * no shell is ever run: placeholders are replaced inside single argv
 * words, so a file name with spaces or `;` stays one argument.  {path} is
 * always the absolute path of the file (emacsctl requires it): a relative
 * path is refused, never passed on.  All of it runs on a worker thread,
 * bounded by ai.transcribe.timeout and ai.transcribe.max_minutes.
 */

#include "lattice.h"
#include "ai/lattice-ai-private.h"

#include <string.h>

/* the transcript a backend may hand back, at most */
#define TRANSCRIPT_MAX_BYTES (4 * 1024 * 1024)

/* ── commands ────────────────────────────────────────────────────────── */

/*
 * expand_home:
 *
 * "~/x" as $HOME/x; anything else unchanged.
 */
static gchar *
expand_home(
	const gchar *path
){
	if (path != NULL && path[0] == '~' && (path[1] == '/' || path[1] == '\0'))
		return g_build_filename(g_get_home_dir(), path + 1, NULL);
	return g_strdup(path);
}

/*
 * template_argv:
 *
 * @template split like a shell would (no shell run), each placeholder
 * replaced inside its word.  A word that is only "{language}" while
 * @language is empty is dropped, with the option before it.
 */
static GStrv
template_argv(
	const gchar  *template_text,
	const gchar  *path,
	const gchar  *wav,
	const gchar  *out,
	const gchar  *model,
	const gchar  *language,
	GError      **error
){
	g_auto(GStrv) words = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	gint n = 0;
	gint i;

	if (template_text == NULL || *template_text == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "the transcription command is empty");
		return NULL;
	}
	if (!g_shell_parse_argv(template_text, &n, &words, error))
		return NULL;

	argv = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < n; i++)
	{
		GString *word;

		if (g_strcmp0(words[i], "{language}") == 0 && (language == NULL || *language == '\0'))
		{
			/* drop "--language {language}" as a pair */
			if (argv->len > 0 && ((const gchar *)g_ptr_array_index(argv, argv->len - 1))[0] == '-')
				g_ptr_array_remove_index(argv, argv->len - 1);
			continue;
		}
		word = g_string_new(words[i]);
		g_string_replace(word, "{path}", path != NULL ? path : "", 0);
		g_string_replace(word, "{wav}", wav != NULL ? wav : "", 0);
		g_string_replace(word, "{out}", out != NULL ? out : "", 0);
		g_string_replace(word, "{model}", model != NULL ? model : "", 0);
		g_string_replace(word, "{language}", language != NULL ? language : "", 0);
		g_ptr_array_add(argv, g_string_free(word, FALSE));
	}
	if (argv->len == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "the transcription command is empty");
		return NULL;
	}
	g_ptr_array_add(argv, NULL);
	return (GStrv)g_ptr_array_free(g_steal_pointer(&argv), FALSE);
}

/**
 * lattice_ai_transcribe_backend: (skip)
 *
 * ai.transcribe.backend, with `auto` decided: emacsctl when the program
 * of ai.transcribe.emacsctl is on PATH, else whisper.  Looks at PATH, so
 * it runs off the main loop.
 */
gchar *
lattice_ai_transcribe_backend(
	LatticeConfig *config
){
	g_autofree gchar *backend = lattice_config_get_string(config, "ai.transcribe.backend");
	g_autofree gchar *command = NULL;
	g_auto(GStrv) words = NULL;
	g_autofree gchar *found = NULL;

	if (backend != NULL && g_strcmp0(backend, "auto") != 0 && *backend != '\0')
		return g_steal_pointer(&backend);

	command = lattice_config_get_string(config, "ai.transcribe.emacsctl");
	if (command != NULL && g_shell_parse_argv(command, NULL, &words, NULL) && words[0] != NULL)
		found = g_find_program_in_path(words[0]);
	return g_strdup(found != NULL ? "emacsctl" : "whisper");
}

/**
 * lattice_ai_transcribe_argv: (skip)
 * @backend: "emacsctl", "whisper" or "command" (not "auto")
 * @path: the media file's absolute path
 * @wav: (nullable): the WAV made from it, for whisper
 * @out: (nullable): the output path without .txt, for whisper
 * @diarize: label speakers whatever ai.transcribe.diarize says (call notes)
 *
 * The transcriber's argv.  Refuses a relative @path, an empty command,
 * and the whisper backend without a model.
 */
GStrv
lattice_ai_transcribe_argv(
	LatticeConfig  *config,
	const gchar    *backend,
	const gchar    *path,
	const gchar    *wav,
	const gchar    *out,
	gboolean        diarize,
	GError        **error
){
	g_autofree gchar *language = lattice_config_get_string(config, "ai.transcribe.language");
	g_autofree gchar *command = NULL;
	g_autofree gchar *model = NULL;
	GStrv argv;

	if (path == NULL || !g_path_is_absolute(path))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "the file to transcribe must be given by its full path, not \"%s\"",
		            path != NULL ? path : "");
		return NULL;
	}

	if (g_strcmp0(backend, "emacsctl") == 0)
	{
		command = lattice_config_get_string(config, "ai.transcribe.emacsctl");
		if (command != NULL && strstr(command, "{path}") == NULL)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
			                    "ai.transcribe.emacsctl has no {path} for the file");
			return NULL;
		}
		argv = template_argv(command, path, NULL, NULL, NULL, language, error);
		if (argv == NULL)
			return NULL;
		/* emacsctl's own options for what the config asks */
		if (language != NULL && *language != '\0' && strstr(command, "{language}") == NULL)
		{
			guint n = g_strv_length(argv);

			argv = g_renew(gchar *, argv, n + 3);
			argv[n] = g_strdup("--language");
			argv[n + 1] = g_strdup(language);
			argv[n + 2] = NULL;
		}
		if ((diarize || lattice_config_get_boolean(config, "ai.transcribe.diarize")) &&
		    !g_strv_contains((const gchar * const *)argv, "--diarize"))
		{
			guint n = g_strv_length(argv);

			argv = g_renew(gchar *, argv, n + 2);
			argv[n] = g_strdup("--diarize");
			argv[n + 1] = NULL;
		}
		return argv;
	}

	if (g_strcmp0(backend, "whisper") == 0)
	{
		g_autofree gchar *raw_model = lattice_config_get_string(config, "ai.transcribe.whisper_model");

		model = expand_home(raw_model);
		if (model == NULL || *model == '\0')
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
			                    "set ai.transcribe.whisper_model to a whisper.cpp model file "
			                    "(or install emacsctl)");
			return NULL;
		}
		if (wav == NULL || out == NULL || !g_path_is_absolute(wav) || !g_path_is_absolute(out))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                    "whisper needs the WAV and output paths in full");
			return NULL;
		}
		command = lattice_config_get_string(config, "ai.transcribe.whisper");
		return template_argv(command, path, wav, out, model, language, error);
	}

	if (g_strcmp0(backend, "command") == 0)
	{
		command = lattice_config_get_string(config, "ai.transcribe.command");
		if (command == NULL || strstr(command, "{path}") == NULL)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
			                    "ai.transcribe.command must contain {path}");
			return NULL;
		}
		return template_argv(command, path, NULL, NULL, NULL, language, error);
	}

	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "unknown transcription backend \"%s\"",
	            backend != NULL ? backend : "");
	return NULL;
}

/**
 * lattice_ai_transcribe_ffmpeg_argv: (skip)
 *
 * ffmpeg turning @input (audio or video) into the 16 kHz mono 16-bit WAV
 * whisper.cpp reads, cut at ai.transcribe.max_minutes.
 */
GStrv
lattice_ai_transcribe_ffmpeg_argv(
	LatticeConfig  *config,
	const gchar    *input,
	const gchar    *wav,
	GError        **error
){
	g_autofree gchar *ffmpeg = lattice_config_get_string(config, "ai.transcribe.ffmpeg");
	g_auto(GStrv) words = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	g_autofree gchar *limit = NULL;
	gint i;

	if (input == NULL || wav == NULL || !g_path_is_absolute(input) || !g_path_is_absolute(wav))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "ffmpeg needs the input and output paths in full");
		return NULL;
	}
	if (ffmpeg == NULL || *ffmpeg == '\0' || !g_shell_parse_argv(ffmpeg, NULL, &words, error))
	{
		if (error != NULL && *error == NULL)
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "ai.transcribe.ffmpeg is empty");
		return NULL;
	}
	limit = g_strdup_printf("%" G_GINT64_FORMAT, lattice_config_get_int(config, "ai.transcribe.max_minutes") * 60);

	argv = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; words[i] != NULL; i++)
		g_ptr_array_add(argv, g_strdup(words[i]));
	g_ptr_array_add(argv, g_strdup("-nostdin"));
	g_ptr_array_add(argv, g_strdup("-hide_banner"));
	g_ptr_array_add(argv, g_strdup("-loglevel"));
	g_ptr_array_add(argv, g_strdup("error"));
	g_ptr_array_add(argv, g_strdup("-y"));
	g_ptr_array_add(argv, g_strdup("-i"));
	g_ptr_array_add(argv, g_strdup(input));
	g_ptr_array_add(argv, g_strdup("-t"));
	g_ptr_array_add(argv, g_strdup(limit));
	g_ptr_array_add(argv, g_strdup("-vn"));
	g_ptr_array_add(argv, g_strdup("-ac"));
	g_ptr_array_add(argv, g_strdup("1"));
	g_ptr_array_add(argv, g_strdup("-ar"));
	g_ptr_array_add(argv, g_strdup("16000"));
	g_ptr_array_add(argv, g_strdup("-c:a"));
	g_ptr_array_add(argv, g_strdup("pcm_s16le"));
	g_ptr_array_add(argv, g_strdup(wav));
	g_ptr_array_add(argv, NULL);
	return (GStrv)g_ptr_array_free(g_steal_pointer(&argv), FALSE);
}

/* ── running ─────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeConfig *config;
	gchar         *path;
	gchar         *work_dir;
	GCancellable  *inner;      /* cancelled by the caller or the deadline */
	gulong         forward;    /* the caller's cancellable -> inner */
	GCancellable  *outer;
	guint          deadline;   /* main-context timeout source */
	gboolean       timed_out;
	gboolean       diarize;    /* speaker labels asked for (call notes) */
} Transcription;

static void
transcription_free(
	gpointer data
){
	Transcription *t = data;

	if (t->deadline != 0)
		g_source_remove(t->deadline);
	if (t->outer != NULL && t->forward != 0)
		g_cancellable_disconnect(t->outer, t->forward);
	g_clear_object(&t->outer);
	g_clear_object(&t->inner);
	g_clear_object(&t->config);
	g_free(t->path);
	g_free(t->work_dir);
	g_free(t);
}

static gboolean
on_deadline(
	gpointer data
){
	Transcription *t = data;

	t->deadline = 0;
	t->timed_out = TRUE;
	g_cancellable_cancel(t->inner);
	return G_SOURCE_REMOVE;
}

static void
on_outer_cancelled(
	GCancellable *cancellable,
	gpointer      data
){
	g_cancellable_cancel(G_CANCELLABLE(data));
}

/*
 * run_tool:
 *
 * Runs @argv to the end, killing it when @cancellable fires.  Its stdout
 * is returned (at most TRANSCRIPT_MAX_BYTES); a non-zero exit is an error
 * that quotes the first line of its stderr.
 */
static gchar *
run_tool(
	const gchar * const  *argv,
	GCancellable         *cancellable,
	GError              **error
){
	g_autoptr(GSubprocess) process = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_autoptr(GError) local = NULL;

	process = lattice_relocate_subprocess_new(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE |
	                                                G_SUBPROCESS_FLAGS_STDIN_INHERIT, error);
	if (process == NULL)
		return NULL;
	if (!g_subprocess_communicate_utf8(process, NULL, cancellable, &out, &err, &local))
	{
		g_subprocess_force_exit(process);
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}
	if (!g_subprocess_get_if_exited(process) || g_subprocess_get_exit_status(process) != 0)
	{
		g_autofree gchar *first = NULL;

		if (err != NULL)
		{
			gchar *nl;

			g_strstrip(err);
			first = g_strdup(err);
			nl = strchr(first, '\n');
			if (nl != NULL)
				*nl = '\0';
		}
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s failed%s%s",
		            argv[0], first != NULL && *first != '\0' ? ": " : "",
		            first != NULL ? first : "");
		return NULL;
	}
	if (out != NULL && strlen(out) > TRANSCRIPT_MAX_BYTES)
		out[TRANSCRIPT_MAX_BYTES] = '\0';
	return g_steal_pointer(&out);
}

/*
 * probe_minutes:
 *
 * The media's length in minutes through ffprobe (next to ffmpeg), or -1
 * when it cannot be told; the length check is then left to the backend
 * (whisper's WAV is cut at max_minutes by ffmpeg in any case).
 */
static gdouble
probe_minutes(
	LatticeConfig *config,
	const gchar   *path,
	GCancellable  *cancellable
){
	g_autofree gchar *ffmpeg = lattice_config_get_string(config, "ai.transcribe.ffmpeg");
	g_auto(GStrv) words = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *probe = NULL;
	g_autofree gchar *out = NULL;
	const gchar *argv[] = { NULL, "-v", "error", "-show_entries", "format=duration",
	                        "-of", "csv=p=0", NULL, NULL };

	if (ffmpeg == NULL || !g_shell_parse_argv(ffmpeg, NULL, &words, NULL) || words[0] == NULL)
		return -1;
	dir = g_path_get_dirname(words[0]);
	if (g_strcmp0(dir, ".") == 0)
		probe = g_find_program_in_path("ffprobe");
	else
		probe = g_build_filename(dir, "ffprobe", NULL);
	if (probe == NULL || !g_file_test(probe, G_FILE_TEST_IS_EXECUTABLE))
		return -1;
	argv[0] = probe;
	argv[7] = path;
	out = run_tool(argv, cancellable, NULL);
	if (out == NULL || *g_strstrip(out) == '\0')
		return -1;
	return g_ascii_strtod(out, NULL) / 60.0;
}

static void
transcribe_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *unused
){
	Transcription *t = task_data;
	g_autofree gchar *backend = lattice_ai_transcribe_backend(t->config);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *wav = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *text = NULL;
	gdouble minutes;
	gint64 max_minutes = lattice_config_get_int(t->config, "ai.transcribe.max_minutes");

	minutes = probe_minutes(t->config, t->path, t->inner);
	if (minutes > (gdouble)max_minutes)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE,
		                        "the recording is %.0f minutes long; ai.transcribe.max_minutes allows %"
		                        G_GINT64_FORMAT, minutes, max_minutes);
		return;
	}

	if (g_strcmp0(backend, "whisper") == 0)
	{
		g_auto(GStrv) convert = NULL;
		g_autofree gchar *ignored = NULL;
		g_autofree gchar *txt = NULL;

		wav = g_build_filename(t->work_dir, "audio.wav", NULL);
		out = g_build_filename(t->work_dir, "transcript", NULL);
		convert = lattice_ai_transcribe_ffmpeg_argv(t->config, t->path, wav, &error);
		argv = convert != NULL ? lattice_ai_transcribe_argv(t->config, backend, t->path, wav, out, t->diarize, &error) : NULL;
		if (argv == NULL)
			goto fail;
		ignored = run_tool((const gchar * const *)convert, t->inner, &error);
		if (ignored == NULL)
			goto fail;
		g_clear_pointer(&ignored, g_free);
		ignored = run_tool((const gchar * const *)argv, t->inner, &error);
		if (ignored == NULL)
			goto fail;
		txt = g_strconcat(out, ".txt", NULL);
		if (!g_file_get_contents(txt, &text, NULL, &error))
			goto fail;
	}
	else
	{
		argv = lattice_ai_transcribe_argv(t->config, backend, t->path, NULL, NULL, t->diarize, &error);
		if (argv == NULL)
			goto fail;
		text = run_tool((const gchar * const *)argv, t->inner, &error);
		if (text == NULL)
			goto fail;
	}

	g_strstrip(text);
	g_task_return_pointer(task, g_steal_pointer(&text), g_free);
	return;

fail:
	if (t->timed_out)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                        "transcription took longer than ai.transcribe.timeout (%" G_GINT64_FORMAT " s)",
		                        lattice_config_get_int(t->config, "ai.transcribe.timeout"));
		return;
	}
	g_task_return_error(task, g_steal_pointer(&error));
}

/**
 * lattice_ai_transcribe_async: (skip)
 * @config: the config (ai.transcribe.*)
 * @path: the media file's absolute path
 * @work_dir: a private directory for the WAV and the output (0700); the
 *   caller removes it
 * @diarize: label speakers (emacsctl --diarize) whatever the config says
 *
 * Transcribes @path with the configured backend on a worker thread.
 */
void
lattice_ai_transcribe_async(
	LatticeConfig       *config,
	const gchar         *path,
	const gchar         *work_dir,
	gboolean             diarize,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	Transcription *t;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_ai_transcribe_async);
	if (path == NULL || !g_path_is_absolute(path))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "the file to transcribe must be given by its full path");
		return;
	}

	t = g_new0(Transcription, 1);
	t->config = g_object_ref(config);
	t->path = g_strdup(path);
	t->work_dir = g_strdup(work_dir);
	t->diarize = diarize;
	t->inner = g_cancellable_new();
	if (cancellable != NULL)
	{
		t->outer = g_object_ref(cancellable);
		t->forward = g_cancellable_connect(cancellable, G_CALLBACK(on_outer_cancelled),
		                                   g_object_ref(t->inner), g_object_unref);
	}
	t->deadline = g_timeout_add_seconds((guint)lattice_config_get_int(config, "ai.transcribe.timeout"),
	                                    on_deadline, t);
	/* the task data outlives the deadline source: it is removed in the free */
	g_task_set_task_data(task, t, transcription_free);
	g_task_run_in_thread(task, transcribe_thread);
}

/**
 * lattice_ai_transcribe_finish: (skip)
 *
 * Returns: (transfer full): the transcript, or %NULL with @error set
 */
gchar *
lattice_ai_transcribe_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}
