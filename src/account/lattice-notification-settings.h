/* lattice-notification-settings.h - an account's push rules as notification settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_NOTIFICATION_SETTINGS_H
#define LATTICE_NOTIFICATION_SETTINGS_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

/* The longest keyword accepted (matrix-glib's pattern bound). */
#define LATTICE_NOTIFICATION_KEYWORD_MAX (512)

/* The most keywords an account may hold through lattice. */
#define LATTICE_NOTIFICATION_MAX_KEYWORDS (100)

/**
 * LatticeNotificationToggle:
 * @LATTICE_NOTIFICATION_TOGGLE_MENTIONS: messages that mention the user
 *   (`m.mentions`, the user's display name or user name, `@room`); off,
 *   they notify as any other message of their chat does
 * @LATTICE_NOTIFICATION_TOGGLE_DIRECT: messages in direct chats
 *   (plain and encrypted)
 * @LATTICE_NOTIFICATION_TOGGLE_GROUP: messages in group rooms (plain and
 *   encrypted)
 * @LATTICE_NOTIFICATION_TOGGLE_INVITES: invitations to rooms
 * @LATTICE_NOTIFICATION_TOGGLE_CALLS: incoming calls
 * @LATTICE_NOTIFICATION_TOGGLE_KEYWORDS: messages containing one of the
 *   user's keywords
 *
 * The account-wide switches of the notification settings, each backed by
 * one or more server-default push rules.  Append-only.
 */
typedef enum
{
	LATTICE_NOTIFICATION_TOGGLE_MENTIONS,
	LATTICE_NOTIFICATION_TOGGLE_DIRECT,
	LATTICE_NOTIFICATION_TOGGLE_GROUP,
	LATTICE_NOTIFICATION_TOGGLE_INVITES,
	LATTICE_NOTIFICATION_TOGGLE_CALLS,
	LATTICE_NOTIFICATION_TOGGLE_KEYWORDS
} LatticeNotificationToggle;

GType
lattice_notification_toggle_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_NOTIFICATION_TOGGLE (lattice_notification_toggle_get_type ())

/* The number of #LatticeNotificationToggle values. */
#define LATTICE_NOTIFICATION_N_TOGGLES (6)

const gchar *
lattice_notification_toggle_get_label(
	LatticeNotificationToggle toggle
);

const gchar *
lattice_notification_toggle_get_description(
	LatticeNotificationToggle toggle
);

/**
 * LatticeRoomNotificationLevel:
 * @LATTICE_ROOM_NOTIFICATION_DEFAULT: follow the account-wide settings
 * @LATTICE_ROOM_NOTIFICATION_ALL: every message notifies (with sound)
 * @LATTICE_ROOM_NOTIFICATION_MENTIONS: only mentions and keywords
 * @LATTICE_ROOM_NOTIFICATION_MUTE: nothing notifies, mentions included
 *
 * One room's notification level, kept as push rules on the server (a
 * room rule for %LATTICE_ROOM_NOTIFICATION_ALL and
 * %LATTICE_ROOM_NOTIFICATION_MENTIONS, an override rule for
 * %LATTICE_ROOM_NOTIFICATION_MUTE).  Append-only.
 */
typedef enum
{
	LATTICE_ROOM_NOTIFICATION_DEFAULT,
	LATTICE_ROOM_NOTIFICATION_ALL,
	LATTICE_ROOM_NOTIFICATION_MENTIONS,
	LATTICE_ROOM_NOTIFICATION_MUTE
} LatticeRoomNotificationLevel;

GType
lattice_room_notification_level_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_ROOM_NOTIFICATION_LEVEL (lattice_room_notification_level_get_type ())

const gchar *
lattice_room_notification_level_get_label(
	LatticeRoomNotificationLevel level
);

const gchar *
lattice_room_notification_level_to_string(
	LatticeRoomNotificationLevel level
);

gboolean
lattice_room_notification_level_from_string(
	const gchar                   *text,
	LatticeRoomNotificationLevel  *level,
	GError                       **error
);

#define LATTICE_TYPE_NOTIFICATION_SETTINGS (lattice_notification_settings_get_type ())

G_DECLARE_FINAL_TYPE(LatticeNotificationSettings, lattice_notification_settings, LATTICE, NOTIFICATION_SETTINGS,
                     GObject)

LatticeNotificationSettings *
lattice_notification_settings_new_local(void);

gboolean
lattice_notification_settings_get_enabled(
	LatticeNotificationSettings *self,
	LatticeNotificationToggle    toggle
);

void
lattice_notification_settings_set_enabled_async(
	LatticeNotificationSettings *self,
	LatticeNotificationToggle    toggle,
	gboolean                     enabled,
	GCancellable                *cancellable,
	GAsyncReadyCallback          callback,
	gpointer                     user_data
);

gchar **
lattice_notification_settings_get_keywords(
	LatticeNotificationSettings *self
);

gboolean
lattice_notification_settings_check_keyword(
	const gchar  *keyword,
	gchar       **normalized,
	GError      **error
);

void
lattice_notification_settings_add_keyword_async(
	LatticeNotificationSettings *self,
	const gchar                 *keyword,
	GCancellable                *cancellable,
	GAsyncReadyCallback          callback,
	gpointer                     user_data
);

void
lattice_notification_settings_remove_keyword_async(
	LatticeNotificationSettings *self,
	const gchar                 *keyword,
	GCancellable                *cancellable,
	GAsyncReadyCallback          callback,
	gpointer                     user_data
);

LatticeRoomNotificationLevel
lattice_notification_settings_get_room_level(
	LatticeNotificationSettings *self,
	const gchar                 *room_id
);

void
lattice_notification_settings_set_room_level_async(
	LatticeNotificationSettings  *self,
	const gchar                  *room_id,
	LatticeRoomNotificationLevel  level,
	GCancellable                 *cancellable,
	GAsyncReadyCallback           callback,
	gpointer                      user_data
);

gboolean
lattice_notification_settings_finish(
	LatticeNotificationSettings  *self,
	GAsyncResult                 *result,
	GError                      **error
);

gboolean
lattice_notification_settings_get_server_default(
	LatticeNotificationSettings *self
);

G_END_DECLS

#endif /* LATTICE_NOTIFICATION_SETTINGS_H */
