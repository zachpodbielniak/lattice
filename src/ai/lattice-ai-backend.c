/* lattice-ai-backend.c - LatticeAiCall and the LatticeAiBackend interface
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeAiCall is one request as a backend sees it: the destination
 * (provider, model, effort, server, key) and what to send.  Its API key
 * is wiped when the call is freed.
 *
 * The interface's optional methods have safe defaults: no effort levels,
 * locality decided from the URL alone (Ollama or OpenAI-compatible on a
 * loopback address), every provider usable, no decision model.
 */

#include "lattice.h"
#include "ai/lattice-ai-private.h"

#include <string.h>

/* ── LatticeAiCall ───────────────────────────────────────────────────── */

struct _LatticeAiCall
{
	gatomicrefcount  ref_count;
	gchar           *provider;
	gchar           *model;
	gchar           *effort;
	gchar           *base_url;
	gchar           *api_key;
	gchar           *system_prompt;
	gchar           *prompt;
	GBytes          *image;
	gchar           *image_mimetype;
	gint             max_tokens;
	guint            timeout;
	gchar           *proxy;
	gchar           *cut_off;
};

G_DEFINE_BOXED_TYPE(LatticeAiCall, lattice_ai_call, lattice_ai_call_ref, lattice_ai_call_unref)

/* frees a string that may hold a secret, zeroing it first */
static void
free_secret(
	gchar **secret
){
	if (*secret != NULL)
		explicit_bzero(*secret, strlen(*secret));
	g_clear_pointer(secret, g_free);
}

/**
 * lattice_ai_call_new:
 * @provider: the provider ("ollama", "claude", ...)
 * @model: (nullable): the model, or %NULL / "" for the provider's default
 * @effort: (nullable): "default", "low" ... "max"
 * @base_url: (nullable): the server, for Ollama and OpenAI-compatible
 *
 * Returns: (transfer full): a new call
 */
LatticeAiCall *
lattice_ai_call_new(
	const gchar *provider,
	const gchar *model,
	const gchar *effort,
	const gchar *base_url
){
	LatticeAiCall *self = g_new0(LatticeAiCall, 1);

	g_atomic_ref_count_init(&self->ref_count);
	self->provider = g_strdup(provider);
	self->model = g_strdup(model != NULL ? model : "");
	self->effort = g_strdup(effort != NULL ? effort : "default");
	self->base_url = g_strdup(base_url);
	self->max_tokens = 1024;
	self->timeout = 120;
	return self;
}

/**
 * lattice_ai_call_ref:
 * @self: a #LatticeAiCall
 *
 * Returns: (transfer full): @self
 */
LatticeAiCall *
lattice_ai_call_ref(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_ref_count_inc(&self->ref_count);
	return self;
}

/**
 * lattice_ai_call_unref:
 * @self: (transfer full): a #LatticeAiCall
 *
 * The last reference wipes the API key and frees the call.
 */
void
lattice_ai_call_unref(
	LatticeAiCall *self
){
	if (self == NULL || !g_atomic_ref_count_dec(&self->ref_count))
		return;
	free_secret(&self->api_key);
	g_free(self->provider);
	g_free(self->model);
	g_free(self->effort);
	g_free(self->base_url);
	g_free(self->system_prompt);
	g_free(self->prompt);
	g_clear_pointer(&self->image, g_bytes_unref);
	g_free(self->image_mimetype);
	free_secret(&self->proxy);   /* it may hold a password */
	g_free(self->cut_off);
	g_free(self);
}

/**
 * lattice_ai_call_get_provider:
 * @self: a #LatticeAiCall
 *
 * Returns: (transfer none): the provider
 */
const gchar *
lattice_ai_call_get_provider(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->provider;
}

/**
 * lattice_ai_call_get_model:
 * @self: a #LatticeAiCall
 *
 * Returns: (transfer none): the model; "" for the provider's default
 */
const gchar *
lattice_ai_call_get_model(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->model;
}

/**
 * lattice_ai_call_get_effort:
 * @self: a #LatticeAiCall
 *
 * Returns: (transfer none): "default" or a level
 */
const gchar *
lattice_ai_call_get_effort(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->effort;
}

/**
 * lattice_ai_call_get_base_url:
 * @self: a #LatticeAiCall
 *
 * Returns: (transfer none) (nullable): the server, or %NULL for a hosted API
 */
const gchar *
lattice_ai_call_get_base_url(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->base_url;
}

/**
 * lattice_ai_call_get_api_key:
 * @self: a #LatticeAiCall
 *
 * Returns: (transfer none) (nullable): the API key, from lattice's secret store
 */
const gchar *
lattice_ai_call_get_api_key(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->api_key;
}

/**
 * lattice_ai_call_set_api_key:
 * @self: a #LatticeAiCall
 * @api_key: (nullable): the key
 */
void
lattice_ai_call_set_api_key(
	LatticeAiCall *self,
	const gchar   *api_key
){
	g_return_if_fail(self != NULL);
	free_secret(&self->api_key);
	self->api_key = g_strdup(api_key);
}

/**
 * lattice_ai_call_get_system_prompt:
 * @self: a #LatticeAiCall
 *
 * Returns: (transfer none) (nullable): the system prompt (for a decision,
 *   the yes/no question)
 */
const gchar *
lattice_ai_call_get_system_prompt(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->system_prompt;
}

/**
 * lattice_ai_call_set_system_prompt:
 * @self: a #LatticeAiCall
 * @system_prompt: (nullable): the system prompt
 */
void
lattice_ai_call_set_system_prompt(
	LatticeAiCall *self,
	const gchar   *system_prompt
){
	g_return_if_fail(self != NULL);
	g_free(self->system_prompt);
	self->system_prompt = g_strdup(system_prompt);
}

/**
 * lattice_ai_call_get_prompt:
 * @self: a #LatticeAiCall
 *
 * Returns: (transfer none) (nullable): the user prompt (the fenced data)
 */
const gchar *
lattice_ai_call_get_prompt(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->prompt;
}

/**
 * lattice_ai_call_set_prompt:
 * @self: a #LatticeAiCall
 * @prompt: (nullable): the user prompt
 */
void
lattice_ai_call_set_prompt(
	LatticeAiCall *self,
	const gchar   *prompt
){
	g_return_if_fail(self != NULL);
	g_free(self->prompt);
	self->prompt = g_strdup(prompt);
}

/**
 * lattice_ai_call_get_image:
 * @self: a #LatticeAiCall
 * @mimetype: (out) (optional) (transfer none): its type
 *
 * Returns: (transfer none) (nullable): the image sent with the prompt
 */
GBytes *
lattice_ai_call_get_image(
	LatticeAiCall *self,
	const gchar  **mimetype
){
	g_return_val_if_fail(self != NULL, NULL);
	if (mimetype != NULL)
		*mimetype = self->image_mimetype;
	return self->image;
}

/**
 * lattice_ai_call_set_image:
 * @self: a #LatticeAiCall
 * @image: (nullable): the image
 * @mimetype: (nullable): its type ("image/png")
 */
void
lattice_ai_call_set_image(
	LatticeAiCall *self,
	GBytes        *image,
	const gchar   *mimetype
){
	g_return_if_fail(self != NULL);
	g_clear_pointer(&self->image, g_bytes_unref);
	g_free(self->image_mimetype);
	self->image = image != NULL ? g_bytes_ref(image) : NULL;
	self->image_mimetype = g_strdup(mimetype);
}

/**
 * lattice_ai_call_get_max_tokens:
 * @self: a #LatticeAiCall
 *
 * Returns: the longest answer to ask for
 */
gint
lattice_ai_call_get_max_tokens(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->max_tokens;
}

/**
 * lattice_ai_call_set_max_tokens:
 * @self: a #LatticeAiCall
 * @max_tokens: the longest answer to ask for
 */
void
lattice_ai_call_set_max_tokens(
	LatticeAiCall *self,
	gint           max_tokens
){
	g_return_if_fail(self != NULL);
	self->max_tokens = max_tokens;
}

/**
 * lattice_ai_call_get_timeout:
 * @self: a #LatticeAiCall
 *
 * Returns: seconds to wait for the model
 */
guint
lattice_ai_call_get_timeout(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->timeout;
}

/**
 * lattice_ai_call_set_timeout:
 * @self: a #LatticeAiCall
 * @seconds: seconds to wait for the model
 */
void
lattice_ai_call_set_timeout(
	LatticeAiCall *self,
	guint          seconds
){
	g_return_if_fail(self != NULL);
	self->timeout = seconds;
}

/**
 * lattice_ai_call_get_proxy:
 * @self: a #LatticeAiCall
 *
 * The proxy the call has to go through (`matrix.proxy`): an http, https or
 * socks5 URI.  A backend that cannot use it fails the call; it never
 * connects without it.  A call to a model on this computer has none.
 *
 * Returns: (transfer none) (nullable): the proxy, or %NULL for none
 */
const gchar *
lattice_ai_call_get_proxy(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->proxy;
}

/**
 * lattice_ai_call_set_proxy:
 * @self: a #LatticeAiCall
 * @proxy: (nullable): the proxy to go through, %NULL or "" for none
 */
void
lattice_ai_call_set_proxy(
	LatticeAiCall *self,
	const gchar   *proxy
){
	g_return_if_fail(self != NULL);
	free_secret(&self->proxy);
	self->proxy = (proxy != NULL && *proxy != '\0') ? g_strdup(proxy) : NULL;
}

/**
 * lattice_ai_call_get_cut_off:
 * @self: a #LatticeAiCall
 *
 * Why the answer is not whole, once it came: one sentence for the user.
 *
 * Returns: (transfer none) (nullable): the reason, or %NULL for a whole
 *   answer
 */
const gchar *
lattice_ai_call_get_cut_off(
	LatticeAiCall *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->cut_off;
}

/**
 * lattice_ai_call_set_cut_off:
 * @self: a #LatticeAiCall
 * @why: (nullable): why the answer is not whole, one sentence
 *
 * For a backend, before it gives an answer the model did not finish (the
 * token limit, a filter): the result says so beside the text
 * (lattice_ai_result_get_notice()).
 */
void
lattice_ai_call_set_cut_off(
	LatticeAiCall *self,
	const gchar   *why
){
	g_return_if_fail(self != NULL);
	g_free(self->cut_off);
	self->cut_off = g_strdup(why);
}

/* ── LatticeAiBackend ────────────────────────────────────────────────── */

G_DEFINE_INTERFACE(LatticeAiBackend, lattice_ai_backend, G_TYPE_OBJECT)

static void
lattice_ai_backend_default_init(
	LatticeAiBackendInterface *iface
){
	(void)iface;
}

/**
 * lattice_ai_backend_chat_async:
 * @self: a #LatticeAiBackend
 * @call: what to send, and where
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the answer
 * @user_data: data for @callback
 *
 * Sends the call's prompt to its model.
 */
void
lattice_ai_backend_chat_async(
	LatticeAiBackend    *self,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeAiBackendInterface *iface;

	g_return_if_fail(LATTICE_IS_AI_BACKEND(self));
	g_return_if_fail(call != NULL);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	g_return_if_fail(iface->chat_async != NULL);
	iface->chat_async(self, call, cancellable, callback, user_data);
}

/**
 * lattice_ai_backend_chat_stream_async:
 * @self: a #LatticeAiBackend
 * @call: what to send, and where
 * @delta: (scope call) (closure delta_data) (nullable): called with each
 *   piece of the answer as it arrives, until @callback runs
 * @delta_data: data for @delta
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the whole answer
 * @user_data: data for @callback
 *
 * lattice_ai_backend_chat_async(), with the answer handed over piece by
 * piece as the model writes it.  @delta and @delta_data must stay valid
 * until @callback runs.  A backend that cannot stream answers in one
 * piece (no @delta calls); finish with lattice_ai_backend_chat_stream_finish().
 */
void
lattice_ai_backend_chat_stream_async(
	LatticeAiBackend    *self,
	LatticeAiCall       *call,
	LatticeAiDeltaFunc   delta,
	gpointer             delta_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeAiBackendInterface *iface;

	g_return_if_fail(LATTICE_IS_AI_BACKEND(self));
	g_return_if_fail(call != NULL);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	if (iface->chat_stream_async == NULL || delta == NULL)
	{
		lattice_ai_backend_chat_async(self, call, cancellable, callback, user_data);
		return;
	}
	iface->chat_stream_async(self, call, delta, delta_data, cancellable, callback, user_data);
}

/**
 * lattice_ai_backend_chat_stream_finish:
 * @self: a #LatticeAiBackend
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Finishes lattice_ai_backend_chat_stream_async().
 *
 * Returns: (transfer full): the whole answer, or %NULL with @error set
 */
gchar *
lattice_ai_backend_chat_stream_finish(
	LatticeAiBackend  *self,
	GAsyncResult      *result,
	GError           **error
){
	LatticeAiBackendInterface *iface;

	g_return_val_if_fail(LATTICE_IS_AI_BACKEND(self), NULL);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	/* a backend that streams and finishes the same way, or answered in one piece */
	if (iface->chat_stream_finish != NULL && iface->chat_stream_async != NULL)
		return iface->chat_stream_finish(self, result, error);
	return lattice_ai_backend_chat_finish(self, result, error);
}

/**
 * lattice_ai_backend_chat_finish:
 * @self: a #LatticeAiBackend
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full): the model's answer, or %NULL with @error set
 */
gchar *
lattice_ai_backend_chat_finish(
	LatticeAiBackend  *self,
	GAsyncResult      *result,
	GError           **error
){
	LatticeAiBackendInterface *iface;

	g_return_val_if_fail(LATTICE_IS_AI_BACKEND(self), NULL);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	g_return_val_if_fail(iface->chat_finish != NULL, NULL);
	return iface->chat_finish(self, result, error);
}

/**
 * lattice_ai_backend_list_models_async:
 * @self: a #LatticeAiBackend
 * @call: the provider (and server) to ask
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the list
 * @user_data: data for @callback
 *
 * Lists the models the call's provider offers.  A backend without the
 * method answers with an error.
 */
void
lattice_ai_backend_list_models_async(
	LatticeAiBackend    *self,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeAiBackendInterface *iface;

	g_return_if_fail(LATTICE_IS_AI_BACKEND(self));
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	if (iface->list_models_async == NULL)
	{
		g_task_report_new_error(self, callback, user_data, lattice_ai_backend_list_models_async,
		                        LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "this AI backend cannot list models");
		return;
	}
	iface->list_models_async(self, call, cancellable, callback, user_data);
}

/**
 * lattice_ai_backend_list_models_finish:
 * @self: a #LatticeAiBackend
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full): the model names, or %NULL with @error set
 */
GStrv
lattice_ai_backend_list_models_finish(
	LatticeAiBackend  *self,
	GAsyncResult      *result,
	GError           **error
){
	LatticeAiBackendInterface *iface;

	g_return_val_if_fail(LATTICE_IS_AI_BACKEND(self), NULL);
	if (g_async_result_is_tagged(result, lattice_ai_backend_list_models_async))
		return g_task_propagate_pointer(G_TASK(result), error);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	return iface->list_models_finish(self, result, error);
}

/**
 * lattice_ai_backend_list_efforts:
 * @self: a #LatticeAiBackend
 * @call: the provider and model to ask about
 *
 * Returns: (transfer full): the effort levels the model takes, low to
 *   high; empty when none (or the backend cannot tell)
 */
GStrv
lattice_ai_backend_list_efforts(
	LatticeAiBackend *self,
	LatticeAiCall    *call
){
	LatticeAiBackendInterface *iface;

	g_return_val_if_fail(LATTICE_IS_AI_BACKEND(self), NULL);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	if (iface->list_efforts == NULL)
		return g_new0(gchar *, 1);
	return iface->list_efforts(self, call);
}

/**
 * lattice_ai_backend_is_local:
 * @self: a #LatticeAiBackend
 * @call: the destination
 *
 * Whether the call stays on this computer.  Without the method, only
 * Ollama or OpenAI-compatible on a loopback address is.
 *
 * Returns: %TRUE when local
 */
gboolean
lattice_ai_backend_is_local(
	LatticeAiBackend *self,
	LatticeAiCall    *call
){
	LatticeAiBackendInterface *iface;

	g_return_val_if_fail(LATTICE_IS_AI_BACKEND(self), FALSE);
	g_return_val_if_fail(call != NULL, FALSE);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	if (iface->is_local != NULL)
		return iface->is_local(self, call);
	return (g_strcmp0(call->provider, "ollama") == 0 || g_strcmp0(call->provider, "openai-compatible") == 0) &&
	       !lattice_ai_model_is_cloud(call->model) && lattice_ai_url_is_loopback(call->base_url);
}

/**
 * lattice_ai_backend_can_use:
 * @self: a #LatticeAiBackend
 * @call: the destination
 * @error: return location for a #GError
 *
 * Whether the backend can run the call's provider, safely: the ai-glib
 * backend refuses a CLI agent it cannot run with every tool off.
 *
 * Returns: %TRUE when usable
 */
gboolean
lattice_ai_backend_can_use(
	LatticeAiBackend  *self,
	LatticeAiCall     *call,
	GError           **error
){
	LatticeAiBackendInterface *iface;

	g_return_val_if_fail(LATTICE_IS_AI_BACKEND(self), FALSE);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	if (iface->can_use == NULL)
		return TRUE;
	return iface->can_use(self, call, error);
}

/**
 * lattice_ai_backend_offers:
 * @self: a #LatticeAiBackend
 * @provider: a provider name from the config ("ollama", "codex", ...)
 *
 * Whether a settings view offers @provider: a CLI agent the backend
 * cannot run with every tool off is left out of the list.
 *
 * Returns: %TRUE when @provider may be chosen
 */
gboolean
lattice_ai_backend_offers(
	LatticeAiBackend *self,
	const gchar      *provider
){
	LatticeAiBackendInterface *iface;

	g_return_val_if_fail(LATTICE_IS_AI_BACKEND(self), FALSE);
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	if (iface->offers == NULL)
		return TRUE;
	return iface->offers(self, provider);
}

/**
 * lattice_ai_backend_decide_async:
 * @self: a #LatticeAiBackend
 * @call: the decision model; its system prompt is the yes/no question,
 *   its prompt the text it is about
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the answer
 * @user_data: data for @callback
 *
 * Asks a typed yes/no question.  A backend without the method answers
 * with %LATTICE_ERROR_NOT_SUPPORTED.
 */
void
lattice_ai_backend_decide_async(
	LatticeAiBackend    *self,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeAiBackendInterface *iface;

	g_return_if_fail(LATTICE_IS_AI_BACKEND(self));
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	if (iface->decide_async == NULL)
	{
		g_task_report_new_error(self, callback, user_data, lattice_ai_backend_decide_async,
		                        LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "this AI backend has no decision model");
		return;
	}
	iface->decide_async(self, call, cancellable, callback, user_data);
}

/**
 * lattice_ai_backend_decide_finish:
 * @self: a #LatticeAiBackend
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: the probability of yes (0 to 1), or -1 with @error set
 */
gdouble
lattice_ai_backend_decide_finish(
	LatticeAiBackend  *self,
	GAsyncResult      *result,
	GError           **error
){
	LatticeAiBackendInterface *iface;
	GError *local = NULL;
	gdouble p;

	g_return_val_if_fail(LATTICE_IS_AI_BACKEND(self), -1);
	if (g_async_result_is_tagged(result, lattice_ai_backend_decide_async))
	{
		g_task_propagate_boolean(G_TASK(result), error);
		return -1;
	}
	iface = LATTICE_AI_BACKEND_GET_IFACE(self);
	p = iface->decide_finish(self, result, &local);
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return -1;
	}
	return p;
}

/* ── the echo backend (smoke tests on the demo) ─────────────────────── */

/*
 * A backend that never reaches a model: it answers with a fixed text
 * naming the feature's first instruction, in pieces, so gui-smoke and
 * tui-smoke can drive the AI panes of a build without AI, on the offline
 * demo only (lattice_app_get_ai(), LATTICE_AI_SMOKE_ECHO=1 with --demo).
 */
#define LATTICE_TYPE_AI_ECHO_BACKEND (lattice_ai_echo_backend_get_type())
G_DECLARE_FINAL_TYPE(LatticeAiEchoBackend, lattice_ai_echo_backend, LATTICE, AI_ECHO_BACKEND, GObject)

struct _LatticeAiEchoBackend
{
	GObject parent_instance;
};

static void echo_iface_init(LatticeAiBackendInterface *iface);

G_DEFINE_TYPE_WITH_CODE(LatticeAiEchoBackend, lattice_ai_echo_backend, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LATTICE_TYPE_AI_BACKEND, echo_iface_init))

#define ECHO_ANSWER "Echo backend: this is where the model's answer appears. Nothing was sent anywhere."

typedef struct
{
	GTask              *task;
	LatticeAiDeltaFunc  delta;
	gpointer            delta_data;
	guint               at;
} Echo;

static gboolean
echo_next(
	gpointer data
){
	Echo *e = data;
	const gchar *answer = ECHO_ANSWER;
	gsize len = strlen(answer);
	gchar piece[16];

	if (g_task_return_error_if_cancelled(e->task))
		goto done;
	if (e->at < len)
	{
		g_strlcpy(piece, answer + e->at, MIN(sizeof(piece), len - e->at + 1));
		e->at += strlen(piece);
		if (e->delta != NULL)
			e->delta(piece, e->delta_data);
		return G_SOURCE_CONTINUE;
	}
	g_task_return_pointer(e->task, g_strdup(answer), g_free);
done:
	g_object_unref(e->task);
	g_free(e);
	return G_SOURCE_REMOVE;
}

static void
echo_stream_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	LatticeAiDeltaFunc   delta,
	gpointer             delta_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	Echo *e = g_new0(Echo, 1);
	const gchar *delay = g_getenv("LATTICE_AI_SMOKE_ECHO_DELAY_MS");
	guint64 ms = delay != NULL ? g_ascii_strtoull(delay, NULL, 10) : 0;

	(void)call;
	e->task = g_task_new(backend, cancellable, callback, user_data);
	e->delta = delta;
	e->delta_data = delta_data;
	/* a piece every 20 ms; slower for a test that must press Stop
	 * mid-answer (LATTICE_AI_SMOKE_ECHO_DELAY_MS, 1 to 2000) */
	g_timeout_add(ms >= 1 && ms <= 2000 ? (guint)ms : 20, echo_next, e);
}

static void
echo_chat_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	echo_stream_async(backend, call, NULL, NULL, cancellable, callback, user_data);
}

static gchar *
echo_chat_finish(
	LatticeAiBackend  *backend,
	GAsyncResult      *result,
	GError           **error
){
	(void)backend;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
echo_list_models_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(backend, cancellable, callback, user_data);
	const gchar *names[] = { "echo", NULL };

	(void)call;
	g_task_return_pointer(task, g_strdupv((gchar **)names), (GDestroyNotify)g_strfreev);
}

static GStrv
echo_list_models_finish(
	LatticeAiBackend  *backend,
	GAsyncResult      *result,
	GError           **error
){
	(void)backend;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
echo_iface_init(
	LatticeAiBackendInterface *iface
){
	iface->chat_async = echo_chat_async;
	iface->chat_finish = echo_chat_finish;
	iface->chat_stream_async = echo_stream_async;
	iface->list_models_async = echo_list_models_async;
	iface->list_models_finish = echo_list_models_finish;
}

static void
lattice_ai_echo_backend_class_init(
	LatticeAiEchoBackendClass *klass
){
	(void)klass;
}

static void
lattice_ai_echo_backend_init(
	LatticeAiEchoBackend *self
){
	(void)self;
}

/**
 * lattice_ai_backend_new_echo:
 *
 * A backend that reaches no model: every answer is a fixed sentence,
 * streamed in pieces.  For smoke tests and demonstrations on the offline
 * demo.
 *
 * Returns: (transfer full): the backend
 */
LatticeAiBackend *
lattice_ai_backend_new_echo(void)
{
	return g_object_new(LATTICE_TYPE_AI_ECHO_BACKEND, NULL);
}
