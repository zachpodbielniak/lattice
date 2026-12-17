/* lattice-darwin.h - the few libc calls macOS lacks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Private, macOS only, never installed.  config.mk force-includes it
 * (-include) into our own objects and into those of deps/, so neither the
 * sources nor the submodules need an #ifdef for a platform difference.
 * Every replacement keeps the guarantee of the call it stands in for:
 *
 *   getrandom()       the kernel's generator, through getentropy(2)
 *   explicit_bzero()  a wipe the compiler may not remove, memset_s()
 *   st_mtim           the nanosecond timestamp, named st_mtimespec here
 */
#ifndef LATTICE_DARWIN_H
#define LATTICE_DARWIN_H

#if defined(__APPLE__) && !defined(__ASSEMBLER__)

/* memset_s() is declared only when this is set before <string.h> */
#ifndef __STDC_WANT_LIB_EXT1__
#define __STDC_WANT_LIB_EXT1__ 1
#endif

#include <stddef.h>
#include <string.h>
#include <sys/types.h>
#include <sys/random.h>
#include <sys/stat.h>

#define st_mtim st_mtimespec

/* getentropy() refuses more than 256 bytes at once.  getrandom() may
 * return short, and its callers loop, so one piece per call is enough. */
static __inline__ ssize_t
lattice_darwin_getrandom(
	void         *buffer,
	size_t        length,
	unsigned int  flags
){
	size_t piece = length < 256 ? length : 256;

	(void)flags;
	if (getentropy(buffer, piece) != 0)
		return -1;
	return (ssize_t)piece;
}
#define getrandom(buffer, length, flags) lattice_darwin_getrandom((buffer), (length), (flags))

static __inline__ void
lattice_darwin_explicit_bzero(
	void   *buffer,
	size_t  length
){
	if (length > 0)
		(void)memset_s(buffer, length, 0, length);
}
#define explicit_bzero(buffer, length) lattice_darwin_explicit_bzero((buffer), (length))

#endif /* __APPLE__ */

#endif /* LATTICE_DARWIN_H */
