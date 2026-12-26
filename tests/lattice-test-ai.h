/* lattice-test-ai.h - the AI tests' shared fake backend, fake notifier and fixture
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Shared by tests/test-ai-{gating,providers,features,transcribe,run}.c.
 * Header-only, like lattice-test-homeserver.h: every helper is static and
 * G_GNUC_UNUSED, so a test file that does not use one gets no warning.
 *
 * Hermetic: no model is reached.  FakeBackend implements LatticeAiBackend
 * and records every call it gets (provider, model, effort, system prompt,
 * the fenced material, the image), so the tests assert on what WOULD be
 * sent, not only on what comes back.  Messages come from the offline demo
 * through the real search index.  Transcription runs fake emacsctl,
 * whisper-cli and ffmpeg scripts that record their argv.
 *
 * These run in every build: with AI=0 the fake is the only backend there
 * is, so the gate, the policy, gathering and prompting are tested there
 * too.  What AI=1 adds is ai-glib's backend, tested in ai-glib itself and
 * by the opt-in `make ai-smoke`.
 */

#ifndef LATTICE_TEST_AI_H
#define LATTICE_TEST_AI_H

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <time.h>

#define DEMO_DEV "!lattice-dev:lattice.demo"     /* encrypted, has threads */
#define DEMO_RELEASES "!releases:lattice.demo"   /* unencrypted */
#define DEMO_HQ "!hq:matrix.org"                 /* unencrypted, 12 unread */

/* ── FakeBackend ─────────────────────────────────────────────────────── */

#define FAKE_TYPE_BACKEND (fake_backend_get_type())
G_DECLARE_FINAL_TYPE(FakeBackend, fake_backend, FAKE, BACKEND, GObject)

struct _FakeBackend
{
	GObject    parent_instance;
	GPtrArray *calls;        /* LatticeAiCall, every chat and decide */
	gchar     *reply;        /* what chat answers */
	gboolean   hang;         /* chat waits until cancelled */
	gdouble    p_reply;      /* decide: "needs a reply" */
	gdouble    p_spam;       /* decide: "spam" */
	guint      decisions;
	GStrv      stream;       /* chat_stream: these pieces, one per main loop turn, then them joined */
	gchar     *fail;         /* chat fails with this message */
	guint      delay_ms[4];  /* the n-th chat answers this late (the last for every later one) */
	guint      list_delay_ms; /* list_models answers this late */
	gboolean   echo;         /* chat answers with the prompt it was sent */
	guint      answered;     /* chats answered or failed */
	gchar     *cut_off;      /* chat's answer is not whole, for this reason */
};

static void fake_iface_init(LatticeAiBackendInterface *iface);

G_DEFINE_TYPE_WITH_CODE(FakeBackend, fake_backend, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LATTICE_TYPE_AI_BACKEND, fake_iface_init))

static void
fake_finalize(
	GObject *object
){
	FakeBackend *self = FAKE_BACKEND(object);

	g_ptr_array_unref(self->calls);
	g_free(self->reply);
	g_strfreev(self->stream);
	g_free(self->fail);
	g_free(self->cut_off);
	G_OBJECT_CLASS(fake_backend_parent_class)->finalize(object);
}

static void
fake_backend_class_init(
	FakeBackendClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = fake_finalize;
}

static void
fake_backend_init(
	FakeBackend *self
){
	self->calls = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_ai_call_unref);
	self->reply = g_strdup("A short summary.");
}

static void
on_fake_cancelled(
	GCancellable *cancellable,
	gpointer      data
){
	GTask *task = data;

	g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
	g_object_unref(task);
}

/* a chat answered later: after a delay, piece by piece, or both */
typedef struct
{
	FakeBackend        *self;        /* the task holds the reference */
	GTask              *task;
	LatticeAiCall      *call;
	LatticeAiDeltaFunc  delta;       /* NULL: answered in one piece */
	gpointer            delta_data;
	guint               next;        /* the next piece of self->stream */
} FakeReply;

/* @task's answer: the failure, the joined pieces, the prompt or the reply */
static void
fake_return(
	FakeBackend   *self,
	GTask         *task,
	LatticeAiCall *call
){
	self->answered++;
	lattice_ai_call_set_cut_off(call, self->cut_off);
	if (self->fail != NULL)
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", self->fail);
	else if (self->stream != NULL)
		g_task_return_pointer(task, g_strjoinv("", self->stream), g_free);
	else if (self->echo)
		g_task_return_pointer(task, g_strdup(lattice_ai_call_get_prompt(call)), g_free);
	else
		g_task_return_pointer(task, g_strdup(self->reply), g_free);
}

/* one piece per main loop turn, as a model streams; then the whole answer */
static gboolean
on_fake_piece(
	gpointer data
){
	FakeReply *r = data;

	if (r->delta != NULL && r->self->stream != NULL && r->self->stream[r->next] != NULL)
	{
		r->delta(r->self->stream[r->next], r->delta_data);
		r->next++;
		return G_SOURCE_CONTINUE;
	}
	fake_return(r->self, r->task, r->call);
	g_object_unref(r->task);
	lattice_ai_call_unref(r->call);
	g_free(r);
	return G_SOURCE_REMOVE;
}

static gboolean
on_fake_delayed(
	gpointer data
){
	g_idle_add(on_fake_piece, data);
	return G_SOURCE_REMOVE;
}

static void
fake_chat_start(
	FakeBackend         *self,
	LatticeAiCall       *call,
	LatticeAiDeltaFunc   delta,
	gpointer             delta_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	guint delay = self->delay_ms[MIN(self->calls->len, G_N_ELEMENTS(self->delay_ms) - 1)];
	FakeReply *r;

	g_ptr_array_add(self->calls, lattice_ai_call_ref(call));
	if (self->hang && cancellable != NULL)
	{
		g_cancellable_connect(cancellable, G_CALLBACK(on_fake_cancelled), task, NULL);
		return;
	}
	if (delay == 0 && (delta == NULL || self->stream == NULL))
	{
		fake_return(self, task, call);
		g_object_unref(task);
		return;
	}
	r = g_new0(FakeReply, 1);
	r->self = self;
	r->task = task;
	r->call = lattice_ai_call_ref(call);
	r->delta = delta;
	r->delta_data = delta_data;
	if (delay > 0)
		g_timeout_add(delay, on_fake_delayed, r);
	else
		g_idle_add(on_fake_piece, r);
}

static void
fake_chat_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	fake_chat_start(FAKE_BACKEND(backend), call, NULL, NULL, cancellable, callback, user_data);
}

/* streams self->stream when it is set; otherwise one piece, as chat_async */
static void
fake_chat_stream_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	LatticeAiDeltaFunc   delta,
	gpointer             delta_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	fake_chat_start(FAKE_BACKEND(backend), call, delta, delta_data, cancellable, callback, user_data);
}

static gchar *
fake_chat_finish(
	LatticeAiBackend  *backend,
	GAsyncResult      *result,
	GError           **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* the models a fake Ollama has; one at localhost:9 does not answer */
static gboolean
on_fake_models(
	gpointer data
){
	GTask *task = data;
	const gchar *names[] = { "gpt-oss:20b", "llama3.2:3b", "qwen2.5vl:7b", NULL };

	if (g_strcmp0(g_task_get_task_data(task), "http://localhost:9") == 0)
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED, "connection refused");
	else
		g_task_return_pointer(task, g_strdupv((gchar **)names), (GDestroyNotify)g_strfreev);
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

static void
fake_list_models_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	FakeBackend *self = FAKE_BACKEND(backend);
	GTask *task = g_task_new(backend, cancellable, callback, user_data);

	g_task_set_task_data(task, g_strdup(lattice_ai_call_get_base_url(call)), g_free);
	if (self->list_delay_ms > 0)
		g_timeout_add(self->list_delay_ms, on_fake_models, task);
	else
		on_fake_models(task);
}

static GStrv
fake_list_models_finish(
	LatticeAiBackend  *backend,
	GAsyncResult      *result,
	GError           **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static GStrv
fake_list_efforts(
	LatticeAiBackend *backend,
	LatticeAiCall    *call
){
	const gchar *levels[] = { "low", "medium", "high", NULL };

	if (g_str_has_prefix(lattice_ai_call_get_model(call), "gpt-oss"))
		return g_strdupv((gchar **)levels);
	return g_new0(gchar *, 1);
}

static void
fake_decide_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	FakeBackend *self = FAKE_BACKEND(backend);
	g_autoptr(GTask) task = g_task_new(backend, cancellable, callback, user_data);
	gdouble *p = g_new(gdouble, 1);

	g_ptr_array_add(self->calls, lattice_ai_call_ref(call));
	*p = strstr(lattice_ai_call_get_system_prompt(call), "spam") != NULL ? self->p_spam : self->p_reply;
	self->decisions++;
	g_task_return_pointer(task, p, g_free);
}

static gdouble
fake_decide_finish(
	LatticeAiBackend  *backend,
	GAsyncResult      *result,
	GError           **error
){
	g_autofree gdouble *p = g_task_propagate_pointer(G_TASK(result), error);

	return p != NULL ? *p : -1;
}

/* as if ai-glib could not run codex with its tools off */
static gboolean
fake_offers(
	LatticeAiBackend *backend,
	const gchar      *provider
){
	(void)backend;
	return g_strcmp0(provider, "codex") != 0;
}

static void
fake_iface_init(
	LatticeAiBackendInterface *iface
){
	iface->offers = fake_offers;
	iface->chat_async = fake_chat_async;
	iface->chat_stream_async = fake_chat_stream_async;
	iface->chat_finish = fake_chat_finish;
	iface->list_models_async = fake_list_models_async;
	iface->list_models_finish = fake_list_models_finish;
	iface->list_efforts = fake_list_efforts;
	iface->decide_async = fake_decide_async;
	iface->decide_finish = fake_decide_finish;
}

G_GNUC_UNUSED static LatticeAiCall *
last_call(
	FakeBackend *fake
){
	g_assert_cmpuint(fake->calls->len, >, 0);
	return g_ptr_array_index(fake->calls, fake->calls->len - 1);
}

/* ── fixture ─────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeConfig *config;
	LatticeApp    *app;
	LatticeAi     *ai;
	FakeBackend   *fake;
} Fixture;

G_GNUC_UNUSED static void
set_bool(
	Fixture     *f,
	const gchar *key,
	gboolean     value
){
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_config_set_boolean(f->config, key, value, &error));
	g_assert_no_error(error);
}

G_GNUC_UNUSED static void
set_string(
	Fixture     *f,
	const gchar *key,
	const gchar *value
){
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_config_set_string(f->config, key, value, &error));
	g_assert_no_error(error);
}

G_GNUC_UNUSED static void
set_int(
	Fixture     *f,
	const gchar *key,
	gint64       value
){
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_config_set_int(f->config, key, value, &error));
	g_assert_no_error(error);
}

G_GNUC_UNUSED static void
fixture_init(
	Fixture       *f,
	gconstpointer  data
){
	f->config = lattice_config_new();
	f->app = lattice_app_new(f->config);
	lattice_app_activate_demo(f->app);
	f->ai = lattice_app_get_ai(f->app);
	f->fake = g_object_new(FAKE_TYPE_BACKEND, NULL);
	lattice_ai_set_backend(f->ai, LATTICE_AI_BACKEND(f->fake));
	set_bool(f, "ai.enabled", TRUE);
}

G_GNUC_UNUSED static void
fixture_clear(
	Fixture       *f,
	gconstpointer  data
){
	g_clear_object(&f->fake);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
}

/* accepts what is pending for @feature in rooms of kind @encrypted */
G_GNUC_UNUSED static void
agree(
	Fixture          *f,
	LatticeAiFeature  feature,
	gboolean          encrypted
){
	g_autoptr(LatticeAiConfirmation) c = lattice_ai_get_confirmation(f->ai, feature, encrypted);

	if (c != NULL)
		lattice_ai_confirmation_accept(c, f->config);
	g_assert_null(lattice_ai_get_confirmation(f->ai, feature, encrypted));
}

typedef struct
{
	gboolean         done;
	LatticeAiResult *result;
	GError          *error;
} Wait;

G_GNUC_UNUSED static void
on_run(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Wait *w = data;

	w->result = lattice_ai_run_finish(LATTICE_AI(source), result, &w->error);
	w->done = TRUE;
}

/* runs @request to the end on the default context */
G_GNUC_UNUSED static LatticeAiResult *
run(
	Fixture           *f,
	LatticeAiRequest  *request,
	GCancellable      *cancellable,
	GError           **error
){
	Wait w = { FALSE, NULL, NULL };
	gint64 deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;

	lattice_ai_run_async(f->ai, request, cancellable, on_run, &w);
	while (!w.done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(w.done);
	if (w.error != NULL)
		g_propagate_error(error, w.error);
	return w.result;
}

G_GNUC_UNUSED static LatticeAiResult *
run_ok(
	Fixture          *f,
	LatticeAiRequest *request
){
	g_autoptr(GError) error = NULL;
	LatticeAiResult *result = run(f, request, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	return result;
}

G_GNUC_UNUSED static guint
count_substr(
	const gchar *haystack,
	const gchar *needle
){
	guint n = 0;
	const gchar *p = haystack;

	while ((p = strstr(p, needle)) != NULL)
	{
		n++;
		p += strlen(needle);
	}
	return n;
}

/* ── choices ─────────────────────────────────────────────────────────── */

typedef struct
{
	gboolean done;
	GStrv    choices;
	GError  *error;
	guint    n;        /* callbacks: exactly one is expected */
} ChoiceWait;

G_GNUC_UNUSED static void
on_choices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ChoiceWait *w = data;

	w->choices = lattice_ai_list_choices_finish(LATTICE_AI(source), result, &w->error);
	w->done = TRUE;
	w->n++;
}

G_GNUC_UNUSED static GStrv
choices(
	Fixture      *f,
	const gchar  *key,
	GError      **error
){
	ChoiceWait w = { FALSE, NULL, NULL, 0 };

	lattice_ai_list_choices_async(f->ai, key, NULL, on_choices, &w);
	while (!w.done)
		g_main_context_iteration(NULL, TRUE);
	if (w.error != NULL)
		g_propagate_error(error, w.error);
	return w.choices;
}

/* ── transcription ───────────────────────────────────────────────────── */

/* a fake program in @dir that logs its argv, one per line, to @log */
G_GNUC_UNUSED static gchar *
fake_program(
	const gchar *dir,
	const gchar *name,
	const gchar *log,
	const gchar *body
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *script = g_strdup_printf(
		"#!/bin/sh\nfor a in \"$@\"; do printf '%%s\\n' \"$a\" >> '%s'; done\n%s\n", log, body);

	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	return g_steal_pointer(&path);
}

/* ── triage of notifications ─────────────────────────────────────────── */

#define FAKE_TYPE_NOTIFIER (fake_notifier_get_type())
G_DECLARE_FINAL_TYPE(FakeNotifier, fake_notifier, FAKE, NOTIFIER, GObject)

struct _FakeNotifier
{
	GObject    parent_instance;
	GPtrArray *shown;   /* LatticeNotification */
};

static void fake_notifier_iface_init(LatticeNotifierInterface *iface);

G_DEFINE_TYPE_WITH_CODE(FakeNotifier, fake_notifier, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, fake_notifier_iface_init))

static gboolean
fake_notifier_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	g_ptr_array_add(FAKE_NOTIFIER(notifier)->shown, g_object_ref(notification));
	return TRUE;
}

static void
fake_notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = fake_notifier_show;
}

static void
fake_notifier_finalize(
	GObject *object
){
	g_ptr_array_unref(FAKE_NOTIFIER(object)->shown);
	G_OBJECT_CLASS(fake_notifier_parent_class)->finalize(object);
}

static void
fake_notifier_class_init(
	FakeNotifierClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = fake_notifier_finalize;
}

static void
fake_notifier_init(
	FakeNotifier *self
){
	self->shown = g_ptr_array_new_with_free_func(g_object_unref);
}

G_GNUC_UNUSED static LatticeNotification *
notification_in(
	const gchar *room_id,
	const gchar *text
){
	LatticeNotification *n = lattice_notification_new("@you:lattice.demo", room_id, "$n1", "Alice in Release notes",
	                                                  NULL, LATTICE_NOTIFICATION_REASON_MESSAGE);

	lattice_notification_set_triage_text(n, text);
	return n;
}

G_GNUC_UNUSED static void
wait_shown(
	FakeNotifier *notifier,
	guint         n
){
	gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;

	while (notifier->shown->len < n && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(notifier->shown->len, ==, n);
}

/* ── waiting and the search index ────────────────────────────────────── */

/* waits for @w on the default context, at most 20 s */
G_GNUC_UNUSED static void
spin_until_done(
	Wait *w
){
	gint64 deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;

	while (!w->done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(w->done);
}

/* the event id of @room_id's first message, from the search index */
G_GNUC_UNUSED static gchar *
first_event(
	Fixture     *f,
	const gchar *room_id
){
	g_autofree gchar *query = g_strdup_printf("messages | filter room_id == \"%s\" | sort ts ASC | limit 1 | "
	                                          "fields event_id", room_id);
	g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_sync(lattice_app_get_query_engine(f->app),
	                                                                   query, NULL, NULL);

	g_assert_nonnull(rows);
	g_assert_cmpuint(lattice_query_result_get_n_rows(rows), ==, 1);
	return g_strdup(lattice_query_result_get_cell(rows, 0, 0));
}

#endif /* LATTICE_TEST_AI_H */
