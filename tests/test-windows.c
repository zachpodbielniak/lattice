/* test-windows.c - what src/compat/lattice-windows.c promises
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Windows only (make WINDOWS=1 windows-tests); skipped elsewhere.  The
 * calls are the ones the library makes: open(), flock(), mkdtemp(), ...
 * are lattice-windows.h's here.
 */

#include <lattice.h>
#include <string.h>

#ifdef G_OS_WIN32

#include <glib/gstdio.h>
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

static gchar *
scratch(void)
{
	g_autoptr(GError) error = NULL;
	gchar *dir = lattice_file_make_private_dir("lattice-test", &error);

	g_assert_no_error(error);
	return dir;
}

/* Who may do what with @path, as text (SDDL). */
static gchar *
access_list(
	const gchar *path
){
	g_autofree wchar_t *name = g_utf8_to_utf16(path, -1, NULL, NULL, NULL);
	PSECURITY_DESCRIPTOR descriptor = NULL;
	wchar_t *text = NULL;
	gchar *out;

	g_assert_cmpint(GetNamedSecurityInfoW(name, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, NULL, NULL,
	                                      &descriptor), ==, ERROR_SUCCESS);
	g_assert_true(ConvertSecurityDescriptorToStringSecurityDescriptorW(descriptor, SDDL_REVISION_1,
	                                                                  DACL_SECURITY_INFORMATION, &text, NULL));
	out = g_utf16_to_utf8(text, -1, NULL, NULL, NULL);
	LocalFree(text);
	LocalFree(descriptor);
	return out;
}

/* Nobody but the user, SYSTEM and Administrators, in a made directory and
 * in what is made inside it. */
static void
test_private_dir(void)
{
	g_autofree gchar *dir = scratch();
	g_autofree gchar *deep = g_build_filename(dir, "a", "b", NULL);
	const gchar *paths[2];
	guint i;

	g_assert_cmpint(g_mkdir_with_parents(deep, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(deep, 0700), ==, 0);
	paths[0] = dir;
	paths[1] = deep;
	for (i = 0; i < G_N_ELEMENTS(paths); i++)
	{
		g_autofree gchar *list = access_list(paths[i]);

		g_test_message("%s", list);
		/* everyone, users, authenticated users, guests */
		g_assert_null(strstr(list, ";;;WD)"));
		g_assert_null(strstr(list, ";;;BU)"));
		g_assert_null(strstr(list, ";;;AU)"));
		g_assert_null(strstr(list, ";;;BG)"));
		g_assert_nonnull(strstr(list, ";;;SY)"));
	}
}

static void
test_nofollow(void)
{
	g_autofree gchar *dir = scratch();
	g_autofree gchar *file = g_build_filename(dir, "gr\xc3\xb6\xc3\x9f""e.txt", NULL);
	g_autofree gchar *link = g_build_filename(dir, "link.txt", NULL);
	g_autofree wchar_t *wide_file = g_utf8_to_utf16(file, -1, NULL, NULL, NULL);
	g_autofree wchar_t *wide_link = g_utf8_to_utf16(link, -1, NULL, NULL, NULL);
	struct stat st;
	gint fd;

	fd = open(file, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(write(fd, "a\nb", 3), ==, 3);
	g_assert_cmpint(fsync(fd), ==, 0);
	g_assert_cmpint(fstat(fd, &st), ==, 0);
	/* no line ending was rewritten */
	g_assert_cmpint(st.st_size, ==, 3);
	g_assert_true(S_ISREG(st.st_mode));
	g_assert_cmpint(st.st_mtim.tv_sec, >, 1700000000);
	close(fd);
	/* and GLib sees the same name */
	g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));
	g_assert_cmpint(open(file, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600), <, 0);
	g_assert_cmpint(errno, ==, EEXIST);
	if (!CreateSymbolicLinkW(wide_link, wide_file, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
	{
		g_test_skip("no symbolic links here (Developer Mode is off)");
		return;
	}
	g_assert_cmpint(lstat(link, &st), ==, 0);
	g_assert_true(S_ISLNK(st.st_mode));
	g_assert_cmpint(open(link, O_RDONLY | O_NOFOLLOW), <, 0);
	g_assert_cmpint(errno, ==, ELOOP);
	fd = open(link, O_RDONLY);
	g_assert_cmpint(fd, >=, 0);
	close(fd);
}

/* Bytes stay bytes, however a library opens its file: an encrypted secret
 * with a 0x0a in it was once written as 0x0d 0x0a, and never opened again. */
static void
test_binary(void)
{
	static const gchar bytes[] = "a\nb\r\n\x1a\nc";
	g_autofree gchar *dir = scratch();
	g_autofree gchar *made = g_build_filename(dir, "made-XXXXXX", NULL);
	g_autofree gchar *plain = g_build_filename(dir, "plain", NULL);
	g_autofree gchar *back = NULL;
	gsize length;
	FILE *file;
	gint fd;

	fd = g_mkstemp_full(made, O_WRONLY | O_CLOEXEC, 0600);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(write(fd, bytes, sizeof(bytes)), ==, (gint)sizeof(bytes));
	close(fd);
	g_assert_true(g_file_get_contents(made, &back, &length, NULL));
	g_assert_cmpmem(back, length, bytes, sizeof(bytes));
	g_clear_pointer(&back, g_free);
	file = g_fopen(plain, "w");
	g_assert_nonnull(file);
	g_assert_cmpuint(fwrite(bytes, 1, sizeof(bytes), file), ==, sizeof(bytes));
	fclose(file);
	g_assert_true(g_file_get_contents(plain, &back, &length, NULL));
	g_assert_cmpmem(back, length, bytes, sizeof(bytes));
}

static gpointer
hold_open(
	gpointer data
){
	g_usleep(300 * 1000);
	close(GPOINTER_TO_INT(data));
	return NULL;
}

/* Saving waits for whoever reads the file just now (a virus scanner). */
static void
test_replace_open(void)
{
	g_autofree gchar *dir = scratch();
	g_autofree gchar *file = g_build_filename(dir, "config.yaml", NULL);
	g_autofree gchar *back = NULL;
	g_autoptr(GError) error = NULL;
	GThread *thread;
	gint fd;

	g_assert_true(g_file_set_contents(file, "old", -1, NULL));
	fd = open(file, O_RDONLY);
	g_assert_cmpint(fd, >=, 0);
	thread = g_thread_new("reader", hold_open, GINT_TO_POINTER(fd));
	lattice_file_write_atomic(file, "new", -1, 0600, &error);
	g_assert_no_error(error);
	g_thread_join(thread);
	g_assert_true(g_file_get_contents(file, &back, NULL, NULL));
	g_assert_cmpstr(back, ==, "new");
}

static void
test_lock(void)
{
	g_autofree gchar *dir = scratch();
	g_autofree gchar *file = g_build_filename(dir, "lock", NULL);
	gint a = open(file, O_RDWR | O_CREAT, 0600);
	gint b = open(file, O_RDWR, 0);

	g_assert_cmpint(flock(a, LOCK_EX | LOCK_NB), ==, 0);
	g_assert_cmpint(flock(b, LOCK_EX | LOCK_NB), <, 0);
	g_assert_cmpint(errno, ==, EWOULDBLOCK);
	/* what is locked can still be written */
	g_assert_cmpint(write(b, "x", 1), ==, 1);
	close(a);
	g_assert_cmpint(flock(b, LOCK_EX | LOCK_NB), ==, 0);
	close(b);
}

static void
test_resolve_inside(void)
{
	static const gchar * const bad[] = { "C:x", "C:/Windows/win.ini", "..\\x", "a\\b", "x.png:hidden", "/x", "../x",
	                                     "" };
	g_autofree gchar *dir = scratch();
	g_autofree gchar *file = g_build_filename(dir, "x.png", NULL);
	g_autofree gchar *inside = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	g_assert_true(g_file_set_contents(file, "x", 1, NULL));
	inside = lattice_path_resolve_inside(dir, "x.png", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_suffix(inside, "\\x.png"));
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_assert_null(lattice_path_resolve_inside(dir, bad[i], &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
		g_clear_error(&error);
	}
}

/* Names strangers give their files. */
static void
test_names(void)
{
	static const gchar * const names[][2] = {
		{ "photo.jpg", "photo.jpg" },
		{ "..\\..\\evil.bat", "evil.bat" },
		{ "notes.txt:payload.exe", "notes.txt_payload.exe" },
		{ "CON.txt", "_CON.txt" },
		{ "nul", "_nul" },
		{ "COM1.png", "_COM1.png" },
		{ "console.txt", "console.txt" },
		{ "a?b*c.png", "a_b_c.png" },
		{ "setup.exe. . ", "setup.exe" },
		{ "...", "file" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *name = lattice_media_suggest_filename(names[i][0], NULL);

		g_assert_cmpstr(name, ==, names[i][1]);
	}
}

/* The store's lock, and that no system folder is read. */
static void
test_places(void)
{
	g_auto(GStrv) themes = lattice_theme_get_shipped_dirs();
	guint i;

	for (i = 0; themes[i] != NULL; i++)
	{
		g_assert_null(strstr(themes[i], "ProgramData"));
		g_assert_true(g_ascii_isalpha(themes[i][0]) && themes[i][1] == ':');
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/windows/private-dir", test_private_dir);
	g_test_add_func("/windows/nofollow", test_nofollow);
	g_test_add_func("/windows/binary", test_binary);
	g_test_add_func("/windows/replace-open", test_replace_open);
	g_test_add_func("/windows/lock", test_lock);
	g_test_add_func("/windows/resolve-inside", test_resolve_inside);
	g_test_add_func("/windows/names", test_names);
	g_test_add_func("/windows/places", test_places);
	return g_test_run();
}

#else

static void
test_skipped(void)
{
	g_test_skip("Windows only");
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/windows/skipped", test_skipped);
	return g_test_run();
}

#endif
