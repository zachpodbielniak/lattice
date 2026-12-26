#!/usr/bin/env bash
# lattice-tui-capture.sh - run a terminal program in a private tmux and capture it
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-tui-capture.sh [--size WxH] [--type TEXT] [--keys KEYS]... [--text TEXT]...
#                               [--mouse COL,ROW]... [--paste TEXT]... [--expect TEXT]...
#                               OUT -- COMMAND [ARGS...]
#
# Starts COMMAND in a detached tmux session on a private server socket
# (tmux -L lattice-capture-<pid>, no user tmux.conf), waits until it has
# drawn, optionally types TEXT into it (vi keymap: "i", TEXT, Enter),
# then runs the --keys (tmux key names, space-separated) and --text
# (literal text) steps in the order given, and --mouse steps (a left
# click at a 1-based column and row, sent as the X10 mouse sequence a
# terminal reports) and --paste steps (a bracketed paste of TEXT, "\n" is
# a line's end), saving the pane after each
# step, writes those snapshots and the final pane as plain text to OUT,
# kills that private server and nothing else, then checks every
# --expect string is somewhere in OUT.
#
# Nothing here touches a display: tmux is a terminal, not a window.
#
# Examples:
#   tools/lattice-tui-capture.sh shot.txt -- env HOME=/tmp/h build/release/lattice --demo --backend tui
#   tools/lattice-tui-capture.sh --type 'hello' --expect 'hello' out.txt -- build/release/lattice --demo -b tui
#   tools/lattice-tui-capture.sh --keys 'Escape S' --expect 'Sync timeout' out.txt -- build/release/lattice --demo -b tui
#   tools/lattice-tui-capture.sh --mouse 5,8 out.txt -- build/release/lattice --demo -b tui
#   tools/lattice-tui-capture.sh --keys i --paste 'one\ntwo' out.txt -- build/release/lattice --demo -b tui

set -euo pipefail

usage () {
	echo 'lattice-tui-capture.sh requires an output file and a command'
	echo 'lattice-tui-capture.sh [--size WxH] [--type TEXT] [--keys KEYS]... [--text TEXT]... [--mouse COL,ROW]... [--paste TEXT]... [--expect TEXT]... OUT -- COMMAND [ARGS...]'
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
	local -a steps=()
	local out=""

	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			--size) size="${2}"; shift 2 ;;
			--type) typed="${2}"; shift 2 ;;
			--expect) expect+=("${2}"); shift 2 ;;
			--keys) steps+=("k:${2}"); shift 2 ;;
			--text) steps+=("t:${2}"); shift 2 ;;
			--mouse) steps+=("m:${2}"); shift 2 ;;
			--paste) steps+=("p:${2}"); shift 2 ;;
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

	# the steps, each followed by a snapshot of the pane
	: > "${out}"
	local step
	local -a keys
	for step in "${steps[@]}"
	do
		if [[ ${status} -ne 0 ]]
		then
			break
		fi
		case "${step}" in
			k:*)
				read -r -a keys <<< "${step#k:}"
				local key
				for key in "${keys[@]}"
				do
					# one key at a time: Escape then a letter must not read as Alt+letter
					tmux -L "${socket}" send-keys -t capture "${key}"
					sleep 0.15
				done
				;;
			t:*) tmux -L "${socket}" send-keys -t capture -l -- "${step#t:}" ;;
			p:*)
				# a bracketed paste (if the program asked for them), as a
				# terminal sends it: "\n" in the argument is a line's end
				local pasted
				printf -v pasted '%b' "${step#p:}"
				tmux -L "${socket}" set-buffer -b capture -- "${pasted}"
				tmux -L "${socket}" paste-buffer -p -d -b capture -t capture
				;;
			m:*)
				# X10 mouse: ESC [ M, then button, column and row, each
				# plus 32 (1-based column and row): press, then release
				local col="${step#m:}"
				local row="${col#*,}"
				local press
				local release
				col="${col%,*}"
				printf -v press '\033[M%b%b%b' "\\x$(printf '%x' 32)" "\\x$(printf '%x' $(( 32 + col )))" \
					"\\x$(printf '%x' $(( 32 + row )))"
				printf -v release '\033[M%b%b%b' "\\x$(printf '%x' 35)" "\\x$(printf '%x' $(( 32 + col )))" \
					"\\x$(printf '%x' $(( 32 + row )))"
				tmux -L "${socket}" send-keys -t capture -l -- "${press}${release}"
				;;
		esac
		sleep 0.6
		{
			echo "----- after: ${step#?:}"
			tmux -L "${socket}" capture-pane -p -t capture | sed 's/[[:space:]]*$//'
		} >> "${out}"
	done

	if [[ ${#steps[@]} -gt 0 ]]
	then
		echo "----- final" >> "${out}"
	fi
	tmux -L "${socket}" capture-pane -p -t capture | sed 's/[[:space:]]*$//' >> "${out}"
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
