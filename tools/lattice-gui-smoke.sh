#!/usr/bin/env bash
# lattice-gui-smoke.sh - sign the GTK frontend in to a scripted mock homeserver, headless
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-gui-smoke.sh <build dir>
#
# Starts <build dir>/tests/lattice-mock-hs (a homeserver on 127.0.0.1
# only), writes a scratch config that allows plain http to loopback, then
# runs <build dir>/lattice under tools/lattice-headless.sh (never the real
# display) with LATTICE_GUI_SMOKE=1: the frontend signs in as the mock's
# alice with password, keeps the session in memory, waits for the room
# list, saves <build dir>/gui-smoke.png and exits.  Fails unless it
# printed "gui-smoke: signed in", the welcome page no longer offers to
# sign in ("gui-smoke: welcome offers sign-in: no"), and the PNG exists.
# The mock's first sync of the room that opens is limited (5 of its 45
# events, as after a night offline); the run fails unless the frontend
# loaded the rest by back-pagination ("gui-smoke: history: N rows", N >= 40).
#
# Then the people offered under an "Invite" field (people_field below), and
# putting rooms into spaces (space_menus below), and the addresses and media
# of a room's settings (room_settings below).
# Then the account button's face (account_face below): initials, a picture,
# initials again, another account.
#
# Then a second mock with a chat of months (--long), signed in to again:
# searching it says how far back it reached, and fetching the older
# messages from the prompt finds the one from six weeks ago (<build dir>/
# gui-smoke-search-back.png, gui-smoke-search-fetched.png).
#
# The demo runs also make a smart folder and choose its row in the room
# list (LATTICE_GUI_SMOKE_FOLDER): the query pane must show its 3 rows (the
# demo's images: two photos and the GIF).
#
# Then the call view: the offline demo (no network, no devices) joins its
# call with video (LATTICE_SCREENSHOT_CALL=video) and saves
# <build dir>/gui-smoke-call.png; it must report four tiles, at least two
# of them drawing test-pattern video when GStreamer is built in, and the
# screen share stage shown (Carol Diaz presents), drawing her test-pattern
# screen when GStreamer is built in.  The frontend waits for those frames
# itself (polling on its main loop, up to 10 s; "gui-smoke: call ready
# after waiting N ms" or "call not ready"), so a busy machine cannot catch
# the call before its first frames.  Then picture-in-picture: in the call,
# another room opens (LATTICE_SCREENSHOT_CALL=pip, <build dir>/
# gui-smoke-pip.png); the banner must show the call small, with a picture
# when GStreamer is built in.
#
# Examples:
#   tools/lattice-gui-smoke.sh build/release
#   make gui-smoke

set -euo pipefail

usage () {
	echo 'lattice-gui-smoke.sh requires a build directory'
	echo 'lattice-gui-smoke.sh <build dir>'
	exit 2
}

# stop_mock:
# Stops the mock homeserver, if one runs.
stop_mock () {
	if [[ -n "${mock_pid:-}" ]]
	then
		kill "${mock_pid}" 2>/dev/null || true
		wait "${mock_pid}" 2>/dev/null || true
	fi
	mock_pid=""
}

# fit_run <build dir> <name> <WIDTHxHEIGHT> [VAR=value...] -- <lattice options...>:
# Opens every dialog, menu and game window of the frontend in a window of
# that size (clients/gtk/lattice-gtk-fit.c); its output goes to
# <build dir>/gui-smoke-fit-<name>.log.
fit_run () {
	local build="${1}" name="${2}" size="${3}"
	local fit_home="${build}/gui-smoke-fit-${name}-home"
	local fit_env=()

	shift 3
	while [[ "${1}" != "--" ]]
	do
		fit_env+=("${1}")
		shift
	done
	shift
	mkdir -p "${fit_home}/.config/gtk-4.0"
	printf '[Settings]\ngtk-decoration-layout=:\n' > "${fit_home}/.config/gtk-4.0/settings.ini"
	tools/lattice-headless.sh env HOME="${fit_home}" XDG_CONFIG_HOME="${fit_home}/.config" \
		XDG_DATA_HOME="${fit_home}/.local/share" XDG_STATE_HOME="${fit_home}/.local/state" \
		XDG_CACHE_HOME="${fit_home}/.cache" LATTICE_SCREENSHOT_SIZE="${size}" LATTICE_SCREENSHOT_WAIT_MS=90000 \
		LATTICE_GUI_SMOKE_FIT=1 "${fit_env[@]}" LATTICE_SCREENSHOT="${fit_home}/end.png" \
		"${build}/lattice" --backend gtk "$@" > "${build}/gui-smoke-fit-${name}.log" 2>&1
}

# fit_phone <build dir>:
# Nothing may lie off a phone's screen: the cover screen of a folding
# phone (344 px, the narrowest in use) upright and on its side, offline,
# in the room with the games, and signed in to a mock homeserver.  What
# one run cannot open another does; only the camera may be missing.  Then
# the dialogs again as a phone draws them (LATTICE_GTK_TOUCH=1), and every
# room with its panes through its whole history: upright, on its side, on
# the unfolded screen (690 px), in a desktop's window, and upright with
# larger text (130 %).
fit_phone () {
	local build
	local name
	local step
	local failed=0
	local pids=()

	build="$(realpath -m "${1}")"
	rm -rf -- "${build}"/gui-smoke-fit-*
	mkdir -p "${build}/gui-smoke-fit-mock-home/.config/lattice"
	start_mock "${build}" "${build}/gui-smoke-fit-mock-home"
	"${build}/lattice" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
		> "${build}/gui-smoke-fit-mock-home/.config/lattice/config.yaml"
	fit_run "${build}" upright 344x780 'LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo' -- --demo &
	pids+=("$!")
	fit_run "${build}" side 780x344 'LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo' -- --demo &
	pids+=("$!")
	fit_run "${build}" games 344x780 'LATTICE_SCREENSHOT_ROOM=!games:lattice.demo' -- --demo &
	pids+=("$!")
	fit_run "${build}" mock 344x780 LATTICE_GUI_SMOKE=1 "LATTICE_GUI_SMOKE_SERVER=${url}" \
		LATTICE_GUI_SMOKE_USER=alice 'LATTICE_GUI_SMOKE_PASSWORD=correct horse' -- &
	pids+=("$!")
	for name in "${pids[@]}"
	do
		wait "${name}" || failed=1
	done
	stop_mock
	pids=()
	fit_run "${build}" touch 344x780 LATTICE_GTK_TOUCH=1 'LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo' -- --demo &
	pids+=("$!")
	fit_run "${build}" rooms-upright 344x780 LATTICE_GTK_TOUCH=1 LATTICE_GUI_SMOKE_LINKS_OUT=1 LATTICE_GUI_SMOKE_FIT_ROOMS=1 -- --demo &
	pids+=("$!")
	fit_run "${build}" rooms-text 344x780 LATTICE_GTK_TOUCH=1 LATTICE_GUI_SMOKE_LINKS_OUT=1 LATTICE_GUI_SMOKE_FIT_TEXT=1.3 \
		LATTICE_GUI_SMOKE_FIT_ROOMS=1 -- --demo &
	pids+=("$!")
	fit_run "${build}" rooms-side 835x321 LATTICE_GTK_TOUCH=1 LATTICE_GUI_SMOKE_LINKS_OUT=1 LATTICE_GUI_SMOKE_FIT_ROOMS=1 -- --demo &
	pids+=("$!")
	fit_run "${build}" rooms-unfolded 690x830 LATTICE_GTK_TOUCH=1 LATTICE_GUI_SMOKE_LINKS_OUT=1 LATTICE_GUI_SMOKE_FIT_ROOMS=1 -- --demo &
	pids+=("$!")
	fit_run "${build}" rooms-desktop 1000x640 LATTICE_GTK_TOUCH=0 LATTICE_GUI_SMOKE_FIT_ROOMS=1 -- --demo &
	pids+=("$!")
	for name in "${pids[@]}"
	do
		wait "${name}" || failed=1
	done
	for name in upright side games mock touch rooms-upright rooms-text rooms-side rooms-unfolded rooms-desktop
	do
		if ! grep -qE '^gui-smoke: fit: [0-9]+ checked, 0 do not fit$' "${build}/gui-smoke-fit-${name}.log" ||
			grep -qE 'exceeds|Gtk-CRITICAL' "${build}/gui-smoke-fit-${name}.log"
		then
			grep -E '^gui-smoke: fit|exceeds|CRITICAL' "${build}/gui-smoke-fit-${name}.log" | grep -v 'did not open' >&2 || true
			echo "gui-smoke: fit (${name}): something lies off a phone's screen (${build}/gui-smoke-fit-${name}.log)" >&2
			failed=1
		fi
	done
	# many custom emoji have half of the emoji chooser at least
	for name in upright touch
	do
		if ! grep -qE '^gui-smoke: emoji chooser: its own [0-9]+ px, custom [0-9]+ px: half at least$' "${build}/gui-smoke-fit-${name}.log"
		then
			grep '^gui-smoke: emoji chooser' "${build}/gui-smoke-fit-${name}.log" >&2 || true
			echo "gui-smoke: fit (${name}): the custom emoji have too little of the emoji chooser" >&2
			failed=1
		fi
	done
	# messages that wrap were among them, or that check saw nothing
	for name in rooms-upright rooms-text rooms-side rooms-unfolded rooms-desktop
	do
		if ! grep -qE '^gui-smoke: fit: [0-9]+ rooms, [1-9][0-9]* times a message that wraps$' "${build}/gui-smoke-fit-${name}.log"
		then
			echo "gui-smoke: fit (${name}): no message that wraps was looked at" >&2
			failed=1
		fi
	done
	while IFS= read -r step
	do
		[[ "${step}" == "scan" ]] && continue
		echo "gui-smoke: fit: ${step} did not open in any run" >&2
		failed=1
	done < <(sed -n 's/^gui-smoke: fit: \(.*\): did not open$/\1/p' "${build}"/gui-smoke-fit-{upright,games,mock}.log \
		| sort | uniq -c | awk '$1 == 3 { print $2 }')
	[[ "${failed}" -eq 0 ]] || exit 1
	echo 'gui-smoke: 344x780 and 780x344: every dialog, menu and game window fits a phone'
	echo 'gui-smoke: 344x780, 835x321, 690x830 and 1000x640: every room, thread and dashboard fits'
}

# touch_run <build dir> <name> <room> <steps>:
# A finger does <steps> (tests/gi/real-touch.py) in <room> of the demo, in
# a phone's window; its output goes to <build dir>/gui-smoke-touch-<name>.log.
touch_run () {
	local build="${1}" name="${2}" room="${3}" steps="${4}"
	local touch_home="${build}/gui-smoke-touch-${name}-home"

	mkdir -p "${touch_home}/.config/gtk-4.0"
	printf '[Settings]\ngtk-decoration-layout=:\n' > "${touch_home}/.config/gtk-4.0/settings.ini"
	tools/lattice-headless.sh --size 344x780 env HOME="${touch_home}" XDG_CONFIG_HOME="${touch_home}/.config" \
		XDG_DATA_HOME="${touch_home}/.local/share" XDG_STATE_HOME="${touch_home}/.local/state" \
		XDG_CACHE_HOME="${touch_home}/.cache" LATTICE_SCREENSHOT_SIZE=344x780 LATTICE_SCREENSHOT_WAIT_MS=100000 \
		LATTICE_GTK_TOUCH=1 LATTICE_GUI_SMOKE_TOUCH=1 LATTICE_SCREENSHOT_ROOM="${room}" \
		LATTICE_SCREENSHOT="${touch_home}/end.png" \
		python3 -I tests/gi/real-touch.py "${steps}" -- "${build}/lattice" --demo --backend gtk \
		> "${build}/gui-smoke-touch-${name}.log" 2>&1
}

# touch_expect <log> <step> <text>:
# After <step>, and before the next one, the frontend said <text>.
touch_expect () {
	if ! awk -v step="real-touch: ${2}" -v text="${3}" '
		$0 == step { on = 1; next }
		/^real-touch: / { on = 0 }
		on && index($0, text) { found = 1 }
		END { exit !found }' "${1}"
	then
		grep -E '^(real-touch|gui-smoke: touch):' "${1}" >&2 || tail -20 "${1}" >&2
		echo "gui-smoke: touch: no \"${3}\" after ${2} (${1})" >&2
		exit 1
	fi
}

# touch_check <build dir>:
# What a finger does (clients/gtk/lattice-gtk-touch.c), with a virtual
# touchscreen: a slide over a message scrolls and selects nothing; held, a
# message has its menu and a field its text bar; what was copied is
# pasted; Back closes the menu, the bar and the prompt, one at a time; the
# first tap on a board in the chat opens the game; the field gives up the
# focus when the keyboard goes, has it again when the keyboard is back, and
# Backspace deletes there; "Jump to latest" ends the glide of a flick.
touch_check () {
	local build
	local name
	local log
	local rc=0
	local pids=()

	build="$(realpath -m "${1}")"
	rm -rf -- "${build}"/gui-smoke-touch-*
	touch_run "${build}" chat '!lattice-dev:lattice.demo' \
		'message:0,300 message~ @Back message~ [Copy_text] composer~ [Paste] rooms open-room' &
	pids+=("$!")
	touch_run "${build}" prompt '!weekend:lattice.demo' 'composer~ @Back [Download] @Back [Download] [Cancel] @Back' &
	pids+=("$!")
	touch_run "${build}" handle '!lattice-dev:lattice.demo' \
		'message~ [Copy_text] composer~ [Paste] handle [Select_all] [Cut] composer~ [Paste] handle~' &
	pids+=("$!")
	touch_run "${build}" game '!games:lattice.demo' '172,300:0,260 172,300:0,260 square =1' &
	pids+=("$!")
	touch_run "${build}" typing '!lattice-dev:lattice.demo' \
		'composer @a @b @c @F9 @F10 @F9 @BackSpace composer~ @BackSpace @d' &
	pids+=("$!")
	touch_run "${build}" jump '!lattice-dev:lattice.demo' 'message:0,300 [Jump_to_latest] =2' &
	pids+=("$!")
	for name in "${pids[@]}"
	do
		wait "${name}" || rc="$?"
	done
	if [[ "${rc}" -eq 77 ]]
	then
		echo 'gui-smoke: real touches skipped (needs pipewire)'
		return
	fi
	if [[ "${rc}" -ne 0 ]] || grep -qE 'Gtk-CRITICAL|GLib-GObject-CRITICAL|GLib-CRITICAL' "${build}"/gui-smoke-touch-*.log
	then
		tail -n 12 "${build}"/gui-smoke-touch-*.log >&2
		echo 'gui-smoke: touch: a run failed' >&2
		exit 1
	fi
	log="${build}/gui-smoke-touch-chat.log"
	touch_expect "${log}" 'message:0,300' 'transcript scrolled up, menu none, bar none, tip none, selected "",'
	touch_expect "${log}" 'message~' 'menu [React…][Reply]'
	touch_expect "${log}" '@Back' 'gui-smoke: touch: room, transcript scrolled up, menu none'
	touch_expect "${log}" 'composer~' '[Paste]'
	if ! grep -qE '^gui-smoke: touch: .* composer "[^"]' "${log}"
	then
		grep -E '^(real-touch|gui-smoke: touch):' "${log}" >&2
		echo 'gui-smoke: touch: what was copied was not pasted' >&2
		exit 1
	fi
	touch_expect "${log}" 'rooms' 'gui-smoke: touch: room list,'
	touch_expect "${log}" 'open-room' 'gui-smoke: touch: room,'
	log="${build}/gui-smoke-touch-prompt.log"
	touch_expect "${log}" 'composer~' 'bar [Paste], tip none, selected "", composer "", typing in the composer'
	touch_expect "${log}" '[Download]' 'prompt "Save the video to:"'
	touch_expect "${log}" '[Cancel]' 'gui-smoke: touch: room, transcript at its end, menu none, bar none, tip none, selected "", composer "", typing in the composer, dialog "", prompt ""'
	touch_expect "${log}" '@Back' 'prompt "", side pane closed'
	touch_expect "${log}" '@Back' 'gui-smoke: touch: room list,'
	# the drop under the cursor: the bar, and never GTK's menu over it
	log="${build}/gui-smoke-touch-handle.log"
	touch_expect "${log}" 'handle' 'menu none, bar [Paste][Select all]'
	touch_expect "${log}" '[Select_all]' 'bar [Cut][Copy][Paste]'
	touch_expect "${log}" '[Cut]' 'bar none, tip none, selected "", composer "",'
	touch_expect "${log}" 'handle~' 'menu none, bar '
	if grep -q "GTK's own" "${log}"
	then
		grep -E '^(real-touch|gui-smoke: touch):' "${log}" >&2
		echo "gui-smoke: touch: GTK's own menu came up over the bar" >&2
		exit 1
	fi
	touch_expect "${build}/gui-smoke-touch-game.log" 'square' 'windows 2'
	log="${build}/gui-smoke-touch-typing.log"
	touch_expect "${log}" '@c' 'composer "abc", typing in the composer'
	touch_expect "${log}" '@F10' 'composer "abc", typing nowhere'
	touch_expect "${log}" '@F9' 'composer "abc", typing in the composer'
	touch_expect "${log}" '@BackSpace' 'composer "ab", typing in the composer'
	touch_expect "${log}" '@BackSpace' 'composer "", typing in the composer'
	touch_expect "${log}" '@d' 'composer "d", typing in the composer'
	# the transcript still glides after the finger when the button is tapped,
	# and does not glide on from where it was
	log="${build}/gui-smoke-touch-jump.log"
	touch_expect "${log}" 'message:0,300' 'transcript scrolled up'
	touch_expect "${log}" '[Jump_to_latest]' 'transcript at its end'
	if ! grep '^gui-smoke: touch: ' "${log}" | tail -n 1 | grep -q 'transcript at its end'
	then
		grep -E '^(real-touch|gui-smoke: touch):' "${log}" >&2
		echo 'gui-smoke: touch: the glide went on after the jump to the latest message' >&2
		exit 1
	fi
	echo 'gui-smoke: real touches: scroll, jump to latest, hold, copy and paste, a prompt, a game, typing, Back: as expected'
}

# start_mock <build dir> <dir> [mock options...]:
# Starts a mock homeserver (its output in <dir>/mock.out) and sets url.
start_mock () {
	local i

	# there before it is read: a busy machine starts the mock late
	: > "${2}/mock.out"
	"${1}/tests/lattice-mock-hs" "${@:3}" > "${2}/mock.out" &
	mock_pid=$!
	url=""
	for (( i = 0; i < 100; i++ ))
	do
		url="$(sed -n 's/^url //p' "${2}/mock.out")"
		[[ -n "${url}" ]] && break
		sleep 0.1
	done
	if [[ -z "${url}" ]]
	then
		echo 'gui-smoke: the mock homeserver did not start' >&2
		exit 1
	fi
	case "${url}" in
		http://127.0.0.1:*) ;;
		*) echo "gui-smoke: refusing a non-loopback homeserver: ${url}" >&2; exit 1 ;;
	esac
}

# account_face <build dir>:
# The account button's face (LATTICE_GUI_SMOKE_FACE), signed in to a mock
# homeserver of its own: the initials of an account without a picture, the
# picture once one is set, the initials again when it is removed, and the
# other account's after a switch.  The picture is downloaded once, however
# often the account's state changes meanwhile (the mock counts).
account_face () {
	local build="${1}"
	local fhome="${home}/face"
	local log="${build}/gui-smoke-face.log"
	local line
	local downloads

	mkdir -p "${fhome}/.config/lattice"
	stop_mock
	start_mock "${build}" "${fhome}"
	"${build}/lattice" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
		> "${fhome}/.config/lattice/config.yaml"
	tools/lattice-headless.sh env HOME="${fhome}" XDG_CONFIG_HOME="${fhome}/.config" \
		XDG_DATA_HOME="${fhome}/.local/share" XDG_STATE_HOME="${fhome}/.local/state" \
		XDG_CACHE_HOME="${fhome}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 \
		LATTICE_GUI_SMOKE=1 LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER=alice \
		LATTICE_GUI_SMOKE_PASSWORD='correct horse' LATTICE_GUI_SMOKE_FACE="${PWD}/data/logo-256x256.png" \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-face.png")" \
		"${build}/lattice" --backend gtk > "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }
	for line in 'initials: initials, "Alice Liddell"' 'picture: a picture, "Alice Liddell"' \
		'removed: initials, "Alice Liddell"' 'switched: initials, "Bob Moreno"'
	do
		if ! grep -qxF "gui-smoke: face: ${line}" "${log}"
		then
			grep '^gui-smoke:' "${log}" >&2
			echo "gui-smoke: the account button never showed: ${line}" >&2
			exit 1
		fi
	done
	downloads="$(grep -c '^download ' "${fhome}/mock.out" || true)"
	if [[ "${downloads}" -ne 1 ]]
	then
		echo "gui-smoke: the account's picture was downloaded ${downloads} times, not once" >&2
		exit 1
	fi
	grep '^gui-smoke: face' "${log}"
}

# people_field <build dir>:
# The people offered under an "Invite" field (LATTICE_GUI_SMOKE_PEOPLE),
# signed in to a mock homeserver of its own: in New room a name finds its
# id and Return writes it; in the room's own Invite whoever is in the room
# is not offered.
people_field () {
	local build="${1}"
	local phome="${home}/people"
	local log
	local place
	local line
	local -A want=(
		[new-room]='"bo" offers @bob:mock.test|list shown, field has the keyboard|field "@bob:mock.test, ", list hidden'
		[invite]='"bo" offers nobody|list hidden, field has the keyboard|field "bo", list hidden'
	)

	for place in new-room invite
	do
		log="${build}/gui-smoke-people-${place}.log"
		mkdir -p "${phome}-${place}/.config/lattice"
		stop_mock
		start_mock "${build}" "${phome}-${place}"
		"${build}/lattice" --generate-yaml-config \
			| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
			> "${phome}-${place}/.config/lattice/config.yaml"
		tools/lattice-headless.sh env HOME="${phome}-${place}" XDG_CONFIG_HOME="${phome}-${place}/.config" \
			XDG_DATA_HOME="${phome}-${place}/.local/share" XDG_STATE_HOME="${phome}-${place}/.local/state" \
			XDG_CACHE_HOME="${phome}-${place}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 \
			LATTICE_GUI_SMOKE=1 LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER=alice \
			LATTICE_GUI_SMOKE_PASSWORD='correct horse' LATTICE_GUI_SMOKE_PEOPLE=bo \
			LATTICE_GUI_SMOKE_PEOPLE_IN="${place}" \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-people-${place}.png")" \
			"${build}/lattice" --backend gtk > "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }
		while IFS= read -r -d '|' line
		do
			if ! grep -qxF "gui-smoke: people: ${line}" "${log}"
			then
				grep '^gui-smoke:' "${log}" >&2
				echo "gui-smoke: ${place}: the people under the field never did: ${line}" >&2
				exit 1
			fi
		done <<< "${want[${place}]}|"
		grep '^gui-smoke: people' "${log}"
	done
	stop_mock
	people_keys "${build}" take 'Shift c a r Return' 'field "@carol:lattice.demo", list hidden' &
	place=$!
	people_keys "${build}" escape 'Shift c a r Escape' 'field "car", list hidden'
	wait "${place}"
}

# people_keys <build dir> <name> <keys> <what is left>:
# Real keys in the Invite of the demo's chat with Alice
# (tests/gi/real-keys.py): Return takes the highlighted person, and Escape
# closes the list, not the dialog.
people_keys () {
	local khome="${home}/people-${2}"
	local log="${1}/gui-smoke-people-${2}.log"

	if ! python3 -I -c "import gi; gi.require_version('Gio', '2.0')" > /dev/null 2>&1
	then
		echo "gui-smoke: people: real keys (${2}) skipped (needs python3-gobject)"
		return 0
	fi
	mkdir -p "${khome}"
	tools/lattice-headless.sh env HOME="${khome}" XDG_CONFIG_HOME="${khome}/.config" \
		XDG_DATA_HOME="${khome}/.local/share" XDG_STATE_HOME="${khome}/.local/state" \
		XDG_CACHE_HOME="${khome}/.cache" LATTICE_SCREENSHOT_SIZE=1000x700 \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' LATTICE_SCREENSHOT_WAIT_MS=60000 \
		LATTICE_GUI_SMOKE_PEOPLE='' LATTICE_GUI_SMOKE_PEOPLE_KEEP=6000 \
		REAL_KEYS_AFTER='gui-smoke: people: list shown' \
		LATTICE_SCREENSHOT="$(realpath -m "${1}/gui-smoke-people-${2}.png")" \
		python3 -I tests/gi/real-keys.py "${3}" -- \
		"${1}/lattice" --demo --backend gtk > "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }
	if ! grep -qxF "gui-smoke: people: after the keys: ${4}" "${log}"
	then
		grep '^gui-smoke: people' "${log}" >&2
		echo "gui-smoke: people: \"${3}\" did not leave: ${4}" >&2
		exit 1
	fi
	echo "gui-smoke: people: real keys \"${3}\": ${4}"
}

# space_menus <build dir>:
# Rooms and spaces (LATTICE_GUI_SMOKE_SPACES), signed in to a mock
# homeserver with spaces: a room's menu adds it to a space and removes it,
# offers only the spaces the user may change, and none for an invitation;
# with 40 spaces the menu still fits the screen; a real pointer
# (tests/gi/real-drag.py) drops the room on a space.
space_menus () {
	local build="${1}"
	local run
	local line
	local shome
	local log
	local command
	local -A spaces=([few]=2 [many]=40 [drag]=2)
	local -A want=(
		[few]="first entry 6 px from the menu's edge, menu fits the screen|a room's menu: [Add to Space 0]|added: 1 in the space|its menu then: [Remove from Space 0]|removed: 0 in the space|an invitation's menu: nothing"
		[many]="first entry 6 px from the menu's edge, menu fits the screen|a room's menu: many|added: 1 in the space"
		[drag]='dragged: 1 in the space'
	)

	for run in few many drag
	do
		shome="${home}/spaces-${run}"
		log="${build}/gui-smoke-spaces-${run}.log"
		command=("${build}/lattice" --backend gtk)
		if [[ "${run}" == drag ]]
		then
			if ! python3 -I -c "import gi; gi.require_version('Gio', '2.0')" > /dev/null 2>&1
			then
				echo 'gui-smoke: spaces: dragging skipped (needs python3-gobject)'
				continue
			fi
			command=(python3 -I tests/gi/real-drag.py '180,222:24,124' -- "${command[@]}")
		fi
		mkdir -p "${shome}/.config/lattice"
		stop_mock
		start_mock "${build}" "${shome}" --spaces "${spaces[${run}]}"
		"${build}/lattice" --generate-yaml-config \
			| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
			> "${shome}/.config/lattice/config.yaml"
		tools/lattice-headless.sh --size 1100x720 env HOME="${shome}" XDG_CONFIG_HOME="${shome}/.config" \
			XDG_DATA_HOME="${shome}/.local/share" XDG_STATE_HOME="${shome}/.local/state" \
			XDG_CACHE_HOME="${shome}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 \
			LATTICE_GUI_SMOKE=1 LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER=alice \
			LATTICE_GUI_SMOKE_PASSWORD='correct horse' LATTICE_GUI_SMOKE_SPACES="${run}" \
			LATTICE_GUI_SMOKE_HOLD_S=2 REAL_DRAG_AFTER='gui-smoke: spaces: ready to drag' \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-spaces-${run}.png")" \
			"${command[@]}" > "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }
		while IFS= read -r -d '|' line
		do
			if ! grep -qxF "gui-smoke: spaces: ${line}" "${log}"
			then
				grep '^gui-smoke: spaces' "${log}" >&2
				echo "gui-smoke: spaces (${run}): never saw: ${line}" >&2
				exit 1
			fi
		done <<< "${want[${run}]}|"
		grep '^gui-smoke: spaces' "${log}"
	done
	stop_mock
}

# emoji_shared <build dir>:
# The custom emoji dialog (LATTICE_GUI_SMOKE_EMOJI), signed in to a mock
# homeserver of its own with --emoji: what is added is for the room; the
# user's emoji are shared with it and then, compared picture by picture,
# taken out of their own, but for the one that is another picture there.
emoji_shared () {
	local build="${1}"
	local ehome="${home}/emoji"
	local log="${build}/gui-smoke-emoji.log"
	local line

	mkdir -p "${ehome}/.config/lattice"
	stop_mock
	start_mock "${build}" "${ehome}" --emoji
	"${build}/lattice" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
		> "${ehome}/.config/lattice/config.yaml"
	tools/lattice-headless.sh env HOME="${ehome}" XDG_CONFIG_HOME="${ehome}/.config" \
		XDG_DATA_HOME="${ehome}/.local/share" XDG_STATE_HOME="${ehome}/.local/state" \
		XDG_CACHE_HOME="${ehome}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_SCREENSHOT_ROOM='!design:mock.test' \
		LATTICE_GUI_SMOKE=1 LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER=alice \
		LATTICE_GUI_SMOKE_PASSWORD='correct horse' LATTICE_GUI_SMOKE_EMOJI="${LATTICE_GUI_SMOKE_EMOJI:-1}" \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-emoji.png")" \
		"${build}/lattice" --backend gtk > "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }
	stop_mock
	for line in 'For everyone in this room. You can use them in all your rooms.' \
		'asks: Share your emoji? ' 'asks: Remove 4 duplicates? ' 'Not the same picture as the room'"'"'s, so they stay: :wave:.' \
		'in the end: 0 to share, 1 doubled, "Your copies are removed.'
	do
		if ! grep -qF "${line}" "${log}"
		then
			grep -A2 '^gui-smoke: emoji' "${log}" >&2
			echo "gui-smoke: custom emoji: never saw: ${line}" >&2
			exit 1
		fi
	done
	grep '^gui-smoke: emoji: ["i]' "${log}"
}

# room_settings <build dir>:
# A room's addresses in its settings (LATTICE_GUI_SMOKE_ADDRESSES), signed
# in to a mock homeserver of its own: a local one is added, made the main
# one (the chat tells of it), the room listed in the directory, the address
# deleted.  Then, in the demo, a room whose media is hidden
# (LATTICE_GUI_SMOKE_MEDIA): nothing of a picture until "Show".
room_settings () {
	local build="${1}"
	local rhome="${home}/room-settings"
	local log="${build}/gui-smoke-room-settings.log"
	local line

	mkdir -p "${rhome}/.config/lattice" "${rhome}-media"
	stop_mock
	start_mock "${build}" "${rhome}"
	"${build}/lattice" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' \
		> "${rhome}/.config/lattice/config.yaml"
	tools/lattice-headless.sh env HOME="${rhome}" XDG_CONFIG_HOME="${rhome}/.config" \
		XDG_DATA_HOME="${rhome}/.local/share" XDG_STATE_HOME="${rhome}/.local/state" \
		XDG_CACHE_HOME="${rhome}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_SCREENSHOT_ROOM='!design:mock.test' \
		LATTICE_GUI_SMOKE=1 LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER=alice \
		LATTICE_GUI_SMOKE_PASSWORD='correct horse' LATTICE_GUI_SMOKE_ADDRESSES=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-room-settings.png")" \
		"${build}/lattice" --backend gtk > "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }
	stop_mock
	tools/lattice-headless.sh env HOME="${rhome}-media" XDG_CONFIG_HOME="${rhome}-media/.config" \
		XDG_DATA_HOME="${rhome}-media/.local/share" XDG_STATE_HOME="${rhome}-media/.local/state" \
		XDG_CACHE_HOME="${rhome}-media/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_GUI_SMOKE_MEDIA=1 \
		LATTICE_SCREENSHOT_ROOM='!lattice-dev:lattice.demo' LATTICE_SCREENSHOT_WAIT_MS=7000 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-media-hidden.png")" \
		"${build}/lattice" --demo --backend gtk >> "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }
	for line in 'addresses: at first none' 'addresses: local one added: yes' \
		'addresses: main one published: yes, told in the chat: yes' 'addresses: listed: yes' \
		'addresses: local one deleted: yes' 'media at first: some shown, none hidden' \
		'media hidden: none shown, some hidden' 'media after Show: some shown, none hidden' \
		'media shown again: some shown, none hidden'
	do
		if ! grep -qxF "gui-smoke: ${line}" "${log}"
		then
			grep -E '^gui-smoke: (addresses|media)' "${log}" >&2
			echo "gui-smoke: a room's settings: never saw: ${line}" >&2
			exit 1
		fi
	done
	grep -E '^gui-smoke: (addresses|media)' "${log}"
}

# search_back <build dir>:
# A chat of months, of which the first sync brought the newest messages
# (lattice-mock-hs --long): C-c s says the day it searched back to and
# offers to fetch older messages; Up and RET take the offer, the prompt
# and its words stay, and the message from six weeks ago is found.
search_back () {
	local build="${1}"
	local shome="${home}/search"
	local log="${build}/gui-smoke-search-back.log"
	local line

	mkdir -p "${shome}/.config/lattice"
	stop_mock
	start_mock "${build}" "${shome}" --long 700
	"${build}/lattice" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' -e 's/^  keymap: none$/  keymap: doom/' \
		> "${shome}/.config/lattice/config.yaml"
	search_run () {
		tools/lattice-headless.sh env HOME="${shome}" XDG_CONFIG_HOME="${shome}/.config" \
			XDG_DATA_HOME="${shome}/${1}/share" XDG_STATE_HOME="${shome}/${1}/state" \
			XDG_CACHE_HOME="${shome}/${1}/cache" LATTICE_SCREENSHOT_SIZE=1100x720 \
			LATTICE_GUI_SMOKE=1 LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER=alice \
			LATTICE_GUI_SMOKE_PASSWORD='correct horse' LATTICE_SCREENSHOT_ROOM='!friends:mock.test' \
			LATTICE_GUI_SMOKE_KEYS='C-c s d e n t i s t' LATTICE_GUI_SMOKE_WAIT_MS=600 \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-search-${1}.png")" "${@:2}" \
			"${build}/lattice" --backend gtk > "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }
	}
	search_expect () {
		if ! grep -qF -- "${1}" "${log}"
		then
			grep '^gui-smoke: minibuffer' "${log}" >&2
			echo "gui-smoke: searching back: expected: ${1}" >&2
			exit 1
		fi
	}
	search_run back
	search_expect 'minibuffer note "1 match. Searched back to '
	search_expect 'Older messages are on the homeserver and were not searched.'
	search_expect 'Fetch older messages and keep searching'
	search_run fetched LATTICE_GUI_SMOKE_KEYS_AFTER='Up RET' LATTICE_GUI_SMOKE_FETCH_S=60
	search_expect 'minibuffer prompt, prompt "Search Old friends:", input "dentist"'
	search_expect 'My dentist is Dr. Okafor on Maple Street'
	search_expect 'minibuffer note "3 matches. Searched the whole chat, back to its start on '
	search_expect 'messages could not be read on this computer, so they were not searched.'
	line="$(grep '^gui-smoke: minibuffer note' "${log}")"
	echo "gui-smoke: searching back: ${line#gui-smoke: }"
	stop_mock
}

# cleanup:
# Stops the mock homeserver and removes the scratch HOME.
cleanup () {
	stop_mock
	if [[ -n "${home:-}" && -d "${home}" ]]
	then
		rm -rf -- "${home}"
	fi
}

main () {
	if [[ $# -ne 1 ]]
	then
		usage
	fi

	local build="${1}"
	local out="${build}/gui-smoke.png"
	local log="${build}/gui-smoke.log"
	local url=""

	home="$(realpath -m "${build}/gui-smoke-home")"
	trap cleanup EXIT
	rm -rf -- "${home}" "${out}"
	mkdir -p "${home}/.config/lattice"

	start_mock "${build}" "${home}"

	"${build}/lattice" --generate-yaml-config \
		| sed -e 's/^  allow_insecure_loopback: false/  allow_insecure_loopback: true/' -e 's/^  keymap: none$/  keymap: doom/' \
		> "${home}/.config/lattice/config.yaml"

	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 \
		LATTICE_GUI_SMOKE=1 LATTICE_GUI_SMOKE_SERVER="${url}" LATTICE_GUI_SMOKE_USER=alice \
		LATTICE_GUI_SMOKE_PASSWORD='correct horse' LATTICE_SCREENSHOT="$(realpath -m "${out}")" \
		"${build}/lattice" --backend gtk > "${log}" 2>&1 || { tail -20 "${log}" >&2; exit 1; }

	if ! grep -q '^gui-smoke: signed in as @alice:mock.test' "${log}"
	then
		tail -20 "${log}" >&2
		echo 'gui-smoke: the frontend did not reach the room list' >&2
		exit 1
	fi
	# Send later, signed in: the menu's presets, and "In 30 minutes" kept
	# (the server's or lattice's) shows "Scheduled (1)" beside Send
	if ! grep -qE '^gui-smoke: send later menu: In 30 minutes, In an hour, Tomorrow at 9:00, Monday at 9:00$' "${log}" ||
		! grep -qE '^gui-smoke: scheduled button: Scheduled \(1\)$' "${log}"
	then
		grep -E '^gui-smoke: (send later|scheduled)' "${log}" >&2
		echo 'gui-smoke: the Send later menu or the Scheduled button is wrong' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (send later|scheduled)' "${log}"
	# the Profile dialog's Status row: refused while presence is not
	# shared, set once it is
	if ! grep -qE '^gui-smoke: status row: sharing off: refused$' "${log}" ||
		! grep -qE '^gui-smoke: status row: sharing on: at lunch$' "${log}"
	then
		grep -E '^gui-smoke: status row' "${log}" >&2
		echo 'gui-smoke: the Status row did not follow security.send_presence' >&2
		exit 1
	fi
	grep -E '^gui-smoke: status row' "${log}"
	# a start: the page says the accounts are being opened, and is the
	# dashboard after; the question for the passphrase turns animations off
	# for itself alone; the emoji chooser is made when it is asked for
	if ! grep -q '^gui-smoke: accounts loading: page welcome, says so$' "${log}" ||
		! grep -q '^gui-smoke: accounts opened: page home, says nothing of it$' "${log}" ||
		! grep -q '^gui-smoke: passphrase question shown, animations off on$' "${log}" ||
		! grep -q '^gui-smoke: emoji chooser not made at the start, made once asked for$' "${log}"
	then
		grep -E '^gui-smoke: (accounts|passphrase|emoji|no emoji)' "${log}" >&2
		echo 'gui-smoke: a start does not show what it should, or makes too much of it at once' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (accounts|passphrase|emoji)' "${log}"
	if ! grep -q '^gui-smoke: welcome offers sign-in: no' "${log}"
	then
		grep '^gui-smoke: welcome' "${log}" >&2
		echo 'gui-smoke: signed in, but the welcome page still asks to sign in' >&2
		exit 1
	fi
	# the first sync was limited (5 of 45 events): the room's history
	# above it must have come back by itself, since 5 rows do not fill
	# the view and a view with no scrollbar cannot be scrolled up
	if ! grep -Eq '^gui-smoke: history: ([4-9][0-9]|[1-9][0-9]{2,}) rows' "${log}"
	then
		grep '^gui-smoke: history' "${log}" >&2
		echo 'gui-smoke: a room whose first batch does not fill the view did not load its older history' >&2
		exit 1
	fi
	if [[ ! -s "${out}" ]]
	then
		echo "gui-smoke: no screenshot at ${out}" >&2
		exit 1
	fi
	grep '^gui-smoke:' "${log}"

	account_face "${build}"
	people_field "${build}"
	space_menus "${build}"
	room_settings "${build}"
	emoji_shared "${build}"
	search_back "${build}"

	# the demo's call view, headless (test patterns only, no capture device)
	local call_out="${build}/gui-smoke-call.png"
	local call_log="${build}/gui-smoke-call.log"
	rm -f -- "${call_out}"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 \
		LATTICE_SCREENSHOT_ROOM='!design:lattice.demo' LATTICE_SCREENSHOT_CALL=video LATTICE_GUI_SMOKE_CALL=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${call_out}")" \
		"${build}/lattice" --demo --backend gtk > "${call_log}" 2>&1 || { tail -20 "${call_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: call view with 4 tiles' "${call_log}" || [[ ! -s "${call_out}" ]]
	then
		tail -20 "${call_log}" >&2
		echo 'gui-smoke: the demo call view did not draw its four tiles' >&2
		exit 1
	fi
	# with GStreamer built in, Alice's, Eve's and the local preview play
	if grep -q '(calls built in)' "${call_log}" && grep -q '^gui-smoke: call view with 4 tiles, [01] showing' "${call_log}"
	then
		echo 'gui-smoke: the demo call shows no video' >&2
		exit 1
	fi
	# Carol presents: the stage is up, with her screen when GStreamer plays it
	if ! grep -q '^gui-smoke: screen share stage shown' "${call_log}"
	then
		echo 'gui-smoke: the demo call shows no screen share stage' >&2
		exit 1
	fi
	if grep -q '(calls built in)' "${call_log}" && ! grep -q 'drawing a shared screen' "${call_log}"
	then
		echo 'gui-smoke: the screen share stage draws no shared screen' >&2
		exit 1
	fi
	grep '^gui-smoke: call \(view\|ready\|not ready\)' "${call_log}"
	grep '^gui-smoke: screen share stage' "${call_log}"

	# the preferences build a page when it is first shown, a few rows at a
	# time: closed in the middle of that nothing breaks, and once every page
	# was on show each option has one row, in the schema's order, with the
	# groups that are no options beside them, a third to the page's own and
	# the narrow window's section picker (push rules, ignored users,
	# plugins)
	local prefs_log="${build}/gui-smoke-prefs.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x860 LATTICE_GUI_SMOKE_PREFS=1 \
		LATTICE_SCREENSHOT_WAIT_MS=60000 LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-prefs.png")" \
		"${build}/lattice" --demo --backend gtk > "${prefs_log}" 2>&1 || { tail -20 "${prefs_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: preferences closed with rows still to come$' "${prefs_log}" ||
		! grep -qE '^gui-smoke: preferences: [1-9][0-9]+ pages, ([1-9][0-9]+) rows for \1 options, \1 in their place, built when shown$' "${prefs_log}" ||
		! grep -q '^gui-smoke: preferences: 1 page(s) waited for the dialog to open$' "${prefs_log}" ||
		! grep -q '^gui-smoke: preferences: "online status" and Enter: page security, security.send_presence, in sight$' "${prefs_log}" ||
		! grep -q '^gui-smoke: preferences: 0 page(s) picked in the open dialog had to wait$' "${prefs_log}" ||
		! grep -qE '^gui-smoke: preferences page notifications: [3-9] group' "${prefs_log}" ||
		! grep -qE '^gui-smoke: preferences page security: [3-9] group' "${prefs_log}" ||
		! grep -qE '^gui-smoke: preferences page plugins: [3-9] group' "${prefs_log}" ||
		grep -qE 'Gtk-CRITICAL|Adwaita-CRITICAL|GLib-GObject-CRITICAL|GLib-CRITICAL' "${prefs_log}"
	then
		grep -E '^gui-smoke: preferences|CRITICAL' "${prefs_log}" >&2
		echo 'gui-smoke: the preferences do not show every option once, in its place' >&2
		exit 1
	fi
	grep '^gui-smoke: preferences: ' "${prefs_log}"

	# AI: the preferences are wide enough for every page's name, and
	# turning a feature on in encrypted rooms with a remote model asks
	# twice, the second "ARE YOU REALLY SURE!?"; declining leaves it off
	local ai_log="${build}/gui-smoke-ai.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_GUI_SMOKE_AI=1 LATTICE_AI_SMOKE_ECHO=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-ai.png")" \
		"${build}/lattice" --demo --backend gtk > "${ai_log}" 2>&1 || { tail -20 "${ai_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: preferences 1040 x 900' "${ai_log}"
	then
		grep '^gui-smoke: preferences' "${ai_log}" >&2
		echo 'gui-smoke: the preferences dialog is not sized for every page name' >&2
		exit 1
	fi
	if ! grep -q '^gui-smoke: AI confirmation steps: 2 ("Send encrypted messages to Claude (Anthropic)?", then "ARE YOU REALLY SURE!?"), declined: yes, switch off' "${ai_log}"
	then
		grep '^gui-smoke: AI' "${ai_log}" >&2
		echo 'gui-smoke: the encrypted-room AI confirmation is not two steps, or declining did not keep it off' >&2
		exit 1
	fi
	# a summary streams into the side pane's AI page (the demo's echo backend)
	if ! grep -q '^gui-smoke: AI pane shown, [1-9][0-9]* piece(s) streamed, answer "Echo backend: .*", done' "${ai_log}"
	then
		grep '^gui-smoke: AI pane' "${ai_log}" >&2
		echo 'gui-smoke: an AI answer did not stream into the side pane' >&2
		exit 1
	fi
	# the AI page's drop-downs are filled from the backend, never free
	# text (with ai-glib built in: AI=0 has no providers to list)
	if "${build}/lattice" --version | grep -qx 'ai: yes' && {
	   ! grep -q '^gui-smoke: AI drop-down ai.unencrypted.provider: 1[0-9] (ollama, .*claude-code, opencode' "${ai_log}" ||
	   ! grep -q '^gui-smoke: AI drop-down ai.unencrypted.model: [0-9]* (Default, echo' "${ai_log}" ||
	   ! grep -q '^gui-smoke: AI drop-down ai.unencrypted.effort: [0-9]* (Default' "${ai_log}"; }
	then
		grep '^gui-smoke: AI drop-down' "${ai_log}" >&2
		echo 'gui-smoke: the AI page'"'"'s drop-downs were not filled from the backend' >&2
		exit 1
	fi
	# a lone image being sent: Describe suggests its caption into the composer
	if ! grep -q '^gui-smoke: AI describe offered: yes' "${ai_log}" ||
	   ! grep -q '^gui-smoke: AI caption "Echo backend: ' "${ai_log}"
	then
		grep '^gui-smoke: AI' "${ai_log}" >&2
		echo 'gui-smoke: Describe did not suggest an attached image'"'"'s caption' >&2
		exit 1
	fi
	grep '^gui-smoke: preferences\|^gui-smoke: AI' "${ai_log}"

	# picture-in-picture: in the call, then another room; the banner shows
	# the call small (Carol's shared screen when GStreamer plays it)
	local pip_out="${build}/gui-smoke-pip.png"
	local pip_log="${build}/gui-smoke-pip.log"
	rm -f -- "${pip_out}"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 \
		LATTICE_SCREENSHOT_ROOM='!design:lattice.demo' LATTICE_SCREENSHOT_CALL=pip LATTICE_GUI_SMOKE_CALL=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${pip_out}")" \
		"${build}/lattice" --demo --backend gtk > "${pip_log}" 2>&1 || { tail -20 "${pip_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: picture-in-picture shown' "${pip_log}" || [[ ! -s "${pip_out}" ]]
	then
		tail -20 "${pip_log}" >&2
		echo 'gui-smoke: no picture-in-picture away from the call' >&2
		exit 1
	fi
	if grep -q 'calls built in' "${call_log}" && ! grep -q 'picture-in-picture shown, with a picture' "${pip_log}"
	then
		echo 'gui-smoke: picture-in-picture draws no picture' >&2
		exit 1
	fi
	grep '^gui-smoke: picture-in-picture' "${pip_log}"

	# a sent message's row follows its item: once the demo confirms it, the
	# "Sending…" caption must be gone (GtkListView keeps a row's widgets
	# when the same item comes back, so a row that does not watch its item
	# stays "Sending…" forever)
	local send_out="${build}/gui-smoke-send.png"
	local send_log="${build}/gui-smoke-send.log"
	# the same run pastes an image (Ctrl+V) and edits the draft with
	# C-c ' (Ctrl+G in the vim profile) in a stand-in $VISUAL that appends ", edited"
	local editor="${home}/smoke-editor.sh"
	cat > "${editor}" << 'EDITOR'
#!/bin/sh
printf '%s, edited\n' "$(cat "$1")" > "$1"
EDITOR
	chmod 0700 "${editor}"
	# (a monitor wider than the 1100x720 screenshot: after it, the window
	# widens to open a second pane for the paste check)
	tools/lattice-headless.sh --size 2600x900 env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_GUI_SMOKE_SEND=1 \
		VISUAL="${editor}" LATTICE_SCREENSHOT="$(realpath -m "${send_out}")" \
		"${build}/lattice" --demo --backend gtk > "${send_log}" 2>&1 || { tail -20 "${send_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: after the echo, 0 row(s) still read Sending' "${send_log}"
	then
		grep '^gui-smoke:' "${send_log}" >&2
		echo 'gui-smoke: a confirmed message still reads "Sending…"' >&2
		exit 1
	fi
	grep '^gui-smoke: after the echo' "${send_log}"
	# a long room name in the composer's "Message <room>" placeholder is
	# ellipsized inside the composer, not drawn past its end
	if ! grep -q '^gui-smoke: a long room name fits the composer: yes' "${send_log}"
	then
		grep '^gui-smoke:' "${send_log}" >&2
		echo 'gui-smoke: a long room name runs out of the composer' >&2
		exit 1
	fi
	grep '^gui-smoke: a long room name' "${send_log}"
	# Ctrl+V of an image attaches it as a PNG, and the composer then asks
	# for its caption
	if ! grep -q '^gui-smoke: pasted image attached: yes (1 attachment(s), placeholder "Add a caption' "${send_log}"
	then
		grep '^gui-smoke:' "${send_log}" >&2
		echo 'gui-smoke: a pasted image was not attached' >&2
		exit 1
	fi
	grep '^gui-smoke: pasted image' "${send_log}"
	# closing the pane an image was pasted in leaves the file whole: its
	# upload (or a retry) may still be reading it
	if ! grep -q '^gui-smoke: a paste outlives its pane: yes' "${send_log}"
	then
		grep '^gui-smoke:' "${send_log}" >&2
		echo 'gui-smoke: closing a pane wiped the image pasted in it' >&2
		exit 1
	fi
	grep '^gui-smoke: a paste outlives its pane' "${send_log}"
	# what waits in a composer (a file, a text too long for the drafts, an
	# edit) is not in the room opened after it, and is back with its own
	local waits
	for waits in 'files wait in their room' 'a text too long for the drafts waits in its room' \
		'an edit waits in its room, and the draft is what was there before'
	do
		if ! grep -q "^gui-smoke: ${waits}: yes" "${send_log}"
		then
			grep '^gui-smoke:' "${send_log}" >&2
			echo "gui-smoke: ${waits}: failed" >&2
			exit 1
		fi
		grep "^gui-smoke: ${waits}" "${send_log}"
	done
	# C-c ': the keymap sends the draft to $VISUAL (edit-in-editor), and
	# the edited text comes back
	if ! grep -q "^gui-smoke: C-c ' handled" "${send_log}" ||
		! grep -q "^gui-smoke: after C-c ' the composer reads: before the editor, edited$" "${send_log}"
	then
		grep '^gui-smoke:' "${send_log}" >&2
		echo "gui-smoke: C-c ' did not edit the draft in \$VISUAL" >&2
		exit 1
	fi
	grep "^gui-smoke: after C-c '" "${send_log}"

	# a captioned image (spec v1.10; the demo's photo in Alice's room)
	# shows its caption under the picture
	local caption_out="${build}/gui-smoke-caption.png"
	local caption_log="${build}/gui-smoke-caption.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' LATTICE_SCREENSHOT="$(realpath -m "${caption_out}")" \
		"${build}/lattice" --demo --backend gtk > "${caption_log}" 2>&1 || { tail -20 "${caption_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: captions shown: [1-9]' "${caption_log}"
	then
		grep '^gui-smoke:' "${caption_log}" >&2
		echo 'gui-smoke: a captioned image shows no caption' >&2
		exit 1
	fi
	grep '^gui-smoke: captions shown' "${caption_log}"

	# read receipts: the showcase's readers as small avatars on the right
	# of the newest message each has read
	local receipts_log="${build}/gui-smoke-receipts.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-receipts.png")" \
		"${build}/lattice" --demo --backend gtk > "${receipts_log}" 2>&1 || { tail -20 "${receipts_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: receipt avatars: [1-9]' "${receipts_log}"
	then
		grep '^gui-smoke:' "${receipts_log}" >&2
		echo 'gui-smoke: the showcase shows no read receipt avatars' >&2
		exit 1
	fi
	grep '^gui-smoke: receipt avatars' "${receipts_log}"
	# the column stays its own width (it once took half the row)
	local column
	column="$(sed -n 's/^gui-smoke: receipt column width: \([0-9]*\) of \([0-9]*\)$/\1 \2/p' "${receipts_log}")"
	if [[ -z "${column}" ]] || (( ${column% *} > ${column#* } ))
	then
		grep '^gui-smoke:' "${receipts_log}" >&2
		echo 'gui-smoke: the read receipts column is wider than its fixed width' >&2
		exit 1
	fi
	grep '^gui-smoke: receipt column width' "${receipts_log}"
	# a floating desktop (the headless mutter): the window keeps its buttons
	if ! grep -q '^gui-smoke: window buttons shown' "${receipts_log}"
	then
		grep '^gui-smoke:' "${receipts_log}" >&2
		echo 'gui-smoke: the window lost its buttons on a floating desktop' >&2
		exit 1
	fi
	grep '^gui-smoke: window buttons' "${receipts_log}"
	# ui.tab_width 4: a message's tab stop is four spaces of the code font
	local stops
	stops="$(sed -n 's/^gui-smoke: tab stop \([0-9]*\) px, four code spaces \([0-9]*\) px$/\1 \2/p' "${receipts_log}")"
	if [[ -z "${stops}" ]] || (( ${stops% *} == 0 || ${stops% *} != ${stops#* } ))
	then
		grep '^gui-smoke:' "${receipts_log}" >&2
		echo 'gui-smoke: tabs in messages do not stop every four columns' >&2
		exit 1
	fi
	grep '^gui-smoke: tab stop' "${receipts_log}"

	# the image viewer: most of the window; the original opens fitted,
	# zooms 4x (and can be panned then), fits again; Copy image puts it on
	# the clipboard
	local viewer_log="${build}/gui-smoke-viewer.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_VIEWER=1 \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-viewer.png")" \
		"${build}/lattice" --demo --backend gtk > "${viewer_log}" 2>&1 || { tail -20 "${viewer_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: viewer opened: loaded [0-9]+x[0-9]+, fit, pannable no$' "${viewer_log}" ||
		! grep -qE '^gui-smoke: viewer zoomed: loaded [0-9]+x[0-9]+, 400 %, pannable yes$' "${viewer_log}" ||
		! grep -qE '^gui-smoke: viewer fitted again: loaded [0-9]+x[0-9]+, fit, pannable no$' "${viewer_log}" ||
		! grep -qE '^gui-smoke: viewer ctrl\+scroll: wheel notch x1\.25, 400 px flick x1\.25, 20 px x1\.09$' "${viewer_log}" ||
		! grep -qE '^gui-smoke: viewer size (1[0-9]{3}|[2-9][0-9]{3})x[0-9]+ in a 1280x800 window$' "${viewer_log}" ||
		! grep -qE '^gui-smoke: viewer copied: an image [0-9]+x[0-9]+$' "${viewer_log}"
	then
		grep '^gui-smoke:' "${viewer_log}" >&2
		echo 'gui-smoke: the image viewer does not size, zoom, pan or copy as it should' >&2
		exit 1
	fi
	grep '^gui-smoke: viewer' "${viewer_log}"

	# a sender's avatar: a click opens the profile picture in the same
	# viewer (titled with the sender's name), which loads and zooms
	local avatar_log="${build}/gui-smoke-avatar.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_VIEWER=avatar \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-avatar.png")" \
		"${build}/lattice" --demo --backend gtk > "${avatar_log}" 2>&1 || { tail -20 "${avatar_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: viewer: avatar tooltip "View profile picture"$' "${avatar_log}" ||
		! grep -qE '^gui-smoke: viewer: avatar opened "[^"]+"$' "${avatar_log}" ||
		! grep -qE '^gui-smoke: viewer opened: loaded [0-9]+x[0-9]+, fit, pannable no$' "${avatar_log}" ||
		! grep -qE '^gui-smoke: viewer zoomed: loaded [0-9]+x[0-9]+, 400 %, pannable (yes|no)$' "${avatar_log}"
	then
		grep '^gui-smoke:' "${avatar_log}" >&2
		echo 'gui-smoke: clicking an avatar does not open its picture in the viewer' >&2
		exit 1
	fi
	grep '^gui-smoke: viewer' "${avatar_log}"

	# presence, retry decryption, send later (the demo, Bob's direct chat):
	# Alice's row shows an online dot, Bob's an away dot and the header
	# says Away; Bob's undecryptable message offers Retry decryption; the
	# composer has the Send later button.  Then the app lock: nothing of
	# anyone's presence shows, a pop-out window is hidden, a dialog
	# presented while locked does not stay over the lock page and a
	# recovery key made while locked waits; after unlocking the pop-out is
	# back and the key is shown (two PIN hashes: a longer wait)
	local presence_log="${build}/gui-smoke-presence.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_PRESENCE=1 \
		LATTICE_SCREENSHOT_ROOM='!dm-bob:lattice.demo' LATTICE_SCREENSHOT_WAIT_MS=8000 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-presence.png")" \
		"${build}/lattice" --demo --backend gtk > "${presence_log}" 2>&1 || { tail -20 "${presence_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: presence dots: online yes, away yes$' "${presence_log}" ||
		! grep -qE '^gui-smoke: presence header: Away$' "${presence_log}" ||
		! grep -qE '^gui-smoke: unread dot: round, ([1-9][0-9]*) x \1$' "${presence_log}" ||
		! grep -qE '^gui-smoke: undecryptable menu: .*retry-decrypt' "${presence_log}" ||
		! grep -qE '^gui-smoke: send later button: yes$' "${presence_log}" ||
		! grep -qE '^gui-smoke: locked: presence dots shown no, header shown no, lock page shown yes$' "${presence_log}" ||
		! grep -qE '^gui-smoke: locked: pop-out shown no$' "${presence_log}" ||
		! grep -qE '^gui-smoke: locked: late dialog shown no, recovery keys waiting 1$' "${presence_log}" ||
		! grep -qE '^gui-smoke: unlocked: pop-out shown yes, recovery key shown yes, lock page shown no$' "${presence_log}"
	then
		grep '^gui-smoke:' "${presence_log}" >&2
		echo 'gui-smoke: presence, Retry decryption or Send later is missing, or the app lock shows something it hides' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (presence|unread dot|undecryptable|send later|locked|unlocked)' "${presence_log}"

	# the text of an unread room: heavier than a read one's, and further
	# from the window's colour, in a light window and in a dark one
	# (Dracula: a dark theme whose text is not white already)
	local unread_log="${build}/gui-smoke-unread.log"
	local unread_theme
	for unread_theme in light dracula
	do
		mkdir -p "${home}/unread-${unread_theme}/.config/lattice"
		"${build}/lattice" --generate-yaml-config | sed -e "s/^\( *theme:\).*/\1 ${unread_theme}/" \
			> "${home}/unread-${unread_theme}/.config/lattice/config.yaml"
		tools/lattice-headless.sh env HOME="${home}/unread-${unread_theme}" \
			XDG_CONFIG_HOME="${home}/unread-${unread_theme}/.config" \
			XDG_DATA_HOME="${home}/unread-${unread_theme}/.local/share" \
			XDG_STATE_HOME="${home}/unread-${unread_theme}/.local/state" \
			XDG_CACHE_HOME="${home}/unread-${unread_theme}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 \
			LATTICE_GUI_SMOKE_UNREAD=1 LATTICE_SCREENSHOT_WAIT_MS=3000 \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-unread-${unread_theme}.png")" \
			"${build}/lattice" --demo --backend gtk > "${unread_log}.${unread_theme}" 2>&1 \
			|| { tail -20 "${unread_log}.${unread_theme}" >&2; exit 1; }
	done
	cat "${unread_log}".{light,dracula} > "${unread_log}"
	if [[ "$(grep -cE '^gui-smoke: unread text \((light|dark), (name|last message)\): weight 800 of 400, stands out more$' \
		"${unread_log}")" -ne 4 ]]
	then
		grep '^gui-smoke: unread' "${unread_log}" >&2
		echo 'gui-smoke: an unread room does not stand out from a read one' >&2
		exit 1
	fi
	grep '^gui-smoke: unread text' "${unread_log}"

	# the app lock closed at start-up (a stored PIN): the window's first
	# frame is the lock page, never a room, and the PIN entry has the keys
	local start_locked_log="${build}/gui-smoke-start-locked.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_START_LOCKED=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-start-locked.png")" \
		"${build}/lattice" --demo --backend gtk > "${start_locked_log}" 2>&1 \
		|| { tail -20 "${start_locked_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: start locked: first shown page locked$' "${start_locked_log}" ||
		! grep -qE '^gui-smoke: start locked: lock page shown yes, room list shown no, entry focused yes$' "${start_locked_log}"
	then
		grep '^gui-smoke:' "${start_locked_log}" >&2
		echo 'gui-smoke: a lattice started locked showed something before its lock page' >&2
		exit 1
	fi
	grep -E '^gui-smoke: start locked' "${start_locked_log}"

	# closing the viewer after its right-click menu was opened: the
	# dialog is finalized before its sheet, so the viewer's state must
	# outlive it (0.40.6 crashed here, a read after free)
	local viewer_close_log="${build}/gui-smoke-viewer-close.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_VIEWER=close \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' LATTICE_SCREENSHOT_WAIT_MS=5000 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-viewer-close.png")" \
		"${build}/lattice" --demo --backend gtk > "${viewer_close_log}" 2>&1 ||
		{ tail -20 "${viewer_close_log}" >&2; echo 'gui-smoke: lattice died closing the image viewer' >&2; exit 1; }
	if ! grep -qE '^gui-smoke: viewer closed$' "${viewer_close_log}"
	then
		grep '^gui-smoke:' "${viewer_close_log}" >&2
		echo 'gui-smoke: the image viewer did not close cleanly' >&2
		exit 1
	fi
	grep '^gui-smoke: viewer closed' "${viewer_close_log}"

	# the external editor and a paste outliving their pane: the pane closes
	# while the editor runs and a clipboard read is under way; when they
	# finish, nothing of the freed pane is touched
	# (0.46.19 read freed memory) and the text is kept as the draft
	local editor_close_log="${build}/gui-smoke-editor-close.log"
	tools/lattice-headless.sh --size 1920x1080 env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1920x1080 LATTICE_GUI_SMOKE_EDITOR_CLOSE=1 \
		LATTICE_SCREENSHOT_WAIT_MS=10000 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-editor-close.png")" \
		"${build}/lattice" --demo --backend gtk > "${editor_close_log}" 2>&1 ||
		{ tail -20 "${editor_close_log}" >&2; echo 'gui-smoke: lattice died when the editor of a closed pane exited' >&2; exit 1; }
	if ! grep -qE '^gui-smoke: editor running and a paste reading, their pane closed$' "${editor_close_log}" ||
		! grep -qE '^gui-smoke: editor after its pane closed: draft kept, panes 1$' "${editor_close_log}" ||
		! grep -qE '^gui-smoke: emoji with a link: emoji label yes$' "${editor_close_log}"
	then
		grep '^gui-smoke:' "${editor_close_log}" >&2
		echo 'gui-smoke: the edited text of a closed pane was lost, or a custom emoji lost its image beside a link' >&2
		exit 1
	fi
	grep '^gui-smoke: editor after its pane closed' "${editor_close_log}"

	# choosing a room (Enter on its row; a click takes the same path)
	# puts the cursor in its composer
	local focus_log="${build}/gui-smoke-focus.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_FOCUS=1 \
		GOWL_SOCKET=/nonexistent/gowl-smoke.sock \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-focus.png")" \
		"${build}/lattice" --demo --backend gtk > "${focus_log}" 2>&1 || { tail -20 "${focus_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: room chosen: !weekend:lattice.demo, composer focused: yes' "${focus_log}"
	then
		grep '^gui-smoke:' "${focus_log}" >&2
		echo 'gui-smoke: choosing a room does not put the cursor in its composer' >&2
		exit 1
	fi
	grep '^gui-smoke: room chosen' "${focus_log}"
	# that run claims a gowl session (GOWL_SOCKET): the buttons go
	if ! grep -q '^gui-smoke: window buttons hidden (decoration layout ":")$' "${focus_log}"
	then
		grep '^gui-smoke:' "${focus_log}" >&2
		echo 'gui-smoke: the window kept its buttons under a tiling window manager' >&2
		exit 1
	fi
	grep '^gui-smoke: window buttons' "${focus_log}"

	# keys (ui.keymap doom): typed through the window's key path
	local keys_log="${build}/gui-smoke-keys.log"
	keys_run () {
		tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
			XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
			XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 "$@" \
			"${build}/lattice" --demo --backend gtk > "${keys_log}" 2>&1 || { tail -20 "${keys_log}" >&2; exit 1; }
	}
	keys_expect () {
		if ! grep -qF "${1}" "${keys_log}"
		then
			grep '^gui-smoke:' "${keys_log}" >&2
			echo "gui-smoke: keys: expected: ${1}" >&2
			exit 1
		fi
	}
	# C-f (GTK, every profile, also while writing): search the open room
	keys_run LATTICE_GUI_SMOKE_KEYS='C-f' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-search.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Search '
	# C-x: the which-key list
	keys_run LATTICE_GUI_SMOKE_KEYS='C-x' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-which.png")"
	keys_expect 'gui-smoke: minibuffer echo, prompt "", input "", 0 matches (), 14 hints, sequence C-x'
	# C-x b lat: rooms by fuzzy match
	keys_run LATTICE_GUI_SMOKE_KEYS='C-x b l a t' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-rooms.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Switch to room:", input "lat", 2 matches (Lattice Dev, Release notes)'
	# C-j down the list and C-k back up (Ctrl+K is also the room search outside a prompt)
	keys_run LATTICE_GUI_SMOKE_KEYS='C-x b C-j C-j C-k' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-move.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Switch to room:"'
	keys_expect 'gui-smoke: minibuffer selected 1'
	# C-x C-f: file names, from the home directory
	keys_run LATTICE_GUI_SMOKE_KEYS='C-x C-f' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-find.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Find file:", input "~/"'
	# SPC out of the composer: the doom leader (15 prefixes and keys, +dashboard among them)
	keys_run LATTICE_GUI_SMOKE_KEYS='SPC' LATTICE_GUI_SMOKE_TYPING=0 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-leader.png")"
	keys_expect 'gui-smoke: minibuffer echo, prompt "", input "", 0 matches (), 16 hints, sequence SPC'
	# C-x b week RET: the room switches
	keys_run LATTICE_GUI_SMOKE_KEYS='C-x b w e e k RET' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-switch.png")"
	keys_expect 'gui-smoke: room !weekend:lattice.demo'
	# M-x sticker-picker, in the minibuffer: C-c i s, and the leader's i s
	keys_run LATTICE_GUI_SMOKE_KEYS='C-c i s p a r' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-sticker.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Sticker:", input "par", 1 matches (party)'
	keys_run LATTICE_GUI_SMOKE_KEYS='SPC i s' LATTICE_GUI_SMOKE_TYPING=0 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-sticker-leader.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Sticker:", input "", 3 matches (lattice, party, ship)'
	# /sticker: the picker, within a small window; doom starts on the
	# stickers (l l h: the second), / searches, Escape comes back, q closes
	sticker_run () {
		keys_run LATTICE_SCREENSHOT_STICKERS=1 LATTICE_GUI_SMOKE_KEYS='' LATTICE_GUI_SMOKE_KEYS_AFTER="${1}" \
			LATTICE_GUI_SMOKE_WAIT_MS=800 LATTICE_SCREENSHOT_WAIT_MS=4000 LATTICE_SCREENSHOT_SIZE=640x480 \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-sticker-${2}.png")"
	}
	sticker_run 'l l h' doom
	keys_expect 'gui-smoke: sticker picker: 3 stickers, selected party, search "", keyboard in the stickers, inside the window'
	sticker_run 'G g g' doom-ends
	keys_expect 'gui-smoke: sticker picker: 3 stickers, selected lattice, search "", keyboard in the stickers, inside the window'
	sticker_run '/ s h' doom-search
	keys_expect 'gui-smoke: sticker picker: 1 stickers, selected ship, search "sh", keyboard in the search, inside the window'
	sticker_run '/ s h ESC' doom-back
	keys_expect 'gui-smoke: sticker picker: 1 stickers, selected ship, search "sh", keyboard in the stickers, inside the window'
	sticker_run 'q' doom-close
	keys_expect 'gui-smoke: sticker picker: closed'
	sticker_run 'l RET' doom-send
	keys_expect 'gui-smoke: sticker picker: closed'
	# custom emoji in the composer: pictures over their text (also side by
	# side and first in a line), none in code; the cursor steps over one,
	# Backspace takes it whole
	keys_run LATTICE_GUI_SMOKE_KEYS='' LATTICE_SCREENSHOT_COMPOSER=':party: a :lattice::party: `:party:` :ship:' \
		LATTICE_SCREENSHOT_WAIT_MS=4000 LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-composer-emoji.png")"
	keys_expect 'gui-smoke: composer emoji: 4 pictures, 4 over their text'
	keys_expect 'gui-smoke: composer emoji: left of the last is 37, right of it is 43'
	keys_expect 'gui-smoke: composer emoji: after Backspace ":party: a :lattice::party: `:party:` ", 3 pictures'
	# C-x C-z: undefined, said so
	keys_run LATTICE_GUI_SMOKE_KEYS='C-x C-z' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-undefined.png")"
	keys_expect 'gui-smoke: minibuffer message'
	# y on text selected in a message: copied to the clipboard; M-w too
	keys_run LATTICE_GUI_SMOKE_KEYS='y' LATTICE_GUI_SMOKE_TYPING=0 LATTICE_GUI_SMOKE_SELECT=5 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-yank.png")"
	keys_expect 'gui-smoke: message "Copied 5 characters"'
	keys_expect 'gui-smoke: clipboard "Eveni"'
	keys_run LATTICE_GUI_SMOKE_KEYS='M-w' LATTICE_GUI_SMOKE_TYPING=0 LATTICE_GUI_SMOKE_SELECT=3 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-keys-copy.png")"
	keys_expect 'gui-smoke: message "Copied 3 characters"'
	# the normal state's message cursor: from the oldest 5j is five down,
	# from the newest 5k five up; g g the oldest (the transcript scrolls
	# there), G back to the bottom; l into a thread, j in it, h back out
	# (the root selected); r replies to the selection, e edits your own,
	# RET opens its menu; 3 C-y glides up a little, as three C-y do
	local cursor_keys=(LATTICE_GUI_SMOKE_TYPING=0 LATTICE_GUI_SMOKE_WAIT_MS=700 LATTICE_SCREENSHOT_WAIT_MS=4000)
	cursor_run () {
		keys_run "${cursor_keys[@]}" LATTICE_GUI_SMOKE_KEYS="${1}" LATTICE_SCREENSHOT_ROOM='!lattice-dev:lattice.demo' \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-cursor-${2}.png")" "${@:3}"
	}
	cursor_run 'g g 5 j' count
	keys_expect "gui-smoke: selected \$dev-06 in the room, row marked"
	cursor_run 'G 5 k' count-up
	keys_expect "gui-smoke: selected \$dev-14 in the room, row marked"
	cursor_run 'k g g' first
	keys_expect "gui-smoke: selected \$dev-01 in the room, row marked"
	if grep -q 'gui-smoke: transcript scrolled to \([0-9]*\) of \1$' "${keys_log}"
	then
		grep '^gui-smoke:' "${keys_log}" >&2
		echo 'gui-smoke: g g did not scroll up to the oldest message' >&2
		exit 1
	fi
	cursor_run 'g g G' last
	keys_expect 'in the room, row marked'
	if ! grep -q 'gui-smoke: transcript scrolled to \([0-9]*\) of \1$' "${keys_log}"
	then
		grep '^gui-smoke:' "${keys_log}" >&2
		echo 'gui-smoke: G did not go back to the bottom' >&2
		exit 1
	fi
	cursor_run 'g g j l j j' thread
	keys_expect "gui-smoke: selected \$thr-02 in the thread, row marked"
	cursor_run 'g g j l j h' back
	keys_expect "gui-smoke: selected \$dev-02 in the room, row marked"
	cursor_run 'g g j r' reply
	keys_expect "gui-smoke: replying to \$dev-02, editing nothing"
	cursor_run 'g g j j j e' edit
	keys_expect "gui-smoke: replying to nothing, editing \$dev-04"
	cursor_run 'g g j' menu LATTICE_GUI_SMOKE_KEYS_AFTER='RET'
	keys_expect "gui-smoke: selected \$dev-02 in the room, row marked"
	keys_expect 'menu open'
	# within 6 px: the transcript grows by 3 when its last rows are
	# measured, before a glide or after it (1451 and 1454 px here); a C-y
	# that went missing is 27 px
	local glide_one glide_three glide_layout
	glide_same () {
		[[ -n "${1}" && -n "${2}" ]] && (( ${1} - ${2} <= 6 && ${2} - ${1} <= 6 ))
	}
	cursor_run 'C-y C-y C-y' glide
	glide_one="$(sed -n 's/^gui-smoke: transcript scrolled to \([0-9]*\) of [0-9]*$/\1/p' "${keys_log}")"
	cursor_run '3 C-y' glide-count
	glide_three="$(sed -n 's/^gui-smoke: transcript scrolled to \([0-9]*\) of \([0-9]*\)$/\1 \2/p' "${keys_log}")"
	if ! glide_same "${glide_one}" "${glide_three%% *}" || [[ "${glide_three%% *}" -ge "${glide_three##* }" ]]
	then
		echo "gui-smoke: C-y glided to ${glide_one}, 3 C-y to ${glide_three}: not the same, or not up" >&2
		exit 1
	fi
	# a row measured while the glide is still close to the bottom does not
	# take it back there
	cursor_run '3 C-y' glide-layout LATTICE_GUI_SMOKE_GLIDE_LAYOUT=1
	keys_expect 'gui-smoke: layout changed'
	glide_layout="$(sed -n 's/^gui-smoke: transcript scrolled to \([0-9]*\) of [0-9]*$/\1/p' "${keys_log}")"
	if ! glide_same "${glide_layout}" "${glide_three%% *}"
	then
		echo "gui-smoke: 3 C-y glided to ${glide_layout} as the layout changed, to ${glide_three} without" >&2
		exit 1
	fi
	echo 'gui-smoke: message cursor: k, 5k, g g, G, l j h, r, e, RET, C-y and 3 C-y: as expected'
	# ui.keymap none (the default; this run pins doom above): desktop keys,
	# no chords and no normal state
	sed -i 's/^  keymap: doom$/  keymap: none/' "${home}/.config/lattice/config.yaml"
	keys_run LATTICE_GUI_SMOKE_KEYS='C-F' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-none-search-all.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Search all rooms:"'
	keys_run LATTICE_GUI_SMOKE_KEYS='C-P' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-none-palette.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "M-x"'
	keys_run LATTICE_GUI_SMOKE_KEYS='C-f' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-none-search.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Search '
	keys_run LATTICE_GUI_SMOKE_KEYS='C-x' LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-none-cx.png")"
	if grep -qF 'sequence C-x' "${keys_log}"
	then
		echo 'gui-smoke: keys: C-x started a chord under ui.keymap none' >&2
		exit 1
	fi
	# the sticker picker: arrows move, letters search at once
	sticker_run 'Right' none
	keys_expect 'gui-smoke: sticker picker: 3 stickers, selected party, search "", keyboard in the search, inside the window'
	sticker_run 'j' none-types
	keys_expect 'gui-smoke: sticker picker: 0 stickers, selected none, search "j", keyboard in the search, inside the window'
	sed -i 's/^  keymap: none$/  keymap: vim/' "${home}/.config/lattice/config.yaml"
	sticker_run 'l' vim
	keys_expect 'gui-smoke: sticker picker: 3 stickers, selected party, search "", keyboard in the stickers, inside the window'
	sed -i 's/^  keymap: vim$/  keymap: emacs/' "${home}/.config/lattice/config.yaml"
	sticker_run 'C-f C-f C-b' emacs
	keys_expect 'gui-smoke: sticker picker: 3 stickers, selected party, search "", keyboard in the search, inside the window'
	sticker_run 'C-g' emacs-close
	keys_expect 'gui-smoke: sticker picker: closed'
	echo 'gui-smoke: the sticker picker: inside the window, with the keys of doom, vim, emacs and none: as expected'
	sed -i 's/^  keymap: emacs$/  keymap: doom/' "${home}/.config/lattice/config.yaml"
	echo 'gui-smoke: ui.keymap none: C-F, C-P, C-f, and no C-x chord: as expected'
	# real keys, through GTK's controllers (tests/gi/real-keys.py): in a
	# window narrow enough that the thread pane covers the room, Escape
	# in the thread's composer is the normal state in the thread: j
	# selects there and types nothing (0.35.0 typed on into the composer)
	if python3 -I -c "import gi; gi.require_version('Gio', '2.0')" > /dev/null 2>&1
	then
		tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
			XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
			XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=800x700 LATTICE_GUI_SMOKE_REPORT_MS=14000 \
			LATTICE_SCREENSHOT_WAIT_MS=16000 LATTICE_SCREENSHOT_ROOM='!lattice-dev:lattice.demo' \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-real-keys.png")" \
			python3 -I tests/gi/real-keys.py 'Escape Escape g g j t a b c Escape j k' -- \
			"${build}/lattice" --demo --backend gtk > "${keys_log}" 2>&1 || { tail -20 "${keys_log}" >&2; exit 1; }
		keys_expect 'in the thread, row marked'
		keys_expect 'gui-smoke: composer "abc", keyboard in the transcript'
		echo 'gui-smoke: real keys: Escape in a thread composer, then j / k in the thread: as expected'
		# the completion list: what Down chooses past the last row in sight
		# is scrolled to, and Up from the first goes to the last
		rm -rf "${home}/completion"
		mkdir -p "${home}/completion"
		for keys in 'Shift : s m Down Down Down Down Down Down Down Down Down Down Down Down|12' 'Shift : s m Up|34'
		do
			tools/lattice-headless.sh env HOME="${home}/completion" XDG_CONFIG_HOME="${home}/completion/config" \
				XDG_DATA_HOME="${home}/completion/data" XDG_STATE_HOME="${home}/completion/state" \
				XDG_CACHE_HOME="${home}/completion/cache" LATTICE_SCREENSHOT_SIZE=1280x800 \
				LATTICE_GUI_SMOKE_REPORT_MS=14000 LATTICE_SCREENSHOT_WAIT_MS=15000 \
				LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-completion-${keys#*|}.png")" \
				python3 -I tests/gi/real-keys.py "${keys%|*}" -- \
				"${build}/lattice" --demo --backend gtk > "${keys_log}" 2>&1 || { tail -20 "${keys_log}" >&2; exit 1; }
			keys_expect "gui-smoke: completion: 35 offered, ${keys#*|} chosen, in sight"
			rm -rf "${home}/completion"
			mkdir -p "${home}/completion"
		done
		echo 'gui-smoke: real keys: the completion list scrolls to what Up and Down choose: as expected'
		# a real pointer (tests/gi/real-drag.py): the room list's edge,
		# dragged wider, put back with a double click, dragged again
		tools/lattice-headless.sh --size 1100x720 env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
			XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
			XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_GUI_SMOKE_REPORT_MS=14000 \
			LATTICE_SCREENSHOT_WAIT_MS=15000 \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-real-drag.png")" \
			python3 -I tests/gi/real-drag.py '303,400:403,400 403,400*2 303,400:353,400' -- \
			"${build}/lattice" --demo --backend gtk > "${keys_log}" 2>&1 || { tail -20 "${keys_log}" >&2; exit 1; }
		# where the edge is grabbed differs by a pixel between GTK versions
		if ! grep -qE 'gui-smoke: room list (349|350|351) px wide, ui.sidebar_width \1$' "${keys_log}"
		then
			keys_expect 'gui-smoke: room list 350 px wide, ui.sidebar_width 350'
		fi
		echo 'gui-smoke: real pointer: the room list dragged by its edge, a double click in between: as expected'
		# the steps after this one expect the default width
		sed -i 's/^\( *sidebar_width:\).*/\1 0/' "${home}/.config/lattice/config.yaml"
	else
		echo 'gui-smoke: real keys and pointer skipped (needs python3-gobject)'
	fi
	# search: C-c S searches every room as it is typed (results come back
	# from the query engine); RET on a result opens its room at the message.
	# LATTICE_GUI_SMOKE_WAIT_MS is the least wait: the frontend then polls
	# until the search (or the query pane's query) has its results, up to
	# 10 s, so a busy machine cannot press RET before there is a result
	keys_run LATTICE_GUI_SMOKE_KEYS='C-c S h i k e' LATTICE_GUI_SMOKE_WAIT_MS=400 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-search.png")"
	keys_expect 'gui-smoke: minibuffer prompt, prompt "Search all rooms:", input "hike", 1 matches (Alice Chen: [image] From the hike'
	keys_run LATTICE_GUI_SMOKE_KEYS='C-c S h i k e' LATTICE_GUI_SMOKE_WAIT_MS=400 LATTICE_GUI_SMOKE_KEYS_AFTER='RET' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-search-jump.png")"
	keys_expect 'gui-smoke: room !dm-alice:lattice.demo'
	# the query pane runs LQL: a summary with a chart
	keys_run LATTICE_GUI_SMOKE_KEYS='C-g' LATTICE_GUI_SMOKE_WAIT_MS=300 \
		LATTICE_GUI_SMOKE_QUERY='messages | summarize n = count(), by: {room} | sort n DESC | chart bar, x: room, y: n' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-query.png")"
	keys_expect 'gui-smoke: query pane "8 rows'
	# a smart folder: made from a query, its row first in the room list;
	# choosing it opens the query pane with its rows
	keys_run LATTICE_GUI_SMOKE_KEYS='' LATTICE_GUI_SMOKE_WAIT_MS=300 \
		LATTICE_GUI_SMOKE_FOLDER='Photos=attachments | filter kind == "image" | sort ts DESC' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-folder.png")"
	keys_expect 'gui-smoke: smart folder "Photos" is row 0 of the room list'
	keys_expect 'gui-smoke: query pane "3 rows'
	echo 'gui-smoke: keys: which-key, switch-room, find-file, the leader, C-x b RET, undefined, y and M-w copy, search, the query pane, a smart folder: as expected'

	# the video player: a fullscreen button, volume control, the stream
	# moves into fullscreen and back (each switch runs after the event that
	# asked for it, so the screenshot waits for all three steps)
	local player_log="${build}/gui-smoke-player.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_PLAYER=1 \
		LATTICE_SCREENSHOT_WAIT_MS=3000 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-player.png")" \
		"${build}/lattice" --demo --backend gtk > "${player_log}" 2>&1 || { tail -20 "${player_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: player opened: fullscreen button yes, in fullscreen no, stream in dialog, volume control yes$' "${player_log}" ||
		! grep -q '^gui-smoke: player fullscreen: fullscreen button yes, in fullscreen yes, stream in fullscreen$' "${player_log}" ||
		! grep -q '^gui-smoke: player back: fullscreen button yes, in fullscreen no, stream in dialog$' "${player_log}"
	then
		grep '^gui-smoke:' "${player_log}" >&2
		echo 'gui-smoke: the video player lacks fullscreen or volume' >&2
		exit 1
	fi
	grep '^gui-smoke: player' "${player_log}"

	# a signed-in start: an empty list, nothing selected, then rooms
	# arriving in batches and moving as a first sync lists them; nobody
	# scrolled, so the list must still show its top (it used to follow
	# the first room it showed, often to the bottom)
	# With a room picked in between: one that is on screen changes nothing
	# (that moment once counted as the user's own scrolling), the last one
	# is where the list goes and stays.  On the way it may stray by a
	# heading for a frame, not by rooms.
	local start_log="${build}/gui-smoke-rooms-start.log"
	local pick
	local wanted
	for pick in none near far
	do
		wanted='scrolled to 0 of [1-9][0-9]*, strayed [0-9]{1,2}$'
		if [[ "${pick}" == far ]]
		then
			wanted='scrolled to [1-9][0-9]+ of [1-9]'
		fi
		tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
			XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
			XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1000x630 LATTICE_GUI_SMOKE_ROOMS=start \
			LATTICE_GUI_SMOKE_PICK="${pick}" \
			LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-rooms-start.png")" \
			"${build}/lattice" --demo --backend gtk > "${start_log}" 2>&1 || { tail -20 "${start_log}" >&2; exit 1; }
		if ! grep -qE "^gui-smoke: after rooms streamed in, the room list is ${wanted}" "${start_log}"
		then
			grep '^gui-smoke:' "${start_log}" >&2
			echo "gui-smoke: rooms arriving moved the room list (picked: ${pick})" >&2
			exit 1
		fi
		grep '^gui-smoke: after rooms streamed in' "${start_log}"
	done

	# groups: a group of the user's ("Work", Matrix HQ in it) gets its
	# header in its place, and a room's menu offers every other group;
	# People collapsed is a row over the next header (its rooms gone from
	# the list), Low priority collapsed sits in the footer; a room dropped
	# on Favourites moves (Rooms keeps Game night, so its header stays), one dropped on
	# the wrong kind of group (no direct chat on People) does not
	local groups_log="${build}/gui-smoke-groups.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x900 LATTICE_GUI_SMOKE_GROUPS=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-groups.png")" \
		"${build}/lattice" --demo --backend gtk > "${groups_log}" 2>&1 || { tail -20 "${groups_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: group headers: Invites, Favourites, People, Work, Rooms$' "${groups_log}" ||
		! grep -q "^gui-smoke: Matrix HQ's menu moves it to: Favourites, Low priority, No group, New group" "${groups_log}" ||
		! grep -q '^gui-smoke: footer: Low priority; Alice listed: no$' "${groups_log}" ||
		! grep -q '^gui-smoke: after the drops, Design sync is in m.favourite and Weekend plans in m.favourite$' "${groups_log}"
	then
		grep '^gui-smoke:' "${groups_log}" >&2
		echo 'gui-smoke: the room list does not show its groups as it should' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (group headers|Matrix HQ|footer|after the drops)' "${groups_log}"

	# zoom: Ctrl+= twice is 120 %: text, icons and avatars scale with it
	local zoom_log="${build}/gui-smoke-zoom.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1100x720 LATTICE_GUI_SMOKE_ZOOM=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-zoom.png")" \
		"${build}/lattice" --demo --backend gtk > "${zoom_log}" 2>&1 || { tail -20 "${zoom_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: zoom 120 %, text at 1.20 times the desktop'"'"'s, room avatars 48 px$' "${zoom_log}" ||
		! grep -q '^gui-smoke: zoom toast: Zoom 120 %$' "${zoom_log}"
	then
		grep '^gui-smoke:' "${zoom_log}" >&2
		echo 'gui-smoke: Ctrl+= does not zoom the window' >&2
		exit 1
	fi
	grep '^gui-smoke: zoom' "${zoom_log}"
	# custom emoji too (20, 18 and ui.emoji_preview_size 96 at 100 %)
	if ! grep -q '^gui-smoke: a custom emoji is 24 px in a message, 22 px in a reaction, 115 px on hovering$' "${zoom_log}"
	then
		grep '^gui-smoke:' "${zoom_log}" >&2
		echo 'gui-smoke: custom emoji do not follow the zoom, or hovering does not show one larger' >&2
		exit 1
	fi
	grep '^gui-smoke: a custom emoji' "${zoom_log}"
	if ! grep -qx 'gui-smoke: hovering says: Bob Martin reacted with :party:' "${zoom_log}"
	then
		grep '^gui-smoke: hovering' "${zoom_log}" >&2
		echo 'gui-smoke: hovering over a reaction does not say who reacted with what' >&2
		exit 1
	fi

	# tiles: Alice and Matrix HQ open beside the showcase, Alice again only
	# takes the focus, the grid puts the window's buttons on the top-right
	# pane, closing Matrix HQ keeps the focus on Alice (a 1920x1080
	# screen: three panes fit side by side)
	local tiles_log="${build}/gui-smoke-tiles.log"
	tools/lattice-headless.sh --size 1920x1080 env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1920x1080 LATTICE_GUI_SMOKE_TILES=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-tiles.png")" \
		"${build}/lattice" --demo --backend gtk > "${tiles_log}" 2>&1 || { tail -20 "${tiles_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: panes !lattice-dev:lattice.demo, \*!dm-alice:lattice.demo, !hq:matrix.org; window buttons on pane 1$' "${tiles_log}" ||
		! grep -q '^gui-smoke: after closing one, panes !lattice-dev:lattice.demo, \*!dm-alice:lattice.demo$' "${tiles_log}"
	then
		grep '^gui-smoke:' "${tiles_log}" >&2
		echo 'gui-smoke: rooms side by side do not tile as they should' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (panes|after closing)' "${tiles_log}"
	# the same on a 1280x720 screen: only the panes that fit open in the
	# layout (a room that does not fit opens in the focused pane), and
	# closing one is clean (0.35.1 touched the closed pane's toolbar after
	# its widgets were gone: a Gtk-CRITICAL)
	tools/lattice-headless.sh --size 1280x720 env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x720 LATTICE_GUI_SMOKE_TILES=1 \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-tiles-720p.png")" \
		"${build}/lattice" --demo --backend gtk > "${tiles_log}" 2>&1 || { tail -20 "${tiles_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: after closing one, panes ' "${tiles_log}" ||
		grep -E 'exceeds|Gtk-WARNING|Adwaita-WARNING|Gtk-CRITICAL' "${tiles_log}" >&2
	then
		grep '^gui-smoke:' "${tiles_log}" >&2
		echo 'gui-smoke: rooms side by side on 1280x720: a size warning or a critical' >&2
		exit 1
	fi
	grep -E '^gui-smoke: panes' "${tiles_log}" | sed 's/^gui-smoke: /gui-smoke: 1280x720: /'

	# a call in the second pane, and the pane closes while it goes on
	tools/lattice-headless.sh --size 1920x1080 env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1920x1080 LATTICE_GUI_SMOKE_TILES=call \
		LATTICE_SCREENSHOT_WAIT_MS=3000 LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-tiles-call.png")" \
		"${build}/lattice" --demo --backend gtk > "${tiles_log}" 2>&1 || { tail -20 "${tiles_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: the second pane shows call$' "${tiles_log}" ||
		! grep -q '^gui-smoke: after closing a pane with a call, panes \*!lattice-dev:lattice.demo$' "${tiles_log}" ||
		grep -E 'CRITICAL|Gtk-WARNING' "${tiles_log}" >&2
	then
		grep '^gui-smoke:' "${tiles_log}" >&2
		echo 'gui-smoke: a pane with a call does not close cleanly' >&2
		exit 1
	fi
	echo 'gui-smoke: a pane with a call closes cleanly'

	# a video link in the chat: its thumbnail shows before Play (the demo's
	# colour bars, no network); the demo's test stream plays inline and its
	# frames reach the picture (yt-dlp is not run in the demo); a second
	# later another quality is picked in the bar, which keeps playing
	# without the bar being rebuilt (rebuilding it from inside its own
	# drop-down's click destroyed the popover under GTK: a crash)
	local video_log="${build}/gui-smoke-video.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_SCREENSHOT_VIDEO=1 \
		LATTICE_GUI_SMOKE_VIDEO_QUALITY=1 LATTICE_SCREENSHOT_WAIT_MS=4000 \
		LATTICE_SCREENSHOT_ROOM='!weekend:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-video.png")" \
		"${build}/lattice" --demo --backend gtk > "${video_log}" 2>&1 || { tail -20 "${video_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: before play: thumbnails 1 of 1$' "${video_log}" ||
		! grep -q '^gui-smoke: quality picked: 360p$' "${video_log}" ||
		! grep -q '^gui-smoke: at the screenshot, videos 1, playing 1, frames yes, bar kept yes$' "${video_log}"
	then
		grep '^gui-smoke:' "${video_log}" >&2
		echo 'gui-smoke: a video link does not play in the chat' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (before play|quality picked|at the screenshot)' "${video_log}"

	# the demo's link asks to start at 0:12 (&t=12): it plays from there,
	# picture and sound, not from the beginning
	local start_log="${build}/gui-smoke-video-start.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_SCREENSHOT_VIDEO=1 \
		LATTICE_GUI_SMOKE_VIDEO_START=1 LATTICE_SCREENSHOT_WAIT_MS=3000 \
		LATTICE_SCREENSHOT_ROOM='!weekend:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-video-start.png")" \
		"${build}/lattice" --demo --backend gtk > "${start_log}" 2>&1 || { tail -20 "${start_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: at the screenshot, videos 1, playing 1, frames yes.* at 1[2-6]\.[0-9] s of [0-9.]+ s, frame at 1[2-6]\.[0-9] s, sound at 1[2-6]\.[0-9] s, error none' "${start_log}"
	then
		grep '^gui-smoke:' "${start_log}" >&2
		echo 'gui-smoke: a video link with ?t= does not start there' >&2
		exit 1
	fi
	grep -E '^gui-smoke: at the screenshot' "${start_log}"

	# a video file sent to the room (the demo's AVI in Alice's chat) plays
	# in its card like a link: downloaded into memory, frames reach the
	# picture; F goes fullscreen and back, the bar's pop-out and back
	local upload_log="${build}/gui-smoke-video-upload.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_SCREENSHOT_VIDEO=upload \
		LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN=f,f,popout,inline LATTICE_SCREENSHOT_WAIT_MS=11000 \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-video-upload.png")" \
		"${build}/lattice" --demo --backend gtk > "${upload_log}" 2>&1 || { tail -20 "${upload_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: after f: videos 1, playing ., frames yes; .*error none, in fullscreen$' "${upload_log}" ||
		! grep -qE '^gui-smoke: after f: videos 1, playing ., frames yes; .*error none, in inline$' "${upload_log}" ||
		! grep -qE '^gui-smoke: after popout: .*frames yes; .*error none, in popout$' "${upload_log}" ||
		! grep -qE '^gui-smoke: after inline: .*frames yes; .*error none, in inline$' "${upload_log}"
	then
		grep '^gui-smoke:' "${upload_log}" >&2
		echo 'gui-smoke: a video file does not play in its card, fullscreen or popped out' >&2
		exit 1
	fi
	grep -E '^gui-smoke: after ' "${upload_log}" | sed -E 's/; state.*(in [a-z]+)$/, \1/; s/^gui-smoke: /gui-smoke: video file: /'

	# a message's actions: your own message highlighted shows the toolbar
	# (react, reply, thread, edit, pin, options); its right-click menu has
	# every action and the "Copy text as" page; Markdown and org reach the
	# clipboard; Pin pins it (Unpin then, in the menu and the toolbar); the
	# toolbar hides with another message under the pointer (it crashed)
	local actions_log="${build}/gui-smoke-message-actions.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_MESSAGE_ACTIONS=1 \
		LATTICE_SCREENSHOT_WAIT_MS=6000 LATTICE_SCREENSHOT_ROOM='!lattice-dev:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-message-actions.png")" \
		"${build}/lattice" --demo --backend gtk > "${actions_log}" 2>&1 || { tail -20 "${actions_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: toolbar shown: react, reply, thread, edit, pin, options$' "${actions_log}" ||
		! grep -q '^gui-smoke: menu: react, reply, thread, edit, pin, forward, share, copy-page, source, remove, main-page, copy-plain, copy-markdown, copy-org$' "${actions_log}" ||
		! grep -qF 'gui-smoke: copied as Markdown: Looks great' "${actions_log}" ||
		! grep -qF '[Alice Chen](https://matrix.to/#/@alice:lattice.demo)' "${actions_log}" ||
		! grep -qF '[[https://matrix.to/#/@alice:lattice.demo][Alice Chen]]' "${actions_log}" ||
		! grep -q '^gui-smoke: pin offered: yes$' "${actions_log}" ||
		! grep -q '^gui-smoke: toolbar after pinning shown: react, reply, thread, edit, unpin, options$' "${actions_log}" ||
		! grep -q '^gui-smoke: toolbar hidden with another message under the pointer: told, hidden, buttons kept$' "${actions_log}"
	then
		grep '^gui-smoke:' "${actions_log}" >&2
		echo 'gui-smoke: a message'"'"'s toolbar or menu is not as it should be' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (toolbar|menu|copied|pin)' "${actions_log}"

	# the toolbar sits on the row hovered: every message in view, top to
	# bottom (a measurement once counted the last placement's margin, and
	# each lower row's toolbar landed higher up)
	local place_log="${build}/gui-smoke-toolbar-place.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_TOOLBAR_PLACE=1 \
		LATTICE_SCREENSHOT_WAIT_MS=1500 LATTICE_SCREENSHOT_ROOM='!lattice-dev:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-toolbar-place.png")" \
		"${build}/lattice" --demo --backend gtk > "${place_log}" 2>&1 || { tail -20 "${place_log}" >&2; exit 1; }
	if grep -q ': OFF$' "${place_log}" || ! grep -qE '^gui-smoke: toolbar on its row: ([3-9]|[1-9][0-9]) of \1$' "${place_log}"
	then
		grep '^gui-smoke:' "${place_log}" >&2
		echo 'gui-smoke: the toolbar is not on the message hovered' >&2
		exit 1
	fi
	grep '^gui-smoke: toolbar on its row' "${place_log}"

	# an audio file plays in its card (no dialog): it loads and plays, a
	# seek to 12 s lands there, pop out keeps it playing in a window (from
	# where it was: never back to the start or a default)
	local audio_log="${build}/gui-smoke-audio.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_AUDIO=1 \
		LATTICE_SCREENSHOT_WAIT_MS=8000 LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-audio.png")" \
		"${build}/lattice" --demo --backend gtk > "${audio_log}" 2>&1 || { tail -20 "${audio_log}" >&2; exit 1; }
	local audio_after_seek audio_after_pop
	audio_after_seek="$(grep '^gui-smoke: audio then:' "${audio_log}" | sed -n 2p | sed -E 's/.* at ([0-9]+) s .*/\1/')"
	audio_after_pop="$(grep '^gui-smoke: audio then:' "${audio_log}" | sed -n 3p | sed -E 's/.* at ([0-9]+) s .*/\1/')"
	if ! grep -q '^gui-smoke: audio then: card yes, loaded yes, playing yes, .* seekable yes, window no$' "${audio_log}" ||
		! grep -q '^gui-smoke: audio then: card yes, loaded yes, playing yes, .* window yes$' "${audio_log}" ||
		[[ -z "${audio_after_seek}" || "${audio_after_seek}" -lt 12 || -z "${audio_after_pop}" ||
			"${audio_after_pop}" -lt "${audio_after_seek}" ]]
	then
		grep '^gui-smoke:' "${audio_log}" >&2
		echo 'gui-smoke: the audio card did not play, seek or pop out as it should' >&2
		exit 1
	fi
	grep '^gui-smoke: audio' "${audio_log}"

	# what another app shares (on Android): a room is asked for, as the one
	# it named is not in the list; the link goes into the composer, unsent
	local share_log="${build}/gui-smoke-share.log"
	local share_home="${home}/share"

	# a phone: no window buttons, and the settings a new user has
	mkdir -p "${share_home}/.config/gtk-4.0"
	printf '[Settings]\ngtk-decoration-layout=:\n' > "${share_home}/.config/gtk-4.0/settings.ini"
	tools/lattice-headless.sh --size 412x900 env HOME="${share_home}" XDG_CONFIG_HOME="${share_home}/.config" \
		XDG_DATA_HOME="${share_home}/.local/share" XDG_STATE_HOME="${share_home}/.local/state" \
		XDG_CACHE_HOME="${share_home}/.cache" LATTICE_SCREENSHOT_SIZE=412x880 LATTICE_SCREENSHOT_WAIT_MS=4000 \
		LATTICE_GUI_SMOKE_SHARE=pick LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-share.png")" \
		"${build}/lattice" --demo --backend gtk > "${share_log}" 2>&1 || { tail -20 "${share_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: share: [1-9][0-9]* rooms to choose from$' "${share_log}" ||
		! grep -qE '^gui-smoke: share: room ![^ ]*, composer "https://example.org/shared"$' "${share_log}" ||
		grep -E 'CRITICAL|WARNING' "${share_log}" >&2
	then
		tail -20 "${share_log}" >&2
		echo "gui-smoke: share: the link is not in the composer of the room that was picked (${share_log})" >&2
		exit 1
	fi
	grep '^gui-smoke: share: room' "${share_log}"

	# a 1280x720 screen: nothing asks for more than it has.  The threads
	# pane beside a room with a video card (0.35.1: "GtkStack exceeds
	# AdwApplicationWindow width: requested 1379 px, 1280 px available"),
	# a video playing in a thread's room, rooms side by side; with 125 %
	# text too.  Any size warning from GTK or Adwaita fails it.
	local small_log="${build}/gui-smoke-720p.log"
	local small
	for small in \
		"LATTICE_GUI_SMOKE_KEYS=SPC r t|LATTICE_GUI_SMOKE_TYPING=0|LATTICE_SCREENSHOT_ROOM=!weekend:lattice.demo" \
		"LATTICE_SCREENSHOT_THREADS=1|LATTICE_GUI_SMOKE_WIDTHS=1" \
		"LATTICE_SCREENSHOT_VIDEO=1" \
		"LATTICE_GUI_SMOKE_TILES=1" \
		"LATTICE_SCREENSHOT_THREADS=1|GDK_DPI_SCALE=1.25"
	do
		local small_env=()

		IFS='|' read -r -a small_env <<< "${small}"
		tools/lattice-headless.sh --size 1280x720 env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
			XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
			XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x720 LATTICE_SCREENSHOT_WAIT_MS=3500 \
			"${small_env[@]}" LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-720p.png")" \
			"${build}/lattice" --demo --backend gtk > "${small_log}" 2>&1 || { tail -20 "${small_log}" >&2; exit 1; }
		if grep -E 'exceeds|Gtk-WARNING|Adwaita-WARNING|Gtk-CRITICAL' "${small_log}" >&2
		then
			echo "gui-smoke: 1280x720 (${small}): GTK or Adwaita warned about sizes" >&2
			exit 1
		fi
	done
	grep '^gui-smoke: widths:' "${small_log}" || true
	echo 'gui-smoke: 1280x720: threads beside a video room, a playing video, panes side by side, 125 % text: no size warnings'

	# a phone (make ANDROID=1): 360 px, and no window buttons in the
	# header.  The welcome page, the showcase room with its polls, a
	# failed message and the live bar, a direct chat with media, a thread
	local phone_home="${build}/gui-smoke-phone-home"
	local phone_log="${build}/gui-smoke-phone.log"
	local phone
	mkdir -p "${phone_home}/.config/gtk-4.0"
	printf '[Settings]\ngtk-decoration-layout=:\n' > "${phone_home}/.config/gtk-4.0/settings.ini"
	for phone in \
		"--standalone" \
		"--demo|LATTICE_SCREENSHOT_ROOM=!lattice-dev:lattice.demo" \
		"--demo|LATTICE_SCREENSHOT_ROOM=!dm-alice:lattice.demo" \
		"--demo|LATTICE_SCREENSHOT_THREADS=1"
	do
		local phone_env=()

		IFS='|' read -r -a phone_env <<< "${phone}"
		tools/lattice-headless.sh env HOME="${phone_home}" XDG_CONFIG_HOME="${phone_home}/.config" \
			XDG_DATA_HOME="${phone_home}/.local/share" XDG_STATE_HOME="${phone_home}/.local/state" \
			XDG_CACHE_HOME="${phone_home}/.cache" LATTICE_SCREENSHOT_SIZE=360x780 LATTICE_SCREENSHOT_WAIT_MS=2500 \
			"${phone_env[@]:1}" LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-phone.png")" \
			"${build}/lattice" "${phone_env[0]}" --backend gtk > "${phone_log}" 2>&1 || { tail -20 "${phone_log}" >&2; exit 1; }
		if grep -E 'exceeds|Gtk-WARNING|Adwaita-WARNING|Gtk-CRITICAL' "${phone_log}" >&2
		then
			echo "gui-smoke: 360x780 (${phone}): wider than a phone" >&2
			exit 1
		fi
	done
	echo 'gui-smoke: 360x780: the welcome page, the showcase room, a direct chat with media and a thread fit a phone'

	fit_phone "${build}"
	touch_check "${build}"

	# pinned messages: the showcase's banner shows the newest of its two
	# pins; a click jumps there and shows the next; the list has both
	local pinned_log="${build}/gui-smoke-pinned.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_PINNED=1 \
		LATTICE_SCREENSHOT_WAIT_MS=2500 LATTICE_SCREENSHOT_ROOM='!lattice-dev:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-pinned.png")" \
		"${build}/lattice" --demo --backend gtk > "${pinned_log}" 2>&1 || { tail -20 "${pinned_log}" >&2; exit 1; }
	if ! grep -q '^gui-smoke: pinned banner shown: Pinned message 1 of 2 | Alice Chen: File · lattice-0.2.0.tar.xz$' "${pinned_log}" ||
		! grep -q '^gui-smoke: after a click, pinned banner shown: Pinned message 2 of 2 | Alice Chen: Evening all!' "${pinned_log}" ||
		! grep -q '^gui-smoke: pinned list: 2$' "${pinned_log}"
	then
		grep '^gui-smoke:' "${pinned_log}" >&2
		echo 'gui-smoke: the pinned messages banner or list is not as it should be' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (pinned|after a click)' "${pinned_log}"

	# the position slider: a jump forward (60 s) and one back (20 s) land
	# there, and the picture goes with the sound (the last frame shown is
	# from where the sound is, not where the video was before the jump)
	local seek_log="${build}/gui-smoke-video-seek.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_SCREENSHOT_VIDEO=1 \
		LATTICE_GUI_SMOKE_VIDEO_SEEK=60,20 LATTICE_GUI_SMOKE_VIDEO_SEEK_GAP_MS=2000 LATTICE_SCREENSHOT_WAIT_MS=5000 \
		LATTICE_SCREENSHOT_ROOM='!weekend:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-video-seek.png")" \
		"${build}/lattice" --demo --backend gtk > "${seek_log}" 2>&1 || { tail -20 "${seek_log}" >&2; exit 1; }
	if ! grep -qE '^gui-smoke: after the jump to 60 s: videos 1, playing 1, frames yes; .* at 6[0-3]\.[0-9] s of .*, frame at 6[0-3]\.[0-9] s, sound at 6[0-3]\.[0-9] s, error none$' "${seek_log}" ||
		! grep -qE '^gui-smoke: at the screenshot, videos 1, playing 1, frames yes; .* at 2[0-3]\.[0-9] s of .*, frame at 2[0-3]\.[0-9] s, sound at 2[0-3]\.[0-9] s, error none$' "${seek_log}"
	then
		grep '^gui-smoke:' "${seek_log}" >&2
		echo 'gui-smoke: a video does not seek (or its picture does not follow its sound)' >&2
		exit 1
	fi
	grep -E '^gui-smoke: (seeked|after the jump|at the screenshot)' "${seek_log}"
	# fullscreen and back by double clicks (and from the pop-out): playing
	# stays playing, paused stays paused, the position only moves forward;
	# a single click still plays or pauses (#458: a double click paused on
	# the way in and played on the way out)
	local full_log="${build}/gui-smoke-video-fullscreen.log"
	tools/lattice-headless.sh env HOME="${home}" XDG_CONFIG_HOME="${home}/.config" \
		XDG_DATA_HOME="${home}/.local/share" XDG_STATE_HOME="${home}/.local/state" \
		XDG_CACHE_HOME="${home}/.cache" LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_SCREENSHOT_VIDEO=1 \
		LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN=dbl,dbl,dbl,dbl,popout,dbl,dbl,inline,pause,dbl,dbl,click,click \
		LATTICE_SCREENSHOT_WAIT_MS=24000 LATTICE_SCREENSHOT_ROOM='!weekend:lattice.demo' \
		LATTICE_SCREENSHOT="$(realpath -m "${build}/gui-smoke-video-fullscreen.png")" \
		"${build}/lattice" --demo --backend gtk > "${full_log}" 2>&1 || { tail -20 "${full_log}" >&2; exit 1; }
	if ! awk '
		/^gui-smoke: after / {
			step = $3; sub(":", "", step)
			playing = $0; sub(/.*playing /, "", playing); sub(/,.*/, "", playing)
			at = $0; sub(/.*, at /, "", at); sub(/ s.*/, "", at)
			where = $0; sub(/.*, in /, "", where)
			n++
			if (at + 0 < last - 0.05) { print "went back from " last " to " at " after " step; bad = 1 }
			last = at + 0
			if (n <= 8 && playing != 1) { print "paused after " step " (step " n ")"; bad = 1 }
			if (n >= 9 && n <= 11 && playing != 0) { print "played after " step " (step " n ")"; bad = 1 }
			if (n == 12 && playing != 1) { print "a click did not play"; bad = 1 }
			if (n == 13 && playing != 0) { print "a click did not pause"; bad = 1 }
			if ((n == 1 || n == 3 || n == 6 || n == 10) && where != "fullscreen") { print "not fullscreen after step " n; bad = 1 }
			if (n == 7 && where != "popout") { print "not back in the pop-out"; bad = 1 }
		}
		END { if (n != 13) { print n " of 13 steps reported"; bad = 1 } exit bad }' "${full_log}"
	then
		grep '^gui-smoke: after ' "${full_log}" >&2
		echo 'gui-smoke: going fullscreen and back changed playing or paused, or went back in the video' >&2
		exit 1
	fi
	echo 'gui-smoke: video fullscreen by double clicks, from the pop-out too: kept playing (or paused), never went back'
	echo "gui-smoke: passed (${out}, ${call_out}, ${pip_out}, ${send_out}, ${caption_out})"
}

main "$@"
