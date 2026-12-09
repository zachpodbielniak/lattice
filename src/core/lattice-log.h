/* lattice-log.h - logging.level and logging.file
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_LOG_H
#define LATTICE_LOG_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

/**
 * LATTICE_LOG_MAX_LINE:
 *
 * A log line is cut to this many bytes before it is written.
 */
#define LATTICE_LOG_MAX_LINE (2048)

gboolean
lattice_log_setup(
	LatticeConfig  *config,
	GError        **error
);

gboolean
lattice_log_level_enabled(
	GLogLevelFlags level
);

void
lattice_log_write(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message
);

gchar *
lattice_log_format_line(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gint64          time_us
);

void
lattice_log_set_stderr(
	gboolean enabled
);

void
lattice_log_flush(void);

void
lattice_log_shutdown(void);

G_END_DECLS

#endif /* LATTICE_LOG_H */
