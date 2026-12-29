/* test-daemon-start.c - `lattice daemon start` finds its own program
 *
 * Copyright (C) 2026 Dan Michael
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The real binary (LATTICE_TEST_BIN), started by its path with no
 * `lattice` on PATH, as from a build directory or an application bundle:
 * the daemon it starts must be that file.  When the system's name for the
 * running program is not used, the start fails with "Failed to execute
 * child process "lattice"".
 */

#include <lattice.h>
#include <glib/gstdio.h>

#include <unistd.h>

typedef struct
{
	gchar *dir;     /* everything of this run */
	gchar *path;    /* an empty directory: the whole PATH */
	gchar *config;
} Run;

/* Runs `@program daemon @command`; its exit status, output in @out. */
static gint
run_daemon_command(
	Run          *run,
	const gchar  *program,
	const gchar  *cwd,
	const gchar  *command,
	gchar       **out
){
	const gchar *argv[] = { program, "daemon", command, "--config", run->config, NULL };
	g_auto(GStrv) env = g_environ_setenv(g_get_environ(), "PATH", run->path, TRUE);
	g_autofree gchar *text = NULL;
	g_autofree gchar *problem = NULL;
	g_autoptr(GError) error = NULL;
	gint status = 0;

	g_spawn_sync(cwd, (gchar **)argv, env, G_SPAWN_DEFAULT, NULL, NULL, &text, &problem, &status, &error);
	g_assert_no_error(error);
	if (problem != NULL && *problem != '\0')
		g_test_message("%s: %s", command, g_strstrip(problem));
	if (out != NULL)
		*out = g_steal_pointer(&text);
	return status;
}

static void
run_init(
	Run *run
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *program = NULL;

	run->dir = g_dir_make_tmp("lattice-start-XXXXXX", &error);
	g_assert_no_error(error);
	run->path = g_build_filename(run->dir, "empty", NULL);
	g_assert_cmpint(g_mkdir(run->path, 0700), ==, 0);
	program = g_build_filename(run->path, "lattice", NULL);
	g_assert_false(g_file_test(program, G_FILE_TEST_EXISTS));
	run->config = g_build_filename(run->dir, "config.yaml", NULL);
	g_assert_true(g_file_set_contents(run->config, "security:\n  secret_backend: passphrase\n", -1, NULL));
}

static void
run_clear(
	Run *run
){
	g_unlink(run->config);
	g_rmdir(run->path);
	g_rmdir(run->dir);
	g_free(run->config);
	g_free(run->path);
	g_free(run->dir);
}

/* start, is it there?, stop, is it gone? */
static void
check_start(
	const gchar *program,
	const gchar *cwd
){
	Run run;
	g_autofree gchar *status = NULL;
	gint started;
	gint running;
	gint stopped;

	run_init(&run);
	started = run_daemon_command(&run, program, cwd, "start", NULL);
	running = run_daemon_command(&run, program, cwd, "status", &status);
	/* stopped before anything is asserted: no daemon outlives the test */
	stopped = run_daemon_command(&run, program, cwd, "stop", NULL);
	g_test_message("status: %s", status);
	g_assert_cmpint(started, ==, 0);
	g_assert_cmpint(running, ==, 0);
	g_assert_cmpint(stopped, ==, 0);
	run_clear(&run);
}

static void
test_start_absolute(void)
{
	check_start(LATTICE_TEST_BIN, NULL);
}

/* ./lattice from its directory: the daemon has another working directory */
static void
test_start_relative(void)
{
	g_autofree gchar *dir = g_path_get_dirname(LATTICE_TEST_BIN);

	check_start("./lattice", dir);
}

/* through a link of another name */
static void
test_start_link(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-link-XXXXXX", &error);
	g_autofree gchar *link = NULL;

	g_assert_no_error(error);
	link = g_build_filename(dir, "my-client", NULL);
	g_assert_cmpint(symlink(LATTICE_TEST_BIN, link), ==, 0);
	check_start(link, NULL);
	g_unlink(link);
	g_rmdir(dir);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/daemon-start/absolute", test_start_absolute);
	g_test_add_func("/daemon-start/relative", test_start_relative);
	g_test_add_func("/daemon-start/link", test_start_link);
	return g_test_run();
}
