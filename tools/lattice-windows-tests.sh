#!/usr/bin/env bash
# lattice-windows-tests.sh - runs the Windows test programs under Wine
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
#   tools/lattice-windows-tests.sh OUTDIR [TEST...]
#
# `make WINDOWS=1 windows-check` runs it: every OUTDIR/tests/test-*.exe, or
# the named ones, with the libraries of OUTDIR/stage.  Wine gets a prefix
# and a home of its own under OUTDIR/wine and neither a display nor a
# session bus, so ~/.wine, the desktop and the keyring are never touched.
# Each program has its own folders.  Wine is not Windows: what only Windows
# shows is in docs/development/windows.org.
#
# A program that fails beside the others runs once more, alone, in new
# folders.  Some tests watch a state that lasts for a moment, and a computer
# with other work looks too late.  What fails alone, too, is a failure; what
# passes then is named at the end.
set -euo pipefail
# with one set, cd prints the folder it chose, and the paths below hold two lines
unset CDPATH

out="$(cd "${1:?usage: $0 OUTDIR [TEST...]}" && pwd -P)"
shift
root="$(cd "$(dirname "$0")/.." && pwd -P)"
limit="${LATTICE_WINDOWS_TEST_TIMEOUT:-120}"
jobs="$(nproc 2>/dev/null || echo 2)"
[ "$jobs" -le 8 ] || jobs=8

command -v wine > /dev/null || { echo "windows tests: wine is not installed" >&2; exit 1; }
[ -x "$out/stage/bin/lattice.exe" ] || { echo "windows tests: no $out/stage: make WINDOWS=1 windows-package" >&2; exit 1; }

wine_dir="$out/wine"
rm -rf "$wine_dir"
mkdir -p "$wine_dir/home" "$wine_dir/logs"
mkdir -m 0700 "$wine_dir/run"

# Wine with nothing of this computer's session
in_wine() {
	env -i PATH="$PATH" LANG=C.UTF-8 HOME="$wine_dir/home" WINEPREFIX="$wine_dir/prefix" \
		XDG_RUNTIME_DIR="$wine_dir/run" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=" "$@"
}

winpath() { printf 'Z:%s' "${1//\//\\}"; }

# One program.  Wine keeps HOME, TMP and XDG_* from its children, so a
# batch file sets them.
run_one() {
	local name dir w rc=0 log
	name="$(basename "$1" .exe)"
	dir="$wine_dir/$name${2:-}"
	log="$wine_dir/logs/$name.log"
	mkdir -p "$dir/home/.config" "$dir/home/.local/share" "$dir/home/.local/state" "$dir/home/.cache" "$dir/tmp"
	w="$(winpath "$dir")"
	{
		printf '@echo off\r\n'
		printf 'set "%s"\r\n' "HOME=$w\\home" "XDG_CONFIG_HOME=$w\\home\\.config" \
			"XDG_DATA_HOME=$w\\home\\.local\\share" "XDG_STATE_HOME=$w\\home\\.local\\state" \
			"XDG_CACHE_HOME=$w\\home\\.cache" "TMPDIR=$w\\tmp" "TEMP=$w\\tmp" "TMP=$w\\tmp" \
			"G_DEBUG=fatal-criticals" "LATTICE_TEST_SRCDIR=Z:$root" \
			"PATH=$(winpath "$out/stage/bin");C:\\windows\\system32;C:\\windows"
		printf '%s\r\nexit %%errorlevel%%\r\n' "$(winpath "$1")"
	} > "$dir/run.bat"
	in_wine timeout "$limit" wine cmd /c "$w\\run.bat" > "$log" 2>&1 < /dev/null || rc=$?
	# a program that never ran says nothing and must not pass
	if [ "$rc" = 0 ] && ! grep -q '^1\.\.[0-9]' "$log"; then
		rc=no-result
	fi
	if [ "$rc" = 0 ]; then
		echo "PASS $name ($(grep -c '^ok' "$log") cases)"
	else
		echo "FAIL $name (exit $rc)"
		tail -n 25 "$log" | sed 's/^/    /'
	fi
}
export -f run_one in_wine winpath
export out root limit wine_dir

if [ $# -gt 0 ]; then
	tests=()
	for t in "$@"; do tests+=("$out/tests/$t.exe"); done
else
	mapfile -t tests < <(find "$out/tests" -maxdepth 1 -name 'test-*.exe' | sort)
fi
[ "${#tests[@]}" -gt 0 ] || { echo "windows tests: none in $out/tests" >&2; exit 1; }

# the prefix once, before many programs want it
in_wine timeout 120 wine cmd /c exit > "$wine_dir/logs/prefix.log" 2>&1 < /dev/null \
	|| { echo "windows tests: Wine cannot make its prefix" >&2; cat "$wine_dir/logs/prefix.log" >&2; exit 1; }
# shellcheck disable=SC2016 # the inner shell expands it
printf '%s\0' "${tests[@]}" | xargs -0 -P "$jobs" -I{} bash -c 'run_one "$1"' _ {} | tee "$wine_dir/results.txt"

mapfile -t failed < <(sed -n 's/^FAIL \([^ ]*\) .*/\1/p' "$wine_dir/results.txt")
again=()
for name in "${failed[@]}"; do
	mv "$wine_dir/logs/$name.log" "$wine_dir/logs/$name.first.log"
	echo "windows tests: $name once more, alone"
	run_one "$out/tests/$name.exe" -again | tee "$wine_dir/again.txt"
	if grep -q '^PASS ' "$wine_dir/again.txt"; then again+=("$name"); fi
done
in_wine wineserver -k || true

passed="$(grep -c '^PASS ' "$wine_dir/results.txt" || true)"
passed=$((passed + ${#again[@]}))
[ "${#again[@]}" = 0 ] || echo "windows tests: passed only alone: ${again[*]}"
echo "windows tests: $passed of ${#tests[@]} programs passed under $(wine --version 2>/dev/null || echo Wine)"
[ "$passed" = "${#tests[@]}" ]
