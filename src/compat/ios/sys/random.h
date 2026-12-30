/* sys/random.h - the header iOS's SDK lacks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Private, iOS only, never installed.  config.mk puts src/compat/ios on the
 * include path of our own objects and of those of deps/.  macOS declares
 * getentropy() here; for an iOS app it is not public, and
 * CCRandomGenerateBytes() is the public call for the same thing: bytes of
 * the system's cryptographic generator, or an error, never weaker ones.
 */
#ifndef LATTICE_IOS_SYS_RANDOM_H
#define LATTICE_IOS_SYS_RANDOM_H

#include <errno.h>
#include <stddef.h>
#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonRandom.h>

static __inline__ int
lattice_ios_getentropy(
	void   *buffer,
	size_t  length
){
	if (length > 256 || CCRandomGenerateBytes(buffer, length) != kCCSuccess)
	{
		errno = EIO;
		return -1;
	}
	return 0;
}
#define getentropy(buffer, length) lattice_ios_getentropy((buffer), (length))

#endif /* LATTICE_IOS_SYS_RANDOM_H */
