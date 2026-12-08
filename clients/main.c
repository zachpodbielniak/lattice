/* main.c - the `lattice` entry point
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Parses the command line, loads the configuration, registers the
 * frontends compiled into this binary and hands over to the selected one.
 * Every decision (config search, backend choice, fallback) is made by
 * liblattice; this file only collects inputs and prints results.
 */

#include <lattice.h>
#include <locale.h>
#include <stdlib.h>

#include "clients.h"

static gchar    *opt_backend = NULL;
static gchar    *opt_config = NULL;
static gboolean  opt_generate = FALSE;
static gboolean  opt_list_backends = FALSE;
static gboolean  opt_list_themes = FALSE;
static gboolean  opt_list_plugins = FALSE;
static gboolean  opt_version = FALSE;
static gboolean  opt_license = FALSE;
static gboolean  opt_demo = FALSE;

static GOptionEntry entries[] = {
	{ "backend", 'b', 0, G_OPTION_ARG_STRING, &opt_backend,
	  "Frontend to run: gtk4 (alias gtk), tui or web (alias htmx)", "NAME" },
	{ "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config,
	  "Read configuration from PATH instead of searching", "PATH" },
	{ "generate-yaml-config", 0, 0, G_OPTION_ARG_NONE, &opt_generate,
	  "Print the complete, commented default configuration and exit", NULL },
	{ "list-backends", 0, 0, G_OPTION_ARG_NONE, &opt_list_backends,
	  "List the frontends in this build and whether they can run here", NULL },
	{ "list-themes", 0, 0, G_OPTION_ARG_NONE, &opt_list_themes,
	  "List built-in and user themes", NULL },
	{ "list-plugins", 0, 0, G_OPTION_ARG_NONE, &opt_list_plugins,
	  "Load plugins and list them with their state, grants and commands", NULL },
	{ "demo", 0, 0, G_OPTION_ARG_NONE, &opt_demo,
	  "Start the offline demo account (sample rooms; nothing leaves this computer)", NULL },
	{ "version", 'V', 0, G_OPTION_ARG_NONE, &opt_version, "Print version information and exit", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

static const gchar description[] =
	"Examples:\n"
	"  lattice                               Start the default frontend (GTK4)\n"
	"  lattice --backend tui                 Start the terminal frontend\n"
	"  lattice -c ~/alt.yaml -b gtk          Use another config file\n"
	"  lattice --generate-yaml-config > ~/.config/lattice/config.yaml\n"
	"  LATTICE_BACKEND=tui lattice           Choose the frontend from the environment\n"
	"  lattice --list-plugins                Show which plugins load and what they may do\n"
	"  lattice --demo --backend tui          Try the terminal client on the offline demo account\n"
	"  lattice --backend web                 Serve the browser frontend on 127.0.0.1 (prints a link)\n"
	"  LATTICE_DEMO=1 lattice                The same demo, chosen from the environment\n"
	"\n"
	"Configuration is read from the first of: --config, $LATTICE_CONFIG,\n"
	"~/.config/lattice/config.yaml, $XDG_CONFIG_DIRS/lattice/config.yaml,\n"
	"/etc/lattice/config.yaml; built-in defaults otherwise.\n"
	"\n"
	"Report bugs privately for anything security-related; see AGENTS.md.\n";

static const gchar license_text[] =
	"lattice - a Matrix client\n"
	"Copyright (C) 2026 Zach Podbielniak\n"
	"\n"
	"This program is free software: you can redistribute it and/or modify\n"
	"it under the terms of the GNU Affero General Public License as published\n"
	"by the Free Software Foundation, either version 3 of the License, or\n"
	"(at your option) any later version.\n"
	"\n"
	"This program is distributed in the hope that it will be useful,\n"
	"but WITHOUT ANY WARRANTY; without even the implied warranty of\n"
	"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the\n"
	"GNU Affero General Public License for more details.\n"
	"\n"
	"You should have received a copy of the GNU Affero General Public License\n"
	"along with this program.  If not, see <https://www.gnu.org/licenses/>.\n";

/*
 * list_plugins:
 *
 * `--list-plugins`: liblattice discovers and loads the plugins; this only
 * prints what it decided.
 */
static int
list_plugins(
	LatticeApp *app
){
	LatticePluginManager *manager;
	GEnumClass *states;
	GListModel *plugins;
	g_auto(GStrv) warnings = NULL;
	g_auto(GStrv) commands = NULL;
	guint i;

	states = g_type_class_ref(LATTICE_TYPE_PLUGIN_STATE);
	manager = lattice_app_get_plugins(app);
	lattice_plugin_manager_load_all(manager);
	plugins = lattice_plugin_manager_get_plugins(manager);
	if (g_list_model_get_n_items(plugins) == 0)
		g_print("no plugins found\n");
	for (i = 0; i < g_list_model_get_n_items(plugins); i++)
	{
		g_autoptr(LatticePlugin) p = g_list_model_get_item(plugins, i);
		g_auto(GStrv) granted = lattice_plugin_get_granted_capabilities(p);
		g_auto(GStrv) requested = lattice_plugin_get_requested_capabilities(p);
		g_autofree gchar *granted_text = g_strjoinv(",", granted);
		g_autofree gchar *requested_text = g_strjoinv(",", requested);
		GEnumValue *state = g_enum_get_value(states, (gint)lattice_plugin_get_state(p));

		g_print("%-20s %-10s %-7s %-9s granted=[%s] requested=[%s]\n", lattice_plugin_get_id(p),
		        lattice_plugin_get_version(p), lattice_plugin_get_runtime(p),
		        state != NULL ? state->value_nick : "?",
		        granted_text, requested_text);
		if (lattice_plugin_get_state_reason(p) != NULL)
			g_print("    %s\n", lattice_plugin_get_state_reason(p));
	}
	commands = lattice_plugin_manager_list_commands(manager);
	for (i = 0; commands[i] != NULL; i++)
		g_print("/%-19s %s\n", commands[i],
		        lattice_plugin_manager_get_command_description(manager, commands[i]));
	warnings = lattice_plugin_manager_get_warnings(manager);
	for (i = 0; warnings[i] != NULL; i++)
		g_printerr("lattice: plugins: %s\n", warnings[i]);
	g_type_class_unref(states);
	return EXIT_SUCCESS;
}

/*
 * register_builtin_backends:
 *
 * Adds every frontend compiled into this binary, in fallback order: the
 * first available one is used when the default cannot run.
 */
static void
register_builtin_backends(
	LatticeApp *app
){
	LatticeBackendRegistry *registry;
	g_autoptr(GError) error = NULL;

	registry = lattice_app_get_backends(app);
#ifdef LATTICE_HAVE_GTK
	{
		g_autoptr(LatticeBackend) gtk = lattice_gtk_backend_new();

		if (!lattice_backend_registry_register(registry, gtk, &error))
			g_warning("%s", error->message);
		g_clear_error(&error);
	}
#endif
#ifdef LATTICE_HAVE_TUI
	{
		g_autoptr(LatticeBackend) tui = lattice_tui_backend_new();

		if (!lattice_backend_registry_register(registry, tui, &error))
			g_warning("%s", error->message);
		g_clear_error(&error);
	}
#endif
#ifdef LATTICE_HAVE_WEB
	{
		g_autoptr(LatticeBackend) web = lattice_web_backend_new();

		if (!lattice_backend_registry_register(registry, web, &error))
			g_warning("%s", error->message);
	}
#endif
	(void)registry;
}

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	g_autofree gchar *notice = NULL;
	LatticeBackend *backend;
	GPtrArray *warnings;
	guint i;

	setlocale(LC_ALL, "");

	ctx = g_option_context_new("- a Matrix client");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx, description);
	/* Backends may take their own toolkit options (e.g. --display). */
	g_option_context_set_ignore_unknown_options(ctx, TRUE);
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}

	if (opt_license)
	{
		g_print("%s", license_text);
		return EXIT_SUCCESS;
	}
	if (opt_version)
	{
		g_print("lattice %s (%s)\n", lattice_get_version(), lattice_get_git_sha());
		return EXIT_SUCCESS;
	}
	if (opt_generate)
	{
		g_print("%s", lattice_config_get_default_yaml());
		return EXIT_SUCCESS;
	}

	config = lattice_config_load(opt_config, &error);
	if (config == NULL)
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	warnings = lattice_config_get_warnings(config);
	for (i = 0; i < warnings->len; i++)
		g_printerr("lattice: config: %s\n", (const gchar *)g_ptr_array_index(warnings, i));
	/* logging.level and logging.file (the library's writer) */
	if (!lattice_log_setup(config, &error))
	{
		g_printerr("lattice: %s\n", error->message);
		g_clear_error(&error);
	}

	app = lattice_app_new(config);
	register_builtin_backends(app);

	if (opt_list_themes)
	{
		g_autoptr(GListModel) themes = lattice_app_list_themes(app);
		const gchar *active = lattice_theme_get_nick(lattice_app_get_theme(app));

		for (i = 0; i < g_list_model_get_n_items(themes); i++)
		{
			g_autoptr(LatticeTheme) t = g_list_model_get_item(themes, i);

			g_print("%-20s %s%s\n", lattice_theme_get_nick(t), lattice_theme_get_label(t),
			        g_strcmp0(lattice_theme_get_nick(t), active) == 0 ? "  (active)" : "");
		}
		return EXIT_SUCCESS;
	}
	if (opt_list_plugins)
		return list_plugins(app);
	if (opt_list_backends)
	{
		g_autoptr(GPtrArray) all = lattice_backend_registry_list(lattice_app_get_backends(app));

		for (i = 0; i < all->len; i++)
		{
			LatticeBackend *b = g_ptr_array_index(all, i);
			g_autoptr(GError) why = NULL;
			gboolean ok = lattice_backend_is_available(b, &why);

			if (ok)
				g_print("%-6s %s\n", lattice_backend_get_name(b), lattice_backend_get_description(b));
			else
				g_print("%-6s %s  [unavailable: %s]\n", lattice_backend_get_name(b),
				        lattice_backend_get_description(b), why->message);
		}
		return EXIT_SUCCESS;
	}

	/* the library decides (--demo or LATTICE_DEMO=1) and signs in */
	if (lattice_app_wants_demo(app, opt_demo))
		lattice_app_activate_demo(app);

	backend = lattice_app_select_backend(app, opt_backend, &notice, &error);
	if (backend == NULL)
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (notice != NULL)
		g_printerr("lattice: %s\n", notice);
	return lattice_backend_run(backend, app, argc, argv);
}
