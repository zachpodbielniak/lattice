/* lattice-notifier.h - message notifications, shown by the frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_NOTIFIER_H
#define LATTICE_NOTIFIER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeNotificationReason:
 * @LATTICE_NOTIFICATION_REASON_MESSAGE: a message the server's push rules
 *   count as a notification (not with `notifications.mentions_only`)
 * @LATTICE_NOTIFICATION_REASON_DIRECT: a message in a direct chat
 * @LATTICE_NOTIFICATION_REASON_MENTION: a message naming the user (user id
 *   or display name, or `m.mentions`)
 * @LATTICE_NOTIFICATION_REASON_HIGHLIGHT: the server raised the room's
 *   highlight count
 * @LATTICE_NOTIFICATION_REASON_WATCH: a new match of a watched smart
 *   folder (#LatticeSmartFolders; the title is the folder's name)
 * @LATTICE_NOTIFICATION_REASON_PLUGIN: a plugin's own (lattice.notify());
 *   it names no account and no room, and takes the place of no other.
 *   Since: 0.78.1
 *
 * Why a message notified.  Append-only.
 */
typedef enum
{
	LATTICE_NOTIFICATION_REASON_MESSAGE,
	LATTICE_NOTIFICATION_REASON_DIRECT,
	LATTICE_NOTIFICATION_REASON_MENTION,
	LATTICE_NOTIFICATION_REASON_HIGHLIGHT,
	LATTICE_NOTIFICATION_REASON_WATCH,
	LATTICE_NOTIFICATION_REASON_PLUGIN
} LatticeNotificationReason;

GType
lattice_notification_reason_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_NOTIFICATION_REASON (lattice_notification_reason_get_type ())

#define LATTICE_TYPE_NOTIFICATION (lattice_notification_get_type ())

G_DECLARE_FINAL_TYPE(LatticeNotification, lattice_notification, LATTICE, NOTIFICATION, GObject)

LatticeNotification *
lattice_notification_new(
	const gchar               *account_id,
	const gchar               *room_id,
	const gchar               *event_id,
	const gchar               *title,
	const gchar               *body,
	LatticeNotificationReason  reason
);

const gchar *
lattice_notification_get_account_id(
	LatticeNotification *self
);

const gchar *
lattice_notification_get_room_id(
	LatticeNotification *self
);

const gchar *
lattice_notification_get_event_id(
	LatticeNotification *self
);

const gchar *
lattice_notification_get_title(
	LatticeNotification *self
);

const gchar *
lattice_notification_get_body(
	LatticeNotification *self
);

LatticeNotificationReason
lattice_notification_get_reason(
	LatticeNotification *self
);

gboolean
lattice_notification_get_sound(
	LatticeNotification *self
);

void
lattice_notification_set_sound(
	LatticeNotification *self,
	gboolean             sound
);

const gchar *
lattice_notification_get_mark(
	LatticeNotification *self
);

void
lattice_notification_set_triage_text(
	LatticeNotification *self,
	const gchar         *text
);

const gchar *
lattice_notification_get_triage_text(
	LatticeNotification *self
);

#define LATTICE_TYPE_NOTIFIER (lattice_notifier_get_type ())

G_DECLARE_INTERFACE(LatticeNotifier, lattice_notifier, LATTICE, NOTIFIER, GObject)

/**
 * LatticeNotifierInterface:
 * @parent_iface: the parent interface
 * @show: present @notification (a desktop notification, a terminal bell
 *   and status line)
 * @withdraw: (nullable): remove what was shown for @room_id (the room was
 *   read); optional
 *
 * What a frontend implements to show notifications.  liblattice decides
 * whether a message notifies and what the notification says; the
 * frontend only draws it.
 */
struct _LatticeNotifierInterface
{
	GTypeInterface parent_iface;

	gboolean (*show)(LatticeNotifier *self, LatticeNotification *notification, GError **error);
	void     (*withdraw)(LatticeNotifier *self, const gchar *account_id, const gchar *room_id);
};

gboolean
lattice_notifier_show(
	LatticeNotifier      *self,
	LatticeNotification  *notification,
	GError              **error
);

void
lattice_notifier_withdraw(
	LatticeNotifier *self,
	const gchar     *account_id,
	const gchar     *room_id
);

G_END_DECLS

#endif /* LATTICE_NOTIFIER_H */
