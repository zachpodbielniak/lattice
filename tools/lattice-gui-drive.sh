#!/usr/bin/env bash
# lattice-gui-drive.sh - click through the GTK frontend headless, through its accessibility tree
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-gui-drive.sh <build dir>
#
# Runs `lattice --demo --backend gtk` in a scratch HOME under
# tools/lattice-headless.sh (never the real display) and drives it the
# way a person would, through AT-SPI (tests/gi/gui-drive.py): send a
# message from the composer, vote in the poll, open the threads pane,
# switch rooms, open room settings, watch the demo GIF play and pause out
# of view; then a second run with ui.gif_autoplay: click, whose GIF waits
# for its play badge; a third with the demo's media picker open (a GIF
# search): a click on a picture sends it to the room.  Each step checks
# what the window then shows.
# Fails when any check fails or GTK logs a warning.
#
# The headless session starts no helper services of its own (its bus has
# no service directories), so this script starts the accessibility bus
# and its registry itself, inside that throwaway session, and turns
# accessibility back on for the one process it drives.
#
# Needs python3-gobject and at-spi2-core (Fedora), skips (77) without.

set -euo pipefail

HERE="$(CDPATH='' cd -- "$(dirname "${BASH_SOURCE[0]}")" > /dev/null && pwd)"
readonly HERE
readonly ROOT="${HERE}/.."
readonly BUS_LAUNCHER='/usr/libexec/at-spi-bus-launcher'
readonly REGISTRY='/usr/libexec/at-spi2-registryd'

# inside the headless session: the a11y bus, its registry, lattice, the driver
inside () {
	if [[ $# -ne 2 ]]
	then
		echo 'inside() requires 2 positional arguments'
		echo 'inside <scratch dir> <lattice binary>'
		exit 1
	fi

	local scratch="${1}"
	local binary="${2}"
	local pid
	local rc
	local helpers=()

	"${BUS_LAUNCHER}" --launch-immediately > "${scratch}/a11y-bus.log" 2>&1 &
	helpers+=("$!")
	sleep 1
	"${REGISTRY}" > "${scratch}/a11y-registry.log" 2>&1 &
	helpers+=("$!")
	sleep 1
	HOME="${scratch}/home" XDG_CONFIG_HOME="${scratch}/home/.config" \
		XDG_DATA_HOME="${scratch}/home/.local/share" XDG_STATE_HOME="${scratch}/home/.local/state" \
		XDG_CACHE_HOME="${scratch}/home/.cache" \
		"${binary}" --demo --backend gtk > "${scratch}/lattice.log" 2>&1 &
	pid=$!
	rc=0
	python3 -I "${ROOT}/tests/gi/gui-drive.py" || rc=$?
	kill "${pid}" 2> /dev/null || true
	wait "${pid}" 2> /dev/null || true

	# again with ui.gif_autoplay: click (a scratch config of its own)
	mkdir -p "${scratch}/home/.config/lattice"
	printf 'ui:\n  gif_autoplay: click\n' > "${scratch}/home/.config/lattice/config.yaml"
	HOME="${scratch}/home" XDG_CONFIG_HOME="${scratch}/home/.config" \
		XDG_DATA_HOME="${scratch}/home/.local/share" XDG_STATE_HOME="${scratch}/home/.local/state" \
		XDG_CACHE_HOME="${scratch}/home/.cache" \
		"${binary}" --demo --backend gtk >> "${scratch}/lattice.log" 2>&1 &
	pid=$!
	python3 -I "${ROOT}/tests/gi/gui-drive.py" --gif-click || rc=$?
	kill "${pid}" 2> /dev/null || true
	wait "${pid}" 2> /dev/null || true

	# and with the demo's media picker open (a GIF search), back to the defaults
	rm -f "${scratch}/home/.config/lattice/config.yaml"
	LATTICE_SCREENSHOT_GIF_PICKER=1 HOME="${scratch}/home" XDG_CONFIG_HOME="${scratch}/home/.config" \
		XDG_DATA_HOME="${scratch}/home/.local/share" XDG_STATE_HOME="${scratch}/home/.local/state" \
		XDG_CACHE_HOME="${scratch}/home/.cache" \
		"${binary}" --demo --backend gtk >> "${scratch}/lattice.log" 2>&1 &
	pid=$!
	python3 -I "${ROOT}/tests/gi/gui-drive.py" --gif-picker || rc=$?
	kill "${pid}" 2> /dev/null || true
	wait "${pid}" 2> /dev/null || true

	# and with its cards (films to ask for)
	LATTICE_SCREENSHOT_GIF_PICKER=cards HOME="${scratch}/home" XDG_CONFIG_HOME="${scratch}/home/.config" \
		XDG_DATA_HOME="${scratch}/home/.local/share" XDG_STATE_HOME="${scratch}/home/.local/state" \
		XDG_CACHE_HOME="${scratch}/home/.cache" \
		"${binary}" --demo --backend gtk >> "${scratch}/lattice.log" 2>&1 &
	pid=$!
	python3 -I "${ROOT}/tests/gi/gui-drive.py" --choices || rc=$?
	kill "${pid}" 2> /dev/null || true
	wait "${pid}" 2> /dev/null || true

	# and with Preferences > Plugins open, a plugin with settings turned on
	mkdir -p "${scratch}/home/.local/share/lattice/plugins"
	cp -rT "${ROOT}/data/plugins/builtin/axis" "${scratch}/home/.local/share/lattice/plugins/axis"
	printf 'plugins:\n  enable: [axis]\n' > "${scratch}/home/.config/lattice/config.yaml"
	LATTICE_SCREENSHOT_PREFS=1 LATTICE_SCREENSHOT_PREFS_PAGE=plugins LATTICE_SCREENSHOT="${scratch}/plugins.png" \
		LATTICE_SCREENSHOT_WAIT_MS=90000 HOME="${scratch}/home" XDG_CONFIG_HOME="${scratch}/home/.config" \
		XDG_DATA_HOME="${scratch}/home/.local/share" XDG_STATE_HOME="${scratch}/home/.local/state" \
		XDG_CACHE_HOME="${scratch}/home/.cache" \
		"${binary}" --demo --backend gtk >> "${scratch}/lattice.log" 2>&1 &
	pid=$!
	python3 -I "${ROOT}/tests/gi/gui-drive.py" --plugin-settings || rc=$?
	kill "${pid}" 2> /dev/null || true
	wait "${pid}" 2> /dev/null || true

	# the registry does not end with its bus: it stayed behind, with every
	# file it had inherited open (a lock of the caller's too)
	kill "${helpers[@]}" 2> /dev/null || true
	wait "${helpers[@]}" 2> /dev/null || true
	return "${rc}"
}

main () {
	if [[ $# -ne 1 && "${1:-}" != '--inside' ]]
	then
		echo 'lattice-gui-drive.sh requires 1 positional argument'
		echo 'lattice-gui-drive.sh <build dir>'
		exit 1
	fi

	local outdir="${1:-}"
	local scratch
	local rc

	# the second half, run by lattice-headless.sh inside the private session
	if [[ "${outdir}" == '--inside' && $# -eq 3 ]]
	then
		inside "${2}" "${3}"
		return
	fi

	if [[ ! -x "${BUS_LAUNCHER}" || ! -x "${REGISTRY}" ]] ||
		! python3 -I -c "import gi; gi.require_version('Atspi', '2.0')" > /dev/null 2>&1
	then
		echo 'gui-drive: skipped (needs at-spi2-core and python3-gobject)'
		exit 77
	fi

	scratch="$(mktemp -d "${outdir}/gui-drive.XXXXXX")"
	mkdir -p "${scratch}/home/.config"
	rc=0
	# five programs are driven one after another: more time than one run gets
	"${HERE}/lattice-headless.sh" --size 1280x800 --time 400 env -u GTK_A11Y -u NO_AT_BRIDGE \
		"${HERE}/lattice-gui-drive.sh" --inside "${scratch}" "$(realpath "${outdir}/lattice")" || rc=$?
	if grep -E 'Gtk-(WARNING|CRITICAL)|-CRITICAL' "${scratch}/lattice.log"
	then
		echo 'gui-drive: GTK logged warnings (above)' >&2
		rc=1
	fi
	if [[ ${rc} -eq 0 ]]
	then
		echo 'gui-drive: passed'
		rm -rf -- "${scratch}"
	else
		echo "gui-drive: FAILED (logs in ${scratch})" >&2
	fi
	exit "${rc}"
}

main "$@"
