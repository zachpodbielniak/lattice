#!/usr/bin/env bash
# lattice-upload-emoji.sh - put the built-in emoji on a homeserver, once
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Uploads every picture of data/emoji/builtin/index.tsv that has no
# address yet and writes the address it gets into that file.  The server
# must keep these media for good: every lattice names them from then on.

set -euo pipefail

usage () {
	echo 'lattice-upload-emoji.sh - put the built-in emoji on a homeserver, once'
	echo
	echo 'Usage: tools/lattice-upload-emoji.sh https://matrix.example.org [index.tsv]'
	echo
	echo 'Reads the access token of an account there from standard input (asked'
	echo 'for on a terminal); it is not stored, printed or put on a command line.'
}

main () {
	if [[ $# -lt 1 || $# -gt 2 || "$1" == -h || "$1" == --help ]]
	then
		usage
		[[ "${1:-}" == -h || "${1:-}" == --help ]] && exit 0
		exit 1
	fi

	local server="${1%/}" index="${2:-data/emoji/builtin/index.tsv}"
	local dir token name file mxc type answer new
	dir="$(dirname "${index}")"

	case "${server}" in
		https://*|http://127.0.0.1:*) ;;
		*) echo "lattice-upload-emoji.sh: not an https:// address: ${server}" >&2; exit 1 ;;
	esac
	if [[ -t 0 ]]
	then
		read -r -s -p 'Access token: ' token
		echo >&2
	else
		read -r token
	fi
	[[ "${token}" =~ ^[A-Za-z0-9._~+/=-]+$ ]] || { echo 'lattice-upload-emoji.sh: that is no access token' >&2; exit 1; }

	# the loop reads the list by itself: nothing else may take its lines
	while IFS=$'\t' read -r -u 3 name file mxc
	do
		case "${name}" in ''|'#'*) continue ;; esac
		[[ "${mxc}" == - ]] || continue
		case "${file}" in
			*.png) type=image/png ;;
			*.gif) type=image/gif ;;
			*.jpg) type=image/jpeg ;;
			*.webp) type=image/webp ;;
			*) echo "lattice-upload-emoji.sh: ${file}: not a picture" >&2; exit 1 ;;
		esac
		# the token goes in on standard input, where no process list shows it
		answer="$(printf 'header = "Authorization: Bearer %s"\n' "${token}" |
			curl -q --silent --show-error --fail --retry 5 --config - --header "Content-Type: ${type}" \
				--data-binary "@${dir}/${file}" "${server}/_matrix/media/v3/upload?filename=${file}")"
		new="$(sed -n 's/.*"content_uri"[[:space:]]*:[[:space:]]*"\(mxc:[^"]*\)".*/\1/p' <<< "${answer//\\\//\/}")"
		[[ "${new}" =~ ^mxc://[A-Za-z0-9.:-]+/[A-Za-z0-9_-]+$ ]] ||
			{ echo "lattice-upload-emoji.sh: ${name}: the server gave no address" >&2; exit 1; }
		# at once: what is up is not sent again when a later one fails
		awk -F '\t' -v OFS='\t' -v n="${name}" -v a="${new}" '$1 == n && $3 == "-" { $3 = a } { print }' \
			"${index}" > "${index}.tmp"
		mv -f "${index}.tmp" "${index}"
		echo "${name}: ${new}"
	done 3< "${index}"
}

main "$@"
