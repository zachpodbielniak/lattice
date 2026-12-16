/* lattice-chat-run.c - grouping consecutive messages into runs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A run is a block of consecutive messages from one sender: only its
 * first message draws the avatar and the name.  Both frontends and the
 * timeline model ask this one function.
 */

#include "lattice.h"
#include "model/lattice-timeline-model-private.h"

/*
 * lattice_chat_run_is_start_internal:
 *
 * The rule itself, once it is known whether the local day changed.
 */
gboolean
lattice_chat_run_is_start_internal(
	const gchar *previous_sender,
	gint64       previous_ms,
	const gchar *sender,
	gint64       timestamp_ms,
	gint64       gap_ms,
	gboolean     day_changed
){
	if (gap_ms <= 0)
		gap_ms = LATTICE_CHAT_RUN_GAP_MS;
	if (previous_sender == NULL || day_changed)
		return TRUE;
	if (g_strcmp0(previous_sender, sender) != 0)
		return TRUE;
	return timestamp_ms - previous_ms > gap_ms;
}

/**
 * lattice_chat_run_is_start:
 * @previous_sender: (nullable): sender of the message before, or %NULL at
 *   the top of the timeline
 * @previous_ms: its timestamp in milliseconds
 * @sender: (nullable): sender of this message
 * @timestamp_ms: its timestamp in milliseconds
 * @gap_ms: pause that breaks a run, or 0 (or less) for
 *   %LATTICE_CHAT_RUN_GAP_MS
 * @new_day: (out) (optional): set to %TRUE when this message is on a
 *   different local calendar day from the one before (or is the first),
 *   which is where a day divider goes
 *
 * A message starts a run when it is the first, when the sender changes,
 * when the local day changes, or when more than @gap_ms passed since the
 * message before.  A timestamp earlier than the one before (clock skew
 * between servers) does not count as a gap.
 *
 * Returns: %TRUE if this message starts a run
 */
gboolean
lattice_chat_run_is_start(
	const gchar *previous_sender,
	gint64       previous_ms,
	const gchar *sender,
	gint64       timestamp_ms,
	gint64       gap_ms,
	gboolean    *new_day
){
	gboolean day_changed;

	/*
	 * The first message is a new day too: that is what dates the top of
	 * a loaded history instead of leaving the first block undated.
	 */
	day_changed = (previous_sender == NULL) || !lattice_text_same_day(previous_ms, timestamp_ms);
	if (new_day != NULL)
		*new_day = day_changed;
	return lattice_chat_run_is_start_internal(previous_sender, previous_ms, sender, timestamp_ms, gap_ms, day_changed);
}
