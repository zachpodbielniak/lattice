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
#include <string.h>
#include <fcntl.h>
#ifdef G_OS_WIN32
#include <stdio.h>
#include <windows.h>
#else
#include <termios.h>
#endif
#include <unistd.h>

#include "clients.h"
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && TARGET_OS_IPHONE
#include <libreios-tls.h>
#endif
#ifdef __ANDROID__
#include <libredroid-dirs.h>
#include <libredroid-timezone.h>
#include <libredroid-tls.h>
#endif
#ifdef LATTICE_HAVE_GST
#include "lattice-voice-client.h"
#endif

static gchar    *opt_backend = NULL;
static gchar    *opt_config = NULL;
static gboolean  opt_generate = FALSE;
static gboolean  opt_list_backends = FALSE;
static gboolean  opt_list_themes = FALSE;
static gboolean  opt_list_plugins = FALSE;
static gboolean  opt_version = FALSE;
static gboolean  opt_license = FALSE;
static gboolean  opt_demo = FALSE;
static gchar    *opt_query = NULL;
static gchar    *opt_format = NULL;
static gboolean  opt_describe = FALSE;
static gboolean  opt_standalone = FALSE;
static gboolean  opt_lrg = FALSE;
static gchar    *opt_lrg_mode = NULL;

static gboolean
on_lrg_option(
	const gchar  *name,
	const gchar  *value,
	gpointer      data,
	GError      **error
);

static GOptionEntry entries[] = {
	{ "backend", 'b', 0, G_OPTION_ARG_STRING, &opt_backend,
	  "Frontend to run: gtk4 (alias gtk), tui, web (alias htmx) or libregnum (alias lrg)", "NAME" },
	{ "lrg", 0, G_OPTION_FLAG_OPTIONAL_ARG, G_OPTION_ARG_CALLBACK, (gpointer)on_lrg_option,
	  "Same as --backend libregnum. MODE is 2d (the default); 3d, 3dvr and vr are reserved", "MODE" },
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
	{ "standalone", 0, 0, G_OPTION_ARG_NONE, &opt_standalone,
	  "Open the accounts here instead of being a client of the daemon (see lattice daemon --help)", NULL },
	{ "query", 'q', 0, G_OPTION_ARG_STRING, &opt_query,
	  "Search history with LQL (or quick-search words), print the result and exit; reads the local search "
	  "index without signing in or syncing", "QUERY" },
	{ "format", 'f', 0, G_OPTION_ARG_STRING, &opt_format,
	  "How --query prints: text (default), csv, json or chart", "FORMAT" },
	{ "describe-query", 0, 0, G_OPTION_ARG_NONE, &opt_describe,
	  "List what --query can read (sources, columns) and its functions, and exit", NULL },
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
	"  lattice daemon status                 The background daemon: run, start, stop, restart, status\n"
	"  lattice --standalone                  Without the daemon, one program at a time\n"
	"  lattice --lrg                         The libregnum frontend (a build with LRG_BACKEND=1)\n"
	"  lattice --lrg 2d --demo               The same, naming the mode, on the demo account\n"
	"  LATTICE_DEMO=1 lattice                The same demo, chosen from the environment\n"
	"  lattice -q 'from:alice has:image since:30d'\n"
	"                                        Search your history from the shell\n"
	"  lattice -q 'attachments | summarize total = sum(size), by: {kind}' -f csv\n"
	"                                        Storage by attachment kind, as CSV\n"
	"  lattice --demo -q 'messages | summarize n = count(), by: {room} | chart hbar' -f chart\n"
	"                                        A chart of the demo's busiest rooms\n"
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

/* `--lrg` or `--lrg MODE` (also `--lrg=MODE`): only kept here */
static gboolean
on_lrg_option(
	const gchar  *name,
	const gchar  *value,
	gpointer      data,
	GError      **error
){
	(void)name;
	(void)data;
	(void)error;
	opt_lrg = TRUE;
	g_free(opt_lrg_mode);
	opt_lrg_mode = g_strdup(value != NULL ? value : "2d");
	return TRUE;
}

/* Whether @name is the libregnum frontend, in a build with or without it. */
static gboolean
names_lrg(
	const gchar *name
){
	return name != NULL && (g_ascii_strcasecmp(name, "libregnum") == 0 || g_ascii_strcasecmp(name, "lrg") == 0);
}

/*
 * resolve_lrg:
 *
 * Turns --lrg into --backend libregnum, and refuses what cannot work with
 * a reason: a mode that is reserved or unknown, another frontend asked for
 * at the same time, and a build without the frontend.
 */
static gboolean
resolve_lrg(
	LatticeApp *app
){
	static const gchar *reserved[] = { "3d", "3dvr", "vr" };
	const gchar *env = g_getenv("LATTICE_BACKEND");
	g_autofree gchar *configured = lattice_config_get_string(lattice_app_get_config(app), "ui.backend");
	const gchar *asked;
	guint i;

	if (opt_lrg)
	{
		for (i = 0; i < G_N_ELEMENTS(reserved); i++)
			if (g_ascii_strcasecmp(opt_lrg_mode, reserved[i]) == 0)
			{
				g_printerr("lattice: --lrg %s is reserved for a later version; use --lrg or --lrg 2d\n",
				           reserved[i]);
				return FALSE;
			}
		if (g_ascii_strcasecmp(opt_lrg_mode, "2d") != 0)
		{
			g_printerr("lattice: unknown --lrg mode \"%s\"; it is 2d (3d, 3dvr and vr are reserved)\n",
			           opt_lrg_mode);
			return FALSE;
		}
		if (opt_backend != NULL && !names_lrg(opt_backend))
		{
			g_printerr("lattice: --lrg and --backend %s ask for two frontends; give one of them\n", opt_backend);
			return FALSE;
		}
		g_free(opt_backend);
		opt_backend = g_strdup("libregnum");
	}
	/* wherever it was asked for, in the order the library asks */
	asked = opt_backend != NULL && *opt_backend != '\0' ? opt_backend : env != NULL && *env != '\0' ? env : configured;
	if (names_lrg(asked) && lattice_backend_registry_lookup(lattice_app_get_backends(app), asked) == NULL)
	{
		g_printerr("lattice: this build has no libregnum frontend; build it with: make LRG_BACKEND=1\n");
		return FALSE;
	}
	return TRUE;
}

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
		/* what files and network reach, as the consent dialog shows it */
		{
			static const gchar *scoped[] = { "files", "network" };
			guint k;

			for (k = 0; k < G_N_ELEMENTS(scoped); k++)
			{
				g_auto(GStrv) scope = lattice_plugin_get_capability_scope(p, scoped[k]);
				guint j;

				for (j = 0; scope != NULL && scope[j] != NULL; j++)
					g_print("    %s: %s\n", scoped[k], scope[j]);
			}
		}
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

/* ── the passphrase on the terminal (lattice --query) ─────────────────── */

/*
 * LatticeCliPrompt:
 *
 * With the passphrase secret store, `lattice --query` asks for the
 * passphrase on the controlling terminal (/dev/tty, echo off), never on
 * the command line or from the environment.  It never creates a store.
 */
#define LATTICE_TYPE_CLI_PROMPT (lattice_cli_prompt_get_type ())
G_DECLARE_FINAL_TYPE(LatticeCliPrompt, lattice_cli_prompt, LATTICE, CLI_PROMPT, GObject)

struct _LatticeCliPrompt
{
	GObject parent_instance;
};

static void lattice_cli_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeCliPrompt, lattice_cli_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, lattice_cli_prompt_iface_init))

static void
lattice_cli_prompt_class_init(
	LatticeCliPromptClass *klass
){
	(void)klass;
}

static void
lattice_cli_prompt_init(
	LatticeCliPrompt *self
){
	(void)self;
}

/* Reads one line from the terminal without echo; NULL without a terminal. */
#ifdef G_OS_WIN32
static gchar *
read_tty_secret(
	const gchar *title
){
	HANDLE in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
	                        OPEN_EXISTING, 0, NULL);
	wchar_t buffer[1024];
	DWORD mode = 0;
	DWORD len = 0;
	gchar *secret = NULL;

	if (in == INVALID_HANDLE_VALUE)
		return NULL;
	if (GetConsoleMode(in, &mode) && SetConsoleMode(in, ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT))
	{
		g_printerr("%s: ", title);
		if (ReadConsoleW(in, buffer, G_N_ELEMENTS(buffer) - 1, &len, NULL))
		{
			while (len > 0 && (buffer[len - 1] == L'\n' || buffer[len - 1] == L'\r'))
				len--;
			secret = g_utf16_to_utf8(buffer, (glong)len, NULL, NULL, NULL);
		}
		/* the stack copy goes at once */
		SecureZeroMemory(buffer, sizeof(buffer));
		SetConsoleMode(in, mode);
		g_printerr("\n");
	}
	CloseHandle(in);
	return secret;
}

/* lattice.exe is a program with a window, so a terminal it is started in
 * does not give it its output: ask for it (--version, --list-themes). */
static void
use_parent_console(void)
{
	HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);

	if ((out != NULL && out != INVALID_HANDLE_VALUE) || !AttachConsole(ATTACH_PARENT_PROCESS))
		return;
	SetConsoleOutputCP(CP_UTF8);
	(void)!freopen("CONOUT$", "w", stdout);
	(void)!freopen("CONOUT$", "w", stderr);
}
#else
static gchar *
read_tty_secret(
	const gchar *title
){
	struct termios old;
	struct termios quiet;
	gchar buffer[1024];
	gsize len = 0;
	gchar c;
	gint fd;

	fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	if (tcgetattr(fd, &old) != 0)
	{
		close(fd);
		return NULL;
	}
	quiet = old;
	quiet.c_lflag &= ~(tcflag_t)ECHO;
	(void)!write(fd, title, strlen(title));
	(void)!write(fd, ": ", 2);
	tcsetattr(fd, TCSAFLUSH, &quiet);
	while (len + 1 < sizeof(buffer) && read(fd, &c, 1) == 1 && c != '\n' && c != '\r')
		buffer[len++] = c;
	buffer[len] = '\0';
	tcsetattr(fd, TCSAFLUSH, &old);
	(void)!write(fd, "\n", 1);
	close(fd);
	{
		gchar *secret = g_strdup(buffer);

		/* the stack copy goes at once */
		memset(buffer, 0, sizeof(buffer));
		return secret;
	}
}
#endif

static void
prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *detail,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(prompt, cancellable, callback, user_data);
	gchar *secret;

	(void)detail;
	if (create)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                        "no accounts yet: start lattice once to sign in");
		return;
	}
	secret = read_tty_secret(title);
	if (secret == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the passphrase is asked on a terminal, and there is none");
		return;
	}
	g_task_return_pointer(task, secret, (GDestroyNotify)lattice_secret_free);
}

static gchar *
prompt_ask_finish(
	LatticeSecretPrompt *prompt,
	GAsyncResult        *result,
	GError             **error
){
	(void)prompt;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lattice_cli_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = prompt_ask_async;
	iface->ask_passphrase_finish = prompt_ask_finish;
}

/* Waits for the accounts to open read-only (lattice --query). */
static void
on_accounts_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError **error = user_data;

	if (!lattice_account_manager_load_finish(LATTICE_ACCOUNT_MANAGER(source), result, error) && *error == NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "could not open the accounts");
	g_object_set_data(source, "lattice-cli-done", GINT_TO_POINTER(1));
}

/*
 * may_run:
 *
 * Every frontend but the window takes the store here, before anything of
 * the accounts is opened (lattice_instance_lock(): two copies of one
 * Matrix device would encrypt with the same keys).  The window takes it
 * itself, after asking a running window to show (LatticeInstance on the
 * session bus).  The demo opens no store.  @instance keeps the lock until
 * main() ends, after the store was flushed.
 */
static gboolean
may_run(
	LatticeApp       *app,
	LatticeBackend   *backend,
	LatticeInstance **instance
){
	g_autoptr(GError) error = NULL;

	if (lattice_app_get_demo(app) || lattice_app_get_daemon_client(app) != NULL ||
	    g_strcmp0(lattice_backend_get_name(backend), "gtk4") == 0)
		return TRUE;
	*instance = lattice_instance_new(lattice_account_manager_get_data_dir(lattice_app_get_accounts(app)));
	if (lattice_instance_lock(*instance, 0, &error))
		return TRUE;
	g_printerr("lattice: %s\n", error->message);
	return FALSE;
}

/*
 * attach:
 *
 * Makes @app a client of the daemon, starting one when none runs
 * (daemon.enabled, unless --standalone).  FALSE: do not go on.
 */
static gboolean
attach(
	LatticeApp           *app,
	LatticeBackend       *backend,
	LatticeDaemonClient **client
){
	const gchar *name = lattice_backend_get_name(backend);
	g_auto(GStrv) command = NULL;
	g_autoptr(GError) error = NULL;

#if defined(__ANDROID__) || defined(G_OS_WIN32) || (defined(__APPLE__) && TARGET_OS_IPHONE)
	/* Android: an app cannot start a program that outlives it (iOS: none at
	 * all).  Windows: there is no daemon (lattice-daemon-main.c) */
	opt_standalone = TRUE;
#endif
	/* the smoke test signs in by itself, with secrets in memory only */
	if (opt_standalone || lattice_app_get_demo(app) || g_getenv("LATTICE_GUI_SMOKE") != NULL ||
	    !lattice_config_get_boolean(lattice_app_get_config(app), "daemon.enabled"))
		return TRUE;
	command = lattice_daemon_command(opt_config);
	*client = lattice_daemon_client_attach(app, name, LATTICE_DAEMON_CLIENT_START |
	                                       (strcmp(name, "gtk4") == 0 || strcmp(name, "libregnum") == 0
	                                        ? LATTICE_DAEMON_CLIENT_WINDOW : LATTICE_DAEMON_CLIENT_NONE),
	                                       (const gchar * const *)command, &error);
	if (*client != NULL)
		return TRUE;
	g_printerr("lattice: %s\n", error->message);
	return FALSE;
}

/*
 * run_query:
 *
 * `--query`: liblattice opens the accounts read-only (or the demo) and
 * runs the query; this prints the result as asked.
 */
static int
run_query(
	LatticeApp *app,
	gboolean    demo
){
	g_autoptr(LatticeQueryResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *query = NULL;
	g_autofree gchar *out = NULL;
	const gchar *format = opt_format != NULL ? opt_format : "text";

	if (g_strcmp0(format, "text") != 0 && g_strcmp0(format, "csv") != 0 && g_strcmp0(format, "json") != 0 &&
	    g_strcmp0(format, "chart") != 0)
	{
		g_printerr("lattice: --format is text, csv, json or chart\n");
		return EXIT_FAILURE;
	}
	if (!demo)
	{
		LatticeAccountManager *manager = lattice_app_get_accounts(app);
		g_autoptr(LatticeCliPrompt) prompt = g_object_new(LATTICE_TYPE_CLI_PROMPT, NULL);

		lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(prompt));
		lattice_account_manager_set_offline(manager, TRUE);
		lattice_account_manager_load_async(manager, NULL, on_accounts_opened, &error);
		while (g_object_get_data(G_OBJECT(manager), "lattice-cli-done") == NULL)
			g_main_context_iteration(NULL, TRUE);
		if (error != NULL)
		{
			g_printerr("lattice: %s\n", error->message);
			return EXIT_FAILURE;
		}
	}
	if (opt_describe)
	{
		out = lattice_query_engine_describe(lattice_app_get_query_engine(app));
		g_print("%s", out);
		return EXIT_SUCCESS;
	}
	query = lattice_query_quick_to_lql(opt_query, NULL, &error);
	if (query != NULL)
		result = lattice_query_engine_run_sync(lattice_app_get_query_engine(app), query, NULL, &error);
	if (result == NULL)
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (g_strcmp0(format, "csv") == 0)
		out = lattice_query_result_to_csv(result);
	else if (g_strcmp0(format, "json") == 0)
		out = lattice_query_result_to_json(result);
	else if (g_strcmp0(format, "chart") == 0)
	{
		const gchar *columns = g_getenv("COLUMNS");

		out = lattice_query_result_render_chart_text(result, columns != NULL ? (guint)atoi(columns) : 80, 0);
		if (out == NULL)
		{
			g_printerr("lattice: the query draws no chart: end it with | chart bar (or hbar, line), x: COLUMN, "
			           "y: COLUMN\n");
			return EXIT_FAILURE;
		}
	}
	else
		out = lattice_query_result_to_text(result);
	g_print("%s", out);
	if (g_strcmp0(format, "json") == 0)
		g_print("\n");
	if (lattice_query_result_get_warning(result) != NULL && g_strcmp0(format, "text") != 0)
		g_printerr("lattice: %s\n", lattice_query_result_get_warning(result));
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
#ifdef LATTICE_HAVE_LRG
	{
		g_autoptr(LatticeBackend) lrg = lattice_lrg_backend_new();

		g_clear_error(&error);
		if (!lattice_backend_registry_register(registry, lrg, &error))
			g_warning("%s", error->message);
	}
#endif
	(void)registry;
}

#ifdef __ANDROID__
static gpointer
wipe_leftovers(
	gpointer data
){
	lattice_file_wipe_private_dirs(*(gint64 *)data);
	return NULL;
}

/*
 * android_init:
 *
 * What the desktop gives a program and Android does not: directories
 * only lattice can read (before the first g_get_user_data_dir()), a list
 * of file types, the phone's time zone (GLib's local time is UTC without
 * it) and a TLS backend with the system's certificates.  Without the directories
 * nothing may be written, so that one ends the start; without the
 * certificates every connection fails by itself, and the demo still runs.
 */
static gboolean
android_init(void)
{
	static gint64 started;
	g_autoptr(GError) error = NULL;

	if (!libredroid_use_private_dirs(&error))
	{
		g_critical("no private directories: %s", error->message);
		return FALSE;
	}
	/* the list of file types in the app's own share/mime: GLib looks for it
	 * in the environment's directories until it is told to use its own */
	g_content_type_set_mime_dirs(NULL);
	if (!libredroid_use_phone_time_zone(&error))
	{
		g_warning("no time zone: %s", error->message);
		g_clear_error(&error);
	}
	if (!libredroid_tls_init(&error))
		g_warning("no TLS: %s", error->message);
	/* Android ends an app without a word: copies of the user's files the
	 * last one did not get to wipe go now */
	started = g_get_real_time();
	g_thread_unref(g_thread_new("lattice-leftovers", wipe_leftovers, &started));
	return TRUE;
}
#endif

#if defined(__APPLE__) && TARGET_OS_IPHONE
/*
 * ios_init:
 *
 * An iOS app cannot load GIO's TLS module, so it is linked and registered
 * here, with the certificates the app carries.  Without them every
 * connection fails by itself, and the demo still runs.  The directories are
 * the app's own, named in the environment by libreios.
 */
static void
ios_init(void)
{
	g_autoptr(GError) error = NULL;

	if (!libreios_tls_init(&error))
		g_warning("no TLS: %s", error->message);
}
#endif

/* The program; what it holds is freed when it returns. */
static int
run(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	/* declared before the app, so its lock outlives everything the app
	 * still writes as it goes (cleanups run in reverse order) */
	g_autoptr(LatticeInstance) instance = NULL;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(LatticeDaemonClient) client = NULL;
	g_autofree gchar *notice = NULL;
	LatticeBackend *backend;
	gint status;
	GPtrArray *warnings;
	guint i;

	/* macOS: this process may be there for one image (sandboxed) */
	if (lattice_media_run_loader(argc, argv, &status))
		return status;
#ifdef G_OS_WIN32
	use_parent_console();
#endif
	setlocale(LC_ALL, "");
#ifdef __ANDROID__
	if (!android_init())
		return EXIT_FAILURE;
#endif
#if defined(__APPLE__) && TARGET_OS_IPHONE
	ios_init();
#endif
	if (argc > 1 && strcmp(argv[1], "daemon") == 0)
		return lattice_daemon_main(argc - 1, argv + 1);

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
		/* what this build was made with (make AI=1, CALLS=1, LRG_BACKEND=1) */
		g_print("ai: %s\ncalls: %s\n", lattice_ai_is_supported() ? "yes" : "no",
		        lattice_call_is_supported() ? "yes" : "no");
#ifdef LATTICE_HAVE_LRG
		g_print("libregnum: yes\n");
#else
		g_print("libregnum: no\n");
#endif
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

	if (!resolve_lrg(app))
		return EXIT_FAILURE;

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
				g_print("%-10s %s\n", lattice_backend_get_name(b), lattice_backend_get_description(b));
			else
				g_print("%-10s %s  [unavailable: %s]\n", lattice_backend_get_name(b),
				        lattice_backend_get_description(b), why->message);
		}
		return EXIT_SUCCESS;
	}

	/* the library decides (--demo or LATTICE_DEMO=1) and signs in */
	if (lattice_app_wants_demo(app, opt_demo))
		lattice_app_activate_demo(app);
	if (opt_query != NULL || opt_describe)
	{
		if (opt_query == NULL)
			opt_query = g_strdup("");
		return run_query(app, lattice_app_get_demo(app));
	}

	backend = lattice_app_select_backend(app, opt_backend, &notice, &error);
	if (backend == NULL)
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (notice != NULL)
		g_printerr("lattice: %s\n", notice);
	if (!attach(app, backend, &client) || !may_run(app, backend, &instance))
		return EXIT_FAILURE;
	status = lattice_backend_run(backend, app, argc, argv);
	/* the frontend is gone: wait for the plugin storage writes still
	 * queued, so nothing a plugin stored is lost at exit */
	lattice_plugin_manager_flush_storage(lattice_app_get_plugins(app));
#ifdef LATTICE_HAVE_GST
	/* the microphone closed, recordings that were not sent wiped */
	lattice_voice_client_flush();
#endif
	lattice_io_flush();
	lattice_log_flush();
	return status;
}

/* how long the end waits for a slow disk; the window is gone by then */
#define CLOSE_TIMEOUT_MS (10000)

int
main(
	int   argc,
	char *argv[]
){
	int status;

	/* an AppImage: before there is another thread */
	lattice_relocate_init();
	status = run(argc, argv);
	/* the accounts' stores write and close on threads of their own */
	if (!lattice_account_manager_wait_closed(CLOSE_TIMEOUT_MS))
		g_printerr("lattice: ended before everything was written\n");
	return status;
}
