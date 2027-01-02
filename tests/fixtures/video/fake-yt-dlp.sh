#!/usr/bin/env bash
# fake-yt-dlp.sh - stands in for yt-dlp in test-video
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: fake-yt-dlp.sh FIXTURE-DIR [yt-dlp arguments...]
# Checks what lattice passes (--ignore-config, the URL last after "--"),
# then answers by the URL: ...fail -> an error, ...novideo -> a post
# without a video, ...slow -> never, else FIXTURE-DIR/youtube.json.  With
# -o TEMPLATE (a download) it writes "fake video" to the file the
# template names ("%%" is "%"), after checking --force-overwrites and
# --print after_move:filepath, and prints the file's name.  A download of
# ...endless writes FILE.pid and goes on until it is killed.

fake_main () {
	local dir="${1}"
	shift
	local saw_ignore=0
	local saw_force=0
	local saw_print=0
	local template=""
	local url=""
	local prev=""
	local before=""

	for arg in "$@"
	do
		[[ "${arg}" == "--ignore-config" ]] && saw_ignore=1
		[[ "${arg}" == "--force-overwrites" ]] && saw_force=1
		[[ "${prev}" == "--print" && "${arg}" == "after_move:filepath" ]] && saw_print=1
		[[ "${prev}" == "-o" ]] && template="${arg}"
		before="${prev}"
		prev="${arg}"
	done
	url="${prev}"
	if [[ ${saw_ignore} -ne 1 ]] || [[ "${before}" != "--" ]]
	then
		echo 'ERROR: lattice called yt-dlp wrongly' >&2
		exit 2
	fi
	case "${url}" in
		*fail*)
			echo 'WARNING: something' >&2
			echo 'ERROR: [youtube] abc: Video unavailable' >&2
			exit 1
			;;
		*novideo*)
			echo "ERROR: [twitter] 123: No video could be found in this tweet" >&2
			exit 1
			;;
		*endless*)
			printf '%s' "$$" > "${template//%%/%}.pid"
			exec sleep 30
			;;
		*slow*)
			sleep 30
			;;
		*)
			if [[ -n "${template}" ]]
			then
				if [[ ${saw_force} -ne 1 ]] || [[ ${saw_print} -ne 1 ]]
				then
					echo 'ERROR: lattice asked for a download wrongly' >&2
					exit 2
				fi
				local file="${template//%%/%}"
				printf 'fake video' > "${file}"
				printf '%s\n' "${file}"
				return 0
			fi
			cat "${dir}/youtube.json"
			;;
	esac
}

fake_main "$@"
