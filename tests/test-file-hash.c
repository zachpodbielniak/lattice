/* test-file-hash.c - lattice_file_sha256_async(): the hash, off the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   - /file-hash/same-as-sync: the async hash of a file equals the
 *     synchronous one; an unreadable file gives NULL, no error
 *   - /file-hash/off-main-loop: the file is a FIFO nobody writes yet; were
 *     it read on the main loop, starting the hash would block before the
 *     test could write, so finishing at all shows the read is elsewhere
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

static void
store_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

static gchar *
hash_async(
	const gchar *path
){
	GAsyncResult *result = NULL;
	gchar *hash;

	lattice_file_sha256_async(path, NULL, store_result, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	hash = lattice_file_sha256_finish(result, NULL);
	g_object_unref(result);
	return hash;
}

static void
test_same_as_sync(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("lattice-hash-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "sticker.png", NULL);
	g_autofree gchar *missing = g_build_filename(dir, "missing", NULL);
	g_autofree gchar *sync = NULL;
	g_autofree gchar *async = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *want = g_compute_checksum_for_string(G_CHECKSUM_SHA256, "not really a png", -1);

	g_assert_true(g_file_set_contents(path, "not really a png", -1, NULL));
	sync = lattice_file_sha256(path);
	async = hash_async(path);
	g_assert_nonnull(sync);
	g_assert_cmpstr(async, ==, sync);
	g_assert_cmpstr(async, ==, want);
	none = hash_async(missing);
	g_assert_null(none);
	g_unlink(path);
	g_rmdir(dir);
}

static void
test_off_main_loop(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("lattice-hash-XXXXXX", NULL);
	g_autofree gchar *fifo = g_build_filename(dir, "fifo", NULL);
	g_autofree gchar *expected = g_compute_checksum_for_string(G_CHECKSUM_SHA256, "written later", -1);
	g_autofree gchar *hash = NULL;
	GAsyncResult *result = NULL;

	g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);
	/* a guard: a read on this thread would hang here forever */
	alarm(20);
	lattice_file_sha256_async(fifo, NULL, store_result, &result);
	/* the writer's open waits for the reader (the worker) to open */
	{
		gint fd = open(fifo, O_WRONLY);

		g_assert_cmpint(fd, >=, 0);
		g_assert_cmpint(write(fd, "written later", strlen("written later")), ==, (gssize)strlen("written later"));
		close(fd);
	}
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	alarm(0);
	hash = lattice_file_sha256_finish(result, NULL);
	g_object_unref(result);
	g_assert_cmpstr(hash, ==, expected);
	g_unlink(fifo);
	g_rmdir(dir);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/file-hash/same-as-sync", test_same_as_sync);
	g_test_add_func("/file-hash/off-main-loop", test_off_main_loop);
	return g_test_run();
}
