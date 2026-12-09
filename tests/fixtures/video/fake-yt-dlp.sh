#!/usr/bin/env bash
# fake-yt-dlp.sh - stands in for yt-dlp in test-video
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: fake-yt-dlp.sh FIXTURE-DIR [yt-dlp arguments...]
# Checks what lattice passes (--ignore-config, the URL last after "--"),
# then answers by the URL: ...fail -> an error, ...novideo -> a post
# without a video, ...slow -> never, else
# FIXTURE-DIR/youtube.json.

fake_main () {
	local dir="${1}"
	shift
	local saw_ignore=0
	local url=""
	local prev=""
	local before=""

	for arg in "$@"
	do
		[[ "${arg}" == "--ignore-config" ]] && saw_ignore=1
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
		*slow*)
			sleep 30
			;;
		*)
			cat "${dir}/youtube.json"
			;;
	esac
}

fake_main "$@"
