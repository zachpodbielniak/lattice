/* lattice-ai-backend.h - what LatticeAi asks a model through
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_AI_BACKEND_H
#define LATTICE_AI_BACKEND_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS

/* ── LatticeAiCall ───────────────────────────────────────────────────── */

typedef struct _LatticeAiCall LatticeAiCall;

GType
lattice_ai_call_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_AI_CALL (lattice_ai_call_get_type())

LatticeAiCall *
lattice_ai_call_new(
	const gchar *provider,
	const gchar *model,
	const gchar *effort,
	const gchar *base_url
);

LatticeAiCall *
lattice_ai_call_ref(
	LatticeAiCall *self
);

void
lattice_ai_call_unref(
	LatticeAiCall *self
);

const gchar *
lattice_ai_call_get_provider(
	LatticeAiCall *self
);

const gchar *
lattice_ai_call_get_model(
	LatticeAiCall *self
);

const gchar *
lattice_ai_call_get_effort(
	LatticeAiCall *self
);

const gchar *
lattice_ai_call_get_base_url(
	LatticeAiCall *self
);

const gchar *
lattice_ai_call_get_api_key(
	LatticeAiCall *self
);

void
lattice_ai_call_set_api_key(
	LatticeAiCall *self,
	const gchar   *api_key
);

const gchar *
lattice_ai_call_get_system_prompt(
	LatticeAiCall *self
);

void
lattice_ai_call_set_system_prompt(
	LatticeAiCall *self,
	const gchar   *system_prompt
);

const gchar *
lattice_ai_call_get_prompt(
	LatticeAiCall *self
);

void
lattice_ai_call_set_prompt(
	LatticeAiCall *self,
	const gchar   *prompt
);

GBytes *
lattice_ai_call_get_image(
	LatticeAiCall *self,
	const gchar  **mimetype
);

void
lattice_ai_call_set_image(
	LatticeAiCall *self,
	GBytes        *image,
	const gchar   *mimetype
);

gint
lattice_ai_call_get_max_tokens(
	LatticeAiCall *self
);

void
lattice_ai_call_set_max_tokens(
	LatticeAiCall *self,
	gint           max_tokens
);

guint
lattice_ai_call_get_timeout(
	LatticeAiCall *self
);

void
lattice_ai_call_set_timeout(
	LatticeAiCall *self,
	guint          seconds
);

const gchar *
lattice_ai_call_get_proxy(
	LatticeAiCall *self
);

void
lattice_ai_call_set_proxy(
	LatticeAiCall *self,
	const gchar   *proxy
);

const gchar *
lattice_ai_call_get_cut_off(
	LatticeAiCall *self
);

void
lattice_ai_call_set_cut_off(
	LatticeAiCall *self,
	const gchar   *why
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeAiCall, lattice_ai_call_unref)

/**
 * LatticeAiDeltaFunc:
 * @delta: the next piece of the answer, as the model writes it
 * @user_data: the data given with it
 *
 * Called for each piece of a streamed answer, on the main context.
 */
typedef void (*LatticeAiDeltaFunc)(const gchar *delta, gpointer user_data);

/* ── LatticeAiBackend ────────────────────────────────────────────────── */

#define LATTICE_TYPE_AI_BACKEND (lattice_ai_backend_get_type())

G_DECLARE_INTERFACE(LatticeAiBackend, lattice_ai_backend, LATTICE, AI_BACKEND, GObject)

/**
 * LatticeAiBackendInterface:
 * @parent_iface: the parent interface
 * @chat_async: sends one prompt (with the call's system prompt, and its
 *   image when it has one) to the call's model and answers with its text
 * @chat_finish: finishes @chat_async
 * @list_models_async: lists the models the call's provider offers
 * @list_models_finish: finishes @list_models_async
 * @list_efforts: the effort levels the call's model takes ("low", "high",
 *   ...), low to high; empty when it takes none
 * @is_local: whether the call's destination is on this computer
 * @can_use: whether the backend can run the call's provider at all (a CLI
 *   agent it cannot run with every tool off is refused here)
 * @decide_async: asks a yes/no question of the call's decision model and
 *   answers with the probability of yes
 * @decide_finish: finishes @decide_async
 * @chat_stream_async: as @chat_async, calling @delta with each piece of
 *   the answer as it arrives; finished with @chat_stream_finish.  Optional: a
 *   backend without it answers in one piece
 * @offers: whether settings should offer the provider named at all (a CLI
 *   agent the backend cannot run with every tool off is not).  Optional:
 *   without it every provider is offered
 * @chat_stream_finish: finishes @chat_stream_async.  Optional: without it
 *   @chat_finish finishes a streamed answer too
 *
 * What #LatticeAi asks a model through.  A build with AI=1 has one made
 * on ai-glib (the default); tests and embedders can give their own with
 * lattice_ai_set_backend().  Every method is called on the main context;
 * the async ones must not block it.
 */
struct _LatticeAiBackendInterface
{
	GTypeInterface parent_iface;

	void      (*chat_async)        (LatticeAiBackend    *self,
	                                LatticeAiCall       *call,
	                                GCancellable        *cancellable,
	                                GAsyncReadyCallback  callback,
	                                gpointer             user_data);
	gchar *   (*chat_finish)       (LatticeAiBackend    *self,
	                                GAsyncResult        *result,
	                                GError             **error);
	void      (*list_models_async) (LatticeAiBackend    *self,
	                                LatticeAiCall       *call,
	                                GCancellable        *cancellable,
	                                GAsyncReadyCallback  callback,
	                                gpointer             user_data);
	GStrv     (*list_models_finish)(LatticeAiBackend    *self,
	                                GAsyncResult        *result,
	                                GError             **error);
	GStrv     (*list_efforts)      (LatticeAiBackend    *self,
	                                LatticeAiCall       *call);
	gboolean  (*is_local)          (LatticeAiBackend    *self,
	                                LatticeAiCall       *call);
	gboolean  (*can_use)           (LatticeAiBackend    *self,
	                                LatticeAiCall       *call,
	                                GError             **error);
	void      (*decide_async)      (LatticeAiBackend    *self,
	                                LatticeAiCall       *call,
	                                GCancellable        *cancellable,
	                                GAsyncReadyCallback  callback,
	                                gpointer             user_data);
	gdouble   (*decide_finish)     (LatticeAiBackend    *self,
	                                GAsyncResult        *result,
	                                GError             **error);
	void      (*chat_stream_async) (LatticeAiBackend    *self,
	                                LatticeAiCall       *call,
	                                LatticeAiDeltaFunc   delta,
	                                gpointer             delta_data,
	                                GCancellable        *cancellable,
	                                GAsyncReadyCallback  callback,
	                                gpointer             user_data);

	gboolean  (*offers)            (LatticeAiBackend    *self,
	                                const gchar         *provider);
	gchar *   (*chat_stream_finish)(LatticeAiBackend    *self,
	                                GAsyncResult        *result,
	                                GError             **error);

	/*< private >*/
	gpointer padding[5];
};

void
lattice_ai_backend_chat_async(
	LatticeAiBackend    *self,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_ai_backend_chat_stream_async(
	LatticeAiBackend    *self,
	LatticeAiCall       *call,
	LatticeAiDeltaFunc   delta,
	gpointer             delta_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_ai_backend_chat_finish(
	LatticeAiBackend  *self,
	GAsyncResult      *result,
	GError           **error
);

gchar *
lattice_ai_backend_chat_stream_finish(
	LatticeAiBackend  *self,
	GAsyncResult      *result,
	GError           **error
);

void
lattice_ai_backend_list_models_async(
	LatticeAiBackend    *self,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GStrv
lattice_ai_backend_list_models_finish(
	LatticeAiBackend  *self,
	GAsyncResult      *result,
	GError           **error
);

GStrv
lattice_ai_backend_list_efforts(
	LatticeAiBackend *self,
	LatticeAiCall    *call
);

gboolean
lattice_ai_backend_is_local(
	LatticeAiBackend *self,
	LatticeAiCall    *call
);

gboolean
lattice_ai_backend_offers(
	LatticeAiBackend *self,
	const gchar      *provider
);

gboolean
lattice_ai_backend_can_use(
	LatticeAiBackend  *self,
	LatticeAiCall     *call,
	GError           **error
);

void
lattice_ai_backend_decide_async(
	LatticeAiBackend    *self,
	LatticeAiCall       *call,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gdouble
lattice_ai_backend_decide_finish(
	LatticeAiBackend  *self,
	GAsyncResult      *result,
	GError           **error
);

LatticeAiBackend *
lattice_ai_backend_new_default(void);

LatticeAiBackend *
lattice_ai_backend_new_echo(void);

G_END_DECLS

#endif /* LATTICE_AI_BACKEND_H */
