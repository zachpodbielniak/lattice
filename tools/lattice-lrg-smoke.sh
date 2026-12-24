#!/usr/bin/env bash
# lattice-lrg-smoke.sh - sign the libregnum frontend in to a mock homeserver, headless
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-lrg-smoke.sh <build dir>
#
# Starts <build dir>/tests/lattice-mock-hs (a homeserver on 127.0.0.1 only)
# and runs `lattice --lrg` twice, side by side, under tools/lattice-headless.sh, never on
# the real display.  The sign-in page is filled in through the frame's own
# input (clients/lrg/lattice-lrg-script.c):
#
#   1. bob signs in and waits in an encrypted room;
#   2. alice's wrong password is refused and the page stays; then she signs
#      in, older history arrives by itself and on scrolling up, she writes a
#      message, answers the question about bob's unverified session, and it
#      reaches the server;
#   3. bob receives and decrypts it (security.share_keys_with is "all" here;
#      by default an unverified session gets no key).
#
# Secrets stay in memory (LATTICE_GUI_SMOKE=1).  Afterwards no file of
# either HOME and no log may contain a password or an access token.
# Pictures: <build dir>/lrg-smoke-alice.png and lrg-smoke-bob.png.
#
# Example (what `make LRG_BACKEND=1 lrg-smoke` runs):
#   tools/lattice-lrg-smoke.sh build/release

set -euo pipefail

usage () {
	echo 'lattice-lrg-smoke.sh requires a build directory'
	echo 'lattice-lrg-smoke.sh <build dir>'
	exit 2
}

# cleanup:
# Stops the mock homeserver and removes the scratch HOMEs.
cleanup () {
	if [[ -n "${mock_pid:-}" ]]
	then
		kill "${mock_pid}" 2> /dev/null || true
		wait "${mock_pid}" 2> /dev/null || true
	fi
	if [[ -n "${home:-}" && -d "${home}" ]]
	then
		rm -rf -- "${home}"
	fi
}

# start_mock <build dir>:
# Starts the mock homeserver and sets url.
start_mock () {
	local i

	"${1}/tests/lattice-mock-hs" > "${home}/mock.out" &
	mock_pid=$!
	url=""
	for (( i = 0; i < 100; i++ ))
	do
		url="$(sed -n 's/^url //p' "${home}/mock.out")"
		[[ -n "${url}" ]] && break
		sleep 0.1
	done
	case "${url}" in
		http://127.0.0.1:*) ;;
		*) echo "lrg-smoke: no mock homeserver on 127.0.0.1 (\"${url}\")" >&2; exit 1 ;;
	esac
}

# sign_in <build dir> <user> <password> <script>:
# One run of the frontend; its log is <build dir>/lrg-smoke-<user>.log.
sign_in () {
	if [[ $# -ne 4 ]]
	then
		echo 'sign_in() requires 4 positional arguments'
		echo 'sign_in <build dir> <user> <password> <script>'
		exit 1
	fi

	local build="${1}"
	local user="${2}"
	local mine="${home}/${user}"
	local log="${build}/lrg-smoke-${user}.log"
	local out="${build}/lrg-smoke-${user}.png"

	rm -f -- "${out}"
	mkdir -p "${mine}/.config/lattice"
	"${build}/lattice" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
			-e 's/^  share_keys_with: verified/  share_keys_with: all/' \
			-e 's/^  level: warning/  level: debug/' \
		> "${mine}/.config/lattice/config.yaml"
	if ! tools/lattice-headless.sh env HOME="${mine}" XDG_CONFIG_HOME="${mine}/.config" \
		XDG_DATA_HOME="${mine}/.local/share" XDG_STATE_HOME="${mine}/.local/state" \
		XDG_CACHE_HOME="${mine}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_SCREENSHOT_ROOM='!design:mock.test' \
		LATTICE_GUI_SMOKE=1 LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER="${user}" \
		LATTICE_GUI_SMOKE_PASSWORD="${3}" LATTICE_GUI_SMOKE_KEYS="${4}" \
		LATTICE_SCREENSHOT="$(realpath -m "${out}")" \
		"${build}/lattice" --lrg > "${log}" 2>&1
	then
		grep -E '^lrg-smoke|CRITICAL|WARNING|Segmentation' "${log}" >&2 || tail -20 "${log}" >&2
		echo "lrg-smoke: ${user}'s run failed; see ${out}" >&2
		exit 1
	fi
	if [[ ! -s "${out}" ]]
	then
		echo "lrg-smoke: no picture at ${out}" >&2
		exit 1
	fi
	grep '^lrg-smoke:' "${log}" | sed "s/^lrg-smoke:/lrg-smoke: ${user}:/"
}

main () {
	if [[ $# -ne 1 ]]
	then
		usage
	fi

	local build="${1}"
	local url=""
	local -r form='await:page=login press:All SERVER press:Return await:choices=2'
	local -r in='await:page=none await:rooms=2 await:room=!design:mock.test'
	local secret
	local bob_pid
	local i

	home="$(realpath -m "${build}/lrg-smoke-home")"
	trap cleanup EXIT
	rm -rf -- "${home}"
	mkdir -p "${home}"
	rm -f -- "${build}"/lrg-smoke-*.log
	start_mock "${build}"

	# bob first: a message is encrypted for the devices there are.  The
	# first sync brings 5 of the room's messages; enough to fill the view
	# must come by itself, the rest on scrolling up
	sign_in "${build}" bob 'battery staple' "${form} press:Return await:fields=2 USER press:Return PASSWORD press:Return ${in} await:message=card" &
	bob_pid=$!
	for (( i = 0; i < 300; i++ ))
	do
		grep -q '^lrg-smoke: room=' "${build}/lrg-smoke-bob.log" 2> /dev/null && break
		sleep 0.1
	done
	sign_in "${build}" alice 'correct horse' \
		"${form} wait:600 click:636,363 await:fields=2 USER press:Return type:not_it press:Return wait:1500 await:fields=2 expect:page=login press:All USER press:Return PASSWORD press:Return ${in} await:rows=20 wheel:700,400,10 wheel:700,400,10 wheel:700,400,10 wheel:700,400,10 await:rows=40 type:Hello_from_the_card press:Return await:page=confirm y await:page=none await:sent=card expect:draft="
	wait "${bob_pid}"

	# passwords, and tokens as the mock makes them (e2_login())
	for secret in 'correct horse' 'battery staple' 'syt_' 'access_token'
	do
		if grep -raqF -- "${secret}" "${home}/alice" "${home}/bob" "${build}/lrg-smoke-alice.log" "${build}/lrg-smoke-bob.log"
		then
			grep -ralF -- "${secret}" "${home}/alice" "${home}/bob" "${build}"/lrg-smoke-*.log >&2 || true
			echo 'lrg-smoke: a password or token reached a file or a log' >&2
			exit 1
		fi
	done
	echo 'lrg-smoke: no secret in any file or log'
	echo 'lrg-smoke: passed'
}

main "$@"
