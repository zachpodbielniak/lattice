#!/usr/bin/env bash
# lattice-lrg-smoke.sh - sign the libregnum frontend in to a mock homeserver, headless
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-lrg-smoke.sh <build dir> [standalone|daemon]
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
# Without a second argument it does so twice: `standalone`, where the window
# has the account and its secrets stay in memory (LATTICE_GUI_SMOKE=1), and
# `daemon`, as people run it: each window starts a lattice daemon in a
# runtime directory of its own, which has the account, with a passphrase
# store whose passphrase the window asks for.  Afterwards no file of
# either HOME and no log may contain a password or an access token.
# Pictures: <build dir>/lrg-smoke-alice.png and lrg-smoke-bob.png.
#
# Example (what `make LRG_BACKEND=1 lrg-smoke` runs):
#   tools/lattice-lrg-smoke.sh build/release

set -euo pipefail

usage () {
	echo 'lattice-lrg-smoke.sh requires a build directory'
	echo 'lattice-lrg-smoke.sh <build dir> [standalone|daemon]'
	exit 2
}

# cleanup:
# Stops the mock homeserver and removes the scratch HOMEs.
cleanup () {
	local user

	for user in alice bob
	do
		if [[ -d "${home:-/nonexistent}/${user}/run" ]]
		then
			as_user "${user}" "${build}/lattice" daemon stop > /dev/null 2>&1 || true
		fi
	done
	if [[ -n "${mock_pid:-}" ]]
	then
		kill "${mock_pid}" 2> /dev/null || true
		wait "${mock_pid}" 2> /dev/null || true
		mock_pid=""
	fi
	if [[ -n "${home:-}" && -d "${home}" ]]
	then
		rm -rf -- "${home}"
	fi
}

# as_user <user> <command...>:
# Runs a command in a user's scratch home, with a runtime directory of its
# own for the daemon's socket.
as_user () {
	local mine="${home}/${1}"

	shift
	env HOME="${mine}" XDG_CONFIG_HOME="${mine}/.config" XDG_DATA_HOME="${mine}/.local/share" \
		XDG_STATE_HOME="${mine}/.local/state" XDG_CACHE_HOME="${mine}/.cache" XDG_RUNTIME_DIR="${mine}/run" "$@"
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
	mkdir -p "${mine}/.config/lattice" "${mine}/run"
	chmod 0700 "${mine}/run"
	"${build}/lattice" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
			-e 's/^  share_keys_with: verified/  share_keys_with: all/' \
			-e "s/^  secret_backend: libsecret/  secret_backend: ${store}/" \
			-e 's/^  level: warning/  level: debug/' \
		> "${mine}/.config/lattice/config.yaml"
	# the display's socket is named by its path: the runtime directory the
	# window gets is the user's own
	# shellcheck disable=SC2016
	if ! tools/lattice-headless.sh bash -c '
			[[ "${WAYLAND_DISPLAY}" == /* ]] || export WAYLAND_DISPLAY="${XDG_RUNTIME_DIR}/${WAYLAND_DISPLAY}"
			export HOME="${1}" XDG_CONFIG_HOME="${1}/.config" XDG_DATA_HOME="${1}/.local/share"
			export XDG_STATE_HOME="${1}/.local/state" XDG_CACHE_HOME="${1}/.cache" XDG_RUNTIME_DIR="${1}/run"
			shift
			exec "$@"' _ "${mine}" \
		env LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_SCREENSHOT_ROOM='!design:mock.test' "${memory[@]}" \
		LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER="${user}" \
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

# round <build dir> <standalone|daemon>:
# Both users, from signing in to the message received.
round () {
	local build="${1}"
	local how="${2}"
	local url=""
	local store=libsecret
	local -a memory=(LATTICE_GUI_SMOKE=1)
	local -r asked='SERVER press:Return await:choices=2'
	local store_phrase=''
	local -r in='await:page=none await:rooms=2 await:room=!design:mock.test'
	local secret
	local bob_pid
	local i

	if [[ "${how}" == daemon ]]
	then
		store=passphrase
		memory=()
		# the daemon makes its store in the middle of the first sign-in
		store_phrase=' await:page=passphrase type:a_smoky_phrase press:Return type:a_smoky_phrase press:Return'
	fi
	home="$(mktemp -d "${TMPDIR:-/tmp}/lattice-lrg.XXXXXX")"
	trap cleanup EXIT
	rm -f -- "${build}"/lrg-smoke-*.log
	start_mock "${build}"

	# bob first: a message is encrypted for the devices there are.  The
	# first sync brings 5 of the room's messages; enough to fill the view
	# must come by itself, the rest on scrolling up.  He types over the
	# server's name that is offered, as people do; alice selects it first
	sign_in "${build}" bob 'battery staple' "await:page=login ${asked} press:Return await:fields=2 USER press:Return PASSWORD press:Return${store_phrase} ${in} await:message=card" &
	bob_pid=$!
	for (( i = 0; i < 300; i++ ))
	do
		grep -q '^lrg-smoke: room=' "${build}/lrg-smoke-bob.log" 2> /dev/null && break
		sleep 0.1
	done
	sign_in "${build}" alice 'correct horse' \
		"await:page=login press:All ${asked} wait:600 click:636,363 await:fields=2 USER press:Return type:not_it press:Return${store_phrase} wait:1500 await:page=login await:fields=2 expect:page=login PASSWORD press:Return ${in} await:rows=20 wheel:700,400,10 wheel:700,400,10 wheel:700,400,10 wheel:700,400,10 await:rows=40 type:Hello_from_the_card press:Return await:page=confirm y await:page=none await:sent=card expect:draft="
	wait "${bob_pid}"

	if [[ "${how}" == daemon ]]
	then
		# the windows are gone, the daemons are not
		[[ "$(as_user alice "${build}/lattice" daemon status | sed -n 's/^clients: //p')" == none ]] \
			|| { echo 'lrg-smoke: no daemon stayed behind the window' >&2; exit 1; }
	fi

	# passwords, and tokens as the mock makes them (e2_login())
	for secret in 'correct horse' 'battery staple' 'a smoky phrase' 'syt_' 'access_token'
	do
		if grep -raqF -- "${secret}" "${home}/alice" "${home}/bob" "${build}/lrg-smoke-alice.log" "${build}/lrg-smoke-bob.log"
		then
			grep -ralF -- "${secret}" "${home}/alice" "${home}/bob" "${build}"/lrg-smoke-*.log >&2 || true
			echo 'lrg-smoke: a password or token reached a file or a log' >&2
			exit 1
		fi
	done
	cleanup
	home=""
	echo "lrg-smoke: ${how}: passed, no secret in any file or log"
}

main () {
	if [[ $# -lt 1 || $# -gt 2 ]]
	then
		usage
	fi

	local build
	local how

	build="$(realpath "${1}")"
	for how in ${2:-standalone daemon}
	do
		case "${how}" in
			standalone|daemon) round "${build}" "${how}" ;;
			*) usage ;;
		esac
	done
	echo 'lrg-smoke: passed'
}

main "$@"
