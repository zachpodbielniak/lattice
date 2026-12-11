/* lattice-notifier.c - message notifications, shown by the frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeNotification is decided and written by liblattice (the sync
 * bridge applies the rules in docs/accounts/index.org and
 * `notifications.*`); a LatticeNotifier, implemented by the frontend,
 * shows it.  The body is %NULL unless `notifications.show_content` is on
 * and the content may be shown, so a frontend never has to decide what is
 * private.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"

#include <string.h>

/* ── LatticeNotificationReason ───────────────────────────────────────── */

GType
lattice_notification_reason_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_NOTIFICATION_REASON_MESSAGE, "LATTICE_NOTIFICATION_REASON_MESSAGE", "message" },
		{ LATTICE_NOTIFICATION_REASON_DIRECT, "LATTICE_NOTIFICATION_REASON_DIRECT", "direct" },
		{ LATTICE_NOTIFICATION_REASON_MENTION, "LATTICE_NOTIFICATION_REASON_MENTION", "mention" },
		{ LATTICE_NOTIFICATION_REASON_HIGHLIGHT, "LATTICE_NOTIFICATION_REASON_HIGHLIGHT", "highlight" },
		{ LATTICE_NOTIFICATION_REASON_WATCH, "LATTICE_NOTIFICATION_REASON_WATCH", "watch" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeNotificationReason"),
		                                                   values));
	return type_id;
}

/* ── LatticeNotification ─────────────────────────────────────────────── */

/**
 * LatticeNotification:
 *
 * One notification: plain text only (titles and bodies are never markup).
 */
struct _LatticeNotification
{
	GObject                    parent_instance;

	gchar                     *account_id;
	gchar                     *room_id;
	gchar                     *event_id;
	gchar                     *title;
	gchar                     *body;
	LatticeNotificationReason  reason;
	gboolean                   sound;
	gchar                     *triage_text;  /* the message, for AI triage only; never shown */
	gchar                     *mark;         /* "reply", "spam", "reply,spam" or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeNotification, lattice_notification, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ACCOUNT_ID,
	PROP_ROOM_ID,
	PROP_EVENT_ID,
	PROP_TITLE,
	PROP_BODY,
	PROP_REASON,
	PROP_SOUND,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_notification_finalize(
	GObject *object
){
	LatticeNotification *self;

	self = LATTICE_NOTIFICATION(object);
	g_free(self->account_id);
	g_free(self->room_id);
	g_free(self->event_id);
	g_free(self->title);
	g_free(self->body);
	if (self->triage_text != NULL)
		explicit_bzero(self->triage_text, strlen(self->triage_text));
	g_free(self->triage_text);
	g_free(self->mark);
	G_OBJECT_CLASS(lattice_notification_parent_class)->finalize(object);
}

static void
lattice_notification_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeNotification *self;

	self = LATTICE_NOTIFICATION(object);
	switch (prop_id)
	{
	case PROP_ACCOUNT_ID:
		g_value_set_string(value, self->account_id);
		break;
	case PROP_ROOM_ID:
		g_value_set_string(value, self->room_id);
		break;
	case PROP_EVENT_ID:
		g_value_set_string(value, self->event_id);
		break;
	case PROP_TITLE:
		g_value_set_string(value, self->title);
		break;
	case PROP_BODY:
		g_value_set_string(value, self->body);
		break;
	case PROP_REASON:
		g_value_set_enum(value, self->reason);
		break;
	case PROP_SOUND:
		g_value_set_boolean(value, self->sound);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_notification_class_init(
	LatticeNotificationClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_notification_finalize;
	object_class->get_property = lattice_notification_get_property;

	/**
	 * LatticeNotification:account-id:
	 *
	 * The user id of the account the message arrived on.
	 */
	props[PROP_ACCOUNT_ID] = g_param_spec_string("account-id", NULL, NULL, NULL,
	                                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeNotification:room-id:
	 *
	 * The room to open when the notification is activated.
	 */
	props[PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL,
	                                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeNotification:event-id:
	 *
	 * The message that notified.
	 */
	props[PROP_EVENT_ID] = g_param_spec_string("event-id", NULL, NULL, NULL,
	                                           G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeNotification:title:
	 *
	 * One line of plain text: the sender and, outside direct chats, the
	 * room.
	 */
	props[PROP_TITLE] = g_param_spec_string("title", NULL, NULL, NULL,
	                                        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeNotification:body:
	 *
	 * The message text, or %NULL when it must not be shown
	 * (`notifications.show_content` off, or content that cannot be
	 * shown); the frontend then shows a generic line.
	 */
	props[PROP_BODY] = g_param_spec_string("body", NULL, NULL, NULL,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeNotification:reason:
	 *
	 * Why the message notified.
	 */
	props[PROP_REASON] = g_param_spec_enum("reason", NULL, NULL, LATTICE_TYPE_NOTIFICATION_REASON,
	                                       LATTICE_NOTIFICATION_REASON_MESSAGE,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeNotification:sound:
	 *
	 * Whether to play a sound (`notifications.sound`).
	 */
	props[PROP_SOUND] = g_param_spec_boolean("sound", NULL, NULL, FALSE,
	                                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_notification_init(
	LatticeNotification *self
){
	(void)self;
}

/**
 * lattice_notification_new:
 * @account_id: the account's user id
 * @room_id: the room
 * @event_id: (nullable): the message
 * @title: one line of plain text
 * @body: (nullable): plain text, or %NULL to hide the content
 * @reason: why it notifies
 *
 * Returns: (transfer full): a new notification
 */
LatticeNotification *
lattice_notification_new(
	const gchar               *account_id,
	const gchar               *room_id,
	const gchar               *event_id,
	const gchar               *title,
	const gchar               *body,
	LatticeNotificationReason  reason
){
	LatticeNotification *self;

	self = g_object_new(LATTICE_TYPE_NOTIFICATION, NULL);
	self->account_id = g_strdup(account_id);
	self->room_id = g_strdup(room_id);
	self->event_id = g_strdup(event_id);
	self->title = g_strdup(title);
	self->body = g_strdup(body);
	self->reason = reason;
	return self;
}

/**
 * lattice_notification_get_account_id:
 * @self: a #LatticeNotification
 *
 * Returns: (transfer none) (nullable): the account's user id
 */
const gchar *
lattice_notification_get_account_id(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), NULL);
	return self->account_id;
}

/**
 * lattice_notification_get_room_id:
 * @self: a #LatticeNotification
 *
 * Returns: (transfer none) (nullable): the room id
 */
const gchar *
lattice_notification_get_room_id(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), NULL);
	return self->room_id;
}

/**
 * lattice_notification_get_event_id:
 * @self: a #LatticeNotification
 *
 * Returns: (transfer none) (nullable): the event id
 */
const gchar *
lattice_notification_get_event_id(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), NULL);
	return self->event_id;
}

/**
 * lattice_notification_get_title:
 * @self: a #LatticeNotification
 *
 * Returns: (transfer none) (nullable): the title (plain text)
 */
const gchar *
lattice_notification_get_title(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), NULL);
	return self->title;
}

/**
 * lattice_notification_get_body:
 * @self: a #LatticeNotification
 *
 * Returns: (transfer none) (nullable): the body (plain text), or %NULL
 *   when the content is hidden
 */
const gchar *
lattice_notification_get_body(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), NULL);
	return self->body;
}

/**
 * lattice_notification_get_reason:
 * @self: a #LatticeNotification
 *
 * Returns: why the message notified
 */
LatticeNotificationReason
lattice_notification_get_reason(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), LATTICE_NOTIFICATION_REASON_MESSAGE);
	return self->reason;
}

/**
 * lattice_notification_get_sound:
 * @self: a #LatticeNotification
 *
 * Returns: whether to play a sound
 */
gboolean
lattice_notification_get_sound(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), FALSE);
	return self->sound;
}

/**
 * lattice_notification_set_sound:
 * @self: a #LatticeNotification
 * @sound: whether to play a sound
 *
 * Set by liblattice from `notifications.sound`.
 */
void
lattice_notification_set_sound(
	LatticeNotification *self,
	gboolean             sound
){
	g_return_if_fail(LATTICE_IS_NOTIFICATION(self));
	self->sound = sound;
}

/**
 * lattice_notification_get_mark:
 * @self: a #LatticeNotification
 *
 * What AI triage (ai.features.triage) made of the message: "reply" (it
 * needs a reply from you), "spam" (it looks like spam or a scam), both
 * ("reply,spam"), or %NULL (not triaged, or neither).  The title already
 * carries a mark for frontends that show only text; a frontend may also
 * raise a "reply" notification's priority.
 *
 * Returns: (transfer none) (nullable): the mark
 */
const gchar *
lattice_notification_get_mark(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), NULL);
	return self->mark;
}

/**
 * lattice_notification_set_triage_text:
 * @self: a #LatticeNotification
 * @text: (nullable): the message's text
 *
 * The message's text, for AI triage only.  liblattice sets it whether or
 * not the notification shows its content (notifications.show_content);
 * it is never shown, and is wiped when the notification is freed.  A
 * frontend never needs to set or read it.
 */
void
lattice_notification_set_triage_text(
	LatticeNotification *self,
	const gchar         *text
){
	g_return_if_fail(LATTICE_IS_NOTIFICATION(self));
	if (self->triage_text != NULL)
		explicit_bzero(self->triage_text, strlen(self->triage_text));
	g_free(self->triage_text);
	self->triage_text = g_strdup(text);
}

/**
 * lattice_notification_get_triage_text:
 * @self: a #LatticeNotification
 *
 * Returns: (transfer none) (nullable): the text set with
 *   lattice_notification_set_triage_text()
 */
const gchar *
lattice_notification_get_triage_text(
	LatticeNotification *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(self), NULL);
	return self->triage_text;
}

/**
 * lattice_notification_set_mark_internal: (skip)
 * @mark: (nullable): "reply", "spam", "reply,spam", or %NULL / ""
 *
 * Records triage's verdict and puts it in front of the title:
 * "\xe2\x86\xa9 " (needs a reply), "\xe2\x9a\xa0 spam? " (looks like spam).
 */
void
lattice_notification_set_mark_internal(
	LatticeNotification *self,
	const gchar         *mark
){
	gchar *title;

	g_return_if_fail(LATTICE_IS_NOTIFICATION(self));
	g_free(self->mark);
	self->mark = mark != NULL && *mark != '\0' ? g_strdup(mark) : NULL;
	if (self->mark == NULL)
		return;
	if (strstr(self->mark, "spam") != NULL)
		title = g_strdup_printf("\xe2\x9a\xa0 spam? %s", self->title != NULL ? self->title : "");
	else
		title = g_strdup_printf("\xe2\x86\xa9 %s", self->title != NULL ? self->title : "");
	g_free(self->title);
	self->title = title;
}

/* ── LatticeNotifier ─────────────────────────────────────────────────── */

G_DEFINE_INTERFACE(LatticeNotifier, lattice_notifier, G_TYPE_OBJECT)

static void
lattice_notifier_default_init(
	LatticeNotifierInterface *iface
){
	(void)iface;
}

/**
 * lattice_notifier_show:
 * @self: a #LatticeNotifier
 * @notification: what to show
 * @error: return location for a #GError
 *
 * Shows @notification.  A notifier without `show` fails with
 * %LATTICE_ERROR_NOT_SUPPORTED.
 *
 * Returns: %TRUE if it was shown
 */
gboolean
lattice_notifier_show(
	LatticeNotifier      *self,
	LatticeNotification  *notification,
	GError              **error
){
	LatticeNotifierInterface *iface;

	g_return_val_if_fail(LATTICE_IS_NOTIFIER(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION(notification), FALSE);
	iface = LATTICE_NOTIFIER_GET_IFACE(self);
	if (iface->show == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "this notifier cannot show anything");
		return FALSE;
	}
	return iface->show(self, notification, error);
}

/**
 * lattice_notifier_withdraw:
 * @self: a #LatticeNotifier
 * @account_id: the account
 * @room_id: the room that was read
 *
 * Removes the notifications shown for @room_id, if the notifier supports
 * it (the default does nothing).
 */
void
lattice_notifier_withdraw(
	LatticeNotifier *self,
	const gchar     *account_id,
	const gchar     *room_id
){
	LatticeNotifierInterface *iface;

	g_return_if_fail(LATTICE_IS_NOTIFIER(self));
	iface = LATTICE_NOTIFIER_GET_IFACE(self);
	if (iface->withdraw != NULL)
		iface->withdraw(self, account_id, room_id);
}
