/* lattice-error.h - the liblattice error domain
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ERROR_H
#define LATTICE_ERROR_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_ERROR:
 *
 * Error domain for liblattice.  Protocol errors keep their matrix-glib
 * domains (`MATRIX_ERROR`, `MATRIX_SERVER_ERROR`).
 */
#define LATTICE_ERROR (lattice_error_quark ())

/**
 * LatticeError:
 * @LATTICE_ERROR_FAILED: unspecified failure
 * @LATTICE_ERROR_CONFIG: invalid configuration file or value
 * @LATTICE_ERROR_IO: a file could not be read or written
 * @LATTICE_ERROR_CONFLICT: the config file changed on disk since it was
 *   loaded; saving would overwrite someone else's edit.  Also: the user
 *   already has a theme with the name of the one to import
 * @LATTICE_ERROR_BACKEND: no usable frontend backend
 * @LATTICE_ERROR_THEME: invalid theme file
 * @LATTICE_ERROR_PLUGIN: a plugin failed to load or run
 * @LATTICE_ERROR_DENIED: a plugin asked for a capability it was not granted
 * @LATTICE_ERROR_NOT_SUPPORTED: not available in this build
 * @LATTICE_ERROR_NOT_FOUND: no such item (a plugin command, a sticker
 *   pack, a file to import)
 * @LATTICE_ERROR_INVALID: untrusted input (a blurhash, an image buffer, a
 *   draft) is malformed or exceeds a size limit
 * @LATTICE_ERROR_NEEDS_CONFIRMATION: the action is allowed but needs the
 *   user's explicit confirmation first (sending into a room with
 *   unverified sessions); the message says why
 * @LATTICE_ERROR_TOO_LARGE: a file is larger than the homeserver accepts
 *   for uploads (refused before anything is uploaded)
 * @LATTICE_ERROR_QUERY: a search query is not valid LQL, or failed while
 *   running (a limit, a timeout); the message points at the place
 * @LATTICE_ERROR_NO_MEDIA: a page holds nothing to play (a post on a
 *   video site that is only text or pictures)
 *
 * Error codes for %LATTICE_ERROR.  New codes are only ever appended.
 */
typedef enum
{
	LATTICE_ERROR_FAILED,
	LATTICE_ERROR_CONFIG,
	LATTICE_ERROR_IO,
	LATTICE_ERROR_CONFLICT,
	LATTICE_ERROR_BACKEND,
	LATTICE_ERROR_THEME,
	LATTICE_ERROR_PLUGIN,
	LATTICE_ERROR_DENIED,
	LATTICE_ERROR_NOT_SUPPORTED,
	LATTICE_ERROR_NOT_FOUND,
	LATTICE_ERROR_INVALID,
	LATTICE_ERROR_NEEDS_CONFIRMATION,
	LATTICE_ERROR_TOO_LARGE,
	LATTICE_ERROR_QUERY,
	LATTICE_ERROR_NO_MEDIA
} LatticeError;

GQuark
lattice_error_quark(void);

GType
lattice_error_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_ERROR (lattice_error_get_type ())

G_END_DECLS

#endif /* LATTICE_ERROR_H */
