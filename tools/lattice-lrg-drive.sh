#!/usr/bin/env bash
# lattice-lrg-drive.sh - click and type through the libregnum frontend's demo, headless
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-lrg-drive.sh <build dir>
#
# Runs `lattice --lrg --demo` in scratch HOMEs under
# tools/lattice-headless.sh (never the real display), one run a subject and
# all of them side by side, and acts as a person would: the script's clicks,
# typing and wheel are the frames' input (clients/lrg/lattice-lrg-script.c
# lists the words).  Each run checks what the window then shows, and saves
# <build dir>/lrg-drive-<subject>.png.
#
#   mouse    rooms and spaces by click, the room filter, scrolling back
#   compose  a message written and sent, a draft kept in the room it was for
#   scenes   scenes of one's own: a shader file, saved again while it shows,
#            with a mistake in it, and mended
#   panes    two rooms and the dashboard beside each other, every layout
#   work     the query pane with a chart, a room's files, a widget, the GIF wall
#   call     a video call on the demo: shared screen, muted, from another room, hung up
#   video    a video file played, and paused when it is not on screen
#   games    a chess piece picked up, a new game looked at
#   ai       a draft put another way by a stand-in model
#   zoom     made larger from the keyboard, and rooms clicked where they are then
#   hands-*  a real keyboard and pointer (tests/gi/real-input.py), which the
#            others put in past the window library: quick typing, a room
#            clicked, the scrollbar let go, copying and pasting, doom's modes
#   frame-*  the same hands on the window's own title bar and edges
#   keys     doom keys: M-x, choosing a scene, the next one, the room prompt
#
# Fails when any check fails, GLib logs a warning or the picture is empty.
#
# Example (what `make LRG_BACKEND=1 lrg-drive` runs):
#   tools/lattice-lrg-drive.sh build/release

set -euo pipefail

# Where things are in the demo's 1272x772 window, without a title bar of its
# own (ui.window_buttons: hide); the frame-* runs are those with one
readonly ALICE='click:230,375'
readonly DEV='click:230,225'
readonly HOME_SPACE='click:43,44'
readonly FIRST_SPACE='click:43,98'
readonly FILTER='click:230,43'
readonly ENTRY='click:700,725'
readonly INFO_BUTTON='click:1176,41'
readonly INFO_PEOPLE='click:1042,420'
readonly INFO_CLOSE='click:1234,36'
readonly SEND_BUTTON='click:1226,725'
readonly EMOJI_BUTTON='click:1116,725'
readonly STICKER_BUTTON='click:1150,725'
# the same rooms at 120 %
readonly ALICE_120='click:276,450'
readonly DEV_120='click:276,270'

# Typed faster than the window draws
readonly QUICK='the_quick_brown_fox_jumps_over_the_lazy_dog_and_types_on_and_on'

# A picture with fewer colours than this has no interface in it
readonly MIN_COLOURS=300

cleanup () {
	if [[ -n "${home:-}" && -d "${home}" ]]
	then
		rm -rf -- "${home}"
	fi
}

# write_scene <home> <scale> <colour expression>:
# A scene with a shader file of its own, written as an editor does.
write_scene () {
	local dir="${1}/.config/lattice/scenes"

	mkdir -p "${dir}"
	printf 'vec4 own_mix(LrgEffect fx,float t){return mix(fx.color1,fx.color2,t);}\nvec4 lrg_effect(LrgEffect fx){return own_mix(fx,%s);}\n' \
		"${3}" > "${dir}/own.glsl.new"
	printf 'name: My own\nextends: holographic\nbackground:\n  effect: own.glsl\n  scale: %s\n' "${2}" > "${dir}/own.yaml.new"
	mv -- "${dir}/own.glsl.new" "${dir}/own.glsl"
	mv -- "${dir}/own.yaml.new" "${dir}/own.yaml"
}

# edit_scene <home> <log>:
# Saves the scene again as the run asks for it, one version after another.
edit_scene () {
	local step
	local i
	local -a seen=('background=lattice-own' 'scale=2' 'background=lattice-nebula')
	local -a colour=('0.5+0.5*sin(fx.uv.x*20.0)' 'no_such_thing' 'fx.uv.y')

	for (( step = 0; step < 3; step++ ))
	do
		for (( i = 0; i < 300; i++ ))
		do
			grep -q "^lrg-smoke: ${seen[step]}$" "${2}" 2> /dev/null && break
			sleep 0.1
		done
		write_scene "${1}" "$(( step + 2 ))" "${colour[step]}"
	done
}

# drive <build dir> <subject> <keymap> <words> [<real input>]:
# One run; its log is <build dir>/lrg-drive-<subject>.log.
drive () {
	if [[ $# -ne 4 && $# -ne 5 ]]
	then
		echo 'drive() requires 4 or 5 positional arguments'
		echo 'drive <build dir> <subject> <keymap> <words> [<real input>]'
		exit 1
	fi

	local build="${1}"
	local subject="${2}"
	local mine="${home}/${subject}"
	local log="${build}/lrg-drive-${subject}.log"
	local out="${build}/lrg-drive-${subject}.png"
	local colours
	local size=1272x772
	local display=1272x772
	local buttons=hide
	if [[ "${subject}" == frame-* ]]
	then
		# a window that is not maximized, in the middle of the display
		size=1100x700
		display=1280x800
		buttons=show
	fi
	local -a command=("${build}/lattice" --lrg --demo)
	local -a debug=()
	local rc=0

	rm -f -- "${out}"
	mkdir -p "${mine}/.config/lattice"
	"${build}/lattice" --generate-yaml-config \
		| sed -e "s/^  keymap: none\$/  keymap: ${3}/" -e "s/^  window_buttons: auto\$/  window_buttons: ${buttons}/" \
		> "${mine}/.config/lattice/config.yaml"
	if [[ "${subject}" == ai ]]
	then
		sed -i '/^ai:/,/^[a-z]/s/^  enabled: false/  enabled: true/' "${mine}/.config/lattice/config.yaml"
	fi
	# what the window tells the desktop is looked at below
	if [[ "${subject}" == keys ]]
	then
		debug=(WAYLAND_DEBUG=client)
	fi
	# with steps for real hands, they start the program
	if [[ -n "${5:-}" ]]
	then
		command=(python3 -I tests/gi/real-input.py "${5}" -- "${command[@]}")
	fi
	tools/lattice-headless.sh --size "${display}" env HOME="${mine}" XDG_CONFIG_HOME="${mine}/.config" \
		XDG_DATA_HOME="${mine}/.local/share" XDG_STATE_HOME="${mine}/.local/state" \
		XDG_CACHE_HOME="${mine}/.cache" LATTICE_SCREENSHOT_SIZE="${size}" \
		REAL_INPUT_AT="$(( (${display%x*} - ${size%x*}) / 2 )),$(( (${display#*x} - ${size#*x}) / 2 ))" \
		LATTICE_GUI_SMOKE_KEYS="${4}" LATTICE_SCREENSHOT="$(realpath -m "${out}")" \
		"${debug[@]}" "${command[@]}" > "${log}" 2>&1 || rc=$?
	# whose window it is: the name of its desktop entry, or the dock does not know it
	if [[ "${subject}" == keys ]]
	then
		if ! grep -qF 'set_app_id("org.lattice.Client.lrg2d")' "${log}" || [[ ! -f data/org.lattice.Client.lrg2d.desktop.in ]]
		then
			echo "lrg-drive: the window does not name its desktop entry" >&2
			rc=1
		fi
		sed -i '/^\[ *[0-9:.]*\]/d' "${log}"
	fi
	# the scenes run makes a mistake on purpose, and must be told about it
	if [[ "${subject}" == scenes ]]
	then
		grep -q 'scene own: the effect does not compile' "${log}" && grep -q 'SHADER: .*no_such_thing' "${log}" || rc=1
		sed -i '/scene own: the effect does not compile\|SHADER: /d' "${log}"
	fi
	if (( rc != 0 )) || [[ ! -s "${out}" ]] || grep -qE 'CRITICAL|WARNING' "${log}"
	then
		sed "s/^/lrg-drive: ${subject}: /" "${log}" >&2
		echo "lrg-drive: ${subject} failed; see ${out}" >&2
		return 1
	fi
	# a window can answer every question and still show nothing
	colours="$(sed -n 's/^lrg-picture: \([0-9]*\) colours$/\1/p' "${log}")"
	if (( ${colours:-0} < MIN_COLOURS ))
	then
		echo "lrg-drive: ${subject}: the window is empty (${colours:-0} colours); see ${out}" >&2
		return 1
	fi
	echo "lrg-drive: ${subject}: $(grep -c '^lrg-smoke:' "${log}") checks"
}

main () {
	if [[ $# -ne 1 ]]
	then
		echo 'lattice-lrg-drive.sh requires a build directory'
		echo 'lattice-lrg-drive.sh <build dir>'
		exit 2
	fi

	local build="${1}"
	local -a pids=()
	local pid
	local failed=0
	local room='expect:room=!dm-alice:lattice.demo'

	home="$(realpath -m "${build}/lrg-drive-home")"
	trap cleanup EXIT
	rm -rf -- "${home}"
	mkdir -p "${home}"

	drive "${build}" mouse none \
		"${ALICE} wait:300 ${room} expect:thread=no wheel:800,400,5 wait:300 ${DEV} wait:300 expect:room=!lattice-dev:lattice.demo expect:rows=10 ${FIRST_SPACE} wait:400 ${HOME_SPACE} wait:400 ${FILTER} wait:100 type:alice wait:300 press:Return wait:300 ${room}" &
	pids+=($!)
	drive "${build}" compose none \
		"${ALICE} wait:300 ${room} ${ENTRY} type:Sent_with_the_keyboard press:Return await:message=keyboard expect:draft= type:Sent_with_the_mouse wait:100 ${SEND_BUTTON} await:message=mouse expect:draft= type:kept_for_later wait:100 ${DEV} wait:400 expect:draft= ${ALICE} wait:400 ${room} expect:draft=kept_for_later" &
	pids+=($!)
	drive "${build}" keys doom \
		"${DEV} wait:200 ESC M-x await:prompt=M-x n e x t - s c e n e RET await:scene=holographic M-x s w i t c h - s c e n e RET await:matches=4 a u r o r a RET await:scene=aurora C-x b await:prompt=Switch_to_room: a l i c e await:matches=1 RET wait:300 ${room}" &
	pids+=($!)
	drive "${build}" zoom emacs \
		"${DEV} wait:200 M-x z o o m - i n RET wait:200 M-x z o o m - i n RET wait:600 ${ALICE_120} wait:300 ${room} ${DEV_120} wait:300 expect:room=!lattice-dev:lattice.demo ${ALICE_120} wait:600 ${room}" &
	pids+=($!)
	drive "${build}" hands-type none "await:rows=5 await:draft=${QUICK} expect:drag=none" \
		"click:700,725 wait:200 type:${QUICK}" &
	pids+=($!)
	drive "${build}" hands-room none "await:rows=5 await:room=!dm-alice:lattice.demo wait:2500 expect:drag=none" \
		"${ALICE} wait:300 move:600,500 move:300,200" &
	pids+=($!)
	# pressed where the bar's handle is while the list still glides and when it
	# has stopped (548-694, then 491-637): beside it, a press turns a page
	drive "${build}" hands-scroll none "await:rows=5 await:newest=no wait:3500 expect:newest=no" \
		"move:800,400 wheel:3 wait:300 drag:1254,560,1254,300 wait:200 move:1200,740 move:1200,300 move:1200,740" &
	pids+=($!)
	# the title bar: the window carried off, made smaller, maximized
	drive "${build}" frame-move none "await:rows=5 expect:bar=yes await:room=!dm-alice:lattice.demo expect:drag=none" \
		"wait:500 move:500,15 wait:300 drag:500,15,560,45 wait:400 click:290,430" &
	pids+=($!)
	# the keyboard stays where it was when the window is moved: in the entry, and in a prompt
	drive "${build}" frame-focus emacs "await:rows=5 await:draft=before_after await:prompt=M-x wait:1500 expect:prompt=M-x" \
		"wait:500 click:640,640 wait:300 type:before_ wait:200 move:500,15 wait:300 drag:500,15,540,35 wait:300 type:after wait:300 chord:Alt,x wait:400 move:500,15 wait:200 drag:500,15,480,25" &
	pids+=($!)
	drive "${build}" frame-size none "await:rows=5 expect:size=1100x700 await:size=1020x640" \
		"wait:500 move:1096,696 wait:400 drag:1096,696,1016,636 wait:300" &
	pids+=($!)
	drive "${build}" frame-maximize none "await:rows=5 expect:maximized=no await:maximized=yes await:size=1280x800" \
		"wait:500 move:500,15 wait:300 double:500,15" &
	pids+=($!)
	# the room info: by the header's button, an entry of it, and its cross
	drive "${build}" hands-info none "await:rows=5 expect:info=no await:info=yes await:form=room press:Escape await:form=none await:info=no" \
		"${INFO_BUTTON} wait:900 ${INFO_PEOPLE} wait:2500 ${INFO_CLOSE}" &
	pids+=($!)
	# copied and pasted: what is selected by itself, then once more behind it
	drive "${build}" hands-paste none "await:rows=5 await:draft=twicetwice." \
		"click:700,725 wait:200 type:twice wait:200 chord:Control,a wait:200 chord:Control,c wait:300 chord:Control,v wait:300 chord:Control,v type:." &
	pids+=($!)
	drive "${build}" hands-doom doom "await:rows=5 await:draft=hello_there await:room=!dm-alice:lattice.demo" \
		"click:700,725 wait:200 type:hello_there wait:1000 key:Escape wait:200 key:space wait:100 key:b wait:100 key:b wait:300 type:alice wait:300 key:Return" &
	pids+=($!)
	# pictures that move, the viewer, the menu and the pickers, in a real window
	drive "${build}" pictures none \
		"${ALICE} wait:600 ${room} await:playing=yes click:560,430 await:open=viewer wait:400 wheel:640,420,3 wait:200 press:Escape await:open=none rclick:560,430 await:open=menu Down Up press:Escape await:open=none ${EMOJI_BUTTON} await:open=picker type:rocket wait:300 press:Return await:open=none ${STICKER_BUTTON} await:open=picker wait:300 press:Return await:open=none await:rows=9 expect:page=none" &
	pids+=($!)
	drive "${build}" cursor vim \
		"${DEV} wait:300 ESC ESC G k k RET await:open=menu ESC await:open=none + await:open=picker q await:open=none r type:answered wait:100 press:Return await:message=answered ESC g g wait:300 G l h" &
	pids+=($!)
	# the pages with rows, one after another: what only a real window draws
	drive "${build}" pages emacs \
		"${DEV} wait:300 M-x p r e f e r e n c e s RET await:form=preferences wait:200 press:Escape await:form=none M-x e d i t - s c e n e RET await:form=scene Down Right wait:200 press:Escape await:form=none M-x s e c u r i t y RET await:form=security wait:200 press:Escape await:form=none M-x a c c o u n t s RET await:form=accounts wait:200 press:Escape await:form=none M-x p l u g i n s RET await:form=plugins wait:200 press:Escape await:form=none expect:page=none" &
	pids+=($!)
	drive "${build}" rooms emacs \
		"${DEV} wait:300 M-x r o o m - p e o p l e RET await:form=room Down Down RET await:form=member wait:200 press:Escape await:form=room press:Escape await:form=none rclick:200,232 await:form=room-menu wait:200 press:Escape await:form=none M-x r o o m - d i r e c t o r y RET await:form=directory press:Escape await:form=none M-x n o t i f i c a t i o n - r u l e s RET await:form=notifications press:Escape await:form=none M-x e x p o r t - r o o m RET await:form=export wait:200 press:Escape await:form=none expect:room=!lattice-dev:lattice.demo" &
	pids+=($!)
	drive "${build}" panes emacs \
		"${DEV} wait:300 M-x s p l i t - r i g h t RET wait:200 a l i c e await:matches=1 RET await:panes=2 M-x n e x t - l a y o u t RET wait:200 M-x n e x t - l a y o u t RET wait:200 M-x o t h e r - p a n e RET wait:200 expect:room=!lattice-dev:lattice.demo M-x d a s h b o a r d RET wait:500 expect:page=none M-x c l o s e - p a n e RET await:panes=1" &
	pids+=($!)
	drive "${build}" hands emacs \
		"${DEV} wait:300 expect:side=290 drag:388,400,468,404 wait:300 expect:side=370 hover:1116,725 await:tip=Emoji click:1082,725 await:form=add Down RET await:form=new-poll press:Return type:Tea? press:Return Down press:Return type:Yes press:Return Down press:Return type:No press:Return wait:200 expect:row=answer:2 Down Down Down Down RET await:form=none M-x a d d RET await:form=add Down Down RET await:form=share-place press:Escape await:form=none click:700,725 type:good_morning rclick:1226,725 await:form=send-later press:Escape await:form=none M-x s t i c k e r - p a c k s RET await:form=sticker-packs press:Escape await:form=none" &
	pids+=($!)
	export LATTICE_SCREENSHOT_GIF_PICKER=1
	drive "${build}" work emacs \
		"wait:600 await:form=gif Right Down wait:300 press:Escape await:form=none ${DEV} wait:200 M-x q u e r y RET await:form=query type:messages_|_summarize_n=count(),_by:{sender}_|_chart wait:200 press:Return await:row=chart expect:row=row:0 press:Escape press:Escape await:form=none M-x r o o m - f i l e s RET await:form=widget wait:200 press:Escape await:form=none M-x d a s h b o a r d RET wait:400 Down Right RET await:form=widget wait:300 press:Escape await:form=none expect:page=none" &
	pids+=($!)
	unset LATTICE_SCREENSHOT_GIF_PICKER
	# the stand-in model of the demo: it echoes, and asks nobody
	LATTICE_AI_SMOKE_ECHO=1 LATTICE_SCREENSHOT_ROOM='!releases:lattice.demo' drive "${build}" ai emacs \
		"wait:600 ${ENTRY} type:lets_ship_it wait:200 M-x a i - r e p h r a s e RET wait:300 RET await:form=ai await:row=replace expect:row=copy press:Escape await:form=none expect:page=none" &
	pids+=($!)
	LATTICE_SCREENSHOT_ROOM='!design:lattice.demo' drive "${build}" call emacs \
		"wait:900 M-x v i d e o - c a l l RET await:call=joined wait:1500 M-x s h a r e - s c r e e n RET wait:1500 M-x m u t e RET C-x b a l i c e await:matches=1 RET wait:900 expect:call=joined M-x r e t u r n - t o - c a l l RET wait:300 expect:room=!design:lattice.demo M-x h a n g - u p RET await:call=none" &
	pids+=($!)
	LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' drive "${build}" video emacs \
		"wait:900 ${ALICE} click:680,140 await:film=playing wait:900 expect:film=playing M-x d a s h b o a r d RET await:film=paused" &
	pids+=($!)
	LATTICE_SCREENSHOT_ROOM='!games:lattice.demo' drive "${build}" games emacs \
		"wait:900 M-x n e w - g a m e RET await:form=new-game wait:200 press:Escape await:form=none wheel:700,400,30 wait:600 click:520,440 await:form=game wait:300 RET RET wait:400 press:Escape press:Escape await:form=none" &
	pids+=($!)
	write_scene "${home}/scenes" 1 'fx.uv.x'
	rm -f -- "${build}/lrg-drive-scenes.log"
	drive "${build}" scenes doom \
		"ESC M-x s w i t c h - s c e n e RET await:matches=5 m y SPC o w n RET await:scene=own await:background=lattice-own await:scale=2 expect:background=lattice-own await:scale=3 await:background=lattice-nebula await:scale=4 await:background=lattice-own" &
	pids+=($!)
	edit_scene "${home}/scenes" "${build}/lrg-drive-scenes.log" &
	pids+=($!)
	for pid in "${pids[@]}"
	do
		wait "${pid}" || failed=1
	done
	if (( failed ))
	then
		exit 1
	fi
	echo 'lrg-drive: passed'
}

main "$@"
