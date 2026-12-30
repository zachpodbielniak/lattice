/* poll.h - poll() for sockets is WSAPoll()
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#pragma once
#include <winsock2.h>
#define poll(f, n, t) WSAPoll((f), (n), (t))
