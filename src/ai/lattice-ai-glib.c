/* lattice-ai-glib.c - the default LatticeAiBackend, on ai-glib (AI=1)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The only file in lattice that talks to ai-glib.  Every call gets a
 * fresh provider on a hermetic AiConfig (ai_config_new_empty()), so no
 * environment variable or ai-glib config file can change where text goes:
 * the server, model, effort and key are the ones lattice's config and
 * secret store hold.  A CLI agent runs only when ai-glib can run it with
 * every tool off (tools-disabled), and always with it set, so a message
 * cannot get an agent to act on this computer.
 *
 * Without AI=1 lattice_ai_backend_new_default() returns NULL and nothing
 * here is compiled.
 */

#include "lattice.h"
#include "ai/lattice-ai-private.h"

#ifdef LATTICE_HAVE_AI

#include <ai-glib.h>

#define LATTICE_TYPE_AI_GLIB_BACKEND (lattice_ai_glib_backend_get_type())
G_DECLARE_FINAL_TYPE(LatticeAiGlibBackend, lattice_ai_glib_backend, LATTICE, AI_GLIB_BACKEND, GObject)

struct _LatticeAiGlibBackend
{
	GObject parent_instance;
};

static void backend_iface_init(LatticeAiBackendInterface *iface);

G_DEFINE_TYPE_WITH_CODE(LatticeAiGlibBackend, lattice_ai_glib_backend, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LATTICE_TYPE_AI_BACKEND, backend_iface_init))

/* ── providers ───────────────────────────────────────────────────────── */

/* lattice's provider names and ai-glib's types */
static gboolean
provider_type(
	const gchar    *provider,
	AiProviderType *type
){
	static const struct { const gchar *name; AiProviderType type; } map[] = {
		{ "ollama", AI_PROVIDER_OLLAMA },
		{ "openai-compatible", AI_PROVIDER_OPENAI_COMPATIBLE },
		{ "claude", AI_PROVIDER_CLAUDE },
		{ "openai", AI_PROVIDER_OPENAI },
		{ "gemini", AI_PROVIDER_GEMINI },
		{ "grok", AI_PROVIDER_GROK },
		{ "claude-code", AI_PROVIDER_CLAUDE_CODE },
		{ "opencode", AI_PROVIDER_OPENCODE },
		{ "claude-tmux", AI_PROVIDER_CLAUDE_TMUX },
		{ "codex", AI_PROVIDER_CODEX_CLI },
		{ "cursor", AI_PROVIDER_CURSOR },
		{ "grok-build", AI_PROVIDER_GROK_BUILD },
		{ "antigravity", AI_PROVIDER_ANTIGRAVITY },
		{ "acp", AI_PROVIDER_ACP },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(map); i++)
	{
		if (g_strcmp0(provider, map[i].name) == 0)
		{
			*type = map[i].type;
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * apply_proxy:
 *
 * @provider's requests go through @call's proxy.  One that is no HTTP
 * client of ai-glib's would connect around it, and is refused.
 */
static gboolean
apply_proxy(
	GObject        *provider,
	LatticeAiCall  *call,
	GError        **error
){
	const gchar *proxy = lattice_ai_call_get_proxy(call);
	g_autoptr(GProxyResolver) resolver = NULL;

	if (proxy == NULL)
		return TRUE;
	if (!AI_IS_CLIENT(provider))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "%s cannot go through the proxy (matrix.proxy)",
		            lattice_ai_provider_label(lattice_ai_call_get_provider(call)));
		return FALSE;
	}
	/* no exceptions: every host, the provider's own redirects included */
	resolver = g_simple_proxy_resolver_new(proxy, NULL);
	soup_session_set_proxy_resolver(ai_client_get_soup_session(AI_CLIENT(provider)), resolver);
	return TRUE;
}

/*
 * make_provider:
 *
 * A new ai-glib provider for @call on its own hermetic config: the
 * server, key, timeout, model, effort and proxy set from the call, and a
 * CLI agent's tools off.
 */
static GObject *
make_provider(
	LatticeAiCall  *call,
	GError        **error
){
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GObject) provider = NULL;
	AiProviderType type;
	const gchar *model = lattice_ai_call_get_model(call);
	const gchar *effort = lattice_ai_call_get_effort(call);
	const gchar *base_url = lattice_ai_call_get_base_url(call);
	const gchar *key = lattice_ai_call_get_api_key(call);

	if (!provider_type(lattice_ai_call_get_provider(call), &type))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "unknown AI provider \"%s\"",
		            lattice_ai_call_get_provider(call));
		return NULL;
	}
	if (type == AI_PROVIDER_OPENAI_COMPATIBLE && (base_url == NULL || *base_url == '\0'))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		                    "set ai.openai_compatible_url to the server's address");
		return NULL;
	}
	if (base_url != NULL && *base_url != '\0')
		ai_config_set_base_url(config, type, base_url);
	if (key != NULL && *key != '\0')
		ai_config_set_api_key(config, type, key);
	ai_config_set_timeout(config, lattice_ai_call_get_timeout(call));

	provider = ai_provider_factory_new(type, config, error);
	if (provider == NULL || !apply_proxy(provider, call, error))
		return NULL;

	if (AI_IS_CLIENT(provider))
	{
		if (model != NULL && *model != '\0')
			ai_client_set_model(AI_CLIENT(provider), model);
		ai_client_set_max_tokens(AI_CLIENT(provider), MAX(lattice_ai_call_get_max_tokens(call), 1));
		ai_client_set_effort_level(AI_CLIENT(provider), g_strcmp0(effort, "default") == 0 ? NULL : effort);
	}
	else if (AI_IS_CLI_CLIENT(provider))
	{
		AiCliClient *cli = AI_CLI_CLIENT(provider);

		/* every tool off, or no run at all (ai-glib refuses to start it) */
		ai_cli_client_set_tools_disabled(cli, TRUE);
		ai_cli_client_set_session_persistence(cli, FALSE);
		if (model != NULL && *model != '\0')
			ai_cli_client_set_model(cli, model);
		if (effort != NULL && g_strcmp0(effort, "default") != 0)
			ai_cli_client_set_effort_level(cli, effort);
		g_object_set(cli, "process-timeout-ms", (gint)MIN(lattice_ai_call_get_timeout(call), 3600) * 1000, NULL);
	}
	return g_steal_pointer(&provider);
}

/* ── chat ────────────────────────────────────────────────────────────── */

/* An answer that is not whole is no error (its text is worth having), but
 * is not passed off as one that is. */
static void
note_cut_off(
	LatticeAiCall *call,
	AiResponse    *response
){
	switch (ai_response_get_stop_reason(response))
	{
	case AI_STOP_REASON_MAX_TOKENS:
	{
		g_autofree gchar *why = g_strdup_printf("The answer was cut off at %d tokens (ai.max_output_tokens).",
		                                        lattice_ai_call_get_max_tokens(call));

		lattice_ai_call_set_cut_off(call, why);
		break;
	}
	case AI_STOP_REASON_CONTENT_FILTER:
		lattice_ai_call_set_cut_off(call, "The answer was cut off by the provider's content filter.");
		break;
	case AI_STOP_REASON_ERROR:
		lattice_ai_call_set_cut_off(call, "The answer was cut off by an error at the provider.");
		break;
	default:
		break;
	}
}

static void
on_chat_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiResponse) response = ai_provider_chat_finish(AI_PROVIDER(source), result, &error);
	gchar *text;

	if (response == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	note_cut_off(g_object_get_data(G_OBJECT(task), "call"), response);
	text = ai_response_get_text(response);
	g_task_return_pointer(task, text != NULL ? text : g_strdup(""), g_free);
}

static void
backend_chat_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(backend, cancellable, callback, user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) provider = make_provider(call, &error);
	AiMessage *message;
	GList *messages;
	const gchar *mimetype = NULL;
	GBytes *image;

	g_task_set_source_tag(task, backend_chat_async);
	if (provider == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	/* the provider lives as long as the request, and so does the call */
	g_task_set_task_data(task, g_object_ref(provider), g_object_unref);
	g_object_set_data_full(G_OBJECT(task), "call", lattice_ai_call_ref(call), (GDestroyNotify)lattice_ai_call_unref);

	message = ai_message_new_user(lattice_ai_call_get_prompt(call) != NULL ? lattice_ai_call_get_prompt(call) : "");
	image = lattice_ai_call_get_image(call, &mimetype);
	if (image != NULL)
		ai_message_add_content_block(message, (AiContentBlock *)ai_image_content_new_from_bytes(
			image, mimetype != NULL ? mimetype : "image/png"));
	messages = g_list_append(NULL, message);
	ai_provider_chat_async(AI_PROVIDER(provider), messages, lattice_ai_call_get_system_prompt(call),
	                       lattice_ai_call_get_max_tokens(call), NULL, cancellable, on_chat_done,
	                       g_steal_pointer(&task));
	g_list_free_full(messages, g_object_unref);
}

/* a streamed chat: the provider's ::delta goes to the caller's function */
typedef struct
{
	GObject            *provider;
	LatticeAiCall      *call;
	gulong              handler;
	LatticeAiDeltaFunc  delta;
	gpointer            delta_data;
} Stream;

static void
stream_free(
	gpointer data
){
	Stream *st = data;

	if (st->handler != 0)
		g_signal_handler_disconnect(st->provider, st->handler);
	g_object_unref(st->provider);
	lattice_ai_call_unref(st->call);
	g_free(st);
}

static void
on_provider_delta(
	GObject     *provider,
	const gchar *text,
	gpointer     data
){
	Stream *st = data;

	(void)provider;
	if (text != NULL && *text != '\0')
		st->delta(text, st->delta_data);
}

static void
on_stream_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	Stream *st = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiResponse) response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result, &error);
	gchar *text;

	/* no more pieces once the answer is in */
	if (st->handler != 0)
	{
		g_signal_handler_disconnect(st->provider, st->handler);
		st->handler = 0;
	}
	if (response == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	note_cut_off(st->call, response);
	text = ai_response_get_text(response);
	g_task_return_pointer(task, text != NULL ? text : g_strdup(""), g_free);
}

static void
backend_chat_stream_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	LatticeAiDeltaFunc   delta,
	gpointer             delta_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) provider = make_provider(call, &error);
	AiMessage *message;
	GList *messages;
	const gchar *mimetype = NULL;
	GBytes *image;
	Stream *st;

	if (provider != NULL && !AI_IS_STREAMABLE(provider))
	{
		/* this provider answers in one piece */
		backend_chat_async(backend, call, cancellable, callback, user_data);
		return;
	}
	task = g_task_new(backend, cancellable, callback, user_data);
	g_task_set_source_tag(task, backend_chat_async);
	if (provider == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	st = g_new0(Stream, 1);
	st->provider = g_object_ref(provider);
	st->call = lattice_ai_call_ref(call);
	st->delta = delta;
	st->delta_data = delta_data;
	st->handler = g_signal_connect(provider, "delta", G_CALLBACK(on_provider_delta), st);
	g_task_set_task_data(task, st, stream_free);

	message = ai_message_new_user(lattice_ai_call_get_prompt(call) != NULL ? lattice_ai_call_get_prompt(call) : "");
	image = lattice_ai_call_get_image(call, &mimetype);
	if (image != NULL)
		ai_message_add_content_block(message, (AiContentBlock *)ai_image_content_new_from_bytes(
			image, mimetype != NULL ? mimetype : "image/png"));
	messages = g_list_append(NULL, message);
	ai_streamable_chat_stream_async(AI_STREAMABLE(provider), messages, lattice_ai_call_get_system_prompt(call),
	                                lattice_ai_call_get_max_tokens(call), NULL, cancellable, on_stream_done,
	                                g_steal_pointer(&task));
	g_list_free_full(messages, g_object_unref);
}

static gchar *
backend_chat_finish(
	LatticeAiBackend  *backend,
	GAsyncResult      *result,
	GError           **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── models and efforts ──────────────────────────────────────────────── */

static gint
compare_names(
	gconstpointer a,
	gconstpointer b
){
	return g_utf8_collate(*(const gchar * const *)a, *(const gchar * const *)b);
}

static void
on_models_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	g_autoptr(GError) error = NULL;
	GList *models = ai_provider_list_models_finish(AI_PROVIDER(source), result, &error);
	GPtrArray *names;
	GList *l;

	if (error != NULL)
	{
		g_list_free_full(models, g_free);
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	names = g_ptr_array_new();
	for (l = models; l != NULL; l = l->next)
	{
		if (l->data != NULL && *(const gchar *)l->data != '\0')
			g_ptr_array_add(names, g_steal_pointer(&l->data));
	}
	g_list_free_full(models, g_free);
	g_ptr_array_sort(names, compare_names);
	g_ptr_array_add(names, NULL);
	g_task_return_pointer(task, g_ptr_array_free(names, FALSE), (GDestroyNotify)g_strfreev);
}

static void
backend_list_models_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(backend, cancellable, callback, user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) provider = make_provider(call, &error);

	if (provider == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	g_task_set_task_data(task, g_object_ref(provider), g_object_unref);
	ai_provider_list_models_async(AI_PROVIDER(provider), cancellable, on_models_listed, g_steal_pointer(&task));
}

static GStrv
backend_list_models_finish(
	LatticeAiBackend  *backend,
	GAsyncResult      *result,
	GError           **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static GStrv
backend_list_efforts(
	LatticeAiBackend *backend,
	LatticeAiCall    *call
){
	g_autoptr(GObject) provider = make_provider(call, NULL);
	g_autoptr(GArray) levels = NULL;
	const gchar *model = lattice_ai_call_get_model(call);
	GStrv out;
	guint i;

	if (provider == NULL)
		return g_new0(gchar *, 1);
	levels = ai_provider_get_supported_efforts(AI_PROVIDER(provider),
	                                           model != NULL && *model != '\0' ? model : NULL);
	out = g_new0(gchar *, levels->len + 1);
	for (i = 0; i < levels->len; i++)
		out[i] = g_strdup(ai_effort_level_to_string(g_array_index(levels, AiEffortLevel, i)));
	return out;
}

static gboolean
backend_is_local(
	LatticeAiBackend *backend,
	LatticeAiCall    *call
){
	g_autoptr(GObject) provider = make_provider(call, NULL);

	/* both have to agree: ai-glib's answer and lattice's own reading of the URL */
	return provider != NULL && ai_provider_is_local(AI_PROVIDER(provider)) &&
	       !lattice_ai_model_is_cloud(lattice_ai_call_get_model(call)) &&
	       lattice_ai_url_is_loopback(lattice_ai_call_get_base_url(call));
}

/* settings list a CLI agent only when ai-glib can run it with every tool off */
static gboolean
backend_offers(
	LatticeAiBackend *backend,
	const gchar      *provider
){
	g_autoptr(AiConfig) config = NULL;
	g_autoptr(GObject) made = NULL;
	AiProviderType type;

	(void)backend;
	if (!provider_type(provider, &type))
		return FALSE;
	config = ai_config_new_empty();
	made = ai_provider_factory_new(type, config, NULL);
	if (made == NULL)
		return FALSE;
	return !AI_IS_CLI_CLIENT(made) || ai_cli_client_can_disable_tools(AI_CLI_CLIENT(made));
}

static gboolean
backend_can_use(
	LatticeAiBackend  *backend,
	LatticeAiCall     *call,
	GError           **error
){
	g_autoptr(GObject) provider = make_provider(call, error);
	const gchar *name = lattice_ai_call_get_provider(call);
	const gchar *key = lattice_ai_call_get_api_key(call);

	if (provider == NULL)
		return FALSE;
	if (AI_IS_CLI_CLIENT(provider) && !ai_cli_client_can_disable_tools(AI_CLI_CLIENT(provider)))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "%s cannot be run with its tools turned off, so lattice does not use it",
		            lattice_ai_provider_label(name));
		return FALSE;
	}
	if (lattice_ai_provider_needs_key(name) && (key == NULL || *key == '\0'))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		            "no API key saved for %s: add it in Preferences > AI", lattice_ai_provider_label(name));
		return FALSE;
	}
	return TRUE;
}

/* ── decisions ───────────────────────────────────────────────────────── */

static void
on_decided(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GTask) task = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiDecisionResponse) response = ai_decider_decide_finish(AI_DECIDER(source), result, &error);
	gdouble *p;

	if (response == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	p = g_new(gdouble, 1);
	*p = ai_decision_response_get_probability(response, "answer", "true");
	g_task_return_pointer(task, p, g_free);
}

static void
backend_decide_async(
	LatticeAiBackend    *backend,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(backend, cancellable, callback, user_data);
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GObject) decider = NULL;
	g_autoptr(AiDecisionRequest) request = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *model = lattice_ai_call_get_model(call);
	const gchar *base_url = lattice_ai_call_get_base_url(call);

	if (g_strcmp0(lattice_ai_call_get_provider(call), "ollama") != 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "decisions run only on the local Ollama");
		return;
	}
	if (base_url != NULL && *base_url != '\0')
		ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, base_url);
	decider = ai_provider_factory_new_decider("ollama", config, &error);
	if (decider == NULL || !apply_proxy(decider, call, &error))
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	if (model != NULL && *model != '\0')
		g_object_set(decider, "decision-model", model, NULL);
	g_object_set(decider, "decision-timeout-ms", (gint)MIN(lattice_ai_call_get_timeout(call), 3600) * 1000, NULL);
	request = ai_decision_request_new(lattice_ai_call_get_prompt(call) != NULL ? lattice_ai_call_get_prompt(call) : "");
	if (!ai_decision_request_add_boolean(request, "answer", lattice_ai_call_get_system_prompt(call), &error))
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	g_task_set_task_data(task, g_object_ref(decider), g_object_unref);
	ai_decider_decide_async(AI_DECIDER(decider), request, cancellable, on_decided, g_steal_pointer(&task));
}

static gdouble
backend_decide_finish(
	LatticeAiBackend  *backend,
	GAsyncResult      *result,
	GError           **error
){
	g_autofree gdouble *p = g_task_propagate_pointer(G_TASK(result), error);

	return p != NULL ? *p : -1;
}

/* ── the type ────────────────────────────────────────────────────────── */

static void
backend_iface_init(
	LatticeAiBackendInterface *iface
){
	iface->chat_async = backend_chat_async;
	iface->chat_finish = backend_chat_finish;
	iface->list_models_async = backend_list_models_async;
	iface->list_models_finish = backend_list_models_finish;
	iface->list_efforts = backend_list_efforts;
	iface->is_local = backend_is_local;
	iface->can_use = backend_can_use;
	iface->offers = backend_offers;
	iface->chat_stream_finish = backend_chat_finish;
	iface->decide_async = backend_decide_async;
	iface->decide_finish = backend_decide_finish;
	iface->chat_stream_async = backend_chat_stream_async;
}

static void
lattice_ai_glib_backend_class_init(
	LatticeAiGlibBackendClass *klass
){
	(void)klass;
}

static void
lattice_ai_glib_backend_init(
	LatticeAiGlibBackend *self
){
	(void)self;
}

#endif /* LATTICE_HAVE_AI */

/**
 * lattice_ai_is_supported:
 *
 * Whether this build has AI (made with AI=1): an ai-glib backend that
 * lattice_ai_backend_new_default() returns.
 *
 * Returns: %TRUE when built with AI=1
 */
gboolean
lattice_ai_is_supported(void)
{
#ifdef LATTICE_HAVE_AI
	return TRUE;
#else
	return FALSE;
#endif
}

/**
 * lattice_ai_backend_new_default:
 *
 * The backend on ai-glib, in a build with AI=1.
 *
 * Returns: (transfer full) (nullable): the backend, or %NULL in a build
 *   without AI
 */
LatticeAiBackend *
lattice_ai_backend_new_default(void)
{
#ifdef LATTICE_HAVE_AI
	return g_object_new(LATTICE_TYPE_AI_GLIB_BACKEND, NULL);
#else
	return NULL;
#endif
}
