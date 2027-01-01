/* lattice-ios.h - what the web and the GTK frontend share on iOS
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Private to the binary.  Both frontends keep the passphrase of the secret
 * store in the same item of the Keychain, so either opens what the other
 * left.  In other builds the web frontend has empty stand-ins of these
 * (lattice-web-device.c).
 */

#ifndef LATTICE_IOS_H
#define LATTICE_IOS_H

#include <lattice.h>

G_BEGIN_DECLS

/* The device's key store (iOS: the Keychain and Face ID); a LatticeSystemKey */
#define LATTICE_TYPE_IOS_KEY (lattice_ios_key_get_type ())
G_DECLARE_FINAL_TYPE(LatticeIosKey, lattice_ios_key, LATTICE, IOS_KEY, GObject)

/* lattice-ios-key.m (iOS) */
LatticeIosKey *
lattice_ios_key_new(void);

gboolean
lattice_ios_key_get_asks(
	LatticeIosKey *self
);

const gchar *
lattice_ios_key_get_method(
	LatticeIosKey *self
);

void
lattice_ios_key_set_asks_async(
	LatticeIosKey *self,
	gboolean             asks,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_ios_key_set_asks_finish(
	LatticeIosKey  *self,
	GAsyncResult         *result,
	GError              **error
);

/* lattice-ios-notify.m (iOS) */
void
lattice_ios_notify_prepare(void);

void
lattice_ios_notify_show(
	const gchar *id,
	const gchar *title,
	const gchar *body
);

void
lattice_ios_notify_remove(
	const gchar *id
);

/* lattice-ios-heic.m (iOS, the GTK frontend); a LatticeMediaHeicFunc */
GBytes *
lattice_ios_heic_decode(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	gint64   max_pixels,
	guint   *width,
	guint   *height,
	GError **error
);

/* lattice-ios-push.m (iOS, the GTK frontend) */
typedef void (*LatticeIosPushFunc)(const gchar *room_id, gpointer user_data);

void
lattice_ios_push_set_handler(
	LatticeIosPushFunc func,
	gpointer           user_data
);

gchar *
lattice_ios_push_dup_app_id(void);

gchar *
lattice_ios_push_dup_device_name(void);

gchar *
lattice_ios_previews_read(
	gboolean *supported
);

gboolean
lattice_ios_previews_write(
	const gchar *text
);

void
lattice_ios_push_set_badge(
	guint count
);

void
lattice_ios_push_withdraw(
	const gchar *room_id
);

G_END_DECLS

#endif /* LATTICE_IOS_H */
