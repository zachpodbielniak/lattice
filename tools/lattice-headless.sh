#!/usr/bin/env bash
# lattice-headless.sh - run a command on a private, invisible display
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-headless.sh [--size WxH] <command> [args...]
#
# Every GUI test, screenshot or smoke run of lattice goes through this.
# It must never reach the developer's live session:
#
#   - the command's environment drops DISPLAY, WAYLAND_DISPLAY and
#     DBUS_SESSION_BUS_ADDRESS and gets a private XDG_RUNTIME_DIR, so it
#     cannot connect to the real compositor, X server or session bus;
#   - the display is a headless mutter (virtual monitor, no output, no
#     Xwayland) on a private Wayland socket inside that runtime dir;
#   - dbus-run-session gives it a throwaway session bus, and the command
#     is told not to use portals, gvfs, dconf or the a11y bus, so nothing
#     is activated on that bus and no user setting is written;
#   - nothing is exported to systemd or D-Bus activation environments
#     (no `systemctl --user import-environment`, no
#     `dbus-update-activation-environment`): only this process tree sees
#     the variables.
#
# The command's exit status is returned.  The runtime dir is removed.
#
# Examples:
#   tools/lattice-headless.sh env LATTICE_SCREENSHOT=/tmp/a.png build/release/lattice
#   tools/lattice-headless.sh --size 1440x900 build/release/lattice --backend gtk

set -euo pipefail

usage () {
	echo 'lattice-headless.sh requires a command'
	echo 'lattice-headless.sh [--size WxH] <command> [args...]'
	exit 1
}

# cleanup:
# Unmounts anything a service mounted under the private runtime dir (a
# FUSE document portal, should one ever start), then removes the dir.
cleanup () {
	if [[ -n "${LATTICE_HEADLESS_RUNTIME:-}" && -d "${LATTICE_HEADLESS_RUNTIME}" ]]
	then
		local mnt
		while read -r mnt
		do
			fusermount3 -u "${mnt}" 2>/dev/null || fusermount -u "${mnt}" 2>/dev/null || true
		done < <(awk -v p="${LATTICE_HEADLESS_RUNTIME}/" 'index($2, p) == 1 { print $2 }' /proc/self/mounts)
		rm -rf "${LATTICE_HEADLESS_RUNTIME}" 2>/dev/null || true
	fi
}

main () {
	local size="1280x800"

	if [[ $# -ge 2 && "${1}" == "--size" ]]
	then
		size="${2}"
		shift 2
	fi
	if [[ $# -lt 1 ]]
	then
		usage
	fi
	if ! command -v mutter >/dev/null 2>&1 || ! command -v dbus-run-session >/dev/null 2>&1
	then
		echo "lattice-headless: needs mutter and dbus-run-session (Fedora: mutter dbus-daemon)" >&2
		exit 77
	fi

	# Global, not local: the EXIT trap runs after main() has returned.
	LATTICE_HEADLESS_RUNTIME="$(mktemp -d "${TMPDIR:-/tmp}/lattice-headless.XXXXXX")"
	chmod 0700 "${LATTICE_HEADLESS_RUNTIME}"
	trap cleanup EXIT

	local socket="lattice-headless-$$"
	local status=0
	local bus_config="${LATTICE_HEADLESS_RUNTIME}/session.conf"

	# A session bus with no service directories: nothing (portals, gvfs,
	# the a11y bus) can be activated on it, so no helper process is ever
	# started on the developer's behalf.
	cat > "${bus_config}" <<-EOF
		<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
		 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
		<busconfig>
		  <type>session</type>
		  <listen>unix:dir=${LATTICE_HEADLESS_RUNTIME}</listen>
		  <policy context="default">
		    <allow send_destination="*" eavesdrop="true"/>
		    <allow eavesdrop="true"/>
		    <allow own="*"/>
		  </policy>
		</busconfig>
	EOF

	# The headless display is mutter, a floating window manager: the
	# developer's own session (a tiling compositor's socket, its desktop
	# names) must not leak in and change what lattice draws (window
	# buttons, ui.window_buttons auto).  A run that wants a tiling session
	# passes GOWL_SOCKET or the like with its command.
	env -u DISPLAY -u WAYLAND_DISPLAY -u DBUS_SESSION_BUS_ADDRESS \
		-u XDG_SESSION_TYPE -u GNOME_SETUP_DISPLAY \
		-u GOWL_SOCKET -u SWAYSOCK -u HYPRLAND_INSTANCE_SIGNATURE -u NIRI_SOCKET -u I3SOCK \
		XDG_CURRENT_DESKTOP=GNOME XDG_SESSION_DESKTOP=gnome DESKTOP_SESSION=gnome \
		XDG_RUNTIME_DIR="${LATTICE_HEADLESS_RUNTIME}" \
		timeout --kill-after=5 120 \
		dbus-run-session --config-file="${bus_config}" -- \
		mutter --headless --no-x11 --wayland-display="${socket}" --virtual-monitor "${size}" -- \
		env WAYLAND_DISPLAY="${socket}" GDK_BACKEND=wayland GTK_A11Y=none NO_AT_BRIDGE=1 \
			GDK_DEBUG=no-portals GTK_USE_PORTAL=0 GIO_USE_VFS=local GSETTINGS_BACKEND=memory \
			"$@" \
		|| status=$?
	return "${status}"
}

main "$@"
