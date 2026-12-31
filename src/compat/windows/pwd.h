/* pwd.h - there is no password database
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#pragma once
#include <stddef.h>
struct passwd
{
	char *pw_name;
	char *pw_dir;
	int   pw_uid;
};
#define getpwuid(u) ((void)(u), (struct passwd *)NULL)
#define getpwnam(n) ((void)(n), (struct passwd *)NULL)
