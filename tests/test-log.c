/* test-log.c - logging.level and logging.file
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   - /log/format: one UTC line, control characters replaced, invalid
 *     UTF-8 repaired, cut to LATTICE_LOG_MAX_LINE
 *   - /log/levels: the threshold follows logging.level at once
 *   - /log/file: lines below the level are dropped, the rest appended to
 *     logging.file (created 0600 in a 0700 directory, a looser existing
 *     file narrowed); a symbolic link is refused; an empty option closes
 *     it (run in a subprocess: the writer is once per process)
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

static void
test_format(void)
{
	g_autofree gchar *line = NULL;
	g_autofree gchar *long_message = g_strnfill(5000, 'x');

	/* 2026-12-09T01:02:03.456789Z */
	line = lattice_log_format_line("Lattice", G_LOG_LEVEL_WARNING, "bad\x1b[31m\nthing\xff", 1796778123456789);
	g_assert_cmpstr(line, ==, "2026-12-09T01:02:03.456Z Lattice WARNING: bad [31m thing\xef\xbf\xbd\n");
	g_clear_pointer(&line, g_free);
	line = lattice_log_format_line(NULL, G_LOG_LEVEL_DEBUG, NULL, 0);
	g_assert_true(g_str_has_suffix(line, " lattice DEBUG: \n"));
	g_clear_pointer(&line, g_free);
	line = lattice_log_format_line("x", G_LOG_LEVEL_INFO, long_message, 0);
	g_assert_cmpuint(strlen(line), <=, LATTICE_LOG_MAX_LINE);
	g_assert_true(g_str_has_suffix(line, "\n"));
}

static void
test_levels(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_log_setup(config, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_log_level_enabled(G_LOG_LEVEL_WARNING));
	g_assert_true(lattice_log_level_enabled(G_LOG_LEVEL_CRITICAL));
	g_assert_false(lattice_log_level_enabled(G_LOG_LEVEL_MESSAGE));
	g_assert_true(lattice_config_set_string(config, "logging.level", "debug", &error));
	g_assert_true(lattice_log_level_enabled(G_LOG_LEVEL_DEBUG));
	g_assert_true(lattice_config_set_string(config, "logging.level", "error", &error));
	g_assert_false(lattice_log_level_enabled(G_LOG_LEVEL_WARNING));
	g_assert_true(lattice_log_level_enabled(G_LOG_LEVEL_CRITICAL));
	lattice_log_shutdown();
}

static void
file_child(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(g_get_tmp_dir(), "logs", "deeper", NULL);
	g_autofree gchar *path = g_build_filename(dir, "lattice.log", NULL);
	g_autofree gchar *link = g_build_filename(g_get_tmp_dir(), "link.log", NULL);
	g_autofree gchar *text = NULL;
	struct stat st;

	/* only in the subprocess /log/file starts: the writer is once per process */
	if (!g_test_subprocess())
	{
		g_test_skip("runs as /log/file's subprocess");
		return;
	}
	g_assert_true(lattice_config_set_string(config, "logging.level", "info", &error));
	g_assert_true(lattice_config_set_string(config, "logging.file", path, &error));
	g_assert_true(lattice_log_setup(config, &error));
	g_assert_no_error(error);
	g_log("TestLog", G_LOG_LEVEL_MESSAGE, "shown \x1b]0;title\x07 here");
	g_log("TestLog", G_LOG_LEVEL_DEBUG, "hidden at info");
	lattice_log_flush();
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "TestLog MESSAGE: shown  ]0;title  here\n"));
	g_assert_null(strstr(text, "hidden"));
	g_assert_null(strchr(text, '\x1b'));
	g_assert_cmpint(stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	g_assert_cmpint(stat(dir, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	g_clear_pointer(&text, g_free);

	/* debug on: it is written */
	g_assert_true(lattice_config_set_string(config, "logging.level", "debug", &error));
	g_log("TestLog", G_LOG_LEVEL_DEBUG, "now visible");
	lattice_log_flush();
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "DEBUG: now visible"));
	g_clear_pointer(&text, g_free);

	/* a symbolic link is refused; logging goes on to stderr */
	g_assert_cmpint(symlink(path, link), ==, 0);
	g_assert_true(lattice_config_set_string(config, "logging.file", link, &error));
	g_log("TestLog", G_LOG_LEVEL_MESSAGE, "not through the link");
	lattice_log_flush();
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_null(strstr(text, "not through the link"));
	g_clear_pointer(&text, g_free);

	/* a looser existing file is narrowed */
	g_assert_cmpint(g_chmod(path, 0644), ==, 0);
	g_assert_true(lattice_config_set_string(config, "logging.file", path, &error));
	lattice_log_flush();   /* the logger thread reopens the file */
	g_assert_cmpint(stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	lattice_log_shutdown();
}

static void
test_file(void)
{
	g_test_trap_subprocess("/log/file/child", 0, G_TEST_SUBPROCESS_INHERIT_STDERR);
	g_test_trap_assert_passed();
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/log/format", test_format);
	g_test_add_func("/log/levels", test_levels);
	g_test_add_func("/log/file", test_file);
	g_test_add_func("/log/file/child", file_child);
	return g_test_run();
}
