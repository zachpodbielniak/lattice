/* lattice-ai-triage.c - notification triage: a notifier around the frontend's
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeApp puts this in front of the frontend's LatticeNotifier.  For a
 * notification in a room whose kind allows triage (ai.features.triage,
 * off by default), it asks the local decision model two yes/no questions
 * (does this need a reply from me? is it spam or a scam?), marks the
 * notification with the answer (lattice_notification_get_mark(), and a
 * sign in front of the title), then passes it on.
 *
 * A notification is never held longer than ai.triage.timeout_ms: one not
 * decided in time goes on unmarked, and the late answer is dropped.  One
 * that triage does not apply to (AI off, the room's kind not allowed, the
 * app lock closed so there is no text, a destination not agreed to) goes
 * on at once, untouched.
 */

#include "lattice.h"
#include "ai/lattice-ai-private.h"
#include "account/lattice-account-private.h"

#define LATTICE_TYPE_AI_TRIAGE_NOTIFIER (lattice_ai_triage_notifier_get_type())
G_DECLARE_FINAL_TYPE(LatticeAiTriageNotifier, lattice_ai_triage_notifier, LATTICE, AI_TRIAGE_NOTIFIER, GObject)

struct _LatticeAiTriageNotifier
{
	GObject          parent_instance;
	LatticeAi       *ai;
	LatticeNotifier *wrapped;
	GPtrArray       *pending;    /* Pending, not owned: each frees itself when its answer came */
};

static void notifier_iface_init(LatticeNotifierInterface *iface);

G_DEFINE_TYPE_WITH_CODE(LatticeAiTriageNotifier, lattice_ai_triage_notifier, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, notifier_iface_init))

/* one notification waiting for its verdict */
typedef struct
{
	LatticeAiTriageNotifier *self;
	LatticeNotification     *notification;
	GCancellable            *cancellable;
	guint                    timeout;
	gboolean                 shown;
} Pending;

static void
pending_free(
	Pending *p
){
	g_ptr_array_remove(p->self->pending, p);
	if (p->timeout != 0)
		g_source_remove(p->timeout);
	g_object_unref(p->self);
	g_object_unref(p->notification);
	g_object_unref(p->cancellable);
	g_free(p);
}

/* passes the notification on, once */
static void
pending_show(
	Pending     *p,
	const gchar *mark
){
	g_autoptr(GError) error = NULL;

	if (p->shown)
		return;
	p->shown = TRUE;
	if (mark != NULL && *mark != '\0')
	{
		lattice_notification_set_mark_internal(p->notification, mark);
		lattice_ai_mark_room_internal(p->self->ai, lattice_notification_get_account_id(p->notification),
		                              lattice_notification_get_room_id(p->notification), mark);
	}
	if (!lattice_notifier_show(p->self->wrapped, p->notification, &error))
		g_debug("notification not shown: %s", error->message);
}

static gboolean
on_triage_timeout(
	gpointer data
){
	Pending *p = data;

	p->timeout = 0;
	/* too slow: shown unmarked; the late answer is dropped */
	g_cancellable_cancel(p->cancellable);
	pending_show(p, NULL);
	return G_SOURCE_REMOVE;
}

static void
on_triaged(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Pending *p = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAiResult) verdict = lattice_ai_run_finish(LATTICE_AI(source), result, &error);

	if (verdict == NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_debug("triage: %s", error->message);
	pending_show(p, verdict != NULL ? lattice_ai_result_get_text(verdict) : NULL);
	pending_free(p);
}

static gboolean
triage_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	LatticeAiTriageNotifier *self = LATTICE_AI_TRIAGE_NOTIFIER(notifier);
	const gchar *text = lattice_notification_get_triage_text(notification);
	const gchar *room_id = lattice_notification_get_room_id(notification);
	g_autoptr(LatticeAiRequest) request = NULL;
	Pending *p;

	/* triage does not apply: on at once, untouched */
	if (self->ai == NULL || text == NULL || *text == '\0' || room_id == NULL ||
	    !lattice_ai_feature_allowed_in_room(self->ai, LATTICE_AI_FEATURE_TRIAGE, room_id))
		return lattice_notifier_show(self->wrapped, notification, error);

	request = lattice_ai_request_new(LATTICE_AI_FEATURE_TRIAGE);
	lattice_ai_request_set_room_id(request, room_id);
	lattice_ai_request_set_event_id(request, lattice_notification_get_event_id(notification));
	lattice_ai_request_set_text(request, text);
	if (!lattice_ai_check(self->ai, request, NULL))
		return lattice_notifier_show(self->wrapped, notification, error);

	p = g_new0(Pending, 1);
	p->self = g_object_ref(self);
	p->notification = g_object_ref(notification);
	p->cancellable = g_cancellable_new();
	g_ptr_array_add(self->pending, p);
	p->timeout = g_timeout_add((guint)lattice_config_get_int(lattice_ai_get_config_internal(self->ai),
	                                                         "ai.triage.timeout_ms"), on_triage_timeout, p);
	lattice_ai_run_async(self->ai, request, p->cancellable, on_triaged, p);
	return TRUE;
}

static void
triage_withdraw(
	LatticeNotifier *notifier,
	const gchar     *account_id,
	const gchar     *room_id
){
	LatticeAiTriageNotifier *self = LATTICE_AI_TRIAGE_NOTIFIER(notifier);
	guint i;

	/* the room was read: what still waits for its verdict is not shown any
	 * more, whatever the verdict (each goes when its request has ended) */
	for (i = 0; i < self->pending->len; i++)
	{
		Pending *p = self->pending->pdata[i];

		if (g_strcmp0(lattice_notification_get_account_id(p->notification), account_id) != 0 ||
		    g_strcmp0(lattice_notification_get_room_id(p->notification), room_id) != 0)
			continue;
		p->shown = TRUE;
		g_cancellable_cancel(p->cancellable);
	}
	lattice_notifier_withdraw(self->wrapped, account_id, room_id);
}

static void
notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = triage_show;
	iface->withdraw = triage_withdraw;
}

static void
lattice_ai_triage_notifier_dispose(
	GObject *object
){
	LatticeAiTriageNotifier *self = LATTICE_AI_TRIAGE_NOTIFIER(object);

	g_clear_object(&self->ai);
	g_clear_object(&self->wrapped);
	G_OBJECT_CLASS(lattice_ai_triage_notifier_parent_class)->dispose(object);
}

static void
lattice_ai_triage_notifier_finalize(
	GObject *object
){
	g_ptr_array_unref(LATTICE_AI_TRIAGE_NOTIFIER(object)->pending);
	G_OBJECT_CLASS(lattice_ai_triage_notifier_parent_class)->finalize(object);
}

static void
lattice_ai_triage_notifier_class_init(
	LatticeAiTriageNotifierClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_ai_triage_notifier_dispose;
	G_OBJECT_CLASS(klass)->finalize = lattice_ai_triage_notifier_finalize;
}

static void
lattice_ai_triage_notifier_init(
	LatticeAiTriageNotifier *self
){
	self->pending = g_ptr_array_new();
}

/**
 * lattice_ai_triage_notifier_new_internal: (skip)
 * @ai: the AI features
 * @wrapped: the frontend's notifier
 *
 * Returns: (transfer full): @wrapped with triage in front of it
 */
LatticeNotifier *
lattice_ai_triage_notifier_new_internal(
	LatticeAi       *ai,
	LatticeNotifier *wrapped
){
	LatticeAiTriageNotifier *self;

	g_return_val_if_fail(LATTICE_IS_NOTIFIER(wrapped), NULL);
	self = g_object_new(LATTICE_TYPE_AI_TRIAGE_NOTIFIER, NULL);
	self->ai = ai != NULL ? g_object_ref(ai) : NULL;
	self->wrapped = g_object_ref(wrapped);
	return LATTICE_NOTIFIER(self);
}
