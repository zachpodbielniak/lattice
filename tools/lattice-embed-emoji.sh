#!/usr/bin/env bash
# lattice-embed-emoji.sh - the built-in emoji as a C table
# (make lattice-builtin-emoji-data.h)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-embed-emoji.sh <index.tsv> > lattice-builtin-emoji-data.h

set -euo pipefail

fail () {
	echo "lattice-embed-emoji.sh: $*" >&2
	exit 1
}

main () {
	if [[ $# -ne 1 ]]
	then
		echo 'lattice-embed-emoji.sh requires 1 argument: index.tsv' >&2
		echo 'lattice-embed-emoji.sh <index.tsv>' >&2
		exit 1
	fi

	local index="$1" dir name file mxc size
	dir="$(dirname "${index}")"

	echo '/* Generated from data/emoji/builtin/ -- do not edit. */'
	echo 'static const struct { const gchar *name; const gchar *mxc; const gchar *data; gsize length; } lattice_builtin_emoji[] = {'
	while IFS=$'\t' read -r name file mxc
	do
		case "${name}" in ''|'#'*) continue ;; esac
		# all three go into C source
		[[ "${name}" =~ ^[A-Za-z0-9_-]+$ ]] || fail "bad name: ${name}"
		[[ "${file}" =~ ^[A-Za-z0-9_-]+\.(png|gif|jpg|webp)$ ]] || fail "bad file: ${file}"
		[[ "${mxc}" == - || "${mxc}" =~ ^mxc://[A-Za-z0-9.:-]+/[A-Za-z0-9_-]+$ ]] || fail "bad address of ${name}: ${mxc}"
		size="$(wc -c < "${dir}/${file}")"
		if [[ "${mxc}" == - ]]
		then
			mxc=NULL
		else
			mxc="\"${mxc}\""
		fi
		printf '{ "%s", %s,\n' "${name}" "${mxc}"
		# three octal digits a byte: no digit after one is taken for part of it
		od -An -v -to1 < "${dir}/${file}" | sed 's/[[:space:]]*$//; s/[[:space:]][[:space:]]*/\\/g; s/^/"/; s/$/"/'
		printf ', %d },\n' "${size}"
	done < "${index}"
	echo '{ NULL, NULL, NULL, 0 } };'
}

main "$@"
