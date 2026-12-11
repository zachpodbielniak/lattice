/* lattice-when.h - "when" for send later: 30m, tomorrow 9:00, mon 18:30
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_WHEN_H
#define LATTICE_WHEN_H

#include <glib.h>

G_BEGIN_DECLS

/**
 * LATTICE_WHEN_MAX_DAYS:
 *
 * The furthest ahead lattice_when_parse() accepts: 365 days.
 */
#define LATTICE_WHEN_MAX_DAYS (365)

gboolean
lattice_when_parse(
	const gchar  *text,
	GDateTime    *now,
	GDateTime   **at,
	gchar       **rest,
	GError      **error
);

gchar *
lattice_when_describe(
	GDateTime *at,
	GDateTime *now
);

G_END_DECLS

#endif /* LATTICE_WHEN_H */
