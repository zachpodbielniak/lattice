/* test-file-fetch.c - files that are not on this system's disk
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   - /file-fetch/local: a file with a path is read where it is
 *   - /file-fetch/copied: one without (on Android, a document of another
 *     app) is copied into a directory only the user can enter, under its
 *     own name made safe
 *   - /file-fetch/missing: what cannot be read is an error, and leaves no
 *     directory behind
 *   - /file-fetch/content-path: what a document calls its path is never
 *     used as one
 *   - /file-fetch/deliver: replaces what was there; a failure in the
 *     middle leaves it as it was
 *   - /file-fetch/leftovers: private directories made before a time go,
 *     newer ones and other people's names stay
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <utime.h>

/* ── a document: a GFile that lies about its path, as Android's does ─── */

typedef struct
{
	GObject  parent;
	gchar   *path;
	gchar   *name;
	gchar   *contents;
} Document;

typedef struct
{
	GObjectClass parent_class;
} DocumentClass;

static void document_file_init(GFileIface *iface);
static GType document_get_type(void);
G_DEFINE_TYPE_WITH_CODE(Document, document, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE(G_TYPE_FILE, document_file_init))

static void
document_finalize(
	GObject *object
){
	Document *self = (Document *)object;

	g_free(self->path);
	g_free(self->name);
	g_free(self->contents);
	G_OBJECT_CLASS(document_parent_class)->finalize(object);
}

static void
document_class_init(
	DocumentClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = document_finalize;
}

static void
document_init(
	Document *self
){
	(void)self;
}

static gboolean
document_has_uri_scheme(
	GFile      *file,
	const char *scheme
){
	(void)file;
	return g_ascii_strcasecmp(scheme, "content") == 0;
}

static char *
document_get_path(
	GFile *file
){
	return g_strdup(((Document *)file)->path);
}

static gboolean
document_is_native(
	GFile *file
){
	(void)file;
	return FALSE;
}

static GFileInfo *
document_query_info(
	GFile                *file,
	const char           *attributes,
	GFileQueryInfoFlags   flags,
	GCancellable         *cancellable,
	GError              **error
){
	GFileInfo *info = g_file_info_new();

	(void)attributes;
	(void)flags;
	(void)cancellable;
	(void)error;
	g_file_info_set_display_name(info, ((Document *)file)->name);
	return info;
}

/* GFile wants a GFileInputStream: the contents by way of a file */
static GFileInputStream *
document_read(
	GFile         *file,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GFileIOStream) io = NULL;
	g_autoptr(GFile) backing = g_file_new_tmp("lattice-test-document-XXXXXX", &io, NULL);
	g_autofree gchar *path = g_file_get_path(backing);
	GFileInputStream *in;

	g_clear_object(&io);   /* Windows replaces no open file */
	g_assert_true(g_file_set_contents(path, ((Document *)file)->contents, -1, NULL));
	in = g_file_read(backing, cancellable, error);
	(void)g_unlink(path);
	return in;
}

static void
document_file_init(
	GFileIface *iface
){
	iface->has_uri_scheme = document_has_uri_scheme;
	iface->get_path = document_get_path;
	iface->is_native = document_is_native;
	iface->query_info = document_query_info;
	iface->read_fn = document_read;
}

static GFile *
document_new(
	const gchar *path,
	const gchar *name,
	const gchar *contents
){
	Document *self = g_object_new(document_get_type(), NULL);

	self->path = g_strdup(path);
	self->name = g_strdup(name);
	self->contents = g_strdup(contents);
	return G_FILE(self);
}

/* ── the tests ───────────────────────────────────────────────────────── */

static void
test_local(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("lattice-fetch-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "note.txt", NULL);
	g_autofree gchar *copied = NULL;
	g_autofree gchar *got = NULL;
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_set_contents(path, "here", -1, NULL));
	got = lattice_file_fetch(file, &copied, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(got, ==, path);
	g_assert_null(copied);
	(void)g_unlink(path);
	(void)g_rmdir(dir);
}

static void
check_copy(
	const gchar *name,
	const gchar *want_name
){
	g_autoptr(GFile) file = document_new("/document/image:33", name, "a picture");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = lattice_file_fetch(file, &dir, &error);
	g_autofree gchar *base = NULL;
	g_autofree gchar *parent = NULL;
	g_autofree gchar *contents = NULL;
	struct stat st;

	g_assert_no_error(error);
	g_assert_nonnull(path);
	g_assert_nonnull(dir);
	parent = g_path_get_dirname(path);
	base = g_path_get_basename(path);
	g_assert_cmpstr(parent, ==, dir);
	if (want_name != NULL)
		g_assert_cmpstr(base, ==, want_name);
	g_assert_cmpuint(strlen(base), <=, 200);
	g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
	g_assert_cmpstr(contents, ==, "a picture");
	g_assert_cmpint(lstat(dir, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	g_assert_cmpint(lstat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	lattice_file_wipe_dir(dir);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
}

static void
test_copied(void)
{
	g_autofree gchar *many = g_strnfill(400, 'x');
	g_autofree gchar *long_name = g_strconcat(many, ".jpeg", NULL);
	g_autofree gchar *wide = NULL;
	g_autoptr(GString) emoji = g_string_new(NULL);
	guint i;

	check_copy("holiday.png", "holiday.png");
	check_copy("caf\xc3\xa9 \xf0\x9f\x8f\x96.png", "caf\xc3\xa9 \xf0\x9f\x8f\x96.png");
	/* a name is a name: it leads nowhere */
	check_copy("../../etc/passwd", ".._.._etc_passwd");
	check_copy("..", "file");
	check_copy("", "file");
	check_copy("a\nb.txt", "a_b.txt");
	check_copy(long_name, NULL);
	/* cut between characters, not through one */
	for (i = 0; i < 80; i++)
		g_string_append(emoji, "\xf0\x9f\x8f\x96");
	wide = g_strconcat(emoji->str, ".png", NULL);
	check_copy(wide, NULL);
}

static void
test_missing(void)
{
	g_autoptr(GFile) file = g_file_new_for_uri("resource:///org/lattice/no-such-thing");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = lattice_file_fetch(file, &dir, &error);

	g_assert_null(path);
	g_assert_null(dir);
	g_assert_nonnull(error);
}

static void
test_content_path(void)
{
	g_autofree gchar *own = g_dir_make_tmp("lattice-fetch-XXXXXX", NULL);
	g_autofree gchar *secret = g_build_filename(own, "store.db", NULL);
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	g_autoptr(GFile) file = document_new(secret, "invoice.pdf", "an invoice");
	g_autoptr(GError) error = NULL;

	/* another app names a file that exists, one of ours */
	g_assert_true(g_file_set_contents(secret, "the keys", -1, NULL));
	path = lattice_file_fetch(file, &dir, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(path, !=, secret);
	g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
	g_assert_cmpstr(contents, ==, "an invoice");
	lattice_file_wipe_dir(dir);
	(void)g_unlink(secret);
	(void)g_rmdir(own);
}

/* a stream that breaks off */
typedef struct
{
	GInputStream parent;
	gboolean     begun;
} Broken;

typedef struct
{
	GInputStreamClass parent_class;
} BrokenClass;

static GType broken_get_type(void);
G_DEFINE_TYPE(Broken, broken, G_TYPE_INPUT_STREAM)

static gssize
broken_read(
	GInputStream  *stream,
	void          *buffer,
	gsize          count,
	GCancellable  *cancellable,
	GError       **error
){
	Broken *self = (Broken *)stream;

	(void)cancellable;
	if (!self->begun && count >= 4)
	{
		self->begun = TRUE;
		memcpy(buffer, "half", 4);
		return 4;
	}
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "broke off");
	return -1;
}

static void
broken_class_init(
	BrokenClass *klass
){
	G_INPUT_STREAM_CLASS(klass)->read_fn = broken_read;
}

static void
broken_init(
	Broken *self
){
	(void)self;
}

static void
test_deliver(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("lattice-fetch-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "saved.txt", NULL);
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autoptr(GInputStream) good = g_memory_input_stream_new_from_data("whole", 5, NULL);
	g_autoptr(GInputStream) bad = g_object_new(broken_get_type(), NULL);
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_set_contents(path, "old and longer", -1, NULL));
	g_assert_true(lattice_file_deliver(file, good, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(path, &first, NULL, NULL));
	g_assert_cmpstr(first, ==, "whole");

	g_assert_false(lattice_file_deliver(file, bad, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_assert_true(g_file_get_contents(path, &second, NULL, NULL));
	g_assert_cmpstr(second, ==, "whole");
	(void)g_unlink(path);
	(void)g_rmdir(dir);
}

static void
test_leftovers(void)
{
	g_autofree gchar *old = lattice_file_make_private_dir("lattice-document", NULL);
	g_autofree gchar *fresh = lattice_file_make_private_dir("lattice-document", NULL);
	g_autofree gchar *base = g_path_get_dirname(old);
	g_autofree gchar *other = g_build_filename(base, "lattice-notes", NULL);
	g_autofree gchar *file = g_build_filename(old, "photo.png", NULL);
	struct utimbuf then = { 1000000, 1000000 };

#ifdef G_OS_WIN32
	g_test_skip("utime() sets no time of a folder there");
	return;
#endif
	g_assert_true(g_file_set_contents(file, "left behind", -1, NULL));
	g_assert_cmpint(g_mkdir(other, 0700), ==, 0);
	g_assert_cmpint(utime(old, &then), ==, 0);
	g_assert_cmpint(utime(other, &then), ==, 0);
	lattice_file_wipe_private_dirs((gint64)2000000 * G_USEC_PER_SEC);
	g_assert_false(g_file_test(old, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(fresh, G_FILE_TEST_IS_DIR));
	g_assert_true(g_file_test(other, G_FILE_TEST_IS_DIR));
	lattice_file_wipe_dir(fresh);
	(void)g_rmdir(other);
}

int
main(
	int   argc,
	char *argv[]
){
	g_autofree gchar *runtime = NULL;
	gint status;

	/* a runtime directory of its own: test_leftovers() clears it */
	runtime = g_dir_make_tmp("lattice-test-runtime-XXXXXX", NULL);
	g_assert_nonnull(runtime);
	g_assert_true(g_setenv("XDG_RUNTIME_DIR", runtime, TRUE));
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/file-fetch/local", test_local);
	g_test_add_func("/file-fetch/copied", test_copied);
	g_test_add_func("/file-fetch/missing", test_missing);
	g_test_add_func("/file-fetch/content-path", test_content_path);
	g_test_add_func("/file-fetch/deliver", test_deliver);
	g_test_add_func("/file-fetch/leftovers", test_leftovers);
	status = g_test_run();
	(void)g_rmdir(runtime);
	return status;
}
