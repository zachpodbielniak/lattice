/* test-ai-gating.c - the AI gate: policy, confirmations, refusals
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Policy and confirmations (levels, for-change, cloud models), the gate
 * matrix, no backend, encrypted-room refusals, a confirmation then the
 * run, and a room that turns encrypted while a request is out.
 *
 * The fake backend, the fixture and the shared helpers are in
 * lattice-test-ai.h.
 */

#include "lattice-test-ai.h"

/* ── confirmations ───────────────────────────────────────────────────── */

static void
test_confirmation_levels(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiConfirmation) none = NULL;
	g_autoptr(LatticeAiConfirmation) enc_local = NULL;
	g_autoptr(LatticeAiConfirmation) unenc_remote = NULL;
	g_autoptr(LatticeAiConfirmation) enc_remote = NULL;

	/* unencrypted + local Ollama: nothing to ask */
	none = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE);
	g_assert_null(none);
	g_assert_false(lattice_ai_is_remote(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE));

	/* encrypted + local: once */
	enc_local = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, TRUE);
	g_assert_nonnull(enc_local);
	g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(enc_local), ==, 1);
	g_assert_true(lattice_ai_confirmation_get_encrypted(enc_local));
	g_assert_false(lattice_ai_confirmation_get_remote(enc_local));
	g_assert_cmpstr(lattice_ai_confirmation_get_record(enc_local), ==, "encrypted:ollama@http://localhost:11434");

	/* unencrypted + remote: once */
	set_string(f, "ai.unencrypted.provider", "claude");
	unenc_remote = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE);
	g_assert_nonnull(unenc_remote);
	g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(unenc_remote), ==, 1);
	g_assert_true(lattice_ai_confirmation_get_remote(unenc_remote));
	g_assert_nonnull(strstr(lattice_ai_confirmation_get_body(unenc_remote, 0), "not on this computer"));
	g_assert_null(lattice_ai_confirmation_get_heading(unenc_remote, 1));

	/* encrypted + remote: twice, the second in capitals */
	set_string(f, "ai.encrypted.provider", "openai");
	enc_remote = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, TRUE);
	g_assert_nonnull(enc_remote);
	g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(enc_remote), ==, 2);
	g_assert_cmpstr(lattice_ai_confirmation_get_heading(enc_remote, 1), ==, "ARE YOU REALLY SURE!?");
	g_assert_true(g_str_has_prefix(lattice_ai_confirmation_get_body(enc_remote, 1), "ARE YOU REALLY SURE!?"));
	g_assert_false(g_str_has_prefix(lattice_ai_confirmation_get_body(enc_remote, 0), "ARE YOU"));
	g_assert_nonnull(strstr(lattice_ai_confirmation_get_body(enc_remote, 0), "end-to-end encrypted"));
	g_assert_cmpstr(lattice_ai_confirmation_get_record(enc_remote), ==, "encrypted:openai");

	/* accepting records it; it is not asked again */
	lattice_ai_confirmation_accept(enc_remote, f->config);
	g_assert_null(lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, TRUE));

	/* another provider is a new destination: asked again */
	set_string(f, "ai.encrypted.provider", "gemini");
	{
		g_autoptr(LatticeAiConfirmation) again = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, TRUE);

		g_assert_nonnull(again);
		g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(again), ==, 2);
	}
	/* and the old record does not cover a hand-made one for another host */
	set_string(f, "ai.encrypted.provider", "ollama");
	lattice_ai_confirmation_accept(enc_local, f->config);
	set_string(f, "ai.ollama_host", "http://192.168.1.20:11434");
	{
		g_autoptr(LatticeAiConfirmation) lan = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, TRUE);

		/* an Ollama on another machine is remote: two steps */
		g_assert_nonnull(lan);
		g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(lan), ==, 2);
		g_assert_true(lattice_ai_is_remote(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, TRUE));
	}
}

static void
test_confirmation_for_change(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiConfirmation) c = NULL;

	/* an unencrypted feature with local Ollama: nothing to ask */
	c = lattice_ai_confirmation_for_change(f->config, "ai.features.rephrase.unencrypted", "true");
	g_assert_null(c);

	/* turning on an encrypted feature with local Ollama: once */
	c = lattice_ai_confirmation_for_change(f->config, "ai.features.summarize.encrypted", "true");
	g_assert_nonnull(c);
	g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(c), ==, 1);
	g_clear_pointer(&c, lattice_ai_confirmation_unref);

	/* the same with a remote encrypted model: twice */
	set_string(f, "ai.encrypted.provider", "claude");
	c = lattice_ai_confirmation_for_change(f->config, "ai.features.summarize.encrypted", "true");
	g_assert_nonnull(c);
	g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(c), ==, 2);
	g_assert_cmpstr(lattice_ai_confirmation_get_heading(c, 1), ==, "ARE YOU REALLY SURE!?");
	g_clear_pointer(&c, lattice_ai_confirmation_unref);

	/* choosing a remote provider while unencrypted features are on: once */
	c = lattice_ai_confirmation_for_change(f->config, "ai.unencrypted.provider", "grok");
	g_assert_nonnull(c);
	g_assert_cmpstr(lattice_ai_confirmation_get_record(c), ==, "unencrypted:grok");
	g_clear_pointer(&c, lattice_ai_confirmation_unref);

	/* pointing Ollama elsewhere makes it remote */
	c = lattice_ai_confirmation_for_change(f->config, "ai.ollama_host", "http://10.0.0.5:11434");
	g_assert_nonnull(c);
	g_assert_true(lattice_ai_confirmation_get_remote(c));
	g_clear_pointer(&c, lattice_ai_confirmation_unref);

	/* nothing is asked while AI is off ... */
	set_bool(f, "ai.enabled", FALSE);
	c = lattice_ai_confirmation_for_change(f->config, "ai.unencrypted.provider", "grok");
	g_assert_null(c);
	/* ... and turning it on asks about what it switches on */
	set_string(f, "ai.unencrypted.provider", "grok");
	c = lattice_ai_confirmation_for_change(f->config, "ai.enabled", "true");
	g_assert_nonnull(c);
	g_clear_pointer(&c, lattice_ai_confirmation_unref);

	/* other options never ask here */
	g_assert_null(lattice_ai_confirmation_for_change(f->config, "ui.theme", "dark"));
}

static void
test_cloud_models(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiConfirmation) local = NULL;
	g_autoptr(LatticeAiConfirmation) cloud = NULL;

	g_assert_true(lattice_ai_model_is_cloud("kimi-k3:cloud"));
	g_assert_true(lattice_ai_model_is_cloud("gemma4:31b-cloud"));
	g_assert_true(lattice_ai_model_is_cloud("GLM-5.2:Cloud"));
	g_assert_false(lattice_ai_model_is_cloud("gemma4:31b"));
	g_assert_false(lattice_ai_model_is_cloud("cloudy-model:7b"));
	g_assert_false(lattice_ai_model_is_cloud(""));
	g_assert_false(lattice_ai_model_is_cloud(NULL));

	/* the local server, a local model: nothing to ask in an unencrypted room */
	set_string(f, "ai.unencrypted.model", "gemma4:e4b");
	local = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE);
	g_assert_null(local);
	g_assert_false(lattice_ai_is_remote(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE));

	/* the same server, a cloud model: remote, asked about, its own destination */
	set_string(f, "ai.unencrypted.model", "kimi-k3:cloud");
	g_assert_true(lattice_ai_is_remote(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE));
	cloud = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE);
	g_assert_nonnull(cloud);
	g_assert_true(lattice_ai_confirmation_get_remote(cloud));
	g_assert_cmpstr(lattice_ai_confirmation_get_record(cloud), ==,
	                "unencrypted:ollama@http://localhost:11434#kimi-k3:cloud");
	g_assert_nonnull(strstr(lattice_ai_confirmation_get_body(cloud, 0), "Ollama's cloud"));

	/* and in an encrypted room it is the two-step, loud confirmation */
	set_string(f, "ai.encrypted.model", "gemma4:31b-cloud");
	{
		g_autoptr(LatticeAiConfirmation) enc = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, TRUE);

		g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(enc), ==, 2);
	}
	/* a choice of model in Settings brings it on too */
	set_string(f, "ai.unencrypted.model", "gemma4:e4b");
	{
		g_autoptr(LatticeAiConfirmation) change =
			lattice_ai_confirmation_for_change(f->config, "ai.unencrypted.model", "glm-5.2:cloud");

		g_assert_nonnull(change);
		g_assert_true(lattice_ai_confirmation_get_remote(change));
	}
}

/* ── the gate ────────────────────────────────────────────────────────── */

static void
test_gate_matrix(
	Fixture       *f,
	gconstpointer  data
){
	guint i;
	gint kind;

	for (i = 0; i < LATTICE_AI_N_FEATURES; i++)
	{
		for (kind = 0; kind < 2; kind++)
		{
			g_autoptr(LatticeAiRequest) request = lattice_ai_request_new((LatticeAiFeature)i);
			g_autofree gchar *key = g_strdup_printf("ai.features.%s.%s", lattice_ai_feature_get_key((LatticeAiFeature)i),
			                                        kind == 1 ? "encrypted" : "unencrypted");
			g_autoptr(GError) error = NULL;

			lattice_ai_request_set_encrypted(request, kind == 1);

			/* AI off: refused whatever the switch says */
			set_bool(f, key, TRUE);
			set_bool(f, "ai.enabled", FALSE);
			g_assert_false(lattice_ai_feature_allowed(f->ai, (LatticeAiFeature)i, kind == 1));
			g_assert_false(lattice_ai_check(f->ai, request, &error));
			g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
			g_clear_error(&error);

			/* AI on, switch off: refused */
			set_bool(f, "ai.enabled", TRUE);
			set_bool(f, key, FALSE);
			if (i != LATTICE_AI_FEATURE_CATCH_UP)
			{
				g_assert_false(lattice_ai_check(f->ai, request, &error));
				g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
				g_clear_error(&error);
			}

			/* on: encrypted needs agreeing to first, unencrypted+local does not;
			 * an agreement is per room kind and destination, so start with none */
			{
				const gchar *none[] = { NULL };

				g_assert_true(lattice_config_set_string_list(f->config, "ai.confirmed", none, NULL));
			}
			set_bool(f, key, TRUE);
			if (kind == 1)
			{
				g_assert_false(lattice_ai_check(f->ai, request, &error));
				g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
				g_clear_error(&error);
				agree(f, (LatticeAiFeature)i, TRUE);
			}
			g_assert_true(lattice_ai_check(f->ai, request, &error));
			g_assert_no_error(error);
			set_bool(f, key, FALSE);
		}
	}
	/* nothing was ever sent */
	g_assert_cmpuint(f->fake->calls->len, ==, 0);
}

static void
test_gate_no_backend(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAiResult) result = NULL;

	lattice_ai_set_backend(f->ai, NULL);
	lattice_ai_request_set_text(request, "hello");
	g_assert_false(lattice_ai_get_enabled(f->ai));
	result = run(f, request, NULL, &error);
	g_assert_null(result);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_assert_nonnull(strstr(error->message, "AI=1"));
}

static void
test_encrypted_room_refused(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAiResult) result = NULL;

	/* allowed in unencrypted rooms only (the default): the encrypted room is refused */
	g_assert_true(lattice_ai_feature_allowed_in_room(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, DEMO_RELEASES));
	g_assert_false(lattice_ai_feature_allowed_in_room(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, DEMO_DEV));
	lattice_ai_request_set_room_id(request, DEMO_DEV);
	lattice_ai_request_set_event_id(request, "$dev-01");
	/* asking for unencrypted cannot make an encrypted room count as one */
	lattice_ai_request_set_encrypted(request, FALSE);
	result = run(f, request, NULL, &error);
	g_assert_null(result);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_cmpuint(f->fake->calls->len, ==, 0);
}

static void
test_needs_confirmation_then_runs(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAiResult) result = NULL;
	g_autoptr(LatticeAiConfirmation) pending = NULL;
	g_autofree gchar *source = NULL;

	set_string(f, "ai.unencrypted.provider", "claude");
	set_string(f, "ai.unencrypted.model", "claude-sonnet-4-5");
	lattice_ai_request_set_text(request, "pls review my pr thx");
	result = run(f, request, NULL, &error);
	g_assert_null(result);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_assert_cmpuint(f->fake->calls->len, ==, 0);

	pending = lattice_ai_get_pending_confirmation(f->ai, request);
	g_assert_nonnull(pending);
	g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(pending), ==, 1);
	lattice_ai_confirmation_accept(pending, f->config);

	result = run_ok(f, request);
	g_assert_true(lattice_ai_result_get_remote(result));
	g_assert_cmpstr(lattice_ai_call_get_provider(last_call(f->fake)), ==, "claude");
	g_assert_cmpstr(lattice_ai_call_get_model(last_call(f->fake)), ==, "claude-sonnet-4-5");
	g_assert_null(lattice_ai_call_get_base_url(last_call(f->fake)));
	source = lattice_ai_result_describe_source(result);
	g_assert_cmpstr(source, ==, "via Claude (Anthropic) · claude-sonnet-4-5 (remote)");
}

/* ── a room's kind changing ──────────────────────────────────────────── */

/* @room_id in the room list with LATTICE_ROOM_FLAGS_ENCRYPTED added */
static void
mark_room_encrypted(
	Fixture     *f,
	const gchar *room_id
){
	LatticeRoomListModel *rooms = lattice_app_get_rooms(f->app);
	LatticeRoomListItem *item = lattice_room_list_model_lookup(rooms, room_id);
	g_autoptr(LatticeRoomData) changed = NULL;

	g_assert_nonnull(item);
	changed = lattice_room_data_new(room_id, lattice_room_list_item_get_name(item));
	lattice_room_data_set_alias(changed, lattice_room_list_item_get_canonical_alias(item));
	lattice_room_data_set_details(changed, lattice_room_list_item_get_avatar_mxc(item),
	                              lattice_room_list_item_get_topic(item));
	lattice_room_data_set_activity(changed, lattice_room_list_item_get_last_activity(item),
	                               lattice_room_list_item_get_last_message(item));
	lattice_room_data_set_counts(changed, lattice_room_list_item_get_unread_count(item),
	                             lattice_room_list_item_get_highlight_count(item));
	lattice_room_data_set_flags(changed, lattice_room_list_item_get_flags(item) | LATTICE_ROOM_FLAGS_ENCRYPTED);
	lattice_room_list_model_update_room(rooms, changed);
	g_assert_true((lattice_room_list_item_get_flags(lattice_room_list_model_lookup(rooms, room_id)) &
	               LATTICE_ROOM_FLAGS_ENCRYPTED) != 0);
}

/*
 * test_room_encrypted_mid_request:
 *
 * A summary starts in an unencrypted room (summaries allowed in
 * unencrypted rooms only, the default), and the room turns encrypted
 * while its messages are still being gathered, before anything is sent.
 * The kind is judged again just before sending: refused, nothing sent.
 */
static void
test_room_encrypted_mid_request(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
	g_autofree gchar *event_id = first_event(f, DEMO_RELEASES);
	Wait w = { FALSE, NULL, NULL };

	set_string(f, "ai.unencrypted.model", "plain-model");
	set_string(f, "ai.encrypted.model", "secret-model");
	g_assert_false(lattice_ai_feature_allowed(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, TRUE));
	lattice_ai_request_set_room_id(request, DEMO_RELEASES);
	lattice_ai_request_set_event_id(request, event_id);
	f->fake->delay_ms[0] = 50;

	lattice_ai_run_async(f->ai, request, NULL, on_run, &w);
	/* gathering is under way and nothing has been sent */
	g_assert_false(w.done);
	g_assert_cmpuint(f->fake->calls->len, ==, 0);
	mark_room_encrypted(f, DEMO_RELEASES);
	/* the gate sees the new kind at once */
	g_assert_false(lattice_ai_feature_allowed_in_room(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, DEMO_RELEASES));
	spin_until_done(&w);
	g_assert_null(w.result);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&w.error);
	g_assert_cmpuint(f->fake->calls->len, ==, 0);
}

/*
 * test_hand_written_records:
 *
 * An agreement is bound to the room kind, the provider and the server: an
 * ai.confirmed entry written into config.yaml by hand for another kind,
 * provider or server (or garbage) agrees to nothing, and an agreement to
 * one server does not carry over when the server changes.
 */
static void
test_hand_written_records(
	Fixture       *f,
	gconstpointer  data
){
	static const gchar * const forged[] = {
		"unencrypted:openai-compatible@http://10.0.0.9:8080",   /* another server */
		"unencrypted:claude",                                    /* another provider */
		"encrypted:openai-compatible@http://10.0.0.5:8080",      /* the other room kind */
		"unencrypted:openai-compatible",                         /* no server */
		"unencrypted:openai-compatible@http://10.0.0.5:8080 ",   /* near miss */
		"garbage", "", ":", NULL
	};
	g_autoptr(LatticeAiConfirmation) needed = NULL;
	g_autoptr(LatticeAiConfirmation) again = NULL;

	set_string(f, "ai.unencrypted.provider", "openai-compatible");
	set_string(f, "ai.openai_compatible_url", "http://10.0.0.5:8080");
	g_assert_true(lattice_config_set_string_list(f->config, "ai.confirmed", forged, NULL));
	needed = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE);
	g_assert_nonnull(needed);
	g_assert_cmpuint(lattice_ai_confirmation_get_n_steps(needed), ==, 1);

	/* agreed through the flow: no question */
	lattice_ai_confirmation_accept(needed, f->config);
	g_assert_null(lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE));

	/* another server: asked again */
	set_string(f, "ai.openai_compatible_url", "http://10.0.0.6:8080");
	again = lattice_ai_get_confirmation(f->ai, LATTICE_AI_FEATURE_SUMMARIZE, FALSE);
	g_assert_nonnull(again);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	/* nothing in the user's config or secret store is read */
	g_setenv("LATTICE_CONFIG", "/nonexistent/lattice-test-config.yaml", TRUE);

#define ADD(path, fn) g_test_add(path, Fixture, NULL, fixture_init, fn, fixture_clear)
	ADD("/ai/confirmation/levels", test_confirmation_levels);
	ADD("/ai/confirmation/for-change", test_confirmation_for_change);
	ADD("/ai/confirmation/cloud-models", test_cloud_models);
	ADD("/ai/gate/matrix", test_gate_matrix);
	ADD("/ai/gate/no-backend", test_gate_no_backend);
	ADD("/ai/gate/encrypted-room-refused", test_encrypted_room_refused);
	ADD("/ai/gate/needs-confirmation-then-runs", test_needs_confirmation_then_runs);
	ADD("/ai/gate/room-encrypted-mid-request", test_room_encrypted_mid_request);
	ADD("/ai/gate/hand-written-records", test_hand_written_records);
#undef ADD
	return g_test_run();
}
