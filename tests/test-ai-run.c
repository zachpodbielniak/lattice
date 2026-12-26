/* test-ai-run.c - an AI run: streaming, cancelling, concurrency, disposal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Streamed deltas, cancelling, two rooms at once, and the app disposed
 * while asking and while gathering.
 *
 * The fake backend, the fixture and the shared helpers are in
 * lattice-test-ai.h.
 */

#include "lattice-test-ai.h"

static void
test_cancel(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	Wait w = { FALSE, NULL, NULL };

	f->fake->hang = TRUE;
	lattice_ai_request_set_text(request, "hello");
	lattice_ai_run_async(f->ai, request, cancellable, on_run, &w);
	while (f->fake->calls->len == 0)
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(w.done);
	g_cancellable_cancel(cancellable);
	while (!w.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_null(w.result);
	g_assert_error(w.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&w.error);
}

/* ── streaming ───────────────────────────────────────────────────────── */

/* what LatticeAi::delta handed over, and where */
typedef struct
{
	GPtrArray        *pieces;         /* gchar *, in the order they came */
	LatticeAiRequest *request;        /* the request every piece should name */
	GThread          *main_thread;
	Wait             *wait;           /* the run: no piece may come after its result */
	guint             wrong_request;
	guint             off_main;
	guint             late;
} Deltas;

static void
on_delta_piece(
	LatticeAi        *ai,
	LatticeAiRequest *request,
	const gchar      *text,
	gpointer          data
){
	Deltas *d = data;

	(void)ai;
	g_ptr_array_add(d->pieces, g_strdup(text));
	if (request != d->request)
		d->wrong_request++;
	/* on the main context, from the main loop: what a frontend draws from */
	if (g_thread_self() != d->main_thread || !g_main_context_is_owner(g_main_context_default()))
		d->off_main++;
	if (d->wait->done)
		d->late++;
}

/*
 * test_stream_delta:
 *
 * A streamed answer reaches LatticeAi::delta piece by piece, in order, on
 * the main context, before the result; every piece is text only: control
 * characters and whole escape sequences (a colour code split across two
 * pieces, an OSC 52 clipboard write) are gone.  Joined, the pieces are
 * exactly the result's cleaned text.
 */
static void
test_stream_delta(
	Fixture       *f,
	gconstpointer  data
){
	const gchar *pieces[] = { "Hel", "lo \x1b[3", "1mbig\x1b", "[0m wor", "ld\x07",
	                          "\x1b]52;c;ZXZpbA==\x07!", NULL };
	const gchar *expected[] = { "Hel", "lo ", "big", " wor", "ld", "!", NULL };
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
	g_autoptr(GPtrArray) got = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(LatticeAiResult) result = NULL;
	g_autoptr(GString) joined = g_string_new(NULL);
	Wait w = { FALSE, NULL, NULL };
	Deltas d = { NULL, NULL, NULL, NULL, 0, 0, 0 };
	gulong handler;
	guint i;

	f->fake->stream = g_strdupv((gchar **)pieces);
	lattice_ai_request_set_text(request, "hello big world");
	d.pieces = got;
	d.request = request;
	d.main_thread = g_thread_self();
	d.wait = &w;
	handler = g_signal_connect(f->ai, "delta", G_CALLBACK(on_delta_piece), &d);
	lattice_ai_run_async(f->ai, request, NULL, on_run, &w);
	/* nothing comes back inside the call itself */
	g_assert_cmpuint(got->len, ==, 0);
	spin_until_done(&w);
	g_signal_handler_disconnect(f->ai, handler);
	g_assert_no_error(w.error);
	result = w.result;

	/* every piece, in order, cleaned, for this request, on the main context */
	g_assert_cmpuint(got->len, ==, g_strv_length((gchar **)expected));
	for (i = 0; i < got->len; i++)
	{
		const gchar *piece = g_ptr_array_index(got, i);

		g_assert_cmpstr(piece, ==, expected[i]);
		g_assert_null(strchr(piece, '\x1b'));
		g_assert_null(strchr(piece, '\x07'));
		g_string_append(joined, piece);
	}
	g_assert_cmpuint(d.wrong_request, ==, 0);
	g_assert_cmpuint(d.off_main, ==, 0);
	g_assert_cmpuint(d.late, ==, 0);

	/* the result is what was streamed, cleaned the same way */
	g_assert_cmpstr(lattice_ai_result_get_text(result), ==, "Hello big world!");
	g_assert_cmpstr(lattice_ai_result_get_text(result), ==, joined->str);
	g_assert_cmpuint(f->fake->calls->len, ==, 1);
}

/* ── rooms at once, the app going ───────────────────────────────────── */

/* a run that also records in which order it finished */
typedef struct
{
	Wait   wait;
	guint  order;
	guint *clock;
} Ordered;

static void
on_run_ordered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Ordered *o = data;

	on_run(source, result, &o->wait);
	o->order = ++(*o->clock);
}

/*
 * test_concurrent_rooms:
 *
 * Two summaries in two rooms in flight at once, the first call answered
 * last: each result carries its own room, event and material.
 */
static void
test_concurrent_rooms(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) a = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
	g_autoptr(LatticeAiRequest) b = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
	g_autofree gchar *a_event = first_event(f, DEMO_RELEASES);
	guint clock = 0;
	Ordered ra = { { FALSE, NULL, NULL }, 0, NULL };
	Ordered rb = { { FALSE, NULL, NULL }, 0, NULL };
	gint64 deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;
	gboolean hq_called_second;

	ra.clock = &clock;
	rb.clock = &clock;
	f->fake->echo = TRUE;
	f->fake->delay_ms[0] = 300;
	f->fake->delay_ms[1] = 10;
	lattice_ai_request_set_room_id(a, DEMO_RELEASES);
	lattice_ai_request_set_event_id(a, a_event);
	lattice_ai_request_set_room_id(b, DEMO_HQ);
	lattice_ai_request_set_event_id(b, "$h-2");
	lattice_ai_run_async(f->ai, a, NULL, on_run_ordered, &ra);
	lattice_ai_run_async(f->ai, b, NULL, on_run_ordered, &rb);

	/* both are sent before either is answered */
	while (f->fake->calls->len < 2 && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(f->fake->calls->len, ==, 2);
	g_assert_false(ra.wait.done);
	g_assert_false(rb.wait.done);
	hq_called_second = strstr(lattice_ai_call_get_prompt(g_ptr_array_index(f->fake->calls, 1)), "MSC4186") != NULL;

	spin_until_done(&ra.wait);
	spin_until_done(&rb.wait);
	g_assert_no_error(ra.wait.error);
	g_assert_no_error(rb.wait.error);
	/* the second call (10 ms) was answered before the first (300 ms) */
	g_assert_true((rb.order < ra.order) == hq_called_second);

	g_assert_cmpstr(lattice_ai_result_get_room_id(ra.wait.result), ==, DEMO_RELEASES);
	g_assert_cmpstr(lattice_ai_result_get_event_id(ra.wait.result), ==, a_event);
	g_assert_null(strstr(lattice_ai_result_get_text(ra.wait.result), "MSC4186"));
	g_assert_cmpstr(lattice_ai_result_get_room_id(rb.wait.result), ==, DEMO_HQ);
	g_assert_cmpstr(lattice_ai_result_get_event_id(rb.wait.result), ==, "$h-2");
	g_assert_nonnull(strstr(lattice_ai_result_get_text(rb.wait.result), "MSC4186"));
	lattice_ai_result_unref(ra.wait.result);
	lattice_ai_result_unref(rb.wait.result);
}

/* drops the fixture's app, its last reference, and checks it is gone */
static void
drop_app(
	Fixture *f
){
	gpointer gone = f->app;

	g_object_add_weak_pointer(G_OBJECT(f->app), &gone);
	g_clear_object(&f->app);
	g_assert_null(gone);
	f->ai = NULL;   /* the app's; only the running request holds it now */
}

/*
 * test_app_disposed_asking:
 *
 * The app's last reference goes while the model is answering: no crash,
 * no use after free (CI runs this under ASan), and the callback runs once
 * with the answer or an error.
 */
static void
test_app_disposed_asking(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
	Wait w = { FALSE, NULL, NULL };
	gint64 deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;

	f->fake->delay_ms[0] = 100;
	lattice_ai_request_set_room_id(request, DEMO_HQ);
	lattice_ai_request_set_event_id(request, "$h-2");
	lattice_ai_run_async(f->ai, request, NULL, on_run, &w);
	while (f->fake->calls->len == 0 && !w.done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(f->fake->calls->len, ==, 1);
	g_assert_false(w.done);

	drop_app(f);
	spin_until_done(&w);
	g_assert_true((w.result != NULL) != (w.error != NULL));
	if (w.result != NULL)
	{
		g_assert_cmpstr(lattice_ai_result_get_text(w.result), ==, "A short summary.");
		g_assert_cmpstr(lattice_ai_result_get_room_id(w.result), ==, DEMO_HQ);
		lattice_ai_result_unref(w.result);
	}
	g_clear_error(&w.error);
	g_assert_cmpuint(f->fake->answered, ==, 1);
}

/*
 * test_app_disposed_gathering:
 *
 * The same while the room's messages are still being read from the
 * search index, before anything was sent.
 */
static void
test_app_disposed_gathering(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
	Wait w = { FALSE, NULL, NULL };

	lattice_ai_request_set_room_id(request, DEMO_HQ);
	lattice_ai_request_set_event_id(request, "$h-2");
	lattice_ai_run_async(f->ai, request, NULL, on_run, &w);
	g_assert_false(w.done);
	g_assert_cmpuint(f->fake->calls->len, ==, 0);

	drop_app(f);
	spin_until_done(&w);
	g_assert_true((w.result != NULL) != (w.error != NULL));
	g_clear_pointer(&w.result, lattice_ai_result_unref);
	g_clear_error(&w.error);
}

/* An answer the model did not finish says so beside its text; one that is
 * whole says nothing. */
static void
test_cut_off(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
	g_autoptr(LatticeAiResult) half = NULL;
	g_autoptr(LatticeAiResult) whole = NULL;

	agree(f, LATTICE_AI_FEATURE_REPHRASE, FALSE);
	lattice_ai_request_set_text(request, "make this nicer");
	f->fake->cut_off = g_strdup("The answer was cut off at 3 tokens.");
	half = run_ok(f, request);
	g_assert_cmpstr(lattice_ai_result_get_text(half), ==, "A short summary.");
	g_assert_cmpstr(lattice_ai_result_get_notice(half), ==, "The answer was cut off at 3 tokens.");

	g_clear_pointer(&f->fake->cut_off, g_free);
	whole = run_ok(f, request);
	g_assert_null(lattice_ai_result_get_notice(whole));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	/* nothing in the user's config or secret store is read */
	g_setenv("LATTICE_CONFIG", "/nonexistent/lattice-test-config.yaml", TRUE);

	g_test_add("/ai/cut-off", Fixture, NULL, fixture_init, test_cut_off, fixture_clear);
#define ADD(path, fn) g_test_add(path, Fixture, NULL, fixture_init, fn, fixture_clear)
	ADD("/ai/cancel", test_cancel);
	ADD("/ai/stream/delta", test_stream_delta);
	ADD("/ai/concurrent-rooms", test_concurrent_rooms);
	ADD("/ai/app-disposed/asking", test_app_disposed_asking);
	ADD("/ai/app-disposed/gathering", test_app_disposed_gathering);
#undef ADD
	return g_test_run();
}
