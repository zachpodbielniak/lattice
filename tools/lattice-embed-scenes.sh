#!/usr/bin/env bash
# lattice-embed-scenes.sh - scene files as a C table (make lattice-scenes.h)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-embed-scenes.sh <scene.yaml>... > lattice-scenes.h

set -euo pipefail

main () {
	if [[ $# -lt 1 ]]
	then
		echo 'lattice-embed-scenes.sh requires at least 1 scene file' >&2
		echo 'lattice-embed-scenes.sh <scene.yaml>...' >&2
		exit 1
	fi

	local file

	echo '/* Generated from data/scenes/ -- do not edit. */'
	echo 'static const struct { const gchar *nick; const gchar *yaml; } lattice_builtin_scenes[] = {'
	for file in "$@"
	do
		printf '{ "%s",\n' "$(basename "${file}" .yaml)"
		sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$/\\n"/' "${file}"
		echo '},'
	done
	echo '};'
}

main "$@"
