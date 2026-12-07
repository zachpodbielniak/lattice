/* lattice-chat-run.h - grouping consecutive messages into runs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CHAT_RUN_H
#define LATTICE_CHAT_RUN_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_CHAT_RUN_GAP_MS:
 *
 * Default pause, in milliseconds, after which a message from the same
 * sender starts a new run (five minutes).
 */
#define LATTICE_CHAT_RUN_GAP_MS (5 * 60 * 1000)

gboolean
lattice_chat_run_is_start(
	const gchar *previous_sender,
	gint64       previous_ms,
	const gchar *sender,
	gint64       timestamp_ms,
	gint64       gap_ms,
	gboolean    *new_day
);

G_END_DECLS

#endif /* LATTICE_CHAT_RUN_H */
