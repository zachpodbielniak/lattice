/* lattice-people.h - people the user already knows, for fields that name one
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PEOPLE_H
#define LATTICE_PEOPLE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_PEOPLE_MAX:
 *
 * The most people lattice_account_list_people_async() lists.
 */
#define LATTICE_PEOPLE_MAX (5000)

/**
 * LATTICE_PEOPLE_MAX_MATCHES:
 *
 * The most lattice_people_match() returns when asked for 0.
 */
#define LATTICE_PEOPLE_MAX_MATCHES (8)

gchar **
lattice_people_split(
	const gchar *text
);

gboolean
lattice_people_is_complete(
	const gchar *text,
	gint         cursor
);

GListModel *
lattice_people_match(
	GListModel  *people,
	const gchar *text,
	gint         cursor,
	GListModel  *present,
	guint        max_results
);

gchar *
lattice_people_apply(
	const gchar *text,
	gint         cursor,
	const gchar *user_id,
	gboolean     many,
	gint        *new_cursor
);

G_END_DECLS

#endif /* LATTICE_PEOPLE_H */
