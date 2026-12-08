/* lattice-editor.c - compose a message in an external editor
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * composer.editor (Ctrl+G in both frontends).  The draft is written to
 * `draft.md` inside a fresh private directory (mode 0700, made with
 * mkdtemp() under $XDG_RUNTIME_DIR, else the temporary directory); the
 * file is created exclusively with mode 0600 and without following
 * links.  The editor runs on that path; afterwards the text is read back
 * (UTF-8, at most LATTICE_EDITOR_MAX_TEXT bytes) and every regular file
 * in the directory (the draft and whatever the editor left: swap and
 * backup files) is overwritten with zeros, synced and removed, then the
 * directory.  This happens on every path, success or failure.
 *
 * The command is composer.editor, else $VISUAL, else $EDITOR, split into
 * an argument vector with g_shell_parse_argv() (quotes as a shell would
 * read them) and run directly: no shell ever sees it, so a config value
 * cannot run anything but the program it names.
 *
 * lattice_editor_edit_async() (GTK) spawns the editor and waits without
 * blocking; lattice_editor_edit_sync() (the terminal, after endwin())
 * runs it in the foreground on the same terminal.
 */

#include "lattice.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DRAFT_NAME "draft.md"

/* ── the command ─────────────────────────────────────────────────────── */

/**
 * lattice_editor_get_argv:
 * @config: (nullable): the configuration (composer.editor)
 * @error: return location for a #GError
 *
 * The editor command as an argument vector: composer.editor, else
 * $VISUAL, else $EDITOR, parsed with g_shell_parse_argv() (never run
 * through a shell).  %LATTICE_ERROR_NOT_FOUND when none is set,
 * %LATTICE_ERROR_CONFIG when the command cannot be parsed.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the
 *   argument vector (the draft's path is appended when it runs)
 */
gchar **
lattice_editor_get_argv(
	LatticeConfig  *config,
	GError        **error
){
	g_autofree gchar *configured = NULL;
	const gchar *command;
	gchar **argv;
	g_autoptr(GError) parse_error = NULL;
	gint argc;

	configured = (config != NULL) ? lattice_config_get_string(config, "composer.editor") : NULL;
	command = configured;
	if (command == NULL || *g_strstrip(configured) == '\0')
		command = g_getenv("VISUAL");
	if (command == NULL || *command == '\0')
		command = g_getenv("EDITOR");
	if (command == NULL || *command == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                    "no editor: set composer.editor, $VISUAL or $EDITOR");
		return NULL;
	}
	if (!g_utf8_validate(command, -1, NULL) || !g_shell_parse_argv(command, &argc, &argv, &parse_error))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "the editor command cannot be read");
		return NULL;
	}
	return argv;
}

/* ── the private draft file ──────────────────────────────────────────── */

typedef struct
{
	gchar *dir;
	gchar *path;
} Draft;

/* Overwrites a regular file with zeros, syncs it and removes it. */
static void
wipe_file(
	const gchar *path
){
	gint fd;
	struct stat st;
	gchar zeros[4096];
	off_t done;

	fd = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd >= 0)
	{
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
		{
			memset(zeros, 0, sizeof zeros);
			for (done = 0; done < st.st_size;)
			{
				ssize_t n = write(fd, zeros, (size_t)MIN((off_t)sizeof zeros, st.st_size - done));

				if (n <= 0)
					break;
				done += n;
			}
			(void)fsync(fd);
		}
		close(fd);
	}
	(void)unlink(path);
}

/* Wipes everything in the draft's directory, then the directory. */
static void
draft_free(
	Draft *draft
){
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	if (draft == NULL)
		return;
	if (draft->dir != NULL && (dir = g_dir_open(draft->dir, 0, NULL)) != NULL)
	{
		while ((name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *path = g_build_filename(draft->dir, name, NULL);

			wipe_file(path);
		}
	}
	if (draft->dir != NULL)
		(void)rmdir(draft->dir);
	g_free(draft->dir);
	g_free(draft->path);
	g_free(draft);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Draft, draft_free)

/* A private 0700 directory with the draft in a 0600 file. */
static Draft *
draft_new(
	const gchar  *text,
	GError      **error
){
	g_autoptr(Draft) draft = NULL;
	g_autofree gchar *template = NULL;
	const gchar *base;
	gint fd;
	gsize len;
	gsize done;

	draft = g_new0(Draft, 1);
	base = g_get_user_runtime_dir();
	if (base == NULL || !g_file_test(base, G_FILE_TEST_IS_DIR))
		base = g_get_tmp_dir();
	template = g_build_filename(base, "lattice-edit-XXXXXX", NULL);
	if (mkdtemp(template) == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot make a private directory for the draft: %s",
		            g_strerror(errno));
		return NULL;
	}
	draft->dir = g_steal_pointer(&template);
	(void)chmod(draft->dir, 0700);
	draft->path = g_build_filename(draft->dir, DRAFT_NAME, NULL);
	fd = open(draft->path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot write the draft: %s", g_strerror(errno));
		return NULL;
	}
	len = (text != NULL) ? strlen(text) : 0;
	for (done = 0; done < len;)
	{
		ssize_t n = write(fd, text + done, len - done);

		if (n <= 0)
		{
			close(fd);
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot write the draft");
			return NULL;
		}
		done += (gsize)n;
	}
	if (fsync(fd) != 0 || close(fd) != 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot write the draft");
		return NULL;
	}
	return g_steal_pointer(&draft);
}

/* Reads the edited draft back: a regular file, UTF-8, size-capped. */
static gchar *
draft_read(
	Draft   *draft,
	GError **error
){
	gint fd;
	struct stat st;
	g_autofree gchar *text = NULL;
	gsize done;

	/* editors may replace the file (write a new one, rename): open by name, no links */
	fd = open(draft->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the editor left no draft");
		return NULL;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
	{
		close(fd);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the draft is not a regular file");
		return NULL;
	}
	if (st.st_size > LATTICE_EDITOR_MAX_TEXT)
	{
		close(fd);
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the draft is larger than %d KiB",
		            LATTICE_EDITOR_MAX_TEXT / 1024);
		return NULL;
	}
	text = g_malloc((gsize)st.st_size + 1);
	for (done = 0; done < (gsize)st.st_size;)
	{
		ssize_t n = read(fd, text + done, (gsize)st.st_size - done);

		if (n <= 0)
			break;
		done += (gsize)n;
	}
	close(fd);
	text[done] = '\0';
	if (!g_utf8_validate(text, (gssize)done, NULL) || memchr(text, '\0', done) != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the draft is not UTF-8 text");
		return NULL;
	}
	/* the final newline most editors add is not part of the message */
	while (done > 0 && (text[done - 1] == '\n' || text[done - 1] == '\r'))
		text[--done] = '\0';
	return g_steal_pointer(&text);
}

/* argv + the draft's path. */
static gchar **
command_for(
	LatticeConfig  *config,
	Draft          *draft,
	GError        **error
){
	g_auto(GStrv) argv = NULL;
	GPtrArray *full;
	guint i;

	argv = lattice_editor_get_argv(config, error);
	if (argv == NULL)
		return NULL;
	full = g_ptr_array_new();
	for (i = 0; argv[i] != NULL; i++)
		g_ptr_array_add(full, g_strdup(argv[i]));
	g_ptr_array_add(full, g_strdup(draft->path));
	g_ptr_array_add(full, NULL);
	return (gchar **)g_ptr_array_free(full, FALSE);
}

/* ── running it ──────────────────────────────────────────────────────── */

/**
 * lattice_editor_edit_sync:
 * @config: (nullable): the configuration (composer.editor)
 * @text: (nullable): the draft so far
 * @error: return location for a #GError
 *
 * Runs the editor in the foreground on the caller's terminal (the
 * terminal frontend calls endwin() first and resumes after) and returns
 * the edited text.  An editor that cannot start or exits with a failure
 * status is %LATTICE_ERROR_FAILED (the draft is kept by the caller).
 * The temporary files are wiped on every path.
 *
 * Returns: (transfer full) (nullable): the new draft
 */
gchar *
lattice_editor_edit_sync(
	LatticeConfig  *config,
	const gchar    *text,
	GError        **error
){
	g_autoptr(Draft) draft = NULL;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) spawn_error = NULL;
	gint status;

	argv = lattice_editor_get_argv(config, error);
	if (argv == NULL)
		return NULL;
	g_clear_pointer(&argv, g_strfreev);
	draft = draft_new(text, error);
	if (draft == NULL)
		return NULL;
	argv = command_for(config, draft, error);
	if (argv == NULL)
		return NULL;
	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_CHILD_INHERITS_STDIN, NULL, NULL, NULL,
	                  NULL, &status, &spawn_error))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "cannot start the editor: %s", spawn_error->message);
		return NULL;
	}
	if (!g_spawn_check_wait_status(status, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the editor failed; the draft is unchanged");
		return NULL;
	}
	return draft_read(draft, error);
}

static void
on_editor_exited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	Draft *draft;
	GError *error;
	gchar *text;

	task = G_TASK(user_data);
	draft = g_task_get_task_data(task);
	error = NULL;
	if (!g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, NULL))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the editor failed; the draft is unchanged");
		return;
	}
	text = draft_read(draft, &error);
	if (text == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, text, g_free);
}

/**
 * lattice_editor_edit_async:
 * @config: (nullable): the configuration (composer.editor)
 * @text: (nullable): the draft so far
 * @cancellable: (nullable): a #GCancellable (the editor is not killed)
 * @callback: completed with lattice_editor_edit_finish()
 * @user_data: data for @callback
 *
 * Spawns the editor on a private copy of the draft and waits for it to
 * exit without blocking (the GTK frontend; a terminal editor needs to be
 * wrapped in a terminal by the command itself, e.g. `gst -e vim`).
 */
void
lattice_editor_edit_async(
	LatticeConfig       *config,
	const gchar         *text,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	Draft *draft;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GSubprocess) process = NULL;
	GError *error;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_editor_edit_async);
	error = NULL;
	argv = lattice_editor_get_argv(config, &error);
	if (argv == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	g_clear_pointer(&argv, g_strfreev);
	draft = draft_new(text, &error);
	if (draft == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	g_task_set_task_data(task, draft, (GDestroyNotify)draft_free);
	argv = command_for(config, draft, &error);
	if (argv != NULL)
		process = g_subprocess_newv((const gchar * const *)argv, G_SUBPROCESS_FLAGS_NONE, &error);
	if (process == NULL)
	{
		g_autofree gchar *message = g_strdup(error != NULL ? error->message : "unknown error");

		g_clear_error(&error);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "cannot start the editor: %s", message);
		g_object_unref(task);
		return;
	}
	g_subprocess_wait_check_async(process, cancellable, on_editor_exited, task);
}

/**
 * lattice_editor_edit_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the edited draft
 */
gchar *
lattice_editor_edit_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
