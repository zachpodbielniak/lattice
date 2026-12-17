#!/bin/sh
# lattice-install-file.sh - install one file, creating its directory
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-install-file.sh <mode> <source> <destination file>
#
# What GNU `install -D -m <mode>` does; the BSD install of macOS has no -D.

set -eu

if [ $# -ne 3 ]
then
	echo 'lattice-install-file.sh <mode> <source> <destination file>' >&2
	exit 1
fi

install -d "$(dirname "${3}")"
install -m "${1}" "${2}" "${3}"
