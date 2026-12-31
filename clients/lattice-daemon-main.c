/* lattice-daemon-main.c - `lattice daemon ...`
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Runs the lattice daemon and controls a running one.  The daemon itself,
 * its socket and its tray icon are liblattice's (LatticeDaemon,
 * LatticeTray); this has the main loop, the signals and the command line.
 */

#include <lattice.h>
#include "clients.h"

#ifndef G_OS_WIN32
#include <glib-unix.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

/* run_daemon(): start again once everything is let go */
#define DAEMON_RESTART (-1)

static gchar    *opt_config = NULL;
static gboolean  opt_json = FALSE;
static gboolean  opt_license = FALSE;

static GOptionEntry entries[] = {
	{ "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config,
	  "Read configuration from PATH instead of searching", "PATH" },
	{ "json", 'j', 0, G_OPTION_ARG_NONE, &opt_json, "status: print the daemon's answer as JSON", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

static const gchar description[] =
	"Commands:\n"
	"  run       Run the daemon in this terminal (Ctrl+C stops it)\n"
	"  start     Start it in the background; does nothing when it runs\n"
	"  stop      Stop it: clients go offline, the tray icon goes away\n"
	"  restart   Stop it and start it again; clients connect again by themselves\n"
	"  status    Say whether it runs, its accounts and its clients\n"
	"\n"
	"Examples:\n"
	"  lattice daemon status                 Is it running?\n"
	"  lattice daemon status --json | yq .clients\n"
	"                                        The connected clients, for a script\n"
	"  lattice daemon restart                After an update\n"
	"  lattice daemon run -c ~/alt.yaml      Another configuration, in the foreground\n"
	"\n"
	"The window and the terminal start the daemon themselves (daemon.enabled).\n";

/* What the running daemon needs. */
typedef struct
{
	GMainLoop     *loop;
	LatticeDaemon *daemon;
	LatticeTray   *tray;
	gboolean       restart;
} Run;

/* This program's file as the system names it, or NULL. */
static gchar *
system_program_path(void)
{
#ifdef __APPLE__
	/* there is no /proc; dyld knows the path the program was started by */
	g_autofree gchar *path = NULL;
	guint32 size = 0;

	/* the first call only says how long the path is */
	(void)_NSGetExecutablePath(NULL, &size);
	path = g_malloc0((gsize)size + 1);
	if (_NSGetExecutablePath(path, &size) != 0)
		return NULL;
	/* absolute, because the daemon has another working directory; links
	 * stay, so Homebrew's still leads to the program after an update */
	return g_canonicalize_filename(path, NULL);
#else
	gchar *path = g_file_read_link("/proc/self/exe", NULL);

	/* an update replaced the file while it ran */
	if (path != NULL && g_str_has_suffix(path, " (deleted)"))
		path[strlen(path) - strlen(" (deleted)")] = '\0';
	return path;
#endif
}

/* This program's file, also after an update replaced it while it ran;
 * else its name, for PATH. */
static gchar *
program_path(void)
{
	gchar *path = lattice_relocate_get_program();

	if (path != NULL)
		return path;
	path = system_program_path();

	if (path != NULL && g_file_test(path, G_FILE_TEST_IS_EXECUTABLE))
		return path;
	g_free(path);
	return g_strdup("lattice");
}

/*
 * lattice_daemon_command:
 *
 * The command that runs a daemon with the configuration at @config (NULL
 * for the usual one), for lattice_daemon_client_attach().
 */
gchar **
lattice_daemon_command(
	const gchar *config
){
	GStrvBuilder *builder = g_strv_builder_new();
	g_autofree gchar *program = program_path();
	gchar **argv;

	g_strv_builder_add_many(builder, program, "daemon", "run", NULL);
	if (config != NULL)
	{
		/* the daemon has another working directory */
		g_autofree gchar *full = g_canonicalize_filename(config, NULL);

		g_strv_builder_add_many(builder, "--config", full, NULL);
	}
	argv = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return argv;
}

/* ── running ─────────────────────────────────────────────────────────── */

static gboolean
on_signal(
	gpointer user_data
){
	g_main_loop_quit(((Run *)user_data)->loop);
	return G_SOURCE_CONTINUE;
}

static void
on_stop_requested(
	LatticeDaemon *daemon,
	gboolean       restart,
	gpointer       user_data
){
	Run *run = user_data;

	(void)daemon;
	run->restart = restart;
	g_main_loop_quit(run->loop);
}

/* Nobody has a window: start one.  It connects like any other client. */
static void
on_open_window(
	LatticeDaemon *daemon,
	const gchar   *token,
	gpointer       user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) env = g_get_environ();

	(void)daemon;
	(void)user_data;
	g_ptr_array_add(argv, program_path());
	if (opt_config != NULL)
	{
		g_ptr_array_add(argv, g_strdup("--config"));
		g_ptr_array_add(argv, g_canonicalize_filename(opt_config, NULL));
	}
	g_ptr_array_add(argv, NULL);
	if (token != NULL)
		env = g_environ_setenv(env, "XDG_ACTIVATION_TOKEN", token, TRUE);
	if (!g_spawn_async(NULL, (gchar **)argv->pdata, env, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error))
		g_warning("could not start a window: %s", error->message);
}

static void
on_tray_show(
	LatticeTray *tray,
	const gchar *token,
	gpointer     user_data
){
	(void)tray;
	lattice_daemon_present(((Run *)user_data)->daemon, NULL, NULL, token);
}

static void
on_tray_stop(
	LatticeTray *tray,
	gpointer     user_data
){
	(void)tray;
	g_main_loop_quit(((Run *)user_data)->loop);
}

static void
on_tray_restart(
	LatticeTray *tray,
	gpointer     user_data
){
	Run *run = user_data;

	(void)tray;
	run->restart = TRUE;
	g_main_loop_quit(run->loop);
}

/* The dot on the icon follows the count (which needs ui.tray). */
static void
on_tray_count(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeTray *tray = LATTICE_TRAY(object);

	(void)pspec;
	(void)user_data;
	lattice_tray_set_icon(tray, lattice_tray_draw_icon(*lattice_tray_get_count_label(tray) != '\0'));
}

static int
run_daemon(
	LatticeApp      *app,
	LatticeInstance *instance
){
	g_autoptr(GDBusConnection) bus = NULL;
	g_autoptr(GError) error = NULL;
	Run run = { 0 };
	guint terminate;
	guint interrupt;

	/* one daemon per store, and none beside a lattice --standalone; a
	 * daemon that is just stopping (restart) gets a moment */
	if (!lattice_instance_lock(instance, 5000, &error))
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	run.loop = g_main_loop_new(NULL, FALSE);
	run.daemon = lattice_daemon_new(app);
	g_signal_connect(run.daemon, "stop-requested", G_CALLBACK(on_stop_requested), &run);
	g_signal_connect(run.daemon, "open-window", G_CALLBACK(on_open_window), &run);
	if (!lattice_daemon_start(run.daemon, &error))
	{
		g_printerr("lattice: %s\n", error->message);
		g_object_unref(run.daemon);
		g_main_loop_unref(run.loop);
		return EXIT_FAILURE;
	}
	terminate = g_unix_signal_add(SIGTERM, on_signal, &run);
	interrupt = g_unix_signal_add(SIGINT, on_signal, &run);
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (bus != NULL)
	{
		/* the daemon outlives a bus that goes, and says so in its log */
		g_dbus_connection_set_exit_on_close(bus, FALSE);
		run.tray = lattice_tray_new_for_daemon(app, bus);
		g_signal_connect(run.tray, "show-window", G_CALLBACK(on_tray_show), &run);
		g_signal_connect(run.tray, "quit", G_CALLBACK(on_tray_stop), &run);
		g_signal_connect(run.tray, "restart", G_CALLBACK(on_tray_restart), &run);
		g_signal_connect(run.tray, "notify::count-label", G_CALLBACK(on_tray_count), NULL);
	}
	g_main_loop_run(run.loop);

	/* the icon first: what it offers is over */
	g_clear_object(&run.tray);
	if (bus != NULL)
		g_dbus_connection_flush_sync(bus, NULL, NULL);
	lattice_daemon_shutdown(run.daemon);
	g_source_remove(terminate);
	g_source_remove(interrupt);
	g_object_unref(run.daemon);
	g_main_loop_unref(run.loop);
	return run.restart ? DAEMON_RESTART : EXIT_SUCCESS;
}

/* ── controlling a running one ───────────────────────────────────────── */

static int
print_status(
	const gchar *data_dir
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *answer = lattice_daemon_client_call_sync(data_dir, "daemon.status", NULL, &error);
	g_autofree gchar *text = NULL;

	if (answer == NULL)
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND))
			g_print("%s\n", opt_json ? "{\"running\":false}" : "not running");
		else
			g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (opt_json)
	{
		g_print("%s\n", answer);
		return EXIT_SUCCESS;
	}
	text = lattice_daemon_client_describe_status(answer);
	g_print("%s", text);
	return EXIT_SUCCESS;
}

static int
start_daemon(
	LatticeApp *app
){
	g_autoptr(LatticeDaemonClient) client = NULL;
	g_auto(GStrv) command = lattice_daemon_command(opt_config);
	g_autoptr(GError) error = NULL;

	client = lattice_daemon_client_attach(app, "cli", LATTICE_DAEMON_CLIENT_START, (const gchar * const *)command,
	                                      &error);
	if (client == NULL)
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

static int
stop_daemon(
	const gchar *data_dir,
	gboolean     restart
){
	g_autoptr(GError) error = NULL;

	if (lattice_daemon_client_stop_sync(data_dir, restart, &error))
		return EXIT_SUCCESS;
	g_printerr("lattice: %s\n", error->message);
	return EXIT_FAILURE;
}

/*
 * lattice_daemon_main:
 *
 * `lattice daemon ...`: @argv from "daemon" on.
 */
int
lattice_daemon_main(
	int    argc,
	char **argv
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = NULL;
	const gchar *data_dir;
	const gchar *command;
	int status;

	g_set_prgname("lattice daemon");
	ctx = g_option_context_new("run|start|stop|restart|status");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_summary(ctx, "The lattice daemon has the accounts; windows, terminals and other programs "
	                                  "are its clients.");
	g_option_context_set_description(ctx, description);
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (opt_license)
	{
		g_print("AGPL-3.0-or-later; see lattice --license\n");
		return EXIT_SUCCESS;
	}
	if (argc != 2)
	{
		g_autofree gchar *help = g_option_context_get_help(ctx, TRUE, NULL);

		g_printerr("%s", help);
		return EXIT_FAILURE;
	}
	command = argv[1];
	config = lattice_config_load(opt_config, &error);
	if (config == NULL)
	{
		g_printerr("lattice: %s\n", error->message);
		return EXIT_FAILURE;
	}
	{
		/* before the app, so the lock outlives everything it still writes
		 * as it goes (cleanups run in reverse order) */
		g_autoptr(LatticeInstance) instance = NULL;
		g_autoptr(LatticeApp) app = NULL;

		if (strcmp(command, "run") == 0 && !lattice_log_setup(config, &error))
		{
			g_printerr("lattice: %s\n", error->message);
			g_clear_error(&error);
		}
		app = lattice_app_new(config);
		data_dir = lattice_account_manager_get_data_dir(lattice_app_get_accounts(app));
		if (strcmp(command, "run") == 0)
		{
			instance = lattice_instance_new(data_dir);
			status = run_daemon(app, instance);
			lattice_plugin_manager_flush_storage(lattice_app_get_plugins(app));
			lattice_io_flush();
			lattice_log_flush();
		}
		else if (strcmp(command, "status") == 0)
			status = print_status(data_dir);
		else if (strcmp(command, "start") == 0)
			status = start_daemon(app);
		else if (strcmp(command, "stop") == 0 || strcmp(command, "restart") == 0)
			status = stop_daemon(data_dir, strcmp(command, "restart") == 0);
		else
		{
			g_printerr("lattice: no command \"%s\"; run lattice daemon --help\n", command);
			status = EXIT_FAILURE;
		}
	}
	if (status == DAEMON_RESTART)
	{
		g_auto(GStrv) again = lattice_daemon_command(opt_config);

		/* everything is written and the lock is gone with the app: this
		 * process becomes the new daemon, so whoever watches it (systemd)
		 * sees one that never ended */
		execvp(again[0], again);
		g_printerr("lattice: could not start again\n");
		return EXIT_FAILURE;
	}
	return status;
}

#else /* G_OS_WIN32 */

/* No daemon there: its socket could not tell the user's own programs from
 * another user's (lattice_ipc_link_check_peer()).  A window has the
 * accounts itself. */
gchar **
lattice_daemon_command(
	const gchar *config
){
	(void)config;
	return g_new0(gchar *, 1);
}

int
lattice_daemon_main(
	int    argc,
	char **argv
){
	(void)argc;
	(void)argv;
	g_printerr("lattice: there is no daemon on Windows; start lattice itself\n");
	return 1;
}

#endif
