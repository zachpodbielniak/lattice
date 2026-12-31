/* lattice-relocate.h - lattice from a folder that moves (the AppImage)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_RELOCATE_H
#define LATTICE_RELOCATE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

void
lattice_relocate_init(void);

const gchar *
lattice_relocate_get_root(void);

gchar *
lattice_relocate_get_program(void);

gchar **
lattice_relocate_get_child_environ(void);

GSubprocess *
lattice_relocate_subprocess_new(
	const gchar * const  *argv,
	GSubprocessFlags      flags,
	GError              **error
);

G_END_DECLS

#endif /* LATTICE_RELOCATE_H */
