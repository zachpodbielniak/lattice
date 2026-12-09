/* test-io.c - nothing that can block runs on the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The ordered I/O thread (lattice_io_run_in_thread(), writes, wipes,
 * flushes) and the asynchronous forms built on it: configuration saves
 * (in order, the conflict check kept), drafts (the file read off the main
 * loop, merged with what changed meanwhile), sticker packs (read on a
 * worker, swapped in on the main loop).
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

typedef struct
{
	gboolean  done;
	gboolean  ok;
	GError   *error;
	gpointer  value;
} Wait;

/* run the main context until @w is done */
static void
spin(
	Wait *w
){
	gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (!w->done && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(w->done);
}

static gchar *
read_all(
	const gchar *path
){
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

/* ── the I/O thread ──────────────────────────────────────────────────── */

static void
on_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *w = user_data;

	(void)source;
	w->ok = lattice_file_write_finish(result, &w->error);
	w->done = TRUE;
}

static void
on_flushed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *w = user_data;

	(void)source;
	w->ok = lattice_io_flush_finish(result, &w->error);
	w->done = TRUE;
}

static void
on_wiped(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *w = user_data;

	(void)source;
	w->ok = lattice_file_wipe_dir_finish(result, &w->error);
	w->done = TRUE;
}

/* writes run in order (the last one wins), 0600 in a new 0700 folder;
 * a flush answers after everything queued before it */
static void
test_writes_in_order(void)
{
	g_autofree gchar *dir = g_build_filename(g_get_tmp_dir(), "io", "deep", NULL);
	g_autofree gchar *path = g_build_filename(dir, "file.txt", NULL);
	g_autofree gchar *text = NULL;
	Wait last = { 0 };
	Wait flushed = { 0 };
	GStatBuf st;
	guint i;

	for (i = 0; i < 20; i++)
	{
		g_autofree gchar *body = g_strdup_printf("write %u", i);
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

		lattice_file_write_async(path, bytes, 0600, NULL, i == 19 ? on_written : NULL, i == 19 ? &last : NULL);
	}
	lattice_io_flush_async(NULL, on_flushed, &flushed);
	spin(&flushed);
	g_assert_true(flushed.ok);
	spin(&last);
	g_assert_no_error(last.error);
	text = read_all(path);
	g_assert_cmpstr(text, ==, "write 19");
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	g_assert_cmpint(g_stat(dir, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
}

/* a failed write is an error for its caller, not a crash */
static void
test_write_failure(void)
{
	g_autoptr(GBytes) bytes = g_bytes_new_static("x", 1);
	g_autofree gchar *blocker = g_build_filename(g_get_tmp_dir(), "io-blocker", NULL);
	g_autofree gchar *path = g_build_filename(blocker, "file.txt", NULL);
	Wait w = { 0 };

	g_assert_true(g_file_set_contents(blocker, "a file, not a folder", -1, NULL));
	lattice_file_write_async(path, bytes, 0600, NULL, on_written, &w);
	spin(&w);
	g_assert_false(w.ok);
	g_assert_nonnull(w.error);
	g_clear_error(&w.error);
}

/* a private folder wiped on the thread */
static void
test_wipe(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = lattice_file_make_private_dir("lattice-iotest", &error);
	g_autofree gchar *file = NULL;
	Wait w = { 0 };

	g_assert_no_error(error);
	file = g_build_filename(dir, "secret", NULL);
	g_assert_true(g_file_set_contents(file, "secret", -1, NULL));
	lattice_file_wipe_dir_async(dir, NULL, on_wiped, &w);
	spin(&w);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
}

/* ── the configuration ───────────────────────────────────────────────── */

static void
on_config_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *w = user_data;

	w->ok = lattice_config_save_finish(LATTICE_CONFIG(source), result, &w->error);
	w->done = TRUE;
}

/* saves queued back to back all succeed (each expects the one before);
 * a hand edit on disk is a conflict and the file is kept */
static void
test_config_save(void)
{
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "cfg", "config.yaml", NULL);
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	Wait a = { 0 };
	Wait b = { 0 };
	Wait c = { 0 };

	lattice_config_set_save_path(config, path);
	g_assert_true(lattice_config_set_string(config, "ui.theme", "nord", &error));
	lattice_config_save_async(config, NULL, on_config_saved, &a);
	g_assert_true(lattice_config_set_boolean(config, "ui.compact", TRUE, &error));
	lattice_config_save_async(config, NULL, on_config_saved, &b);
	spin(&a);
	spin(&b);
	g_assert_no_error(a.error);
	g_assert_no_error(b.error);
	g_assert_cmpstr(lattice_config_get_path(config), ==, path);
	text = read_all(path);
	g_assert_nonnull(strstr(text, "theme: nord"));
	g_assert_nonnull(strstr(text, "compact: true"));
	g_clear_pointer(&text, g_free);

	/* edited by hand: refused, the edit kept; a later save is refused too */
	g_assert_true(g_file_set_contents(path, "ui:\n  theme: dark  # by hand\n", -1, NULL));
	g_assert_true(lattice_config_set_string(config, "ui.theme", "light", &error));
	lattice_config_save_async(config, NULL, on_config_saved, &c);
	spin(&c);
	g_assert_error(c.error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&c.error);
	text = read_all(path);
	g_assert_nonnull(strstr(text, "by hand"));
	g_clear_pointer(&text, g_free);
	memset(&c, 0, sizeof c);
	lattice_config_save_async(config, NULL, on_config_saved, &c);
	spin(&c);
	g_assert_error(c.error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&c.error);
}

/* ── drafts ──────────────────────────────────────────────────────────── */

static void
on_drafts_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *w = user_data;

	w->ok = lattice_draft_store_load_finish(LATTICE_DRAFT_STORE(source), result, &w->error);
	w->done = TRUE;
}

/* the file is read off the main loop; a room changed meanwhile keeps the
 * change, a room cleared meanwhile stays cleared, and a save asked for
 * while reading waits, so no draft on disk is lost */
static void
test_drafts(void)
{
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "drafts", "drafts.yaml", NULL);
	g_autoptr(LatticeDraftStore) first = lattice_draft_store_new(path);
	g_autoptr(LatticeDraftStore) second = NULL;
	g_autoptr(LatticeDraftStore) third = NULL;
	g_autoptr(GError) error = NULL;
	Wait w = { 0 };
	guint notified = 0;

	g_assert_true(lattice_draft_store_set(first, "!a:example.org", "from disk a", &error));
	g_assert_true(lattice_draft_store_set(first, "!b:example.org", "from disk b", &error));
	g_assert_true(lattice_draft_store_set(first, "!c:example.org", "from disk c", &error));
	g_assert_true(lattice_draft_store_save(first, &error));

	second = lattice_draft_store_new(path);
	g_signal_connect_swapped(second, "notify::loaded", G_CALLBACK(g_atomic_int_inc), &notified);
	lattice_draft_store_load_async(second, NULL, on_drafts_loaded, &w);
	g_assert_false(lattice_draft_store_get_loaded(second));
	/* while it reads: one room typed in, one cleared, and a save */
	g_assert_true(lattice_draft_store_set(second, "!a:example.org", "typed now", &error));
	g_assert_true(lattice_draft_store_set(second, "!b:example.org", NULL, &error));
	lattice_draft_store_save_in_background(second);
	spin(&w);
	g_assert_true(w.ok);
	g_assert_true(lattice_draft_store_get_loaded(second));
	g_assert_cmpuint(notified, ==, 1);
	g_assert_cmpstr(lattice_draft_store_get(second, "!a:example.org"), ==, "typed now");
	g_assert_null(lattice_draft_store_get(second, "!b:example.org"));
	g_assert_cmpstr(lattice_draft_store_get(second, "!c:example.org"), ==, "from disk c");

	/* the deferred save wrote the merged set */
	lattice_io_flush();
	third = lattice_draft_store_new(path);
	g_assert_true(lattice_draft_store_load(third, &error));
	g_assert_cmpstr(lattice_draft_store_get(third, "!a:example.org"), ==, "typed now");
	g_assert_null(lattice_draft_store_get(third, "!b:example.org"));
	g_assert_cmpstr(lattice_draft_store_get(third, "!c:example.org"), ==, "from disk c");
}

/* ── sticker packs ───────────────────────────────────────────────────── */

static void
on_stickers_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *w = user_data;

	w->ok = lattice_sticker_store_load_finish(LATTICE_STICKER_STORE(source), result, &w->error);
	w->done = TRUE;
}

/* the packs are read on a worker; until then nothing local is listed */
static void
test_sticker_packs(void)
{
	g_autofree gchar *user = g_build_filename(g_get_tmp_dir(), "stickers-user", NULL);
	g_autofree gchar *pack = g_build_filename(user, "cats", NULL);
	g_autofree gchar *manifest = g_build_filename(pack, "pack.yaml", NULL);
	g_autofree gchar *image = g_build_filename(pack, "loaf.png", NULL);
	g_autoptr(LatticeStickerStore) store = lattice_sticker_store_new(NULL);
	/* a 1x1 PNG header is all the probe reads */
	static const guint8 png[] = {
		0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R',
		0, 0, 0, 1, 0, 0, 0, 1, 8, 6, 0, 0, 0, 0x1f, 0x15, 0xc4, 0x89
	};
	Wait w = { 0 };
	guint loaded = 0;

	g_assert_cmpint(g_mkdir_with_parents(pack, 0700), ==, 0);
	g_assert_true(g_file_set_contents(manifest, "id: cats\nname: Cats\n", -1, NULL));
	g_assert_true(g_file_set_contents(image, (const gchar *)png, sizeof png, NULL));
	lattice_sticker_store_set_user_dir(store, user);
	g_signal_connect_swapped(store, "loaded", G_CALLBACK(g_atomic_int_inc), &loaded);
	lattice_sticker_store_load_async(store, NULL, on_stickers_loaded, &w);
	g_assert_true(lattice_sticker_store_is_loading(store));
	g_assert_false(lattice_sticker_store_is_loaded(store));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_sticker_store_get_packs(store)), ==, 0);
	spin(&w);
	g_assert_true(w.ok);
	g_assert_false(lattice_sticker_store_is_loading(store));
	g_assert_true(lattice_sticker_store_is_loaded(store));
	g_assert_cmpuint(loaded, ==, 1);
	g_assert_nonnull(lattice_sticker_store_lookup_pack(store, "cats"));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/io/writes-in-order", test_writes_in_order);
	g_test_add_func("/io/write-failure", test_write_failure);
	g_test_add_func("/io/wipe", test_wipe);
	g_test_add_func("/io/config-save", test_config_save);
	g_test_add_func("/io/drafts", test_drafts);
	g_test_add_func("/io/sticker-packs", test_sticker_packs);
	return g_test_run();
}
