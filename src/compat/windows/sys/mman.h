/* mman.h - no shared video frames on Windows: the daemon does not run there
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#pragma once
#include <stddef.h>
#define PROT_READ 1
#define MAP_SHARED 1
#define MAP_FAILED ((void *)-1)
#define mmap(a, l, p, f, d, o) ((void)(l), MAP_FAILED)
#define munmap(a, l) ((void)(a), 0)
