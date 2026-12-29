/* lattice-genconfig.c - render the default config and option docs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Build-time tool: writes data/default-config.yaml and
 * docs/configuration/options.org from the option schema, so neither is
 * ever edited by hand.  `make config-files` runs it.
 */

#include "lattice.h"

#include <stdlib.h>

static gchar *opt_yaml = NULL;
static gchar *opt_org = NULL;
static gchar *opt_system_yaml = NULL;

static GOptionEntry entries[] = {
	{ "yaml", 0, 0, G_OPTION_ARG_FILENAME, &opt_yaml, "Write the default YAML config to PATH", "PATH" },
	{ "org", 0, 0, G_OPTION_ARG_FILENAME, &opt_org, "Write the org option reference to PATH", "PATH" },
	{ "system-yaml", 0, 0, G_OPTION_ARG_FILENAME, &opt_system_yaml,
	  "Write the default YAML config to PATH, without other systems' options", "PATH" },
	{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

static gboolean
write_text(
	const gchar *path,
	gchar       *text
){
	g_autoptr(GError) error = NULL;
	gboolean ok;

	ok = g_file_set_contents(path, text, -1, &error);
	if (!ok)
		g_printerr("lattice-genconfig: %s\n", error->message);
	g_free(text);
	return ok;
}

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;

	ctx = g_option_context_new("- generate lattice config files");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx,
		"Example:\n  lattice-genconfig --yaml data/default-config.yaml --org docs/configuration/options.org\n");
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("lattice-genconfig: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (opt_yaml == NULL && opt_org == NULL && opt_system_yaml == NULL)
	{
		g_print("%s", lattice_config_schema_render_yaml());
		return EXIT_SUCCESS;
	}
	if (opt_yaml != NULL && !write_text(opt_yaml, lattice_config_schema_render_yaml()))
		return EXIT_FAILURE;
	if (opt_org != NULL && !write_text(opt_org, lattice_config_schema_render_org()))
		return EXIT_FAILURE;
	if (opt_system_yaml != NULL && !write_text(opt_system_yaml, lattice_config_schema_render_system_yaml()))
		return EXIT_FAILURE;
	return EXIT_SUCCESS;
}
