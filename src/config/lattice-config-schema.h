/* lattice-config-schema.h - the table every config option is declared in
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The schema is the single source of truth for configuration: the loader
 * validates against it, getters fall back to its defaults, the UI writes
 * through it, and tools/lattice-genconfig renders data/default-config.yaml
 * and docs/configuration/options.org from it.  A drift test fails when the
 * checked-in files differ from what the schema renders.
 */

#ifndef LATTICE_CONFIG_SCHEMA_H
#define LATTICE_CONFIG_SCHEMA_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeConfigType:
 * @LATTICE_CONFIG_TYPE_SECTION: a mapping that groups options (no value)
 * @LATTICE_CONFIG_TYPE_BOOLEAN: `true` or `false`
 * @LATTICE_CONFIG_TYPE_INT: an integer within the entry's min/max
 * @LATTICE_CONFIG_TYPE_STRING: free text
 * @LATTICE_CONFIG_TYPE_ENUM: one of the entry's `|`-separated choices
 * @LATTICE_CONFIG_TYPE_STRING_LIST: a sequence of strings
 *
 * Value kinds an option can have.
 */
typedef enum
{
	LATTICE_CONFIG_TYPE_SECTION,
	LATTICE_CONFIG_TYPE_BOOLEAN,
	LATTICE_CONFIG_TYPE_INT,
	LATTICE_CONFIG_TYPE_STRING,
	LATTICE_CONFIG_TYPE_ENUM,
	LATTICE_CONFIG_TYPE_STRING_LIST
} LatticeConfigType;

GType
lattice_config_type_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CONFIG_TYPE (lattice_config_type_get_type ())

/**
 * LatticeConfigFlags:
 * @LATTICE_CONFIG_FLAG_NONE: no flags
 * @LATTICE_CONFIG_FLAG_COMMENTED: rendered commented-out in the default
 *   config (an optional setting; the schema default applies when absent)
 * @LATTICE_CONFIG_FLAG_RESTART: takes effect after a restart
 * @LATTICE_CONFIG_FLAG_SECURITY: weakens a security default when changed;
 *   the UI asks for confirmation
 * @LATTICE_CONFIG_FLAG_DYNAMIC: the choices are known only at run time
 *   (the models a provider has, the effort levels a model takes); the UI
 *   offers them in a drop-down filled by lattice_ai_list_choices_async(),
 *   never as free text
 * @LATTICE_CONFIG_FLAG_MACOS: read on macOS only: no other system shows it
 *   (lattice_config_option_is_for_this_system())
 *
 * Per-option flags.
 */
typedef enum /*< flags >*/
{
	LATTICE_CONFIG_FLAG_NONE      = 0,
	LATTICE_CONFIG_FLAG_COMMENTED = 1 << 0,
	LATTICE_CONFIG_FLAG_RESTART   = 1 << 1,
	LATTICE_CONFIG_FLAG_SECURITY  = 1 << 2,
	LATTICE_CONFIG_FLAG_DYNAMIC   = 1 << 3,
	LATTICE_CONFIG_FLAG_MACOS     = 1 << 4
} LatticeConfigFlags;

GType
lattice_config_flags_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CONFIG_FLAGS (lattice_config_flags_get_type ())

/**
 * LatticeConfigOption:
 * @key: dotted path, e.g. "ui.backend"
 * @type: the #LatticeConfigType
 * @flags: #LatticeConfigFlags
 * @default_value: the default rendered as YAML scalar text ("true", "42",
 *   "gtk4"); for string lists a comma-separated list; %NULL for sections
 * @choices: for enums, the allowed values separated by `|`
 * @min: minimum for ints
 * @max: maximum for ints
 * @example: for commented options, the example value shown (may differ
 *   from the default); %NULL to show the default
 * @doc: the documentation, one paragraph per line
 *
 * One schema entry.  Instances are static and owned by the library.
 */
typedef struct
{
	const gchar        *key;
	LatticeConfigType   type;
	LatticeConfigFlags  flags;
	const gchar        *default_value;
	const gchar        *choices;
	gint64              min;
	gint64              max;
	const gchar        *example;
	const gchar        *doc;
} LatticeConfigOption;

GType
lattice_config_option_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CONFIG_OPTION (lattice_config_option_get_type ())

guint
lattice_config_schema_get_n_options(void);

const LatticeConfigOption *
lattice_config_schema_get_option(
	guint index
);

const LatticeConfigOption *
lattice_config_schema_lookup(
	const gchar *key
);

gboolean
lattice_config_option_is_for_this_system(
	const LatticeConfigOption *option
);

gboolean
lattice_config_option_validate(
	const LatticeConfigOption  *option,
	const gchar                *value,
	GError                    **error
);

gchar *
lattice_config_option_get_title(
	const LatticeConfigOption *option
);

gchar *
lattice_config_option_get_summary(
	const LatticeConfigOption *option
);

gchar **
lattice_config_option_get_choices(
	const LatticeConfigOption *option
);

const gchar *
lattice_config_option_get_section(
	const LatticeConfigOption *option
);

gchar *
lattice_config_schema_render_yaml(void);

gchar *
lattice_config_schema_render_system_yaml(void);

gchar *
lattice_config_schema_render_org(void);

G_END_DECLS

#endif /* LATTICE_CONFIG_SCHEMA_H */
