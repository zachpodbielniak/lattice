/* lattice-windows.c - the POSIX calls Windows lacks (lattice-windows.h)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef _WIN32

#include "compat/lattice-windows.h"

#include <process.h>
#include <stdarg.h>
#include <windows.h>
#include <sddl.h>
#include <bcrypt.h>

/* the user who owns it, SYSTEM and Administrators, inherited by what is
 * made inside; nothing from the directory above (P) */
#define PRIVATE_ACCESS L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;%ls)"

/* the lock file standing in for a lock on a directory, which Windows lacks */
#define DIR_LOCK_NAME ".lattice-lock"

/* the byte flock() locks: Windows locks forbid reading and writing what
 * they cover, so it is one far behind the end of any file */
#define LOCK_OFFSET_HIGH (0x7fffffff)

static int
errno_from_windows(
	DWORD code
){
	switch (code)
	{
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:
	case ERROR_INVALID_NAME:
	case ERROR_BAD_NETPATH:
		return ENOENT;
	case ERROR_ACCESS_DENIED:
	case ERROR_SHARING_VIOLATION:
		return EACCES;
	case ERROR_FILE_EXISTS:
	case ERROR_ALREADY_EXISTS:
		return EEXIST;
	case ERROR_LOCK_VIOLATION:
	case ERROR_IO_PENDING:
		return EWOULDBLOCK;
	case ERROR_DISK_FULL:
	case ERROR_HANDLE_DISK_FULL:
		return ENOSPC;
	case ERROR_NOT_ENOUGH_MEMORY:
	case ERROR_OUTOFMEMORY:
		return ENOMEM;
	default:
		return EIO;
	}
}

/*
 * The C runtime opens a file as text unless told otherwise, and then writes
 * CR LF for LF and stops reading at a ^Z.  What lattice and its libraries
 * write is bytes (encrypted secrets, pictures), and they were written for
 * systems without that: every file is binary, before main() runs.
 */
static void __attribute__((constructor))
files_are_binary(void)
{
	(void)_set_fmode(_O_BINARY);
}

static wchar_t *
wide(
	const char *path
){
	wchar_t *out = path != NULL ? g_utf8_to_utf16(path, -1, NULL, NULL, NULL) : NULL;

	if (out == NULL)
		errno = EINVAL;
	return out;
}

int
(lattice_win_open)(
	const char *path,
	int         flags,
	...
){
	g_autofree gchar *lock_path = NULL;
	g_autofree wchar_t *name = NULL;
	int mode = 0;
	int fd;

	if ((flags & _O_CREAT) != 0)
	{
		va_list args;

		va_start(args, flags);
		mode = va_arg(args, int);
		va_end(args);
	}
	/* a directory is only ever opened to lock it */
	if ((flags & O_DIRECTORY) != 0)
	{
		lock_path = g_build_filename(path, DIR_LOCK_NAME, NULL);
		path = lock_path;
		flags = (flags & (O_NOFOLLOW | _O_NOINHERIT)) | _O_RDWR | _O_CREAT;
		mode = 0600;
	}
	name = wide(path);
	if (name == NULL)
		return -1;
	/* Windows knows no open that fails on a link: the name is looked at
	 * before, and the open file once more, by its attributes, after */
	if ((flags & O_NOFOLLOW) != 0)
	{
		DWORD attributes = GetFileAttributesW(name);

		if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
		{
			errno = ELOOP;
			return -1;
		}
	}
	fd = _wopen(name, (flags & ~(O_NOFOLLOW | O_DIRECTORY)) | _O_BINARY,
	            (mode & 0200) != 0 ? _S_IREAD | _S_IWRITE : _S_IREAD);
	if (fd >= 0 && (flags & O_NOFOLLOW) != 0)
	{
		HANDLE link = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
		                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
		BY_HANDLE_FILE_INFORMATION by_name;
		BY_HANDLE_FILE_INFORMATION opened;
		gboolean same;

		/* what the name is now must be the very file that was opened */
		same = link != INVALID_HANDLE_VALUE && GetFileInformationByHandle(link, &by_name) &&
		       GetFileInformationByHandle((HANDLE)_get_osfhandle(fd), &opened) &&
		       (by_name.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
		       by_name.dwVolumeSerialNumber == opened.dwVolumeSerialNumber &&
		       by_name.nFileIndexHigh == opened.nFileIndexHigh && by_name.nFileIndexLow == opened.nFileIndexLow;
		if (link != INVALID_HANDLE_VALUE)
			CloseHandle(link);
		if (!same)
		{
			_close(fd);
			errno = ELOOP;
			return -1;
		}
	}
	return fd;
}

/* The access list of a private directory, for LocalFree(); NULL on failure. */
static PSECURITY_DESCRIPTOR
private_descriptor(void)
{
	PSECURITY_DESCRIPTOR out = NULL;
	HANDLE token = NULL;
	union
	{
		TOKEN_USER user;
		BYTE       bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
	} info;
	DWORD size = 0;
	wchar_t *sid = NULL;

	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return NULL;
	if (GetTokenInformation(token, TokenUser, &info, sizeof info, &size) &&
	    ConvertSidToStringSidW(info.user.User.Sid, &sid))
	{
		wchar_t text[512];

		_snwprintf(text, G_N_ELEMENTS(text), PRIVATE_ACCESS, sid);
		text[G_N_ELEMENTS(text) - 1] = L'\0';
		if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(text, SDDL_REVISION_1, &out, NULL))
			out = NULL;
		LocalFree(sid);
	}
	CloseHandle(token);
	return out;
}

/* Makes one directory; private_: for this user alone. */
static int
make_dir(
	const char *path,
	gboolean    private_
){
	g_autofree wchar_t *name = wide(path);
	SECURITY_ATTRIBUTES attributes = { sizeof attributes, NULL, FALSE };
	BOOL made;
	DWORD code;

	if (name == NULL)
		return -1;
	if (private_)
	{
		attributes.lpSecurityDescriptor = private_descriptor();
		if (attributes.lpSecurityDescriptor == NULL)
		{
			errno = EACCES;
			return -1;
		}
	}
	made = CreateDirectoryW(name, private_ ? &attributes : NULL);
	code = made ? 0 : GetLastError();
	if (attributes.lpSecurityDescriptor != NULL)
		LocalFree(attributes.lpSecurityDescriptor);
	if (made)
		return 0;
	errno = errno_from_windows(code);
	return -1;
}

int
lattice_win_mkdir_with_parents(
	const char *path,
	int         mode
){
	g_autofree gchar *parent = NULL;

	if (path == NULL || *path == '\0')
	{
		errno = EINVAL;
		return -1;
	}
	if (g_file_test(path, G_FILE_TEST_IS_DIR))
		return 0;
	parent = g_path_get_dirname(path);
	if (strcmp(parent, path) != 0 && !g_file_test(parent, G_FILE_TEST_IS_DIR) &&
	    lattice_win_mkdir_with_parents(parent, mode) != 0)
		return -1;
	if (make_dir(path, (mode & 0077) == 0) == 0)
		return 0;
	/* another process was first */
	return errno == EEXIST && g_file_test(path, G_FILE_TEST_IS_DIR) ? 0 : -1;
}

char *
lattice_win_mkdtemp(
	char *template_
){
	static const char letters[] = "abcdefghijklmnopqrstuvwxyz0123456789";
	size_t length = strlen(template_);
	int tries;

	if (length < 6 || strcmp(template_ + length - 6, "XXXXXX") != 0)
	{
		errno = EINVAL;
		return NULL;
	}
	for (tries = 0; tries < 100; tries++)
	{
		unsigned char random[6];
		int i;

		if (lattice_win_getrandom(random, sizeof random, 0) != (ssize_t)sizeof random)
			return NULL;
		for (i = 0; i < 6; i++)
			template_[length - 6 + i] = letters[random[i] % (sizeof letters - 1)];
		if (make_dir(template_, TRUE) == 0)
			return template_;
		if (errno != EEXIST)
			return NULL;
	}
	errno = EEXIST;
	return NULL;
}

/* @resolved is always NULL here; the result is for free() */
char *
lattice_win_realpath(
	const char *path,
	char       *resolved
){
	g_autofree wchar_t *name = wide(path);
	g_autofree wchar_t *full = NULL;
	g_autofree gchar *text = NULL;
	const gchar *start;
	HANDLE handle;
	DWORD length;

	if (name == NULL || resolved != NULL)
	{
		errno = EINVAL;
		return NULL;
	}
	handle = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
	                     FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (handle == INVALID_HANDLE_VALUE)
	{
		errno = errno_from_windows(GetLastError());
		return NULL;
	}
	length = GetFinalPathNameByHandleW(handle, NULL, 0, FILE_NAME_NORMALIZED);
	full = g_new0(wchar_t, (gsize)length + 1);
	if (length == 0 || GetFinalPathNameByHandleW(handle, full, length + 1, FILE_NAME_NORMALIZED) == 0)
	{
		CloseHandle(handle);
		errno = EIO;
		return NULL;
	}
	CloseHandle(handle);
	text = g_utf16_to_utf8(full, -1, NULL, NULL, NULL);
	if (text == NULL)
	{
		errno = EINVAL;
		return NULL;
	}
	/* \\?\C:\dir is C:\dir, \\?\UNC\server\share is \\server\share */
	start = text;
	if (g_str_has_prefix(text, "\\\\?\\UNC\\"))
	{
		text[6] = '\\';
		start = text + 6;
	}
	else if (g_str_has_prefix(text, "\\\\?\\"))
		start = text + 4;
	return strdup(start);
}

static void
to_timespec(
	const FILETIME  *from,
	struct timespec *to
){
	guint64 ticks = ((guint64)from->dwHighDateTime << 32) | from->dwLowDateTime;

	/* 100 ns since 1601 */
	ticks -= G_GUINT64_CONSTANT(116444736000000000);
	to->tv_sec = (time_t)(ticks / 10000000);
	to->tv_nsec = (long)(ticks % 10000000) * 100;
}

static int
stat_handle(
	HANDLE                   handle,
	struct lattice_win_stat *st
){
	BY_HANDLE_FILE_INFORMATION info;
	struct timespec when;

	memset(st, 0, sizeof *st);
	/* a console, a pipe */
	if (GetFileType(handle) != FILE_TYPE_DISK)
	{
		st->st_mode = _S_IFCHR | 0600;
		return 0;
	}
	if (!GetFileInformationByHandle(handle, &info))
	{
		errno = errno_from_windows(GetLastError());
		return -1;
	}
	if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
		st->st_mode = S_IFLNK | 0777;
	else if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
		st->st_mode = _S_IFDIR | 0700;
	else
		st->st_mode = _S_IFREG | ((info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0 ? 0400 : 0600);
	st->st_dev = info.dwVolumeSerialNumber;
	st->st_ino = ((unsigned long long)info.nFileIndexHigh << 32) | info.nFileIndexLow;
	st->st_nlink = info.nNumberOfLinks;
	st->st_size = (long long)(((guint64)info.nFileSizeHigh << 32) | info.nFileSizeLow);
	to_timespec(&info.ftLastWriteTime, &st->st_mtim);
	st->st_mtime = st->st_mtim.tv_sec;
	to_timespec(&info.ftLastAccessTime, &when);
	st->st_atime = when.tv_sec;
	to_timespec(&info.ftCreationTime, &when);
	st->st_ctime = when.tv_sec;
	return 0;
}

static int
stat_path(
	const char              *path,
	DWORD                    flags,
	struct lattice_win_stat *st
){
	g_autofree wchar_t *name = wide(path);
	HANDLE handle;
	int result;

	if (name == NULL)
		return -1;
	handle = CreateFileW(name, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	                     OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | flags, NULL);
	if (handle == INVALID_HANDLE_VALUE)
	{
		errno = errno_from_windows(GetLastError());
		return -1;
	}
	result = stat_handle(handle, st);
	CloseHandle(handle);
	return result;
}

int
lattice_win_stat(
	const char              *path,
	struct lattice_win_stat *st
){
	return stat_path(path, 0, st);
}

int
lattice_win_lstat(
	const char              *path,
	struct lattice_win_stat *st
){
	return stat_path(path, FILE_FLAG_OPEN_REPARSE_POINT, st);
}

int
lattice_win_fstat(
	int                      fd,
	struct lattice_win_stat *st
){
	HANDLE handle = (HANDLE)_get_osfhandle(fd);

	if (handle == INVALID_HANDLE_VALUE)
	{
		errno = EBADF;
		return -1;
	}
	return stat_handle(handle, st);
}

#define REPLACE_TRIES   (40)
#define REPLACE_WAIT_US (25 * 1000)
#define READ_TRIES      (10)

int
lattice_win_rename(
	const char *from,
	const char *to
){
	int tries;

	for (tries = 0; (g_rename)(from, to) != 0; tries++)
	{
		if ((errno != EACCES && errno != EPERM) || tries == REPLACE_TRIES)
			return -1;
		g_usleep(REPLACE_WAIT_US);
	}
	return 0;
}

gboolean
lattice_win_get_contents(
	const char  *path,
	char       **contents,
	gsize       *length,
	GError     **error
){
	GError *local = NULL;
	int tries;

	for (tries = 0; !(g_file_get_contents)(path, contents, length, &local); tries++)
	{
		/* a folder says the same, and stays one */
		if ((!g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_ACCES) &&
		     !g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_PERM)) || tries == READ_TRIES ||
		    g_file_test(path, G_FILE_TEST_IS_DIR))
		{
			g_propagate_error(error, local);
			return FALSE;
		}
		g_clear_error(&local);
		g_usleep(REPLACE_WAIT_US);
	}
	return TRUE;
}

gboolean
lattice_win_set_contents(
	const char             *path,
	const char             *contents,
	gssize                  length,
	GFileSetContentsFlags   flags,
	int                     mode,
	GError                **error
){
	GError *local = NULL;
	int tries;

	for (tries = 0; !(g_file_set_contents_full)(path, contents, length, flags, mode, &local); tries++)
	{
		if ((!g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_ACCES) &&
		     !g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_PERM)) || tries == REPLACE_TRIES)
		{
			g_propagate_error(error, local);
			return FALSE;
		}
		g_clear_error(&local);
		g_usleep(REPLACE_WAIT_US);
	}
	return TRUE;
}

/*
 * Every exit() of the program, the one after main() too (config.mk links
 * with --wrap=exit).  ExitProcess() stops all other threads wherever they
 * are, and then lets each library clean up: one that wants a lock a stopped
 * thread held waits for ever, and an invisible lattice.exe keeps the store.
 * So the program's own handlers run and its files are flushed, and then the
 * process ends without asking the libraries.
 */
void __wrap_exit(int status) __attribute__((noreturn));

void
__wrap_exit(
	int status
){
	_cexit();
	(void)fflush(NULL);
	TerminateProcess(GetCurrentProcess(), (UINT)status);
	abort();
}

/* Only the tests make links.  Windows allows it in Developer Mode. */
int
symlink(
	const char *target,
	const char *path
){
	g_autofree gchar *native = g_strdelimit(g_strdup(target), "/", '\\');
	g_autofree wchar_t *to = wide(native);
	g_autofree wchar_t *name = wide(path);

	if (to != NULL && name != NULL && CreateSymbolicLinkW(name, to, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
		return 0;
	errno = EPERM;
	return -1;
}

int
lattice_win_touch(
	const char *path
){
	g_autofree wchar_t *name = wide(path);
	FILETIME now;
	HANDLE handle;
	BOOL ok;

	if (name == NULL)
		return -1;
	handle = CreateFileW(name, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	                     OPEN_EXISTING, 0, NULL);
	if (handle == INVALID_HANDLE_VALUE)
	{
		errno = errno_from_windows(GetLastError());
		return -1;
	}
	GetSystemTimeAsFileTime(&now);
	ok = SetFileTime(handle, NULL, &now, &now);
	CloseHandle(handle);
	if (ok)
		return 0;
	errno = EIO;
	return -1;
}

int
lattice_win_flock(
	int fd,
	int operation
){
	HANDLE handle = (HANDLE)_get_osfhandle(fd);
	OVERLAPPED at;
	DWORD flags = 0;

	if (handle == INVALID_HANDLE_VALUE)
	{
		errno = EBADF;
		return -1;
	}
	memset(&at, 0, sizeof at);
	at.OffsetHigh = LOCK_OFFSET_HIGH;
	if ((operation & LOCK_UN) != 0)
		return UnlockFileEx(handle, 0, 1, 0, &at) ? 0 : -1;
	if ((operation & LOCK_EX) != 0)
		flags |= LOCKFILE_EXCLUSIVE_LOCK;
	if ((operation & LOCK_NB) != 0)
		flags |= LOCKFILE_FAIL_IMMEDIATELY;
	if (LockFileEx(handle, flags, 0, 1, 0, &at))
		return 0;
	errno = errno_from_windows(GetLastError());
	return -1;
}

ssize_t
lattice_win_getrandom(
	void         *buffer,
	size_t        length,
	unsigned int  flags
){
	ULONG piece = (ULONG)MIN(length, (size_t)1 << 20);

	(void)flags;
	if (BCryptGenRandom(NULL, buffer, piece, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
	{
		errno = EIO;
		return -1;
	}
	return (ssize_t)piece;
}

void
lattice_win_explicit_bzero(
	void   *buffer,
	size_t  length
){
	SecureZeroMemory(buffer, length);
}

ssize_t
lattice_win_pwrite(
	int         fd,
	const void *data,
	size_t      length,
	long long   at
){
	if (_lseeki64(fd, at, SEEK_SET) < 0)
		return -1;
	return _write(fd, data, (unsigned int)MIN(length, (size_t)1 << 30));
}

char *
lattice_win_strcasestr(
	const char *text,
	const char *needle
){
	size_t length = strlen(needle);

	for (;; text++)
	{
		if (g_ascii_strncasecmp(text, needle, length) == 0)
			return (char *)text;
		if (*text == '\0')
			return NULL;
	}
}

void *
lattice_win_memmem(
	const void *text,
	size_t      text_len,
	const void *needle,
	size_t      needle_len
){
	const char *p = text;

	for (; text_len >= needle_len; p++, text_len--)
		if (memcmp(p, needle, needle_len) == 0)
			return (void *)p;
	return NULL;
}

#endif /* _WIN32 */
