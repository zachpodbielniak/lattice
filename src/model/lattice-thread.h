/* lattice-thread.h - one thread of a room (m.thread), live
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_THREAD_H
#define LATTICE_THREAD_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LATTICE_TYPE_THREAD (lattice_thread_get_type ())

G_DECLARE_FINAL_TYPE(LatticeThread, lattice_thread, LATTICE, THREAD, GObject)

LatticeThread *
lattice_thread_new(
	const gchar *room_id,
	const gchar *root_id
);

const gchar *
lattice_thread_get_room_id(
	LatticeThread *self
);

const gchar *
lattice_thread_get_root_id(
	LatticeThread *self
);

const gchar *
lattice_thread_get_root_sender(
	LatticeThread *self
);

const gchar *
lattice_thread_get_root_preview(
	LatticeThread *self
);

guint
lattice_thread_get_reply_count(
	LatticeThread *self
);

const gchar *
lattice_thread_get_latest_sender(
	LatticeThread *self
);

const gchar *
lattice_thread_get_latest_preview(
	LatticeThread *self
);

gint64
lattice_thread_get_latest_timestamp(
	LatticeThread *self
);

gint64
lattice_thread_get_activity(
	LatticeThread *self
);

gboolean
lattice_thread_get_participated(
	LatticeThread *self
);

guint
lattice_thread_get_unread_count(
	LatticeThread *self
);

guint
lattice_thread_get_highlight_count(
	LatticeThread *self
);

gchar *
lattice_thread_describe(
	LatticeThread *self
);

gboolean
lattice_thread_set_root(
	LatticeThread *self,
	const gchar   *sender_name,
	const gchar   *preview,
	gint64         timestamp_ms
);

gboolean
lattice_thread_set_summary(
	LatticeThread *self,
	guint          reply_count,
	gboolean       participated
);

gboolean
lattice_thread_set_latest(
	LatticeThread *self,
	const gchar   *sender_name,
	const gchar   *preview,
	gint64         timestamp_ms
);

gboolean
lattice_thread_set_unread(
	LatticeThread *self,
	guint          unread_count,
	guint          highlight_count
);

gint
lattice_thread_compare_activity(
	gconstpointer a,
	gconstpointer b,
	gpointer      user_data
);

G_END_DECLS

#endif /* LATTICE_THREAD_H */
