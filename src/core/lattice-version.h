/* lattice-version.h - compile- and run-time version information
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_VERSION_H
#define LATTICE_VERSION_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib.h>
#include "lattice-version-generated.h"

G_BEGIN_DECLS

/**
 * LATTICE_CHECK_VERSION:
 * @major: required major version
 * @minor: required minor version
 * @micro: required micro version
 *
 * Compile-time check that the headers are at least the given version.
 */
#define LATTICE_CHECK_VERSION(major,minor,micro) \
	(LATTICE_MAJOR_VERSION > (major) || \
	 (LATTICE_MAJOR_VERSION == (major) && LATTICE_MINOR_VERSION > (minor)) || \
	 (LATTICE_MAJOR_VERSION == (major) && LATTICE_MINOR_VERSION == (minor) && \
	  LATTICE_MICRO_VERSION >= (micro)))

const gchar *
lattice_get_version(void);

const gchar *
lattice_get_git_sha(void);

G_END_DECLS

#endif /* LATTICE_VERSION_H */
