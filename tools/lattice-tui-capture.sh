#!/usr/bin/env bash
# lattice-tui-capture.sh - run a terminal program in a private tmux and capture it
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-tui-capture.sh [--size WxH] [--type TEXT] [--expect TEXT]... OUT -- COMMAND [ARGS...]
#
# Starts COMMAND in a detached tmux session on a private server socket
# (tmux -L lattice-capture-<pid>, no user tmux.conf), waits until it has
# drawn, optionally types TEXT into it (vi keymap: "i", TEXT, Enter),
# writes the pane as plain text to OUT, kills that private server and
# nothing else, then checks every --expect string is in the capture.
#
# Nothing here touches a display: tmux is a terminal, not a window.
#
# Examples:
#   tools/lattice-tui-capture.sh shot.txt -- env HOME=/tmp/h build/release/lattice --demo --backend tui
#   tools/lattice-tui-capture.sh --type 'hello' --expect 'hello' out.txt -- build/release/lattice --demo -b tui

set -euo pipefail

usage () {
	echo 'lattice-tui-capture.sh requires an output file and a command'
	echo 'lattice-tui-capture.sh [--size WxH] [--type TEXT] [--expect TEXT]... OUT -- COMMAND [ARGS...]'
	exit 2
}

# wait_for:
# Polls the pane until it contains $2, for at most $3 tenths of a second.
wait_for () {
	local socket="${1}"
	local text="${2}"
	local tenths="${3}"
	local i

	for (( i = 0; i < tenths; i++ ))
	do
		if tmux -L "${socket}" capture-pane -p -t capture 2>/dev/null | grep -qF -- "${text}"
		then
			return 0
		fi
		sleep 0.1
	done
	return 1
}

main () {
	local size="120x36"
	local typed=""
	local -a expect=()
	local out=""

	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			--size) size="${2}"; shift 2 ;;
			--type) typed="${2}"; shift 2 ;;
			--expect) expect+=("${2}"); shift 2 ;;
			--) shift; break ;;
			-*) usage ;;
			*) out="${1}"; shift ;;
		esac
	done
	if [[ -z "${out}" || $# -lt 1 ]]
	then
		usage
	fi
	if ! command -v tmux >/dev/null 2>&1
	then
		echo "lattice-tui-capture: needs tmux" >&2
		exit 77
	fi

	local socket="lattice-capture-$$"
	local width="${size%x*}"
	local height="${size#*x}"
	local status=0
	local quoted
	printf -v quoted '%q ' "$@"

	# A private server: -L names its own socket, -f /dev/null skips the
	# user's configuration; TMUX is dropped so we never talk to theirs.
	env -u TMUX tmux -L "${socket}" -f /dev/null new-session -d -s capture -x "${width}" -y "${height}" \
		"${quoted}; sleep 2"
	trap 'tmux -L "'"${socket}"'" kill-server 2>/dev/null || true' EXIT

	if ! wait_for "${socket}" "lattice" 100
	then
		echo "lattice-tui-capture: the program drew nothing in 10 s" >&2
		status=1
	fi
	sleep 0.5

	if [[ -n "${typed}" && ${status} -eq 0 ]]
	then
		tmux -L "${socket}" send-keys -t capture i
		tmux -L "${socket}" send-keys -t capture -l -- "${typed}"
		tmux -L "${socket}" send-keys -t capture Enter
		wait_for "${socket}" "${typed}" 30 || true
		# the demo server confirms after a moment
		sleep 0.8
	fi

	tmux -L "${socket}" capture-pane -p -t capture | sed 's/[[:space:]]*$//' > "${out}"
	tmux -L "${socket}" kill-server 2>/dev/null || true
	trap - EXIT

	local missing=0
	local want
	for want in "${expect[@]}"
	do
		if ! grep -qF -- "${want}" "${out}"
		then
			echo "lattice-tui-capture: missing: ${want}" >&2
			missing=$(( missing + 1 ))
		fi
	done
	if [[ ${missing} -gt 0 ]]
	then
		echo "lattice-tui-capture: ${missing} expected string(s) missing; capture in ${out}" >&2
		status=1
	fi
	return "${status}"
}

main "$@"
