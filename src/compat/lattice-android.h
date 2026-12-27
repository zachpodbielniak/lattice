/* lattice-android.h - the libc call Android lacks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Private, Android only, never installed.  config.mk force-includes it
 * (-include) into our own objects, as lattice-darwin.h is on macOS, so the
 * sources need no #ifdef for it.
 *
 *   explicit_bzero()  a wipe the compiler may not remove: bionic has
 *                     memset_explicit() instead, from Android 14 only
 */
#ifndef LATTICE_ANDROID_H
#define LATTICE_ANDROID_H

#if defined(__ANDROID__) && !defined(__ASSEMBLER__)

#include <stddef.h>
#include <string.h>

static __inline__ void
lattice_android_explicit_bzero(
	void   *buffer,
	size_t  length
){
	memset(buffer, 0, length);
	/* the assembler "reads" the buffer, so the zeroes must be there */
	__asm__ __volatile__("" : : "r"(buffer) : "memory");
}
#define explicit_bzero(buffer, length) lattice_android_explicit_bzero((buffer), (length))

#endif /* __ANDROID__ */

#endif /* LATTICE_ANDROID_H */
