/* lattice-version.c - run-time version information
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"

/**
 * lattice_get_version:
 *
 * Returns: (transfer none): the version of the running liblattice
 */
const gchar *
lattice_get_version(void)
{
	return LATTICE_VERSION_STRING;
}

/**
 * lattice_get_git_sha:
 *
 * Returns: (transfer none): the git revision liblattice was built from,
 *   with "-UNSTAGED" appended for a dirty tree, or "unknown"
 */
const gchar *
lattice_get_git_sha(void)
{
	return LATTICE_GIT_SHA;
}
