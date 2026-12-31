/* lattice-windows.h - the POSIX calls Windows lacks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Private, Windows only, never installed.  config.mk force-includes it
 * (-include) into our own objects and into those of deps/, and puts
 * src/compat/windows/ (small headers named as the POSIX ones Windows does
 * not have) on the include path, so no submodule needs a change.  Every
 * replacement keeps the guarantee of the call it stands in for:
 *
 *   open(), g_open()         O_NOFOLLOW refuses a link or junction, paths
 *                            are UTF-8, O_CLOEXEC is not inherited
 *   g_mkdir_with_parents(),
 *   mkdtemp()                a 0700 directory is made with an access list
 *                            of the user, SYSTEM and Administrators alone,
 *                            which what is made inside inherits
 *   flock()                  LockFileEx(): dropped by the system when the
 *                            process ends, however it ends
 *   getrandom()              the system's generator (BCryptGenRandom)
 *   explicit_bzero()         a wipe the compiler may not remove
 *   realpath()               the path with every link resolved
 *
 * fchmod() does nothing: there are no modes, the directory's access list
 * says who may read.  Users have no number: getuid() is 0, as st_uid is.
 */
#ifndef LATTICE_WINDOWS_H
#define LATTICE_WINDOWS_H

#if defined(_WIN32) && !defined(__ASSEMBLER__) && !defined(RC_INVOKED)

/* before any header of the C library */
#ifndef _POSIX_THREAD_SAFE_FUNCTIONS
#define _POSIX_THREAD_SAFE_FUNCTIONS 200112L
#endif

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <io.h>
#include <direct.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
/* GLib's own open and mkdir macros come first, ours replace them */
#include <glib.h>
#include <glib/gstdio.h>

#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT
#endif
/* bits the C runtime does not use */
#define O_NOFOLLOW  0x10000000
#define O_DIRECTORY 0x20000000
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif

#ifndef S_IFLNK
#define S_IFLNK 0120000
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (0)
#endif

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

/* struct stat with st_mtim, and a file number that means something: the C
 * runtime has whole seconds and st_ino 0.  GLib's g_stat() and g_lstat() are the same calls here. */
struct lattice_win_stat
{
	unsigned long long st_dev;
	unsigned long long st_ino;
	unsigned short     st_mode;
	unsigned int       st_nlink;
	int                st_uid;
	int                st_gid;
	long long          st_size;
	time_t             st_atime;
	time_t             st_mtime;
	time_t             st_ctime;
	struct timespec    st_mtim;
};

typedef int lattice_win_uid;
#define uid_t lattice_win_uid

int     (lattice_win_open)(const char *path, int flags, ...);
int     lattice_win_mkdir_with_parents(const char *path, int mode);
char   *lattice_win_mkdtemp(char *template_);
char   *lattice_win_realpath(const char *path, char *resolved);
int     symlink(const char *target, const char *path);
int     lattice_win_lstat(const char *path, struct lattice_win_stat *st);
int     lattice_win_stat(const char *path, struct lattice_win_stat *st);
int     lattice_win_fstat(int fd, struct lattice_win_stat *st);
int     lattice_win_touch(const char *path);
int     lattice_win_flock(int fd, int operation);
ssize_t lattice_win_getrandom(void *buffer, size_t length, unsigned int flags);
void    lattice_win_explicit_bzero(void *buffer, size_t length);
ssize_t lattice_win_pwrite(int fd, const void *data, size_t length, long long at);
char   *lattice_win_strcasestr(const char *text, const char *needle);
void   *lattice_win_memmem(const void *text, size_t text_len, const void *needle, size_t needle_len);

#undef open
#undef g_open
#undef g_mkdir_with_parents
#define open   lattice_win_open
#define g_open lattice_win_open
#define g_mkdir_with_parents lattice_win_mkdir_with_parents
/* GLib passes these flags on as they are, and a file opened without
 * _O_BINARY gets a CR before every LF: an encrypted file would be broken.
 * (lattice-windows.c makes binary the default as well.) */
#undef g_mkstemp_full
#define g_mkstemp_full(t, f, m) (g_mkstemp_full)((t), (f) | _O_BINARY, (m))
/* Windows replaces no file that somebody has open, a virus scanner for one,
 * and opens none that is just being replaced: tried again for a second (to
 * read, a quarter of one) */
gboolean lattice_win_get_contents(const char *path, char **contents, gsize *length, GError **error);
int      lattice_win_rename(const char *from, const char *to);
gboolean lattice_win_set_contents(const char *path, const char *contents, gssize length, GFileSetContentsFlags flags,
                                  int mode, GError **error);
#undef g_rename
#define g_rename(from, to) lattice_win_rename((from), (to))
#define g_file_get_contents(p, c, l, e) lattice_win_get_contents((p), (c), (l), (e))
#define g_file_set_contents_full(p, c, l, f, m, e) lattice_win_set_contents((p), (c), (l), (f), (m), (e))
/* the runtime's own take a name in the system's code page, which is UTF-8
 * only in a program whose manifest says so */
#define unlink(p) g_unlink(p)
#define rmdir(p)  g_rmdir(p)
#undef mkdtemp
#define mkdtemp(t)            lattice_win_mkdtemp(t)
#define realpath(p, r)        lattice_win_realpath((p), (r))
#define lstat(p, s)           lattice_win_lstat((p), (s))
#define flock(f, o)           lattice_win_flock((f), (o))
#undef stat
#undef fstat
#define stat  lattice_win_stat
#define fstat lattice_win_fstat
#undef g_stat
#undef g_lstat
#define g_stat   lattice_win_stat
#define g_lstat  lattice_win_lstat
#define GStatBuf struct lattice_win_stat
/* only ever "now" (the media cache's LRU clock) */
#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif
#define utimensat(d, p, t, f) ((void)(d), (void)(t), (void)(f), lattice_win_touch(p))
#define fsync(f)              _commit(f)
#define fchmod(f, m)          ((void)(f), (void)(m), 0)
#define getuid()              (0)
#define geteuid()             (0)
#define getrandom(b, l, f)    lattice_win_getrandom((b), (l), (f))
#define explicit_bzero(b, l)  lattice_win_explicit_bzero((b), (l))
#define pwrite(f, d, l, a)    lattice_win_pwrite((f), (d), (l), (a))
#define strcasestr(t, n)      lattice_win_strcasestr((t), (n))
#define memmem(t, tl, n, nl)  lattice_win_memmem((t), (tl), (n), (nl))
#define setsid()              (-1)

#endif /* _WIN32 */

#endif /* LATTICE_WINDOWS_H */
