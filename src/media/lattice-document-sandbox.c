/* lattice-document-sandbox.c - a PDF read by poppler's tools in a sandbox
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each question about a PDF is one short process: pdfinfo (how many pages,
 * how large), pdftoppm (one page as plain pixels) or pdftotext (its
 * words).  It runs under bubblewrap, as the image loaders do, and has
 *
 *   - no network, no other process in sight, no capability, an empty
 *     environment;
 *   - of the files only /usr (read-only) and the font configuration, and a
 *     /tmp of its own in memory: nothing of the user's;
 *   - the PDF as its standard input, and its standard output to answer;
 *   - limits on memory, processor time and the length of the answer, and it
 *     is killed after READ_TIMEOUT_S or when the question is cancelled.
 *
 * Without bubblewrap or poppler there is no answer: a PDF is never read
 * outside of the sandbox.  In an AppImage both come with it
 * (data/appimage/bwrap shows the sandbox the AppImage's files).
 */

#include "media/lattice-document-private.h"

#if defined(__linux__) && !defined(__ANDROID__)

#include <errno.h>
#include <fcntl.h>
#include <gio/gunixinputstream.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#define READ_TIMEOUT_S   (30)
#define MAX_MEMORY_BYTES (G_GUINT64_CONSTANT(2) * 1024 * 1024 * 1024)

/* In the child, before it is bwrap: only calls that are safe there. */
static void
limit_child(
	gpointer user_data
){
	struct rlimit memory = { MAX_MEMORY_BYTES, MAX_MEMORY_BYTES };
	struct rlimit seconds = { READ_TIMEOUT_S, READ_TIMEOUT_S };
	struct rlimit none = { 0, 0 };

	(void)user_data;
	(void)setrlimit(RLIMIT_AS, &memory);
	(void)setrlimit(RLIMIT_CPU, &seconds);
	(void)setrlimit(RLIMIT_CORE, &none);
}

/*
 * read_all:
 *
 * What comes from @from until its end, at most @max bytes, for at most
 * READ_TIMEOUT_S.
 */
static GByteArray *
read_all(
	gint           from,
	gsize          max,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GByteArray) out = g_byte_array_new();
	g_autofree guint8 *buffer = g_malloc(65536);
	gint64 deadline = g_get_monotonic_time() + READ_TIMEOUT_S * G_USEC_PER_SEC;
	GPollFD fds[2];
	gboolean can_cancel;

	fds[0].fd = from;
	fds[0].events = G_IO_IN | G_IO_HUP | G_IO_ERR;
	can_cancel = cancellable != NULL && g_cancellable_make_pollfd(cancellable, &fds[1]);
	while (TRUE)
	{
		gint64 left = deadline - g_get_monotonic_time();
		gssize n;

		fds[0].revents = 0;
		fds[1].revents = 0;
		if (left <= 0 || g_cancellable_is_cancelled(cancellable))
			break;
		if (g_poll(fds, can_cancel ? 2 : 1, (gint)(left / 1000) + 1) < 0 && errno != EINTR)
			break;
		if (fds[0].revents == 0)
			continue;
		n = read(from, buffer, 65536);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0 || out->len + (gsize)n > max)
		{
			if (n == 0)
			{
				if (can_cancel)
					g_cancellable_release_fd(cancellable);
				return g_steal_pointer(&out);
			}
			break;
		}
		g_byte_array_append(out, buffer, (guint)n);
	}
	if (can_cancel)
		g_cancellable_release_fd(cancellable);
	if (!g_cancellable_set_error_if_cancelled(cancellable, error))
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "The PDF took too long to read, or is damaged");
	return NULL;
}

/* poppler's @tool outside of the sandbox, and in it: one comes with an
 * AppImage.  NULL when it is missing. */
static gchar *
find_tool(
	const gchar  *tool,
	GError      **error
){
	const gchar *root = lattice_relocate_get_root();
	g_autofree gchar *outside = NULL;
	g_autofree gchar *inside = NULL;

	if (root != NULL)
	{
		outside = g_build_filename(root, "libexec", "poppler", tool, NULL);
		inside = g_build_filename("/lattice-app/usr/libexec/poppler", tool, NULL);
		if (g_file_test(outside, G_FILE_TEST_IS_EXECUTABLE))
			return g_steal_pointer(&inside);
		g_clear_pointer(&outside, g_free);
		g_clear_pointer(&inside, g_free);
	}
	outside = g_build_filename("/usr/bin", tool, NULL);
	if (g_file_test(outside, G_FILE_TEST_IS_EXECUTABLE))
		return g_steal_pointer(&outside);
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                    "To show a PDF, lattice needs poppler-utils installed");
	return NULL;
}

/*
 * ask:
 * @arguments: for @tool, NULL-terminated
 * @words: take its complaints too (they say when there is a password)
 * @ok: (out): whether it ended well
 *
 * Runs @tool in the sandbox with the PDF as its input.
 */
static GByteArray *
ask(
	gint                 fd,
	const gchar         *tool,
	const gchar * const *arguments,
	gboolean             words,
	gsize                max,
	gboolean            *ok,
	GCancellable        *cancellable,
	GError             **error
){
	static const gchar * const sandbox[] = {
		"--unshare-all", "--die-with-parent", "--new-session", "--cap-drop", "ALL", "--clearenv",
		"--setenv", "LC_ALL", "C.UTF-8", "--setenv", "HOME", "/tmp", "--ro-bind", "/usr", "/usr",
		"--symlink", "usr/bin", "/bin", "--symlink", "usr/lib", "/lib", "--symlink", "usr/lib64", "/lib64",
		"--ro-bind-try", "/etc/fonts", "/etc/fonts", "--ro-bind-try", "/etc/ld.so.cache", "/etc/ld.so.cache",
		"--ro-bind-try", "/etc/alternatives", "/etc/alternatives",
		"--ro-bind-try", "/var/cache/fontconfig", "/var/cache/fontconfig", "--tmpfs", "/tmp", "--dev", "/dev",
		"--chdir", "/tmp", "--", NULL
	};
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GByteArray) out = NULL;
	g_autofree gchar *bwrap = g_find_program_in_path("bwrap");
	g_autofree gchar *program = NULL;
	g_autofree gchar *name = NULL;
	gint input;
	guint i;

	*ok = FALSE;
	program = find_tool(tool, error);
	if (program == NULL)
		return NULL;
	if (bwrap == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "To show a PDF safely, lattice needs bubblewrap installed");
		return NULL;
	}
	/* opened again: a place to read from of its own, and no writing */
	name = g_strdup_printf("/proc/self/fd/%d", fd);
	input = open(name, O_RDONLY | O_CLOEXEC);
	if (input < 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "The PDF cannot be read: %s", g_strerror(errno));
		return NULL;
	}
	g_ptr_array_add(argv, bwrap);
	for (i = 0; sandbox[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)sandbox[i]);
	g_ptr_array_add(argv, program);
	for (i = 0; arguments[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)arguments[i]);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | (words ? G_SUBPROCESS_FLAGS_STDERR_MERGE
	                                                                            : G_SUBPROCESS_FLAGS_STDERR_SILENCE));
	g_subprocess_launcher_take_stdin_fd(launcher, input);
	g_subprocess_launcher_set_child_setup(launcher, limit_child, NULL, NULL);
	process = g_subprocess_launcher_spawnv(launcher, (const gchar * const *)argv->pdata, error);
	if (process == NULL)
		return NULL;
	out = read_all(g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(process))), max,
	               cancellable, error);
	/* an answer that is complete comes from one that ends by itself */
	if (out == NULL)
		g_subprocess_force_exit(process);
	(void)g_subprocess_wait(process, NULL, NULL);
	*ok = out != NULL && g_subprocess_get_successful(process);
	return g_steal_pointer(&out);
}

gboolean
lattice_document_reader_open(
	gint            fd,
	GArray         *pages,
	gboolean       *more,
	gpointer       *state,
	GCancellable   *cancellable,
	GError        **error
){
	g_autofree gchar *last = g_strdup_printf("%d", LATTICE_DOCUMENT_MAX_PAGES);
	const gchar *arguments[] = { "-f", "1", "-l", last, "-", NULL };
	g_autoptr(GByteArray) out = NULL;
	g_autofree gchar *text = NULL;
	gboolean ok;

	*state = NULL;
	out = ask(fd, "pdfinfo", arguments, TRUE, 1024 * 1024, &ok, cancellable, error);
	if (out == NULL)
		return FALSE;
	text = g_utf8_make_valid((const gchar *)out->data, (gssize)out->len);
	if (ok && lattice_document_parse_info(text, pages, more))
		return TRUE;
	if (strstr(text, "Incorrect password") != NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "This PDF has a password. Save it and open it in a PDF reader.");
	else if (strstr(text, "bwrap: ") != NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "This system does not let lattice make a sandbox, and a PDF is not read without one");
	else
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "This PDF is damaged");
	return FALSE;
}

GBytes *
lattice_document_reader_page(
	gint                        fd,
	gpointer                    state,
	guint                       page,
	const LatticeDocumentPage  *size,
	guint                      *width,
	guint                      *height,
	GCancellable               *cancellable,
	GError                    **error
){
	g_autofree gchar *number = g_strdup_printf("%u", page + 1);
	gchar resolution[G_ASCII_DTOSTR_BUF_SIZE];
	const gchar *arguments[] = { "-f", number, "-l", number, "-singlefile", "-cropbox", "-r", resolution, "-", NULL };
	g_autoptr(GByteArray) out = NULL;
	GBytes *pixels;
	gboolean ok;

	(void)state;
	/* not by pixels: those are of the page before it is turned */
	g_ascii_formatd(resolution, sizeof(resolution), "%.4f", *width * 72.0 / size->width);
	out = ask(fd, "pdftoppm", arguments, FALSE, ((gsize)*width + 8) * ((gsize)*height + 8) * 3 + 64, &ok, cancellable,
	          error);
	if (out == NULL)
		return NULL;
	pixels = ok ? lattice_document_parse_ppm(out->data, out->len, width, height) : NULL;
	if (pixels == NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "This page is damaged");
	return pixels;
}

void
lattice_document_reader_close(
	gpointer state
){
	(void)state;
}

gchar *
lattice_document_read_text(
	GBytes        *data,
	GCancellable  *cancellable,
	GError       **error
){
	g_autofree gchar *last = g_strdup_printf("%d", LATTICE_DOCUMENT_MAX_PAGES);
	const gchar *arguments[] = { "-layout", "-enc", "UTF-8", "-l", last, "-", "-", NULL };
	g_autoptr(GArray) pages = g_array_new(FALSE, FALSE, sizeof(LatticeDocumentPage));
	g_autoptr(GByteArray) out = NULL;
	gpointer state;
	gboolean more = FALSE;
	gboolean ok = FALSE;
	gchar *text;
	gchar *p;
	gint fd;

	fd = lattice_document_memory_file_internal(data, error);
	if (fd < 0)
		return NULL;
	/* this one says what is wrong with it */
	if (lattice_document_reader_open(fd, pages, &more, &state, cancellable, error))
		out = ask(fd, "pdftotext", arguments, FALSE, 32 * 1024 * 1024, &ok, cancellable, error);
	close(fd);
	if (out == NULL)
		return NULL;
	text = g_utf8_make_valid((const gchar *)out->data, (gssize)MIN(out->len, LATTICE_DOCUMENT_MAX_TEXT));
	/* the end of a page */
	for (p = text; *p != '\0'; p++)
	{
		if (*p == '\f')
			*p = '\n';
	}
	g_strchomp(text);
	if (*text == '\0')
	{
		g_free(text);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "There is no text in this PDF: its pages are pictures");
		return NULL;
	}
	if (out->len > LATTICE_DOCUMENT_MAX_TEXT || more)
	{
		gchar *cut = g_strconcat(text, "\n\n(There is more in the PDF than is shown here.)", NULL);

		g_free(text);
		return cut;
	}
	return text;
}

#endif /* Linux */
