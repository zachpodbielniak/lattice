#!/usr/bin/env bash
# lattice-lrg-screenshots.sh - the libregnum frontend's pictures for the documentation
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-lrg-screenshots.sh <build dir> <output dir>
#
# The offline demo in every scene, light and dark, and the pages, each on
# its own private headless display (tools/lattice-headless.sh), four at a
# time.  Writes <output dir>/lrg-<name>.png.
#
# LRG_SHOTS="query ai" takes only those.
#
# Example (what `make LRG_BACKEND=1 lrg-screenshots` runs):
#   tools/lattice-lrg-screenshots.sh build/release docs/screenshots

set -euo pipefail

# name | scene | theme | keymap | size | script (% types a |) | more variables
readonly -a SHOTS=(
	'deep-space|deep-space|catppuccin-mocha|doom|1360x860||'
	'holographic|holographic|tokyo-night|doom|1360x860||'
	'aurora|aurora|dracula|doom|1360x860||'
	'underwater|underwater|catppuccin-mocha|doom|1360x860||'
	'deep-space-light|deep-space|catppuccin-latte|none|1360x860||'
	'aurora-light|aurora|solarized-light|none|1360x860||'
	'minibuffer|deep-space|catppuccin-mocha|doom|1360x860|M-x s c e n e await:matches=1|'
	'burst|underwater|tokyo-night|none|1360x860|click:700,790 type:Look_at_the_bubbles press:Return|LATTICE_SCREENSHOT_WAIT_MS=450'
	'pictures|aurora|catppuccin-mocha|none|1360x860||LATTICE_SCREENSHOT_ROOM=!dm-alice:lattice.demo'
	'menu|deep-space|catppuccin-mocha|vim|1360x860|ESC ESC k k k RET await:open=menu j j wait:300|LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo'
	'viewer|holographic|tokyo-night|none|1360x860|await:playing=yes click:560,490 await:open=viewer wait:600|LATTICE_SCREENSHOT_ROOM=!dm-alice:lattice.demo'
	'picker|underwater|dracula|none|1360x860|click:1196,790 await:open=picker wait:600|LATTICE_SCREENSHOT_ROOM=!dm-alice:lattice.demo'
	'cards|aurora|catppuccin-mocha|none|1360x1000||LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo'
	'preferences|deep-space|catppuccin-mocha|emacs|1360x860|wait:600 M-x p r e f e r e n c e s RET await:form=preferences wait:400|'
	'scene-editor|aurora|tokyo-night|emacs|1360x860|wait:600 M-x e d i t - s c e n e RET await:form=scene wait:400|'
	'room-info|deep-space|catppuccin-mocha|emacs|1500x940|wait:600 M-x r o o m - i n f o RET await:info=yes wait:900|LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo'
	'room|underwater|catppuccin-mocha|emacs|1360x860|wait:600 M-x r o o m - s e t t i n g s RET await:form=room wait:400|LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo'
	'panes|deep-space|catppuccin-mocha|emacs|1600x900|wait:600 M-x s p l i t - r i g h t RET wait:200 a l i c e await:matches=1 RET wait:600|LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo'
	'dashboard|aurora|dracula|emacs|1360x860|wait:900 M-x d a s h b o a r d RET wait:900|'
	'query|holographic|tokyo-night|emacs|1360x860|wait:600 M-x q u e r y RET await:form=query type:messages_%_summarize_n=count(),_by:{sender}_%_sort_n_DESC_%_chart_hbar,_x:sender,_y:n wait:300 press:Return await:row=chart wait:300|'
	'ai|underwater|catppuccin-mocha|emacs|1360x860|wait:900 click:700,790 type:lets_ship_it_on_friday wait:200 M-x a i - r e p h r a s e RET wait:300 RET await:form=ai wait:900|LATTICE_AI_SMOKE_ECHO=1 LATTICE_SCREENSHOT_ROOM=!releases:lattice.demo'
	'call|deep-space|catppuccin-mocha|emacs|1360x860|wait:900 M-x v i d e o - c a l l RET wait:3500|LATTICE_SCREENSHOT_ROOM=!design:lattice.demo'
	'video|aurora|dracula|emacs|1360x860|wait:900 click:712,162 wait:3000|LATTICE_SCREENSHOT_ROOM=!dm-alice:lattice.demo'
	'chess|underwater|tokyo-night|emacs|1360x1000|wait:900 wheel:700,500,30 wait:900 click:560,360 await:form=game RET RET wait:600|LATTICE_SCREENSHOT_ROOM=!games:lattice.demo'
	'titlebar|deep-space|catppuccin-mocha|none|1360x860||LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo'
	'trust|holographic|tokyo-night|emacs|1360x860|wait:900|LATTICE_SCREENSHOT_ROOM=!dm-bob:lattice.demo'
	'poll|aurora|catppuccin-mocha|emacs|1360x860|wait:600 M-x n e w - p o l l RET await:form=new-poll press:Return type:Where_shall_we_eat? press:Return Down press:Return type:Thai press:Return Down press:Return type:Pizza press:Return wait:300|LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo'
	'narrow|holographic|catppuccin-mocha|none|560x760||'
	'login|deep-space|catppuccin-mocha|none|1100x760||LATTICE_SCREENSHOT_LOGIN=1'
)

cleanup () {
	if [[ -n "${home:-}" && -d "${home}" ]]
	then
		rm -rf -- "${home}"
	fi
}

# shoot <build dir> <output dir> <a line of SHOTS>
shoot () {
	if [[ $# -ne 3 ]]
	then
		echo 'shoot() requires 3 positional arguments'
		echo 'shoot <build dir> <output dir> <description>'
		exit 1
	fi

	local name scene theme keymap size keys more
	local mine
	local -a demo=(--demo)
	local -a vars=()

	IFS='|' read -r name scene theme keymap size keys more <<< "${3}"
	keys="${keys//%/|}"
	mine="${home}/${name}"
	mkdir -p "${mine}/.config/lattice"
	"${1}/lattice" --generate-yaml-config \
		| sed -e "s/^  theme: \"system\"/  theme: \"${theme}\"/" -e "s/^  scene: \"deep-space\"/  scene: \"${scene}\"/" \
			-e "s/^  keymap: none\$/  keymap: ${keymap}/" > "${mine}/.config/lattice/config.yaml"
	if [[ "${name}" == login ]]
	then
		demo=()
	fi
	if [[ -n "${more}" ]]
	then
		read -r -a vars <<< "${more}"
	fi
	# a stand-in model that only echoes; it asks nobody
	if [[ "${name}" == ai ]]
	then
		sed -i '/^ai:/,/^[a-z]/s/^  enabled: false/  enabled: true/' "${mine}/.config/lattice/config.yaml"
	fi
	if [[ -n "${keys}" ]]
	then
		vars+=("LATTICE_GUI_SMOKE_KEYS=${keys}")
	fi
	# the bar only where it is what the picture is about: the places in the
	# lines above are those of a window without one
	if [[ "${name}" != titlebar ]]
	then
		sed -i 's/^  window_buttons: auto$/  window_buttons: hide/' "${mine}/.config/lattice/config.yaml"
		size="$(( ${size%x*} - 8 ))x$(( ${size#*x} - 28 ))"
	fi
	if ! tools/lattice-headless.sh --size "${size}" env HOME="${mine}" XDG_CONFIG_HOME="${mine}/.config" \
		XDG_DATA_HOME="${mine}/.local/share" XDG_STATE_HOME="${mine}/.local/state" \
		XDG_CACHE_HOME="${mine}/.cache" LATTICE_SCREENSHOT_SIZE="${size}" LATTICE_SCREENSHOT_WAIT_MS=2500 \
		"${vars[@]}" LATTICE_SCREENSHOT="$(realpath -m "${2}/lrg-${name}.png")" \
		"${1}/lattice" --lrg "${demo[@]}" > "${mine}.log" 2>&1
	then
		cat "${mine}.log" >&2
		echo "lrg-screenshots: ${name} failed" >&2
		return 1
	fi
	echo "lrg-screenshots: ${2}/lrg-${name}.png"
}

main () {
	if [[ $# -ne 2 ]]
	then
		echo 'lattice-lrg-screenshots.sh requires 2 positional arguments'
		echo 'lattice-lrg-screenshots.sh <build dir> <output dir>'
		exit 2
	fi

	local shot
	local failed=0
	local running=0

	home="$(realpath -m "${1}/lrg-screenshot-home")"
	trap cleanup EXIT
	rm -rf -- "${home}"
	mkdir -p "${home}" "${2}"
	for shot in "${SHOTS[@]}"
	do
		if [[ -n "${LRG_SHOTS:-}" && ! " ${LRG_SHOTS} " == *" ${shot%%|*} "* ]]
		then
			continue
		fi
		if (( running >= 4 ))
		then
			wait -n || failed=1
			running=$(( running - 1 ))
		fi
		shoot "${1}" "${2}" "${shot}" &
		running=$(( running + 1 ))
	done
	while (( running > 0 ))
	do
		wait -n || failed=1
		running=$(( running - 1 ))
	done
	(( failed == 0 ))
}

main "$@"
