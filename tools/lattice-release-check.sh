#!/usr/bin/env bash
# lattice-release-check.sh - every check a release needs, in copies of this tree
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: tools/lattice-release-check.sh [--only NAME[,NAME...]] [--list]
#
# `make release-check` runs it.  It checks the commit HEAD names, not what is
# uncommitted, in three copies (LATTICE_RELEASE_CHECK_DIR, default
# ~/.cache/lattice-release-check), so that builds of different kinds run side
# by side and this tree stays free.  A later run builds in the same copies.
#
# Heavy builds run two at a time under a memory limit; what looks at a window
# runs alone, as it is sensitive to timing.  A step fails on an error and on
# any compiler warning.  Each has a log in the folder's logs/.
#
# Examples:
#   make release-check
#   tools/lattice-release-check.sh --only daemon,appimage
#   tools/lattice-release-check.sh --list
set -uo pipefail
unset CDPATH
ulimit -c 0

readonly -a ALL=(tests ai sanitizers symbols light windows daemon gui options appimage)

root="$(cd "$(dirname "$0")/.." && pwd)" || exit 1
base="${LATTICE_RELEASE_CHECK_DIR:-$HOME/.cache/lattice-release-check}"
logs="$base/logs"
only=
failed=()

usage () {
	sed -n 's/^# \{0,1\}//; 7,22p' "$0"
	printf '\nSteps: %s\n' "${ALL[*]}"
}

while [[ $# -gt 0 ]]
do
	case "$1" in
		-h|--help) usage; exit 0 ;;
		--license) echo 'AGPL-3.0-or-later'; exit 0 ;;
		--list) printf '%s\n' "${ALL[@]}"; exit 0 ;;
		--only)
			only="${2:?--only takes the names of steps}"
			shift
			;;
		*) echo "lattice-release-check: unknown argument: $1" >&2; exit 2 ;;
	esac
	shift
done
IFS=, read -r -a names <<< "$only"
for name in "${names[@]}"
do
	if [[ " ${ALL[*]} " != *" $name "* ]]
	then
		echo "lattice-release-check: no step is called $name (--list)" >&2
		exit 2
	fi
done

wants () {
	[[ -z "$only" || ",$only," == *",$1,"* ]]
}

# limited MEMORY COMMAND...: in a scope of its own, so that a leak ends the
# command and not the desktop
limited () {
	local memory="$1"
	shift

	if command -v systemd-run > /dev/null && systemctl --user show-environment > /dev/null 2>&1
	then
		systemd-run --user --scope -q -p MemoryMax="$memory" -p MemorySwapMax=0 "$@"
	else
		"$@"
	fi
}

# step TREE NAME COMMAND...
step () {
	local tree="$1" name="$2" status=0 warnings
	shift 2

	(cd "$base/$tree" && limited "${MEMORY:-8G}" "$@") > "$logs/$name.log" 2>&1 || status=$?
	warnings="$(grep -cE '(^|[^-])warning:' "$logs/$name.log")"
	if [[ "$status" -eq 0 && "$warnings" -eq 0 ]]
	then
		echo "ok      $name"
	else
		echo "FAILED  $name (status $status, $warnings warnings): $logs/$name.log"
		: > "$logs/$name.failed"
	fi
}

# programs GROUPS [make variables]: builds all test programs, then runs them
# in groups side by side.  They are sandboxed one by one.
programs () {
	local groups="$1" out=build/release status=0 g i pid
	local -a sources bins pids=() part
	shift

	if [[ " $* " == *' DEBUG=1 '* ]]
	then
		out=build/debug
	else
		# not with ASAN, which reserves terabytes
		ulimit -v 16000000
	fi
	make "$@" -j5 clean all || return 1
	mapfile -t sources < <(make -s "$@" -f - print-tests \
		<<< $'include Makefile\nprint-tests:\n\t@printf "%s\\n" $(TEST_SOURCES)' | grep '^tests/test-')
	if [[ "${#sources[@]}" -eq 0 ]]
	then
		echo 'no test programs found'
		return 1
	fi
	bins=("${sources[@]##*/}")
	bins=("${bins[@]%.c}")
	make "$@" -j5 "${bins[@]/#/$out/tests/}" || return 1
	for ((g = 0; g < groups; g++))
	do
		part=()
		for ((i = g; i < ${#sources[@]}; i += groups))
		do
			part+=("${sources[i]}")
		done
		make "$@" tests TEST_SOURCES="${part[*]}" > "$out/group-$g.log" 2>&1 &
		pid=$!
		pids+=("$pid")
		# two makes that start at once trip over the record of build flags
		until grep -q 'TAP version' "$out/group-$g.log" || ! kill -0 "$pid" 2> /dev/null
		do
			sleep 0.3
		done
	done
	for pid in "${pids[@]}"
	do
		wait "$pid" || status=1
	done
	for ((g = 0; g < groups; g++))
	do
		cat "$out/group-$g.log"
	done
	return "$status"
}

# symbols TREE PATTERN: what a build without a feature must not export
symbols () {
	local library

	library="$(find "$base/$1/build/release" -maxdepth 1 -name 'liblattice*.so*' -type f | head -n 1)"
	[[ -n "$library" ]] || { echo 'no library'; return 1; }
	! nm -D --defined-only "$library" | grep -E " ($2)"
}

# checks_symbols: called through step, so in a shell of its own
export -f programs symbols limited
export base

# copy TREE: brings a copy to HEAD.  Commits of submodules come from this
# tree, so nothing is fetched from the network that is here already.
copy () {
	local tree="$base/$1" commit path

	if [[ ! -d "$tree/.git" ]]
	then
		git clone -q --no-checkout "$root" "$tree" || return 1
	fi
	git -C "$tree" fetch -q --no-recurse-submodules "$root" HEAD || return 1
	git -C "$tree" -c submodule.recurse=false checkout -q -f FETCH_HEAD || return 1
	while read -r commit path
	do
		if [[ ! -e "$tree/$path/.git" ]]
		then
			rm -df "$tree/$path"
			git clone -q --no-checkout "$root/$path" "$tree/$path" || return 1
		fi
		git -C "$tree/$path" cat-file -e "$commit" 2> /dev/null \
			|| git -C "$tree/$path" fetch -q --no-recurse-submodules "$root/$path" "$commit" || return 1
		git -C "$tree/$path" checkout -q -f "$commit" || return 1
		git -C "$tree/$path" submodule update -q --init --recursive || return 1
	done < <(git -C "$tree" ls-tree -r HEAD deps | awk '$2 == "commit" { print $3, $4 }')
}

mkdir -p "$logs"
rm -f "$logs"/*.log "$logs"/*.failed
if [[ -n "$(git -C "$root" status --porcelain)" ]]
then
	echo 'note: uncommitted changes are not checked'
fi
echo "checking $(git -C "$root" log -1 --format='%h %s')"
for tree in a b c
do
	copy "$tree" || { echo "FAILED  could not bring $base/$tree to that commit"; exit 1; }
done

started="$SECONDS"
if wants tests
then
	MEMORY=7G step a tests bash -c 'programs 3' &
fi
if wants ai
then
	MEMORY=7G step b ai bash -c 'programs 3 AI=1' &
fi
wait
if wants sanitizers
then
	MEMORY=12G step c sanitizers bash -c 'programs 4 DEBUG=1 ASAN=1 UBSAN=1' &
fi
if wants symbols
then
	step a symbols-without-ai bash -c 'symbols a ai_'
	step b symbols-with-ai bash -c 'symbols b "ai_|mcp_"'
fi
if wants light
then
	for name in lrg-cli-check layering-check encoding-check docs-check gir gi-check tui-smoke web-smoke test-integration
	do
		step a "$name" make "$name"
	done
	step b ai-layering-check make AI=1 layering-check
fi
wait
if wants daemon
then
	step a daemon make test-through-daemon
	step a daemon-smoke make daemon-smoke
fi
if wants gui
then
	step a gui-smoke make gui-smoke
	step a gui-drive make gui-drive
	step b ai-gui-smoke make AI=1 gui-smoke
fi
if wants options
then
	step b no-toolkit make GTK=0 TUI=0 -j6 clean lib
	step b no-web make WEB=0 -j6 clean all
	step b no-calls make CALLS=0 -j6 clean all
fi
# in containers, with the compilers and libraries of those systems
if wants windows
then
	MEMORY=12G step c windows make WINDOWS=1 -j4 all windows-check
fi
if wants appimage
then
	step a appimage-mock make -j6 all build/release/tests/lattice-mock-hs
	MEMORY=12G step a appimage make -j4 appimage
	step a appimage-check make appimage-check
fi

shopt -s nullglob
for name in "$logs"/*.failed
do
	name="${name##*/}"
	failed+=("${name%.failed}")
done
echo "finished in $(((SECONDS - started) / 60)) minutes; logs in $logs"
if [[ "${#failed[@]}" -gt 0 ]]
then
	echo "FAILED: ${failed[*]}"
	exit 1
fi
if [[ -n "$only" ]]
then
	echo "passed, of what was asked for: $only"
else
	echo 'passed. By hand: the Android app in an emulator, and what changed on iOS.'
fi
