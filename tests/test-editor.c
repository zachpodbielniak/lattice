/* test-editor.c - composer.editor: the external editor helper
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A fake editor (a shell script written by the test) stands in for the
 * real one: it records the modes of the draft and its directory, checks
 * it got the draft, rewrites it and leaves a swap file behind.
 *
 *   - /editor/argv: composer.editor, then $VISUAL, then $EDITOR, parsed
 *     like a shell would quote (never run through one); none set or an
 *     unparsable command are errors
 *   - /editor/sync and /editor/async: the draft reaches the editor in a
 *     0600 file inside a 0700 directory, the edited text comes back
 *     (without the editor's final newline), and the directory with
 *     every file the editor left is gone afterwards
 *   - /editor/failures: a failing editor, one that leaves binary or an
 *     oversized file, or no file: errors, and nothing left on disk
 *   - /editor/terminal-argv: composer.terminal, then $TERMINAL -e, then
 *     a known terminal on PATH; none is an error
 *   - /editor/terminal-fallback: an editor that fails at once without a
 *     terminal (mode "tty") runs again inside one (a fake terminal that
 *     sets FAKE_IN_TERMINAL) and the edit comes back; one that fails in
 *     the terminal too is an error; no terminal at all is an error that
 *     says so
 *   - /editor/draft-name: the draft is draft.org when the composer writes
 *     org, draft.md for Markdown, draft.txt when formatting is off, so the
 *     editor opens it in the right mode
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

static gchar *scratch;

/* A fake editor: `fake-editor MODE PATH`. */
static gchar *
fake_editor(void)
{
	g_autofree gchar *path = g_build_filename(scratch, "fake editor.sh", NULL);
	const gchar *script =
		"#!/bin/sh\n"
		"mode=\"$1\"; draft=\"$2\"; dir=$(dirname \"$draft\")\n"
		/* GNU's stat, else macOS's */
		"mode_of() { stat -c '%a' \"$1\" 2>/dev/null || stat -f '%Lp' \"$1\"; }\n"
		"mode_of \"$draft\" > \"$FAKE_EDITOR_LOG\"\n"
		"mode_of \"$dir\" >> \"$FAKE_EDITOR_LOG\"\n"
		"echo \"$dir\" >> \"$FAKE_EDITOR_LOG\"\n"
		"cat \"$draft\" >> \"$FAKE_EDITOR_LOG\"\n"
		"echo swap > \"$dir/.draft.md.swp\"\n"
		"case \"$mode\" in\n"
		"  ok) printf 'edited: %s\\n\\n' \"$(cat \"$draft\")\" > \"$draft\" ;;\n"
		"  fail) exit 3 ;;\n"
		"  binary) printf 'bad\\377\\376' > \"$draft\" ;;\n"
		"  huge) head -c 2000000 /dev/zero | tr '\\0' a > \"$draft\" ;;\n"
		"  gone) rm -f \"$draft\" ;;\n"
		"  name) basename \"$draft\" > \"$draft\" ;;\n"
		"  tty) [ -n \"$FAKE_IN_TERMINAL\" ] || exit 1\n"
		"       printf 'edited in a terminal: %s\\n' \"$(cat \"$draft\")\" > \"$draft\" ;;\n"
		"esac\n";

	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	return g_steal_pointer(&path);
}

/* A fake terminal: logs its arguments, drops -e, runs the rest inside
 * "a terminal" (FAKE_IN_TERMINAL=1). */
static gchar *
fake_terminal(void)
{
	g_autofree gchar *path = g_build_filename(scratch, "fake terminal.sh", NULL);
	const gchar *script =
		"#!/bin/sh\n"
		"echo \"$@\" >> \"$FAKE_TERMINAL_LOG\"\n"
		"[ \"$1\" = \"-e\" ] && shift\n"
		"FAKE_IN_TERMINAL=1 exec \"$@\"\n";

	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	return g_steal_pointer(&path);
}

static LatticeConfig *
config_with(
	const gchar *mode
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *editor = fake_editor();
	g_autofree gchar *quoted = g_shell_quote(editor);
	g_autofree gchar *command = g_strdup_printf("%s %s", quoted, mode);
	LatticeConfig *config = lattice_config_new();

	g_assert_true(lattice_config_set_string(config, "composer.editor", command, &error));
	g_assert_no_error(error);
	return config;
}

static gchar *
read_log(void)
{
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(g_getenv("FAKE_EDITOR_LOG"), &text, NULL, NULL));
	return text;
}

/* The editor's directory (third log line) must be gone. */
static void
assert_cleaned(void)
{
	g_autofree gchar *log = read_log();
	g_auto(GStrv) lines = g_strsplit(log, "\n", -1);

	g_autofree gchar *base = NULL;

	/* the draft is wiped on the I/O thread once the run is over */
	while (g_main_context_iteration(NULL, FALSE))
		;
	lattice_io_flush();
	g_assert_cmpuint(g_strv_length(lines), >=, 3);
	base = g_path_get_basename(lines[2]);
	g_assert_true(g_str_has_prefix(base, "lattice-edit-"));
	g_assert_false(g_file_test(lines[2], G_FILE_TEST_EXISTS));
}

static void
test_argv(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_auto(GStrv) argv = NULL;

	g_unsetenv("VISUAL");
	g_unsetenv("EDITOR");
	g_assert_null(lattice_editor_get_argv(config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	g_setenv("EDITOR", "nano -w", TRUE);
	argv = lattice_editor_get_argv(config, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(argv[0], ==, "nano");
	g_assert_cmpstr(argv[1], ==, "-w");
	g_clear_pointer(&argv, g_strfreev);

	g_setenv("VISUAL", "vim", TRUE);
	argv = lattice_editor_get_argv(config, &error);
	g_assert_cmpstr(argv[0], ==, "vim");
	g_assert_null(argv[1]);
	g_clear_pointer(&argv, g_strfreev);

	/* the option wins; quotes are honoured, shell syntax is just text */
	g_assert_true(lattice_config_set_string(config, "composer.editor", "'my editor' --wait ';rm' '$(x)'", &error));
	argv = lattice_editor_get_argv(config, &error);
	g_assert_cmpstr(argv[0], ==, "my editor");
	g_assert_cmpstr(argv[1], ==, "--wait");
	g_assert_cmpstr(argv[2], ==, ";rm");
	g_assert_cmpstr(argv[3], ==, "$(x)");
	g_clear_pointer(&argv, g_strfreev);

	g_assert_true(lattice_config_set_string(config, "composer.editor", "vim 'unterminated", &error));
	g_assert_null(lattice_editor_get_argv(config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_unsetenv("VISUAL");
	g_unsetenv("EDITOR");
}

static void
test_sync(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = config_with("ok");
	g_autofree gchar *text = NULL;
	g_autofree gchar *log = NULL;
	g_auto(GStrv) lines = NULL;

	text = lattice_editor_edit_sync(config, "a draft with \xc3\xa9", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(text, ==, "edited: a draft with \xc3\xa9");
	log = read_log();
	lines = g_strsplit(log, "\n", -1);
	g_assert_cmpstr(lines[0], ==, "600");
	g_assert_cmpstr(lines[1], ==, "700");
	g_assert_cmpstr(lines[3], ==, "a draft with \xc3\xa9");
	assert_cleaned();
}

static void
on_edited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	*(GAsyncResult **)user_data = g_object_ref(result);
}

static void
test_async(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = config_with("ok");
	g_autofree gchar *text = NULL;
	GAsyncResult *result = NULL;

	lattice_editor_edit_async(config, "", NULL, on_edited, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	text = lattice_editor_edit_finish(result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	g_assert_cmpstr(text, ==, "edited: ");
	assert_cleaned();
}

static void
test_failures(void)
{
	const gchar *modes[] = { "fail", "binary", "huge", "gone", NULL };
	const gint codes[] = { LATTICE_ERROR_FAILED, LATTICE_ERROR_INVALID, LATTICE_ERROR_TOO_LARGE,
	                       LATTICE_ERROR_NOT_FOUND };
	guint i;

	for (i = 0; modes[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeConfig) config = config_with(modes[i]);

		g_assert_null(lattice_editor_edit_sync(config, "secret draft", &error));
		g_assert_error(error, LATTICE_ERROR, codes[i]);
		assert_cleaned();
	}
	/* a program that does not exist */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeConfig) config = lattice_config_new();

		g_assert_true(lattice_config_set_string(config, "composer.editor", "/nonexistent/editor", &error));
		g_assert_null(lattice_editor_edit_sync(config, "x", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	}
}

static void
test_terminal_argv(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autofree gchar *saved_path = g_strdup(g_getenv("PATH"));
	g_autofree gchar *bin = g_build_filename(scratch, "bin", NULL);
	g_autofree gchar *xterm = g_build_filename(bin, "xterm", NULL);
	g_autofree gchar *gnome = g_build_filename(bin, "gnome-terminal", NULL);
	g_auto(GStrv) argv = NULL;

	/* nothing on PATH, nothing set */
	g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);
	g_setenv("PATH", bin, TRUE);
	g_unsetenv("TERMINAL");
	g_assert_null(lattice_editor_get_terminal_argv(config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* the first known terminal on PATH, with what it needs to wait */
	g_assert_true(g_file_set_contents(xterm, "#!/bin/sh\n", -1, NULL));
	g_assert_cmpint(g_chmod(xterm, 0700), ==, 0);
	g_assert_true(g_file_set_contents(gnome, "#!/bin/sh\n", -1, NULL));
	g_assert_cmpint(g_chmod(gnome, 0700), ==, 0);
	argv = lattice_editor_get_terminal_argv(config, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(argv[0], ==, gnome);
	g_assert_cmpstr(argv[1], ==, "--wait");
	g_assert_cmpstr(argv[2], ==, "--");
	g_assert_null(argv[3]);
	g_clear_pointer(&argv, g_strfreev);

	/* $TERMINAL wins, with -e */
	g_setenv("TERMINAL", "'my term' --class x", TRUE);
	argv = lattice_editor_get_terminal_argv(config, &error);
	g_assert_cmpstr(argv[0], ==, "my term");
	g_assert_cmpstr(argv[1], ==, "--class");
	g_assert_cmpstr(argv[2], ==, "x");
	g_assert_cmpstr(argv[3], ==, "-e");
	g_assert_null(argv[4]);
	g_clear_pointer(&argv, g_strfreev);

	/* composer.terminal wins, taken whole */
	g_assert_true(lattice_config_set_string(config, "composer.terminal", "gst -e", &error));
	argv = lattice_editor_get_terminal_argv(config, &error);
	g_assert_cmpstr(argv[0], ==, "gst");
	g_assert_cmpstr(argv[1], ==, "-e");
	g_assert_null(argv[2]);
	g_clear_pointer(&argv, g_strfreev);
	g_assert_true(lattice_config_set_string(config, "composer.terminal", "gst 'unterminated", &error));
	g_assert_null(lattice_editor_get_terminal_argv(config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);

	g_unsetenv("TERMINAL");
	g_setenv("PATH", saved_path, TRUE);
}

static gchar *
edit_async(
	LatticeConfig  *config,
	const gchar    *text,
	GError        **error
){
	GAsyncResult *result = NULL;
	gchar *out;

	lattice_editor_edit_async(config, text, NULL, on_edited, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	out = lattice_editor_edit_finish(result, error);
	g_object_unref(result);
	return out;
}

static void
test_terminal_fallback(void)
{
	g_autofree gchar *terminal = fake_terminal();
	g_autofree gchar *quoted = g_shell_quote(terminal);
	g_autofree gchar *terminal_log = g_build_filename(scratch, "terminal-log", NULL);
	g_autofree gchar *saved_path = g_strdup(g_getenv("PATH"));
	g_autofree gchar *empty = g_build_filename(scratch, "empty", NULL);
	g_autofree gchar *logged = NULL;

	g_setenv("FAKE_TERMINAL_LOG", terminal_log, TRUE);
	g_unsetenv("TERMINAL");

	/* a terminal editor: fails bare, works in the terminal */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeConfig) config = config_with("tty");
		g_autofree gchar *text = NULL;

		g_assert_true(lattice_config_set_string(config, "composer.terminal", quoted, &error));
		text = edit_async(config, "draft", &error);
		g_assert_no_error(error);
		g_assert_cmpstr(text, ==, "edited in a terminal: draft");
		g_assert_true(g_file_get_contents(terminal_log, &logged, NULL, NULL));
		g_assert_nonnull(strstr(logged, "tty"));
		assert_cleaned();
	}

	/* $TERMINAL, with -e */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeConfig) config = config_with("tty");
		g_autofree gchar *text = NULL;

		g_setenv("TERMINAL", quoted, TRUE);
		text = edit_async(config, "two", &error);
		g_assert_no_error(error);
		g_assert_cmpstr(text, ==, "edited in a terminal: two");
		g_unsetenv("TERMINAL");
	}

	/* fails in the terminal too: an error, the draft is gone from disk */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeConfig) config = config_with("fail");

		g_assert_true(lattice_config_set_string(config, "composer.terminal", quoted, &error));
		g_assert_null(edit_async(config, "secret", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
		assert_cleaned();
	}

	/* no terminal anywhere: an error that says so */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeConfig) config = config_with("tty");
		const gchar *tools[] = { "stat", "dirname", "cat", "printf", NULL };
		guint i;

		/* a PATH with the fake editor's tools and no terminal */
		g_assert_cmpint(g_mkdir_with_parents(empty, 0700), ==, 0);
		for (i = 0; tools[i] != NULL; i++)
		{
			g_autofree gchar *found = g_find_program_in_path(tools[i]);
			g_autofree gchar *link = g_build_filename(empty, tools[i], NULL);

			g_assert_nonnull(found);
			if (!g_file_test(link, G_FILE_TEST_EXISTS))
				g_assert_cmpint(symlink(found, link), ==, 0);
		}
		g_setenv("PATH", empty, TRUE);
		g_assert_null(edit_async(config, "x", &error));
		g_setenv("PATH", saved_path, TRUE);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
		g_assert_nonnull(strstr(error->message, "terminal"));
		assert_cleaned();
	}
}

/* The extension follows composer.markdown and composer.syntax; the
 * editor gets that file (its edit is the file's own name). */
static void
test_draft_name(void)
{
	static const struct
	{
		const gchar *markdown;
		const gchar *syntax;
		const gchar *name;
	} cases[] = {
		{ "true", "markdown", "draft.md" },
		{ "true", "org", "draft.org" },
		{ "false", "markdown", "draft.txt" },
		{ "false", "org", "draft.txt" },
	};
	guint i;

	g_assert_cmpstr(lattice_editor_get_draft_name(NULL), ==, "draft.md");
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(LatticeConfig) config = config_with("name");
		g_autoptr(GError) error = NULL;
		g_autofree gchar *text = NULL;

		g_assert_true(lattice_config_set_boolean(config, "composer.markdown", g_str_equal(cases[i].markdown, "true"),
		                                         &error));
		g_assert_true(lattice_config_set_string(config, "composer.syntax", cases[i].syntax, &error));
		g_assert_no_error(error);
		g_assert_cmpstr(lattice_editor_get_draft_name(config), ==, cases[i].name);
		text = lattice_editor_edit_sync(config, "x", &error);
		g_assert_no_error(error);
		g_assert_cmpstr(text, ==, cases[i].name);
		assert_cleaned();
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_autofree gchar *log = NULL;
	gint status;

	g_test_init(&argc, &argv, NULL);
	scratch = g_dir_make_tmp("editor-test-XXXXXX", NULL);
	log = g_build_filename(scratch, "log", NULL);
	g_setenv("FAKE_EDITOR_LOG", log, TRUE);
	g_test_add_func("/editor/argv", test_argv);
	g_test_add_func("/editor/sync", test_sync);
	g_test_add_func("/editor/async", test_async);
	g_test_add_func("/editor/failures", test_failures);
	g_test_add_func("/editor/terminal-argv", test_terminal_argv);
	g_test_add_func("/editor/terminal-fallback", test_terminal_fallback);
	g_test_add_func("/editor/draft-name", test_draft_name);
	status = g_test_run();
	g_free(scratch);
	return status;
}
