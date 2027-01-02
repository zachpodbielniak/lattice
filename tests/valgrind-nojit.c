/* valgrind-nojit.c - GLib's regular expressions without machine code
 *
 * Copyright (C) 2027 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Loaded before the other libraries by `make valgrind`, and by nothing
 * else.  PCRE2 compiles a pattern to machine code that reads strings 16
 * bytes at a time, past their end, which is harmless and which Valgrind
 * reports as errors without a name.  Told that there is no compiler, GLib
 * uses PCRE2's interpreter, whose reads are exact, so that a real error in
 * a pattern's text still shows.
 */
#include <stdint.h>

#define NOT_AVAILABLE (-45) /* PCRE2_ERROR_JIT_BADOPTION */

int pcre2_jit_compile_8(void *code, uint32_t options);

int
pcre2_jit_compile_8(
	void     *code,
	uint32_t  options
){
	(void)code;
	(void)options;
	return NOT_AVAILABLE;
}
