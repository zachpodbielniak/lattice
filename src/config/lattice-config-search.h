/* lattice-config-search.h - finding an option by what people call it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CONFIG_SEARCH_H
#define LATTICE_CONFIG_SEARCH_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

gchar **
lattice_config_schema_search(
	const gchar *query
);

guint
lattice_config_schema_get_n_aliases(void);

const gchar *
lattice_config_schema_get_aliases(
	const gchar *key
);

G_END_DECLS

#endif /* LATTICE_CONFIG_SEARCH_H */
