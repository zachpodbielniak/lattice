/* lattice-config-private.h - the configuration read again
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CONFIG_PRIVATE_H
#define LATTICE_CONFIG_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-config-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

/* Takes over @fresh's values and announces the options that differ. */
G_GNUC_INTERNAL void
lattice_config_adopt_internal(
	LatticeConfig *self,
	LatticeConfig *fresh
);

G_END_DECLS

#endif /* LATTICE_CONFIG_PRIVATE_H */
