/* lattice-config.h - loaded, validated, comment-preserving configuration
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CONFIG_H
#define LATTICE_CONFIG_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_CONFIG (lattice_config_get_type ())

G_DECLARE_FINAL_TYPE(LatticeConfig, lattice_config, LATTICE, CONFIG, GObject)

LatticeConfig *
lattice_config_new(void);

LatticeConfig *
lattice_config_new_from_file(
	const gchar  *path,
	GError      **error
);

LatticeConfig *
lattice_config_load(
	const gchar  *explicit_path,
	GError      **error
);

gchar *
lattice_config_find_path(void);

gchar *
lattice_config_get_user_path(void);

const gchar *
lattice_config_get_default_yaml(void);

const gchar *
lattice_config_get_path(
	LatticeConfig *self
);

const gchar *
lattice_config_get_save_path(
	LatticeConfig *self
);

void
lattice_config_set_save_path(
	LatticeConfig *self,
	const gchar   *path
);

GPtrArray *
lattice_config_get_warnings(
	LatticeConfig *self
);

gboolean
lattice_config_is_set(
	LatticeConfig *self,
	const gchar   *key
);

gchar *
lattice_config_get_string(
	LatticeConfig *self,
	const gchar   *key
);

gint64
lattice_config_get_int(
	LatticeConfig *self,
	const gchar   *key
);

gboolean
lattice_config_get_boolean(
	LatticeConfig *self,
	const gchar   *key
);

gchar **
lattice_config_get_string_list(
	LatticeConfig *self,
	const gchar   *key
);

gboolean
lattice_config_set_string(
	LatticeConfig  *self,
	const gchar    *key,
	const gchar    *value,
	GError        **error
);

gboolean
lattice_config_set_int(
	LatticeConfig  *self,
	const gchar    *key,
	gint64          value,
	GError        **error
);

gboolean
lattice_config_set_boolean(
	LatticeConfig  *self,
	const gchar    *key,
	gboolean        value,
	GError        **error
);

gboolean
lattice_config_set_string_list(
	LatticeConfig       *self,
	const gchar         *key,
	const gchar * const *values,
	GError             **error
);

gboolean
lattice_config_needs_confirmation(
	LatticeConfig *self,
	const gchar   *key,
	const gchar   *new_value
);

gchar *
lattice_config_to_string(
	LatticeConfig  *self,
	GError        **error
);

void
lattice_config_save_async(
	LatticeConfig       *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_config_save_finish(
	LatticeConfig  *self,
	GAsyncResult   *result,
	GError        **error
);

void
lattice_config_save_in_background(
	LatticeConfig *self
);

gboolean
lattice_config_save(
	LatticeConfig  *self,
	GError        **error
);

G_END_DECLS

#endif /* LATTICE_CONFIG_H */
