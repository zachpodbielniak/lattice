/* lattice-editor.c - compose a message in an external editor
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * composer.editor (Ctrl+G in both frontends).  The draft is written to
 * `draft.org`, `draft.md` or `draft.txt` (lattice_editor_get_draft_name():
 * what the composer writes, so the editor picks the right mode) inside a
 * fresh private directory (mode 0700, made with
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
 *
 * A graphical frontend has no terminal for a terminal editor (vi, nano,
 * `emacsclient -nw`): such an editor fails at once.  The asynchronous
 * path then runs it again inside a terminal
 * (lattice_editor_get_terminal_argv(): composer.terminal, else
 * $TERMINAL -e, else the first known terminal on PATH), as clawtilla's
 * GTK client does.  Only a failure within
 * LATTICE_EDITOR_TERMINAL_RETRY_US is retried: an editor the user worked
 * in and then quit with an error has had its turn.
 */

#include "lattice.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DRAFT_NAME_ORG      "draft.org"
#define DRAFT_NAME_MARKDOWN "draft.md"
#define DRAFT_NAME_TEXT     "draft.txt"

/**
 * lattice_editor_get_draft_name:
 * @config: (nullable): the configuration (composer.markdown,
 *   composer.syntax)
 *
 * The draft file's name, whose extension tells the editor the mode the
 * text is written in: `draft.txt` when formatting is off
 * (composer.markdown false: the message is sent as plain text),
 * `draft.org` when composer.syntax is `org`, else `draft.md`.  Without a
 * configuration, the defaults: `draft.md`.
 *
 * Returns: (transfer none): the file name, a static string
 */
const gchar *
lattice_editor_get_draft_name(
	LatticeConfig *config
){
	g_autofree gchar *syntax = NULL;

	if (config == NULL)
		return DRAFT_NAME_MARKDOWN;
	if (!lattice_config_get_boolean(config, "composer.markdown"))
		return DRAFT_NAME_TEXT;
	syntax = lattice_config_get_string(config, "composer.syntax");
	if (g_strcmp0(syntax, "org") == 0)
		return DRAFT_NAME_ORG;
	return DRAFT_NAME_MARKDOWN;
}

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

/*
 * Terminals that wait for the program they run, with the arguments that
 * come before it.  gnome-terminal returns at once unless told to wait;
 * xdg-terminal-exec is last because whether it waits depends on the
 * terminal it picks.
 */
static const struct
{
	const gchar *program;
	const gchar *args[3];
} known_terminals[] = {
	{ "gst",               { "-e", NULL, NULL } },
	{ "foot",              { NULL, NULL, NULL } },
	{ "kitty",             { NULL, NULL, NULL } },
	{ "alacritty",         { "-e", NULL, NULL } },
	{ "wezterm",           { "start", "--", NULL } },
	{ "gnome-terminal",    { "--wait", "--", NULL } },
	{ "xterm",             { "-e", NULL, NULL } },
	{ "xdg-terminal-exec", { NULL, NULL, NULL } },
};

/**
 * lattice_editor_get_terminal_argv:
 * @config: (nullable): the configuration (composer.terminal)
 * @error: return location for a #GError
 *
 * The terminal to run a terminal editor in, as the argument vector that
 * comes before the editor's own: composer.terminal (the command with the
 * flag that precedes the program, e.g. `gst -e`), else $TERMINAL
 * followed by `-e`, else the first of gst, foot, kitty, alacritty,
 * wezterm, gnome-terminal, xterm and xdg-terminal-exec found on PATH.
 * Parsed with g_shell_parse_argv(), never run through a shell.
 * %LATTICE_ERROR_NOT_FOUND when there is none, %LATTICE_ERROR_CONFIG
 * when composer.terminal cannot be parsed.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the
 *   terminal's argument vector
 */
gchar **
lattice_editor_get_terminal_argv(
	LatticeConfig  *config,
	GError        **error
){
	g_autofree gchar *configured = NULL;
	const gchar *env;
	gchar **argv;
	GPtrArray *out;
	gint argc;
	guint i;
	guint j;

	/* 1. composer.terminal, whole */
	configured = (config != NULL) ? lattice_config_get_string(config, "composer.terminal") : NULL;
	if (configured != NULL && *g_strstrip(configured) != '\0')
	{
		if (!g_utf8_validate(configured, -1, NULL) || !g_shell_parse_argv(configured, &argc, &argv, NULL))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "composer.terminal cannot be read");
			return NULL;
		}
		return argv;
	}

	/* 2. $TERMINAL -e */
	env = g_getenv("TERMINAL");
	if (env != NULL && *env != '\0' && g_utf8_validate(env, -1, NULL) &&
	    g_shell_parse_argv(env, &argc, &argv, NULL))
	{
		out = g_ptr_array_new();
		for (i = 0; argv[i] != NULL; i++)
			g_ptr_array_add(out, argv[i]);
		g_free(argv);
		g_ptr_array_add(out, g_strdup("-e"));
		g_ptr_array_add(out, NULL);
		return (gchar **)g_ptr_array_free(out, FALSE);
	}

	/* 3. the first known terminal on PATH */
	for (i = 0; i < G_N_ELEMENTS(known_terminals); i++)
	{
		gchar *found = g_find_program_in_path(known_terminals[i].program);

		if (found == NULL)
			continue;
		out = g_ptr_array_new();
		g_ptr_array_add(out, found);
		for (j = 0; known_terminals[i].args[j] != NULL; j++)
			g_ptr_array_add(out, g_strdup(known_terminals[i].args[j]));
		g_ptr_array_add(out, NULL);
		return (gchar **)g_ptr_array_free(out, FALSE);
	}
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
	                    "no terminal to run the editor in: set composer.terminal or $TERMINAL");
	return NULL;
}

/* ── the private draft file ──────────────────────────────────────────── */

typedef struct
{
	gchar *dir;
	gchar *path;
} Draft;

/* Wipes everything in the draft's directory, then the directory. */
static void
draft_free(
	Draft *draft
){
	if (draft == NULL)
		return;
	lattice_file_wipe_dir(draft->dir);
	g_free(draft->dir);
	g_free(draft->path);
	g_free(draft);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Draft, draft_free)

/* A private 0700 directory with the draft in a 0600 file named @name
 * (one of the DRAFT_NAME_* constants). */
static Draft *
draft_new(
	const gchar  *text,
	const gchar  *name,
	GError      **error
){
	g_autoptr(Draft) draft = NULL;
	gint fd;
	gsize len;
	gsize done;

	draft = g_new0(Draft, 1);
	draft->dir = lattice_file_make_private_dir("lattice-edit", error);
	if (draft->dir == NULL)
		return NULL;
	draft->path = g_build_filename(draft->dir, name, NULL);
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
 * Runs the editor in the foreground on the caller's terminal and waits
 * for it (blocking: scripts and tests; the terminal frontend uses
 * lattice_editor_edit_in_terminal_async()) and returns the edited text.  An editor that cannot start or exits with a failure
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
	g_auto(GStrv) env = NULL;
	g_autoptr(GError) spawn_error = NULL;
	gint status;

	argv = lattice_editor_get_argv(config, error);
	if (argv == NULL)
		return NULL;
	g_clear_pointer(&argv, g_strfreev);
	draft = draft_new(text, lattice_editor_get_draft_name(config), error);
	if (draft == NULL)
		return NULL;
	argv = command_for(config, draft, error);
	if (argv == NULL)
		return NULL;
	env = lattice_relocate_get_child_environ();
	if (!g_spawn_sync(NULL, argv, env, G_SPAWN_SEARCH_PATH | G_SPAWN_CHILD_INHERITS_STDIN, NULL, NULL, NULL,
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

/* One run of the editor for lattice_editor_edit_async(). */
typedef struct
{
	Draft          *draft;
	gchar         **argv;         /* the editor and the draft's path */
	LatticeConfig  *config;       /* (nullable) for composer.terminal */
	gboolean        in_terminal;  /* the second run, inside a terminal */
	gboolean        foreground;   /* on the caller's own terminal (the TUI) */
	gint64          started;      /* monotonic, when this run started */
} EditJob;

/* the draft wiped on lattice's I/O thread, its record freed now */
static void
draft_free_in_background(
	Draft *draft
){
	if (draft == NULL)
		return;
	lattice_file_wipe_dir_async(draft->dir, NULL, NULL, NULL);
	g_free(draft->dir);
	g_free(draft->path);
	g_free(draft);
}

static void
edit_job_free(
	EditJob *job
){
	draft_free_in_background(job->draft);
	g_strfreev(job->argv);
	g_clear_object(&job->config);
	g_free(job);
}

static void on_editor_exited(GObject *source, GAsyncResult *result, gpointer user_data);

static void
draft_read_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	GError *error = NULL;
	gchar *text;

	(void)source;
	(void)cancellable;
	text = draft_read(data, &error);
	if (text == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, text, g_free);
}

static void
on_draft_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;
	gchar *text;

	(void)source;
	text = g_task_propagate_pointer(G_TASK(result), &error);
	if (text == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, text, g_free);
}

/*
 * edit_job_spawn:
 *
 * Starts the editor (inside the terminal on the second run) and waits for
 * it without blocking.  Returns FALSE with @error when it cannot start.
 */
static gboolean
edit_job_spawn(
	GTask   *task,
	GError **error
){
	EditJob *job;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	g_auto(GStrv) terminal = NULL;
	guint i;

	job = g_task_get_task_data(task);
	argv = g_ptr_array_new();
	if (job->in_terminal)
	{
		terminal = lattice_editor_get_terminal_argv(job->config, error);
		if (terminal == NULL)
			return FALSE;
		for (i = 0; terminal[i] != NULL; i++)
			g_ptr_array_add(argv, terminal[i]);
	}
	for (i = 0; job->argv[i] != NULL; i++)
		g_ptr_array_add(argv, job->argv[i]);
	g_ptr_array_add(argv, NULL);
	/* the terminal frontend lends its terminal: the editor gets stdin too */
	process = lattice_relocate_subprocess_new((const gchar * const *)argv->pdata,
	                                          job->foreground ? G_SUBPROCESS_FLAGS_STDIN_INHERIT : G_SUBPROCESS_FLAGS_NONE, error);
	if (process == NULL)
		return FALSE;
	job->started = g_get_monotonic_time();
	g_subprocess_wait_check_async(process, g_task_get_cancellable(task), on_editor_exited, g_object_ref(task));
	return TRUE;
}

/*
 * on_editor_exited:
 *
 * Success: the draft is read back.  A failure within
 * LATTICE_EDITOR_TERMINAL_RETRY_US of a bare start: a terminal editor
 * without a terminal, so the same editor runs again inside one.  Any
 * other failure leaves the draft as it was.
 */
static void
on_editor_exited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	EditJob *job;
	GError *error;
	gchar *text;

	task = G_TASK(user_data);
	job = g_task_get_task_data(task);
	error = NULL;
	if (!g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, NULL))
	{
		if (!job->in_terminal && !job->foreground &&
		    g_get_monotonic_time() - job->started < LATTICE_EDITOR_TERMINAL_RETRY_US &&
		    !g_task_return_error_if_cancelled(task))
		{
			g_autoptr(GError) terminal_error = NULL;

			job->in_terminal = TRUE;
			if (edit_job_spawn(task, &terminal_error))
				return;
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED,
			                        "the editor failed, and running it in a terminal did not work: %s",
			                        terminal_error->message);
			return;
		}
		if (!g_task_had_error(task))
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED,
			                        "the editor failed; the draft is unchanged");
		return;
	}
	/* read back on the I/O thread */
	{
		g_autoptr(GTask) read = g_task_new(NULL, NULL, on_draft_read, g_object_ref(task));

		g_task_set_task_data(read, job->draft, NULL);
		lattice_io_run_in_thread(read, draft_read_thread);
	}
	(void)error;
	(void)text;
}

/* what the I/O thread needs to write the draft: the text and the name
 * (chosen on the caller's thread, which owns the configuration) */
typedef struct
{
	gchar       *text;
	const gchar *name;   /* static */
} DraftSpec;

static void
draft_spec_free(
	gpointer data
){
	DraftSpec *spec = data;

	g_free(spec->text);
	g_free(spec);
}

static void
draft_new_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	GError *error = NULL;
	Draft *draft;

	(void)source;
	(void)cancellable;
	draft = draft_new(((DraftSpec *)data)->text, ((DraftSpec *)data)->name, &error);
	if (draft == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, draft, (GDestroyNotify)draft_free);
}

/* the draft file is there (made on the I/O thread): start the editor */
static void
on_draft_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	EditJob *job = g_task_get_task_data(task);
	GError *error = NULL;

	(void)source;
	job->draft = g_task_propagate_pointer(G_TASK(result), &error);
	if (job->draft == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	job->argv = command_for(job->config, job->draft, &error);
	if (job->argv == NULL || !edit_job_spawn(task, &error))
	{
		g_autofree gchar *message = g_strdup(error != NULL ? error->message : "unknown error");

		g_clear_error(&error);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "cannot start the editor: %s", message);
	}
}

static void
edit_start(
	LatticeConfig       *config,
	const gchar         *text,
	gboolean             foreground,
	gpointer             source_tag,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GTask) make = NULL;
	g_auto(GStrv) argv = NULL;
	DraftSpec *spec;
	EditJob *job;
	GError *error;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, source_tag);
	error = NULL;
	argv = lattice_editor_get_argv(config, &error);
	if (argv == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	job = g_new0(EditJob, 1);
	job->config = (config != NULL) ? g_object_ref(config) : NULL;
	job->foreground = foreground;
	/* a foreground editor already has a terminal: never a second one */
	job->in_terminal = FALSE;
	g_task_set_task_data(task, job, (GDestroyNotify)edit_job_free);
	spec = g_new0(DraftSpec, 1);
	spec->text = g_strdup(text != NULL ? text : "");
	spec->name = lattice_editor_get_draft_name(config);
	make = g_task_new(NULL, NULL, on_draft_made, g_object_ref(task));
	g_task_set_task_data(make, spec, draft_spec_free);
	lattice_io_run_in_thread(make, draft_new_thread);
}

/**
 * lattice_editor_edit_async:
 * @config: (nullable): the configuration (composer.editor,
 *   composer.terminal)
 * @text: (nullable): the draft so far
 * @cancellable: (nullable): a #GCancellable (the editor is not killed)
 * @callback: completed with lattice_editor_edit_finish()
 * @user_data: data for @callback
 *
 * Spawns the editor on a private copy of the draft and waits for it to
 * exit without blocking (the GTK frontend).  An editor that fails within
 * LATTICE_EDITOR_TERMINAL_RETRY_US runs again inside a terminal
 * (lattice_editor_get_terminal_argv()), which is how a terminal editor
 * works from a graphical window.  The draft file is made, read back and
 * wiped on lattice's I/O thread.
 */
void
lattice_editor_edit_async(
	LatticeConfig       *config,
	const gchar         *text,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	edit_start(config, text, FALSE, lattice_editor_edit_async, cancellable, callback, user_data);
}

/**
 * lattice_editor_edit_in_terminal_async: (finish-func lattice_editor_edit_finish)
 * @config: (nullable): the configuration (composer.editor)
 * @text: (nullable): the draft so far
 * @cancellable: (nullable): a #GCancellable (the editor is not killed)
 * @callback: completed with lattice_editor_edit_finish()
 * @user_data: data for @callback
 *
 * For the terminal frontend: the editor runs on the caller's own
 * terminal (stdin, stdout and stderr inherited; the caller stops reading
 * and drawing until @callback), and the caller's main loop keeps running
 * meanwhile.  Nothing is retried in another terminal.
 */
void
lattice_editor_edit_in_terminal_async(
	LatticeConfig       *config,
	const gchar         *text,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	edit_start(config, text, TRUE, lattice_editor_edit_in_terminal_async, cancellable, callback, user_data);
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
