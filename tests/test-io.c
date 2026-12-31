/* test-io.c - nothing that can block runs on the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The ordered I/O thread (lattice_io_run_in_thread(), writes, wipes,
 * flushes) and the asynchronous forms built on it: configuration saves
 * (in order; what another program wrote meanwhile stays), drafts (the file
 * read off the main loop, merged with what changed meanwhile, also by
 * another client), sticker packs (read on a worker, swapped in on the main
 * loop).
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>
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

static void
on_key(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	g_string_append_printf(user_data, "%s ", key);
}

static void
on_save_failed(
	LatticeConfig *config,
	const gchar   *message,
	gpointer       user_data
){
	gchar **into = user_data;

	(void)config;
	g_free(*into);
	*into = g_strdup(message);
}

static gboolean
on_time(
	gpointer user_data
){
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

static void
run_for(
	guint ms
){
	gboolean over = FALSE;

	g_timeout_add(ms, on_time, &over);
	while (!over)
		g_main_context_iteration(NULL, TRUE);
}

/* saves queued back to back all succeed (each expects the one before);
 * what was edited by hand stays, with the new value on top; a file that is
 * no configuration any more is left alone, and nothing is given up */
static void
test_config_save(void)
{
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "cfg", "config.yaml", NULL);
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *theme = NULL;
	g_autofree gchar *failed = NULL;
	GString *keys = g_string_new(" ");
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

	/* edited by hand: another option, a comment, a key nobody knows, and
	 * the option that is changed here as well */
	g_assert_true(g_file_set_contents(path, "# mine\nui:\n  theme: dark  # by hand\n  zoom: 120\n  my_note: keep\n", -1,
	                                  NULL));
	g_assert_true(lattice_config_set_string(config, "ui.theme", "light", &error));
	g_signal_connect(config, "changed", G_CALLBACK(on_key), keys);
	lattice_config_save_async(config, NULL, on_config_saved, &c);
	/* changed once more before that is done: not undone by it */
	g_assert_true(lattice_config_set_int(config, "ui.chat_width", 900, &error));
	spin(&c);
	g_assert_no_error(c.error);
	text = read_all(path);
	g_assert_nonnull(strstr(text, "# mine"));
	g_assert_nonnull(strstr(text, "theme: light"));
	g_assert_nonnull(strstr(text, "# by hand"));
	g_assert_nonnull(strstr(text, "zoom: 120"));
	g_assert_nonnull(strstr(text, "my_note: keep"));
	g_assert_null(strstr(text, "chat_width: 900"));
	/* what the file has now is in force; compact went with the edit */
	g_assert_cmpint(lattice_config_get_int(config, "ui.zoom"), ==, 120);
	g_assert_false(lattice_config_get_boolean(config, "ui.compact"));
	g_assert_cmpint(lattice_config_get_int(config, "ui.chat_width"), ==, 900);
	g_assert_nonnull(strstr(keys->str, " ui.zoom "));
	g_assert_nonnull(strstr(keys->str, " ui.compact "));
	g_assert_null(strstr(keys->str, " ui.theme "));
	g_clear_pointer(&text, g_free);

	/* two at once, both meeting another file */
	g_assert_true(g_file_set_contents(path, "ui:\n  tab_width: 2\n", -1, NULL));
	memset(&a, 0, sizeof a);
	memset(&b, 0, sizeof b);
	lattice_config_save_async(config, NULL, on_config_saved, &a);
	g_assert_true(lattice_config_set_boolean(config, "ui.compact", TRUE, &error));
	lattice_config_save_async(config, NULL, on_config_saved, &b);
	spin(&a);
	spin(&b);
	g_assert_no_error(a.error);
	g_assert_no_error(b.error);
	text = read_all(path);
	g_assert_nonnull(strstr(text, "tab_width: 2"));
	g_assert_nonnull(strstr(text, "chat_width: 900"));
	g_assert_nonnull(strstr(text, "compact: true"));
	g_assert_cmpint(lattice_config_get_int(config, "ui.tab_width"), ==, 2);
	g_clear_pointer(&text, g_free);

	/* no configuration any more: left alone, and told */
	g_assert_true(g_file_set_contents(path, "ui: [\n", -1, NULL));
	g_assert_true(lattice_config_set_string(config, "ui.theme", "nord", &error));
	memset(&c, 0, sizeof c);
	lattice_config_save_async(config, NULL, on_config_saved, &c);
	spin(&c);
	g_assert_error(c.error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&c.error);
	g_signal_connect(config, "save-failed", G_CALLBACK(on_save_failed), &failed);
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*was not saved*");
	lattice_config_save_in_background(config);
	while (failed == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_test_assert_expected_messages();
	g_assert_nonnull(strstr(failed, path));
	text = read_all(path);
	g_assert_cmpstr(text, ==, "ui: [\n");
	g_clear_pointer(&text, g_free);
	theme = lattice_config_get_string(config, "ui.theme");
	g_assert_cmpstr(theme, ==, "nord");
	/* mended: the next save has it */
	g_assert_true(g_file_set_contents(path, "ui:\n  tab_width: 3\n", -1, NULL));
	memset(&c, 0, sizeof c);
	lattice_config_save_async(config, NULL, on_config_saved, &c);
	spin(&c);
	g_assert_no_error(c.error);
	text = read_all(path);
	g_assert_nonnull(strstr(text, "tab_width: 3"));
	g_assert_nonnull(strstr(text, "theme: nord"));
	g_string_free(keys, TRUE);
}

/* Both started before there was a file: the second save does not write its
 * defaults over what the first one chose. */
static void
test_config_first_save(void)
{
	g_autoptr(LatticeConfig) one = lattice_config_new();
	g_autoptr(LatticeConfig) two = lattice_config_new();
	g_autofree gchar *path = lattice_config_get_user_path();
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	Wait a = { 0 };
	Wait b = { 0 };

	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	g_assert_true(lattice_config_set_int(one, "ui.zoom", 130, &error));
	g_assert_true(lattice_config_set_string(two, "ui.theme", "nord", &error));
	lattice_config_save_async(one, NULL, on_config_saved, &a);
	lattice_config_save_async(two, NULL, on_config_saved, &b);
	spin(&a);
	spin(&b);
	g_assert_no_error(a.error);
	g_assert_no_error(b.error);
	text = read_all(path);
	g_assert_nonnull(strstr(text, "# lattice configuration"));
	g_assert_nonnull(strstr(text, "zoom: 130"));
	g_assert_nonnull(strstr(text, "theme: nord"));
	g_assert_cmpint(lattice_config_get_int(two, "ui.zoom"), ==, 130);
	g_unlink(path);
}

/* A file that is there and cannot be read is not written over: it may hold
 * what another program saved. */
static void
test_config_unreadable(void)
{
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "unreadable", "config.yaml", NULL);
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	Wait w = { 0 };
	Wait again = { 0 };

#ifdef G_OS_WIN32
	g_test_skip("file modes do not keep anybody from reading there");
	return;
#endif
	if (geteuid() == 0)
	{
		g_test_skip("root reads everything");
		return;
	}
	g_assert_true(lattice_file_write_atomic(path, "ui:\n  zoom: 100\n", -1, 0600, &error));
	config = lattice_config_new_from_file(path, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_file_write_atomic(path, "ui:\n  zoom: 100\n  theme: nord  # by hand\n", -1, 0600, &error));
	g_assert_cmpint(g_chmod(path, 0), ==, 0);
	g_assert_true(lattice_config_set_int(config, "ui.tab_width", 2, &error));
	g_assert_false(lattice_config_save(config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	lattice_config_save_async(config, NULL, on_config_saved, &w);
	spin(&w);
	g_assert_false(w.ok);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_IO);
	/* readable again: both are in it */
	g_assert_cmpint(g_chmod(path, 0600), ==, 0);
	lattice_config_save_async(config, NULL, on_config_saved, &again);
	spin(&again);
	g_assert_no_error(again.error);
	text = read_all(path);
	g_assert_nonnull(strstr(text, "# by hand"));
	g_assert_nonnull(strstr(text, "tab_width: 2"));
	g_clear_error(&w.error);
}

/* An application hears of what another program saves, once, and keeps what
 * its own user changed; a change that could not be saved is saved when the
 * file is one again. */
static void
test_config_followed(void)
{
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "followed", "config.yaml", NULL);
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) keys = g_string_new(" ");
	g_autofree gchar *failed = NULL;
	g_autofree gchar *text = NULL;
	gint64 until;

	g_assert_true(lattice_file_write_atomic(path, "ui:\n  zoom: 100\n  theme: dark\n", -1, 0600, &error));
	config = lattice_config_new_from_file(path, &error);
	g_assert_no_error(error);
	app = lattice_app_new(config);
	g_signal_connect(config, "changed", G_CALLBACK(on_key), keys);
	g_signal_connect(config, "save-failed", G_CALLBACK(on_save_failed), &failed);
	/* not saved yet */
	g_assert_true(lattice_config_set_int(config, "ui.tab_width", 2, &error));
	g_string_assign(keys, " ");
	g_assert_true(g_file_set_contents(path, "ui:\n  zoom: 100\n  theme: nord\n", -1, NULL));
	until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (g_strcmp0(lattice_theme_get_nick(lattice_app_get_theme(app)), "nord") != 0)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		g_main_context_iteration(NULL, TRUE);
	}
	g_assert_cmpstr(keys->str, ==, " ui.theme ");
	g_assert_cmpint(lattice_config_get_int(config, "ui.tab_width"), ==, 2);

	/* broken: nothing changes, and a save says so */
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*was not saved*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*not read again*");
	g_assert_true(g_file_set_contents(path, "ui: [", -1, NULL));
	lattice_config_save_in_background(config);
	run_for(900);
	g_test_assert_expected_messages();
	g_assert_nonnull(failed);
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(app)), ==, "nord");
	/* mended: what could not be saved is, without being asked again */
	g_assert_true(g_file_set_contents(path, "ui:\n  zoom: 110\n  theme: nord\n", -1, NULL));
	until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	for (;;)
	{
		g_clear_pointer(&text, g_free);
		/* Windows opens no file that is just being replaced */
		if (g_file_get_contents(path, &text, NULL, NULL) && strstr(text, "tab_width: 2") != NULL)
			break;
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		g_main_context_iteration(NULL, TRUE);
	}
	g_assert_nonnull(strstr(text, "zoom: 110"));
	g_assert_cmpint(lattice_config_get_int(config, "ui.zoom"), ==, 110);
	/* its own save is no news */
	g_string_assign(keys, " ");
	run_for(700);
	g_assert_cmpstr(keys->str, ==, " ");
}

/* The same where the file is a link: another program that writes what it
 * leads to is heard, and saving here keeps the link. */
static void
test_config_followed_link(void)
{
	g_autofree gchar *dir = g_build_filename(g_get_tmp_dir(), "followed-link", NULL);
	g_autofree gchar *file = g_build_filename(dir, "dotfiles", "config.yaml", NULL);
	g_autofree gchar *link = g_build_filename(dir, "config.yaml", NULL);
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	Wait w = { 0 };
	gint64 until;

#ifdef G_OS_WIN32
	g_test_skip("a config file that is a link is replaced by a file there");
	return;
#endif
	g_assert_true(lattice_file_write_atomic(file, "ui:\n  zoom: 100\n", -1, 0600, &error));
	g_assert_cmpint(symlink("dotfiles/config.yaml", link), ==, 0);
	config = lattice_config_new_from_file(link, &error);
	g_assert_no_error(error);
	app = lattice_app_new(config);
	/* where the link leads is found out off the main loop */
	lattice_io_flush();
	run_for(50);
	g_assert_true(lattice_file_write_atomic(file, "ui:\n  zoom: 120  # by hand\n", -1, 0600, &error));
	until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (lattice_config_get_int(config, "ui.zoom") != 120)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		g_main_context_iteration(NULL, TRUE);
	}
	g_assert_true(lattice_config_set_int(config, "ui.tab_width", 2, &error));
	lattice_config_save_async(config, NULL, on_config_saved, &w);
	spin(&w);
	g_assert_true(w.ok);
	g_assert_true(g_file_test(link, G_FILE_TEST_IS_SYMLINK));
	text = read_all(file);
	g_assert_nonnull(strstr(text, "tab_width: 2"));
	g_assert_nonnull(strstr(text, "# by hand"));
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

	g_assert_true(lattice_draft_store_set(first, NULL, "!a:example.org", "from disk a", &error));
	g_assert_true(lattice_draft_store_set(first, NULL, "!b:example.org", "from disk b", &error));
	g_assert_true(lattice_draft_store_set(first, NULL, "!c:example.org", "from disk c", &error));
	g_assert_true(lattice_draft_store_save(first, &error));

	second = lattice_draft_store_new(path);
	g_signal_connect_swapped(second, "notify::loaded", G_CALLBACK(g_atomic_int_inc), &notified);
	lattice_draft_store_load_async(second, NULL, on_drafts_loaded, &w);
	g_assert_false(lattice_draft_store_get_loaded(second));
	/* while it reads: one room typed in, one cleared, and a save */
	g_assert_true(lattice_draft_store_set(second, NULL, "!a:example.org", "typed now", &error));
	g_assert_true(lattice_draft_store_set(second, NULL, "!b:example.org", NULL, &error));
	lattice_draft_store_save_in_background(second);
	spin(&w);
	g_assert_true(w.ok);
	g_assert_true(lattice_draft_store_get_loaded(second));
	g_assert_cmpuint(notified, ==, 1);
	g_assert_cmpstr(lattice_draft_store_get(second, NULL, "!a:example.org"), ==, "typed now");
	g_assert_null(lattice_draft_store_get(second, NULL, "!b:example.org"));
	g_assert_cmpstr(lattice_draft_store_get(second, NULL, "!c:example.org"), ==, "from disk c");

	/* the deferred save wrote the merged set */
	lattice_io_flush();
	third = lattice_draft_store_new(path);
	g_assert_true(lattice_draft_store_load(third, &error));
	g_assert_cmpstr(lattice_draft_store_get(third, NULL, "!a:example.org"), ==, "typed now");
	g_assert_null(lattice_draft_store_get(third, NULL, "!b:example.org"));
	g_assert_cmpstr(lattice_draft_store_get(third, NULL, "!c:example.org"), ==, "from disk c");
}

static void
await_saved(
	LatticeDraftStore *store
){
	lattice_draft_store_save_in_background(store);
	lattice_io_flush();
	run_for(20);
	g_assert_false(lattice_draft_store_get_dirty(store));
}

/* the two clients' drafts of one file: each saves its own rooms, the later
 * change of a room stays, and one that was sent is gone for both */
static void
test_drafts_shared(void)
{
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "shared-drafts", "drafts.yaml", NULL);
	g_autoptr(LatticeDraftStore) one = lattice_draft_store_new(path);
	g_autoptr(LatticeDraftStore) two = lattice_draft_store_new(path);
	g_autoptr(LatticeDraftStore) disk = lattice_draft_store_new(path);
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_draft_store_set(one, NULL, "!both:x", "old", &error));
	g_assert_true(lattice_draft_store_save(one, &error));
	g_assert_true(lattice_draft_store_load(two, &error));

	g_assert_true(lattice_draft_store_set(one, NULL, "!a:x", "from one", &error));
	await_saved(one);
	g_assert_true(lattice_draft_store_set(two, NULL, "!b:x", "from two", &error));
	await_saved(two);
	g_assert_true(lattice_draft_store_load(disk, &error));
	g_assert_cmpstr(lattice_draft_store_get(disk, NULL, "!a:x"), ==, "from one");
	g_assert_cmpstr(lattice_draft_store_get(disk, NULL, "!b:x"), ==, "from two");
	g_assert_cmpstr(lattice_draft_store_get(disk, NULL, "!both:x"), ==, "old");

	/* a room this client has no draft of: leaving it empty is no change */
	g_assert_true(lattice_draft_store_set(two, NULL, "!a:x", "", &error));
	g_assert_true(lattice_draft_store_set(two, NULL, "!c:x", "more", &error));
	await_saved(two);
	g_assert_true(lattice_draft_store_load(disk, &error));
	g_assert_cmpstr(lattice_draft_store_get(disk, NULL, "!a:x"), ==, "from one");

	/* both change one room: the later one, whoever saves last */
	g_assert_true(lattice_draft_store_set(one, NULL, "!both:x", "earlier", &error));
	g_usleep(1100 * 1000);
	g_assert_true(lattice_draft_store_set(two, NULL, "!both:x", "later", &error));
	await_saved(two);
	await_saved(one);
	g_assert_true(lattice_draft_store_load(disk, &error));
	g_assert_cmpstr(lattice_draft_store_get(disk, NULL, "!both:x"), ==, "later");

	/* sent in one of them */
	g_assert_true(lattice_draft_store_set(two, NULL, "!both:x", NULL, &error));
	await_saved(two);
	g_assert_true(lattice_draft_store_set(one, NULL, "!a:x", "again", &error));
	await_saved(one);
	g_assert_true(lattice_draft_store_load(disk, &error));
	g_assert_null(lattice_draft_store_get(disk, NULL, "!both:x"));
	g_assert_cmpstr(lattice_draft_store_get(disk, NULL, "!a:x"), ==, "again");
	g_assert_cmpstr(lattice_draft_store_get(disk, NULL, "!c:x"), ==, "more");

#ifndef G_OS_WIN32   /* the folder holds its lock file there */
	/* a save that fails gives nothing up */
	{
		g_autofree gchar *dir = g_path_get_dirname(path);

		g_assert_cmpint(g_unlink(path), ==, 0);
		g_assert_cmpint(g_rmdir(dir), ==, 0);
		g_assert_true(g_file_set_contents(dir, "in the way", -1, NULL));
		g_assert_true(lattice_draft_store_set(one, NULL, "!d:x", "kept", &error));
		g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "drafts were not saved*");
		lattice_draft_store_save_in_background(one);
		lattice_io_flush();
		run_for(20);
		g_test_assert_expected_messages();
		g_assert_true(lattice_draft_store_get_dirty(one));
		g_assert_cmpint(g_unlink(dir), ==, 0);
		await_saved(one);
		g_assert_true(lattice_draft_store_load(disk, &error));
		g_assert_cmpstr(lattice_draft_store_get(disk, NULL, "!d:x"), ==, "kept");
	}
#endif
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

/* ── the last reference ──────────────────────────────────────────────── */

typedef struct
{
	GMutex   mutex;
	GCond    cond;
	gboolean let_go;      /* the main loop gave up its references */
	gboolean answered;
	GThread *finalized;   /* where the source object went away */
} LastReference;

static void
last_reference_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	LastReference *last = data;

	(void)source;
	(void)cancellable;
	/* the answer is out before the job ends: this thread's reference is
	 * the last one from here on */
	g_task_return_boolean(task, TRUE);
	g_mutex_lock(&last->mutex);
	while (!last->let_go)
		g_cond_wait(&last->cond, &last->mutex);
	g_mutex_unlock(&last->mutex);
}

static void
on_last_reference_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LastReference *last = user_data;

	(void)source;
	g_assert_true(g_task_propagate_boolean(G_TASK(result), NULL));
	last->answered = TRUE;
}

static void
on_last_reference_gone(
	gpointer  data,
	GObject  *where
){
	LastReference *last = data;

	(void)where;
	g_atomic_pointer_set(&last->finalized, g_thread_self());
}

/* A job's source object goes away on the main loop, never on the I/O
 * thread, even when the job's reference was the last. */
static void
test_last_reference(void)
{
	LastReference last = { 0 };
	GObject *source = g_object_new(G_TYPE_OBJECT, NULL);
	GTask *task;

	g_mutex_init(&last.mutex);
	g_cond_init(&last.cond);
	g_object_weak_ref(source, on_last_reference_gone, &last);
	task = g_task_new(source, NULL, on_last_reference_answer, &last);
	g_task_set_task_data(task, &last, NULL);
	lattice_io_run_in_thread(task, last_reference_thread);
	g_object_unref(task);
	g_object_unref(source);
	while (!last.answered)
		g_main_context_iteration(NULL, TRUE);
	/* the answer's own source lets go of the task as well */
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_null(g_atomic_pointer_get(&last.finalized));
	g_mutex_lock(&last.mutex);
	last.let_go = TRUE;
	g_cond_signal(&last.cond);
	g_mutex_unlock(&last.mutex);
	lattice_io_flush();
	while (g_atomic_pointer_get(&last.finalized) == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(last.finalized == g_thread_self());
	g_mutex_clear(&last.mutex);
	g_cond_clear(&last.cond);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/io/writes-in-order", test_writes_in_order);
	g_test_add_func("/io/last-reference", test_last_reference);
	g_test_add_func("/io/write-failure", test_write_failure);
	g_test_add_func("/io/wipe", test_wipe);
	g_test_add_func("/io/config-save", test_config_save);
	g_test_add_func("/io/config-first-save", test_config_first_save);
	g_test_add_func("/io/config-unreadable", test_config_unreadable);
	g_test_add_func("/io/config-followed", test_config_followed);
	g_test_add_func("/io/config-followed-link", test_config_followed_link);
	g_test_add_func("/io/drafts", test_drafts);
	g_test_add_func("/io/drafts-shared", test_drafts_shared);
	g_test_add_func("/io/sticker-packs", test_sticker_packs);
	return g_test_run();
}
