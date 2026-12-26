/* lattice-file.c - small, careful file helpers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"
#include "util/lattice-file-private.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>

/* The directory itself is locked: no file of ours is left in the user's
 * configuration directory for it. */
gint
lattice_file_lock_dir_internal(
	const gchar *path
){
	g_autofree gchar *dir = g_path_get_dirname(path);
	gint fd;

	g_mkdir_with_parents(dir, 0700);
	fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0 && flock(fd, LOCK_EX) != 0)
	{
		close(fd);
		return -1;
	}
	return fd;
}

void
lattice_file_unlock_dir_internal(
	gint lock
){
	if (lock >= 0)
		close(lock);
}

/* As many links in a row as the kernel follows. */
#define MAX_LINKS (40)

gchar *
lattice_file_resolve_link_internal(
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *at = g_strdup(path);
	g_autofree gchar *dir = NULL;
	g_autofree gchar *real_dir = NULL;
	g_autofree gchar *name = NULL;
	struct stat info;
	guint links = 0;

	/* only the last part of the path: directories on the way that are
	 * links (/home on some systems) are nobody's concern */
	while (g_lstat(at, &info) == 0 && S_ISLNK(info.st_mode))
	{
		g_autofree gchar *target = g_file_read_link(at, NULL);
		g_autofree gchar *from = g_path_get_dirname(at);

		if (target == NULL || ++links > MAX_LINKS)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "Cannot write %s: it is a link that leads nowhere",
			            path);
			return NULL;
		}
		g_free(at);
		at = g_path_is_absolute(target) ? g_strdup(target) : g_build_filename(from, target, NULL);
	}
	if (links == 0)
		return g_steal_pointer(&at);

	/* a file that is not there yet is made, a directory is not: a link to a
	 * place that is gone (a repository that moved) is the user's to mend */
	dir = g_path_get_dirname(at);
	real_dir = realpath(dir, NULL);
	if (real_dir == NULL || g_stat(real_dir, &info) != 0 || !S_ISDIR(info.st_mode))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO,
		            "Cannot write %s: it is a link to %s, and that directory does not exist", path, at);
		return NULL;
	}
	if (info.st_uid != geteuid() || (info.st_mode & S_IWOTH) != 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "Cannot write %s: it is a link to %s, a place that is not only yours", path, at);
		return NULL;
	}
	name = g_path_get_basename(at);
	g_free(at);
	at = g_build_filename(real_dir, name, NULL);
	if (g_lstat(at, &info) == 0 && (!S_ISREG(info.st_mode) || info.st_uid != geteuid()))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "Cannot write %s: it is a link to %s, which is not a file of yours", path, at);
		return NULL;
	}
	return g_steal_pointer(&at);
}

/**
 * lattice_file_write_atomic:
 * @path: destination path
 * @contents: data to write
 * @length: length of @contents, or -1 for NUL-terminated
 * @mode: permission bits for a newly created file (e.g. 0600)
 * @error: return location for a #GError
 *
 * Writes @contents to a temporary file beside @path, fsyncs it and renames
 * it over @path, so a crash leaves either the old file or the new one,
 * never a truncated mix.  Missing parent directories are created 0700:
 * lattice's directories hold account state and must not be world-readable.
 * A symbolic link at @path is replaced, not followed.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_file_write_atomic(
	const gchar  *path,
	const gchar  *contents,
	gssize        length,
	gint          mode,
	GError      **error
){
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) local = NULL;

	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(contents != NULL, FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0700) != 0)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO,
		            "Cannot create directory %s: %s", dir, g_strerror(saved));
		return FALSE;
	}
	if (!g_file_set_contents_full(path, contents, length,
	                              G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
	                              mode, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO,
		            "Cannot write %s: %s", path, local->message);
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_file_sha256:
 * @path: a file path
 *
 * Returns: (transfer full) (nullable): the hex SHA-256 of the file's
 *   contents, or %NULL if it cannot be read
 */
gchar *
lattice_file_sha256(
	const gchar *path
){
	g_autofree gchar *data = NULL;
	gsize len;

	if (path == NULL || !g_file_get_contents(path, &data, &len, NULL))
		return NULL;
	return g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)data, len);
}

/* Runs lattice_file_sha256() on a worker thread. */
static void
sha256_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	g_task_return_pointer(task, lattice_file_sha256(task_data), g_free);
}

/**
 * lattice_file_sha256_async:
 * @path: a file path
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (closure user_data): called on the caller's main
 *   context when done
 * @user_data: data for @callback
 *
 * Like lattice_file_sha256(), but reads and hashes the file on a worker
 * thread, so a large file or slow storage never blocks the main loop.
 * Finish with lattice_file_sha256_finish().
 *
 * |[<!-- language="C" -->
 * lattice_file_sha256_async(path, NULL, on_hashed, self);
 * ]|
 */
void
lattice_file_sha256_async(
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_file_sha256_async);
	g_task_set_task_data(task, g_strdup(path), g_free);
	g_task_run_in_thread(task, sha256_in_thread);
}

/**
 * lattice_file_sha256_finish:
 * @result: the #GAsyncResult passed to the callback
 * @error: return location for a #GError, or %NULL
 *
 * Returns: (transfer full) (nullable): the hex SHA-256 of the file's
 *   contents, or %NULL if it could not be read (no error is set for an
 *   unreadable file, as with lattice_file_sha256())
 */
gchar *
lattice_file_sha256_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_path_expand:
 * @path: a path, possibly starting with `~/`
 *
 * Expands a leading `~/` (or a bare `~`) to the home directory.  Other
 * forms (`~user`, environment variables) are deliberately not expanded:
 * config values are data, not shell input.
 *
 * Returns: (transfer full): the expanded path
 */
gchar *
lattice_path_expand(
	const gchar *path
){
	g_return_val_if_fail(path != NULL, NULL);

	if (strcmp(path, "~") == 0)
		return g_strdup(g_get_home_dir());
	if (g_str_has_prefix(path, "~/"))
		return g_build_filename(g_get_home_dir(), path + 2, NULL);
	return g_strdup(path);
}

/*
 * has_bad_component:
 *
 * TRUE when a relative path is empty, absolute, or has a `..`, `.` or
 * empty component: such a path is refused before touching the disk.
 */
static gboolean
has_bad_component(
	const gchar *relative
){
	g_auto(GStrv) parts = NULL;
	guint i;

	if (relative == NULL || *relative == '\0' || g_path_is_absolute(relative) || relative[0] == '~')
		return TRUE;
	if (strchr(relative, '\\') != NULL)
		return TRUE;
	parts = g_strsplit(relative, "/", -1);
	for (i = 0; parts[i] != NULL; i++)
	{
		if (*parts[i] == '\0' || strcmp(parts[i], ".") == 0 || strcmp(parts[i], "..") == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * lattice_path_resolve_inside:
 * @base_dir: a directory
 * @relative: a path relative to @base_dir, from untrusted input (a plugin
 *   manifest, a sticker pack)
 * @error: return location for a #GError
 *
 * Resolves @relative against @base_dir and checks that the result stays
 * inside @base_dir: absolute paths, `~`, `..` and `.` components are
 * refused outright, and after resolving every symlink (`realpath`) the
 * target must still lie below the resolved @base_dir, so a symlink that
 * points out of the directory is refused too.  The target must exist.
 * Fails with %LATTICE_ERROR_DENIED for an escape and %LATTICE_ERROR_IO
 * when something does not exist.
 *
 * Returns: (transfer full) (nullable): the resolved absolute path
 */
gchar *
lattice_path_resolve_inside(
	const gchar  *base_dir,
	const gchar  *relative,
	GError      **error
){
	g_autofree gchar *joined = NULL;
	g_autofree gchar *prefix = NULL;
	gchar *real_base;
	gchar *real_target;
	gchar *result;

	g_return_val_if_fail(base_dir != NULL, NULL);

	if (has_bad_component(relative))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "path \"%s\" must be relative and must not contain \"..\"",
		            relative != NULL ? relative : "");
		return NULL;
	}

	/* both sides resolved: the comparison is between real paths */
	real_base = realpath(base_dir, NULL);
	if (real_base == NULL)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s: %s", base_dir, g_strerror(saved));
		return NULL;
	}
	joined = g_build_filename(real_base, relative, NULL);
	real_target = realpath(joined, NULL);
	if (real_target == NULL)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s: %s", relative, g_strerror(saved));
		free(real_base);
		return NULL;
	}

	/* below the base, never the base itself */
	prefix = g_strconcat(real_base, strcmp(real_base, "/") == 0 ? "" : "/", NULL);
	free(real_base);
	if (!g_str_has_prefix(real_target, prefix) || real_target[strlen(prefix)] == '\0')
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "path \"%s\" resolves outside its directory", relative);
		free(real_target);
		return NULL;
	}
	result = g_strdup(real_target);
	free(real_target);
	return result;
}

/* ── private scratch directories ─────────────────────────────────────── */

/**
 * lattice_file_make_private_dir:
 * @prefix: a name prefix (letters, digits and `-` only)
 * @error: return location for a #GError
 *
 * A fresh directory only the user can enter (mode 0700, made with
 * mkdtemp()) under `$XDG_RUNTIME_DIR` (memory-backed on most systems),
 * else the temporary directory: for drafts handed to an editor and voice
 * recordings, which must never be readable by others or outlive their
 * use.  Remove it with lattice_file_wipe_dir().
 *
 * Returns: (transfer full) (nullable): the directory's path
 */
gchar *
lattice_file_make_private_dir(
	const gchar  *prefix,
	GError      **error
){
	g_autofree gchar *name = NULL;
	gchar *template;
	const gchar *base;
	const gchar *p;

	for (p = prefix; p != NULL && *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-')
			break;
	if (prefix == NULL || *prefix == '\0' || *p != '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid directory prefix");
		return NULL;
	}
	base = g_get_user_runtime_dir();
	if (base == NULL || !g_file_test(base, G_FILE_TEST_IS_DIR))
		base = g_get_tmp_dir();
	name = g_strconcat(prefix, "-XXXXXX", NULL);
	template = g_build_filename(base, name, NULL);
	if (mkdtemp(template) == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot make a private directory: %s",
		            g_strerror(errno));
		g_free(template);
		return NULL;
	}
	(void)chmod(template, 0700);
	return template;
}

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

/**
 * lattice_file_wipe_dir:
 * @dir: (nullable): a directory from lattice_file_make_private_dir()
 *
 * Overwrites every regular file directly in @dir with zeros, syncs and
 * removes it (links and subdirectories are only unlinked or left), then
 * removes @dir.  Errors are ignored: this is cleanup on every path.
 */
void
lattice_file_wipe_dir(
	const gchar *dir
){
	g_autoptr(GDir) handle = NULL;
	const gchar *name;

	if (dir == NULL)
		return;
	if ((handle = g_dir_open(dir, 0, NULL)) != NULL)
	{
		while ((name = g_dir_read_name(handle)) != NULL)
		{
			g_autofree gchar *path = g_build_filename(dir, name, NULL);

			wipe_file(path);
		}
	}
	(void)rmdir(dir);
}
