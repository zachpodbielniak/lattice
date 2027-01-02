/* lattice-test-time.h - how long a test waits for something to happen
 *
 * Copyright (C) 2027 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef LATTICE_TEST_TIME_H
#define LATTICE_TEST_TIME_H

#include <glib.h>

/*
 * lattice_test_patience:
 * @seconds: how long to wait on a computer that runs at its usual speed
 *
 * LATTICE_TEST_SLOW=N (`make valgrind`) waits N times as long.  For
 * deadlines only: a wait that shows that something does not happen stays
 * as it is.
 *
 * Returns: the time in microseconds
 */
G_GNUC_UNUSED static gint64
lattice_test_patience(
	gint64 seconds
){
	const gchar *text = g_getenv("LATTICE_TEST_SLOW");
	gint64 factor = text != NULL ? g_ascii_strtoll(text, NULL, 10) : 1;

	return seconds * CLAMP(factor, 1, 100) * G_USEC_PER_SEC;
}

#endif /* LATTICE_TEST_TIME_H */
