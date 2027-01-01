/* lattice-android.h - what Android's C library and NDK need in gnu89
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
 *   ANativeWindow_clearFrameRate()
 *                     a plain `inline` function of <android/native_window.h>:
 *                     gnu89 also emits it, from each file that includes that,
 *                     and the linker meets it twice.  Declared static first,
 *                     it stays inside each file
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

struct ANativeWindow;
static __inline__ int
ANativeWindow_clearFrameRate(
	struct ANativeWindow *window
);

#endif /* __ANDROID__ */

#endif /* LATTICE_ANDROID_H */
