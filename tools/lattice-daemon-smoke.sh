#!/usr/bin/env bash
# lattice-daemon-smoke.sh - the daemon and real clients of it, end to end
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: tools/lattice-headless.sh tools/lattice-daemon-smoke.sh <build dir>
#
# Runs the built program against tests/lattice-mock-hs on 127.0.0.1 with a
# scratch home, runtime directory and passphrase secret store (no
# keyring), under lattice-headless.sh's private display and session bus:
#
#   - a terminal client starts the daemon by itself;
#   - another program signs in over the socket (tools/lattice-daemon-ask.py);
#   - two terminals and a window are open at once and show the same rooms;
#   - what one writes shows in the other;
#   - `lattice daemon restart` gives another daemon and the clients follow;
#   - the daemon stays when every client is gone;
#   - `lattice daemon stop` ends it and takes the socket away.
#
# Example:
#   make daemon-smoke

set -euo pipefail

usage () {
	echo 'lattice-daemon-smoke.sh requires a build directory'
	echo 'lattice-daemon-smoke.sh <build dir>'
	exit 2
}

say () {
	echo "daemon-smoke: ${1}"
}

fail () {
	echo "daemon-smoke: FAILED: ${1}" >&2
	for pane in one two
	do
		tmux -L "${tmux_socket}" capture-pane -p -t "${pane}" 2>/dev/null | head -40 >&2 || true
	done
	exit 1
}

# wait_until SECONDS WHAT COMMAND...: polls COMMAND until it succeeds
wait_until () {
	local tenths=$(( ${1} * 10 ))
	local what="${2}"
	local i

	for (( i = 0; i < tenths; i++ ))
	do
		if "${@:3}" > /dev/null 2>&1
		then
			return 0
		fi
		sleep 0.1
	done
	fail "${what}"
}

pane_shows () {
	tmux -L "${tmux_socket}" capture-pane -p -t "${1}" | grep -qF -- "${2}"
}

clients_are () {
	[[ "$("${lattice}" daemon status | sed -n 's/^clients: //p')" == "${1}" ]]
}

daemon_gone () {
	! "${lattice}" daemon status
}

cleanup () {
	"${lattice}" daemon stop > /dev/null 2>&1 || true
	tmux -L "${tmux_socket}" kill-server 2>/dev/null || true
	if [[ -n "${mock_pid:-}" ]]
	then
		kill "${mock_pid}" 2>/dev/null || true
		wait "${mock_pid}" 2>/dev/null || true
	fi
	if [[ -n "${home:-}" && -d "${home}" ]]
	then
		rm -rf -- "${home}"
	fi
}

# terminal NAME: a terminal client in the private tmux
terminal () {
	tmux -L "${tmux_socket}" -f /dev/null new-session -d -s "${1}" -x 120 -y 36 "${lattice}" --backend tui
}

main () {
	if [[ $# -ne 1 ]]
	then
		usage
	fi

	local build
	local before
	local after
	local pid
	local url=""
	local lrg_pid=""
	local i

	build="$(realpath "${1}")"
	lattice="${build}/lattice"
	tmux_socket="lattice-daemon-smoke-$$"
	mock_pid=""
	home="$(mktemp -d "${TMPDIR:-/tmp}/lattice-daemon.XXXXXX")"
	trap cleanup EXIT
	mkdir -p "${home}/run" "${home}/.config/lattice"
	chmod 0700 "${home}/run"
	export HOME="${home}" XDG_CONFIG_HOME="${home}/.config" XDG_DATA_HOME="${home}/.local/share"
	export XDG_STATE_HOME="${home}/.local/state" XDG_CACHE_HOME="${home}/.cache"
	# the headless display's socket is in the runtime directory it made: name
	# it by its path, and give the daemon one of its own
	if [[ -n "${WAYLAND_DISPLAY:-}" && "${WAYLAND_DISPLAY}" != /* ]]
	then
		export WAYLAND_DISPLAY="${XDG_RUNTIME_DIR}/${WAYLAND_DISPLAY}"
	fi
	export XDG_RUNTIME_DIR="${home}/run"
	unset LATTICE_CONFIG LATTICE_BACKEND LATTICE_DEMO

	: > "${home}/mock.out"
	"${build}/tests/lattice-mock-hs" > "${home}/mock.out" &
	mock_pid=$!
	for (( i = 0; i < 100; i++ ))
	do
		url="$(sed -n 's/^url //p' "${home}/mock.out")"
		[[ -n "${url}" ]] && break
		sleep 0.1
	done
	[[ "${url}" == http://127.0.0.1:* ]] || fail "no mock homeserver on the loopback address"
	"${lattice}" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
			-e 's/^  secret_backend: libsecret/  secret_backend: passphrase/' \
		> "${home}/.config/lattice/config.yaml"
	grep -q '^  secret_backend: passphrase' "${home}/.config/lattice/config.yaml" || fail "the scratch configuration"

	daemon_gone || fail "a daemon runs before anything started one"
	terminal one
	wait_until 15 "the terminal did not start the daemon" clients_are tui
	say "a terminal client started the daemon"

	# the libregnum frontend, when it is built in: open at its sign-in page
	# while another program signs in, then asked for a room by the daemon
	if "${lattice}" --list-backends | grep -q '^libregnum'
	then
		LATTICE_SCREENSHOT="${build}/daemon-smoke-lrg.png" LATTICE_SCREENSHOT_SIZE=1100x720 \
			LATTICE_GUI_SMOKE_KEYS='await:page=login await:page=none await:rooms=2 await:room=!lobby:mock.test' \
			timeout 60 "${lattice}" --lrg > "${home}/lrg.log" 2>&1 &
		lrg_pid=$!
		wait_until 20 "the libregnum window beside the terminal" clients_are "tui, libregnum"
		wait_until 20 "the sign-in page of the libregnum window" grep -q 'page=login' "${home}/lrg.log"
	fi

	tools/lattice-daemon-ask.py --passphrase 'smoke test' account.login \
		"{\"how\":\"password\",\"homeserver\":\"${url}\",\"user\":\"alice\",\"password\":\"correct horse\"}" \
		> "${home}/login.json" || fail "signing in over the socket: $(cat "${home}/login.json")"
	grep -q '@alice:mock.test' "${home}/login.json" || fail "the answer to signing in"
	# the first one still asked who to sign in: there is somebody now
	wait_until 10 "the sign-in screen goes" bash -c \
		"! tmux -L '${tmux_socket}' capture-pane -p -t one | grep -qF 'sign in to Matrix'"
	if [[ -n "${lrg_pid}" ]]
	then
		tools/lattice-daemon-ask.py window.present \
			"{\"room\":\"$(tools/lattice-daemon-ask.py --find-room "Smoke test lobby")\"}" > /dev/null
		wait "${lrg_pid}" || { tail -20 "${home}/lrg.log" >&2; fail "the libregnum window"; }
		[[ -s "${build}/daemon-smoke-lrg.png" ]] || fail "no picture of the libregnum window"
		say "the libregnum window left its sign-in page and showed the room asked for"
	fi
	terminal two
	wait_until 15 "two terminals at once" clients_are "tui, tui"
	wait_until 20 "the rooms in the first terminal" pane_shows one "Smoke test lobby"
	wait_until 20 "the rooms in the second terminal" pane_shows two "Smoke test lobby"
	say "two terminals show the account another program signed in"

	# one writes, the other shows it
	tools/lattice-daemon-ask.py chat.text \
		"{\"room\":\"$(tools/lattice-daemon-ask.py --find-room "Smoke test lobby")\",\"text\":\"written once\"}" > /dev/null
	wait_until 15 "the message in the first terminal's list or chat" pane_shows one "written once"
	wait_until 15 "the message in the second terminal's list or chat" pane_shows two "written once"
	say "a message shows in both"

	LATTICE_SCREENSHOT="${build}/daemon-smoke.png" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_SCREENSHOT_ROOM="$(
		tools/lattice-daemon-ask.py --find-room "Smoke test lobby")" timeout 60 "${lattice}" --backend gtk \
		> "${home}/gtk.log" 2>&1 || { tail -20 "${home}/gtk.log" >&2; fail "the window beside two terminals"; }
	[[ -s "${build}/daemon-smoke.png" ]] || fail "no picture of the window"
	clients_are "tui, tui" || fail "the terminals after the window closed"
	say "a window ran beside them (${build}/daemon-smoke.png)"

	before="$("${lattice}" daemon status --json | sed -n 's/.*"id":"\([^"]*\)".*/\1/p')"
	# its store needs the passphrase again: somebody has to be asked
	tools/lattice-daemon-ask.py --passphrase 'smoke test' --serve 20 &
	local answering=$!
	"${lattice}" daemon restart || fail "restarting"
	after="$("${lattice}" daemon status --json | sed -n 's/.*"id":"\([^"]*\)".*/\1/p')"
	[[ -n "${after}" && "${before}" != "${after}" ]] || fail "the same daemon after a restart"
	wait_until 20 "the terminals after a restart" bash -c \
		"[[ \"\$(\"${lattice}\" daemon status | grep -o tui | wc -l)\" -eq 2 ]]"
	kill "${answering}" 2>/dev/null || true
	wait "${answering}" 2>/dev/null || true
	say "restarted; the terminals came back"

	tmux -L "${tmux_socket}" kill-session -t two
	tmux -L "${tmux_socket}" kill-session -t one
	wait_until 10 "the daemon alone" clients_are none
	say "the daemon stays without clients"

	"${lattice}" daemon stop || fail "stopping"
	daemon_gone || fail "it answers after it stopped"
	[[ -z "$(find "${home}/run/lattice" -name '*.sock' 2>/dev/null)" ]] || fail "the socket is still there"
	say "stopped, and the socket is gone"

	# one nobody can reach any more does not stay behind
	"${lattice}" daemon start || fail "starting it by hand"
	pid="$("${lattice}" daemon status --json | sed -n 's/.*"pid":\([0-9]*\).*/\1/p')"
	[[ -n "${pid}" ]] || fail "the daemon's process id"
	rm -f -- "${home}"/run/lattice/*.sock
	wait_until 10 "a daemon without its socket ends" bash -c "! kill -0 ${pid}"
	say "one that lost its socket ended"
	say "ok"
}

main "$@"
