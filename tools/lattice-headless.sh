#!/usr/bin/env bash
# lattice-headless.sh - run a command on a private, invisible display
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-headless.sh [--size WxH] [--time SECONDS] <command> [args...]
#
# Every GUI test, screenshot or smoke run of lattice goes through this,
# and this goes through xvfb-run: the headless-mutter one from Zach's
# dotfiles (~/bin/scripts/xvfb-run on PATH, or the copy in tools/).  It
# must never reach the developer's live session:
#
#   - the command gets a private XDG_RUNTIME_DIR and loses DISPLAY,
#     WAYLAND_DISPLAY and DBUS_SESSION_BUS_ADDRESS, so it cannot connect
#     to the real compositor, X server or session bus;
#   - the display is a headless mutter (virtual monitor, no output, no
#     Xwayland) on a private Wayland socket inside that runtime dir;
#   - the session bus is private and has no service directories, so
#     nothing can be D-Bus-activated on it: a stray xdg-document-portal
#     started that way unmounts the real /run/user/<uid>/doc and breaks
#     every flatpak and desktop portal;
#   - GTK is told not to use portals, gvfs, dconf or the a11y bus;
#   - nothing is exported to systemd or D-Bus activation environments.
#
# The command's exit status is returned; 77 (skipped) when no suitable
# xvfb-run, mutter or dbus-run-session is installed.  $LATTICE_XVFB_RUN
# names another xvfb-run of the same kind.
#
# Examples:
#   tools/lattice-headless.sh env LATTICE_SCREENSHOT=/tmp/a.png build/release/lattice
#   tools/lattice-headless.sh --size 1440x900 build/release/lattice --backend gtk

set -euo pipefail

usage () {
	echo 'lattice-headless.sh requires a command'
	echo 'lattice-headless.sh [--size WxH] [--time SECONDS] <command> [args...]'
	exit 1
}

# find_xvfb_run:
# Prints the xvfb-run to use: $LATTICE_XVFB_RUN, else the one on PATH,
# else the copy in tools/.  Only the headless-Wayland xvfb-run (the one
# from Zach's dotfiles, vendored as tools/xvfb-run; its help says
# "headless mutter", or since its --compositor option "headless Wayland
# compositor") is accepted: Debian's Xvfb-based script takes no --size
# and gives no private runtime dir.
find_xvfb_run () {
	local candidate
	local help
	local here

	# CDPATH cleared: with one set, cd prints the directory it chose,
	# and that line would end up in here
	here="$(CDPATH='' cd -- "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
	for candidate in "${LATTICE_XVFB_RUN:-}" "$(command -v xvfb-run 2>/dev/null || true)" "${here}/xvfb-run"
	do
		[[ -n "${candidate}" && -x "${candidate}" ]] || continue
		# the whole help read first: piped into grep -q, which stops at
		# the first match, xvfb-run could die of SIGPIPE mid-write and,
		# under pipefail, a good candidate was refused now and then
		help="$("${candidate}" --help 2>/dev/null || true)"
		# the headless-Wayland one ("headless mutter" before 2026-12-11,
		# "headless Wayland compositor" since --compositor), never
		# Debian's Xvfb script
		if [[ "${help}" == *'headless mutter'* || "${help}" == *'headless Wayland'* ]]
		then
			printf '%s\n' "${candidate}"
			return 0
		fi
	done
	return 1
}

main () {
	local size="1280x800"
	local limit=120
	local xvfb

	while [[ $# -ge 2 ]]
	do
		case "${1}" in
			--size) size="${2}" ;;
			--time) limit="${2}" ;;
			*) break ;;
		esac
		shift 2
	done
	if [[ ! "${limit}" =~ ^[1-9][0-9]*$ ]]
	then
		echo "lattice-headless: --time takes a number of seconds, not ${limit}" >&2
		exit 1
	fi
	if [[ $# -lt 1 ]]
	then
		usage
	fi
	if ! xvfb="$(find_xvfb_run)"
	then
		echo "lattice-headless: no headless-mutter xvfb-run found (tools/xvfb-run is missing?)" >&2
		exit 77
	fi
	if ! command -v mutter >/dev/null 2>&1 || ! command -v dbus-run-session >/dev/null 2>&1
	then
		echo "lattice-headless: needs mutter and dbus-run-session (Fedora: mutter dbus-daemon)" >&2
		exit 77
	fi

	# xvfb-run gives the command a private XDG_RUNTIME_DIR, a session bus
	# with no service directories (no portal, gvfs or dconf can start, so
	# the real /run/user/<uid>/doc mount is never touched), a headless
	# mutter and a GTK told to stay local.  Here only lattice's own
	# additions: the headless display is mutter, a floating window
	# manager, so the developer's tiling session (its socket, its desktop
	# names) must not leak in and change what lattice draws (window
	# buttons, ui.window_buttons auto); a run that wants a tiling session
	# passes GOWL_SOCKET or the like with its command.  The whole run is
	# bounded (--time).  LATTICE_HEADLESS=1 (the child only) lets the scripts that
	# inject real input (tests/gi/real-keys.py, real-drag.py) refuse to
	# run anywhere else.
	exec env -u GOWL_SOCKET -u SWAYSOCK -u HYPRLAND_INSTANCE_SIGNATURE -u NIRI_SOCKET -u I3SOCK \
		XDG_CURRENT_DESKTOP=GNOME XDG_SESSION_DESKTOP=gnome DESKTOP_SESSION=gnome LATTICE_HEADLESS=1 \
		timeout --kill-after=5 "${limit}" \
		"${xvfb}" --size "${size}" -- "$@"
}

main "$@"
