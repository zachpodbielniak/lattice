/* lattice-ai-smoke.c - the AI features against a real local Ollama
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * `make AI=1 ai-smoke`.  Not part of `make tests`: it needs a model on
 * this computer.  It skips (exit 77) without AI in the build or without
 * an Ollama on localhost, and never uses a remote or cloud model.
 *
 * On the offline demo it runs, through ai-glib and the real model:
 *   summarize (a message), rephrase, ask history (the query must check
 *   out as LQL), catch-up, and a media summary of a recording made with
 *   espeak-ng and transcribed by the configured backend (emacsctl when
 *   present, else whisper-cli with $LATTICE_AI_SMOKE_WHISPER_MODEL).
 *
 *   LATTICE_AI_SMOKE_MODEL   the model (default: qwen2.5:0.5b if the
 *                            server has it, else its first local chat
 *                            model)
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>

#define SKIP (77)

static gint failures;

typedef struct
{
	gboolean done;
	gpointer value;
	GError  *error;
} Wait;

static void
on_choices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Wait *w = data;

	w->value = lattice_ai_list_choices_finish(LATTICE_AI(source), result, &w->error);
	w->done = TRUE;
}

static void
on_run(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Wait *w = data;

	w->value = lattice_ai_run_finish(LATTICE_AI(source), result, &w->error);
	w->done = TRUE;
}

static void
spin(
	Wait *w,
	guint seconds
){
	gint64 deadline = g_get_monotonic_time() + (gint64)seconds * G_TIME_SPAN_SECOND;

	while (!w->done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
}

/* the model to use: asked for, the smallest known, or the first local chat model */
static gchar *
pick_model(
	GStrv models
){
	const gchar *wanted = g_getenv("LATTICE_AI_SMOKE_MODEL");
	guint i;

	if (wanted != NULL && *wanted != '\0')
		return g_strdup(wanted);
	if (g_strv_contains((const gchar * const *)models, "qwen2.5:0.5b"))
		return g_strdup("qwen2.5:0.5b");
	for (i = 0; models[i] != NULL; i++)
		if (!lattice_ai_model_is_cloud(models[i]) && strstr(models[i], "embed") == NULL)
			return g_strdup(models[i]);
	return NULL;
}

static LatticeAiResult *
run(
	LatticeAi        *ai,
	LatticeAiRequest *request,
	const gchar      *what
){
	Wait w = { FALSE, NULL, NULL };
	gint64 start = g_get_monotonic_time();

	lattice_ai_run_async(ai, request, NULL, on_run, &w);
	spin(&w, 600);
	if (!w.done || w.value == NULL)
	{
		g_printerr("ai-smoke: %s: FAILED: %s\n", what, w.error != NULL ? w.error->message : "timed out");
		g_clear_error(&w.error);
		failures++;
		return NULL;
	}
	g_print("ai-smoke: %s: ok (%.1f s, %u messages)\n", what, (g_get_monotonic_time() - start) / 1e6,
	        lattice_ai_result_get_n_messages(w.value));
	return w.value;
}

static void
show(
	LatticeAiResult *result
){
	g_autofree gchar *source = lattice_ai_result_describe_source(result);
	g_autofree gchar *head = g_strndup(lattice_ai_result_get_text(result), 300);

	g_print("    %s\n    %s\n", source, head);
	if (lattice_ai_result_get_remote(result))
	{
		g_printerr("ai-smoke: the answer came from a remote model\n");
		failures++;
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	g_auto(GStrv) models = NULL;
	g_autofree gchar *model = NULL;
	LatticeAi *ai;
	Wait w = { FALSE, NULL, NULL };

	(void)argc;
	(void)argv;
	if (!lattice_ai_is_supported())
	{
		g_print("ai-smoke: SKIP: built without AI (make AI=1)\n");
		return SKIP;
	}
	config = lattice_config_new();
	app = lattice_app_new(config);
	lattice_app_activate_demo(app);
	ai = lattice_app_get_ai(app);
	lattice_config_set_boolean(config, "ai.enabled", TRUE, NULL);
	lattice_config_set_string(config, "ai.ollama_host", "http://localhost:11434", NULL);

	/* the server's models, through ai-glib */
	lattice_ai_list_choices_async(ai, "ai.unencrypted.model", NULL, on_choices, &w);
	spin(&w, 30);
	models = w.value;
	if (models == NULL)
	{
		g_print("ai-smoke: SKIP: no Ollama on localhost:11434 (%s)\n", w.error != NULL ? w.error->message : "?");
		g_clear_error(&w.error);
		return SKIP;
	}
	g_print("ai-smoke: Ollama lists %u models\n", g_strv_length(models));
	model = pick_model(models);
	if (model == NULL || lattice_ai_model_is_cloud(model))
	{
		g_print("ai-smoke: SKIP: no local chat model\n");
		return SKIP;
	}
	g_print("ai-smoke: model %s\n", model);
	lattice_config_set_string(config, "ai.unencrypted.model", model, NULL);
	lattice_config_set_string(config, "ai.media.model", model, NULL);

	/* summarize one of Release notes' messages */
	{
		g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
		g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_sync(
			lattice_app_get_query_engine(app),
			"messages | filter room_id == \"!releases:lattice.demo\" | sort ts DESC | limit 1 | fields event_id",
			NULL, NULL);
		g_autoptr(LatticeAiResult) result = NULL;

		lattice_ai_request_set_room_id(request, "!releases:lattice.demo");
		lattice_ai_request_set_event_id(request, lattice_query_result_get_cell(rows, 0, 0));
		result = run(ai, request, "summarize");
		if (result != NULL)
			show(result);
	}

	/* rephrase */
	{
		g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
		g_autoptr(LatticeAiResult) result = NULL;

		lattice_ai_request_set_text(request, "hey can u look at my pr when u get a sec thx");
		lattice_ai_request_set_tone(request, LATTICE_AI_TONE_FORMAL);
		result = run(ai, request, "rephrase");
		if (result != NULL)
			show(result);
	}

	/* ask history: a small model may not write valid LQL; that is reported, not fatal */
	{
		g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_ASK_HISTORY);
		Wait a = { FALSE, NULL, NULL };

		lattice_ai_request_set_text(request, "which rooms have unread messages?");
		lattice_ai_run_async(ai, request, NULL, on_run, &a);
		spin(&a, 600);
		if (a.value != NULL)
		{
			g_print("ai-smoke: ask history: ok: %s\n", lattice_ai_result_get_lql(a.value));
			lattice_ai_result_unref(a.value);
		}
		else
		{
			g_print("ai-smoke: ask history: the model's answer was refused (%s)\n",
			        a.error != NULL ? a.error->message : "timed out");
			g_clear_error(&a.error);
		}
	}

	/* catch up, unencrypted rooms */
	{
		g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_CATCH_UP);
		g_autoptr(LatticeAiResult) result = run(ai, request, "catch-up");

		if (result != NULL)
			show(result);
	}

	/* a spoken recording, transcribed here, summarized */
	{
		g_autofree gchar *espeak = g_find_program_in_path("espeak-ng");
		g_autoptr(GError) error = NULL;
		g_autofree gchar *dir = g_dir_make_tmp("lattice-ai-smoke-XXXXXX", &error);
		g_autofree gchar *wav = dir != NULL ? g_build_filename(dir, "note.wav", NULL) : NULL;
		const gchar *whisper_model = g_getenv("LATTICE_AI_SMOKE_WHISPER_MODEL");

		if (whisper_model != NULL)
		{
			lattice_config_set_string(config, "ai.transcribe.backend", "whisper", NULL);
			lattice_config_set_string(config, "ai.transcribe.whisper_model", whisper_model, NULL);
		}
		if (espeak == NULL || wav == NULL)
			g_print("ai-smoke: media: SKIP: no espeak-ng to make a recording\n");
		else
		{
			const gchar *say[] = { espeak, "-w", wav, "We will release lattice version one on Friday afternoon.",
			                       NULL };
			gint status = 0;

			if (!g_spawn_sync(NULL, (gchar **)say, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
			                  NULL, NULL, NULL, NULL, &status, &error) || status != 0)
				g_print("ai-smoke: media: SKIP: espeak-ng failed\n");
			else
			{
				g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_MEDIA_SUMMARY);
				g_autoptr(LatticeAiResult) result = NULL;

				lattice_ai_request_set_file(request, wav);
				result = run(ai, request, "media summary");
				if (result != NULL)
				{
					g_autofree gchar *lower = g_ascii_strdown(lattice_ai_result_get_transcript(result), -1);

					g_print("    transcript: %s\n", lattice_ai_result_get_transcript(result));
					show(result);
					if (strstr(lower, "friday") == NULL)
					{
						g_printerr("ai-smoke: the transcript lost \"Friday\"\n");
						failures++;
					}
				}
			}
			g_remove(wav);
		}
		if (dir != NULL)
			g_rmdir(dir);
	}

	if (failures > 0)
	{
		g_printerr("ai-smoke: %d failure%s\n", failures, failures == 1 ? "" : "s");
		return 1;
	}
	g_print("ai-smoke: all passed\n");
	return 0;
}
