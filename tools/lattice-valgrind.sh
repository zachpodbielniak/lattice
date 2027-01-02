#!/usr/bin/env bash
# lattice-valgrind.sh - the test programs under Valgrind's memcheck
#
# Copyright (C) 2027 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: tools/lattice-valgrind.sh [-j JOBS] [--no-build] [--list] [PROGRAM...]
#
# `make valgrind` runs it.  A PROGRAM is the name of a test program with or
# without "test-", or a pattern; without one all of them run.  They are
# built with DEBUG=1 and run in the sandbox of `make tests`, several at a
# time.  Reported are memory errors (invalid and uninitialised reads, bad
# frees) and memory that is definitely lost.
#
# Each program has two logs in build/debug/valgrind/: NAME.log, what it
# printed, and NAME.PID.memcheck, what Valgrind found.  Known faults of
# other people's libraries are in tests/valgrind.supp.
#
# Examples:
#   make valgrind                            # everything
#   make valgrind T="account plugin-*"       # what a change touched
#   make valgrind T=media JOBS=1
#   tools/lattice-valgrind.sh --no-build -j 4 e2ee
set -uo pipefail
unset CDPATH
ulimit -c 0

root="$(cd "$(dirname "$0")/.." && pwd)" || exit 1
out=build/debug
logs="$root/$out/valgrind"
jobs=
build=1
list=0
patterns=()

usage () {
	sed -n 's/^# \{0,1\}//; 7,23p' "$0"
}

while [[ $# -gt 0 ]]
do
	case "$1" in
		-h|--help) usage; exit 0 ;;
		--license) echo 'AGPL-3.0-or-later'; exit 0 ;;
		-j)
			jobs="${2:?-j takes a number}"
			shift
			;;
		--no-build) build=0 ;;
		--list) list=1 ;;
		-*) echo "lattice-valgrind: unknown option: $1" >&2; exit 2 ;;
		*) patterns+=("${1#test-}") ;;
	esac
	shift
done
if [[ -n "$jobs" && ! "$jobs" =~ ^[1-9][0-9]*$ ]]
then
	echo 'lattice-valgrind: -j takes a number' >&2
	exit 2
fi
cd "$root" || exit 1

# the programs of this configuration: some need LRG_BACKEND=1 or AI=1
mapfile -t all < <(make -s DEBUG=1 -f - print-tests \
	<<< $'include Makefile\nprint-tests:\n\t@printf "%s\\n" $(TEST_SOURCES)' \
	| sed -n 's|^tests/test-\(.*\)\.c$|\1|p')
if [[ "${#all[@]}" -eq 0 ]]
then
	echo 'lattice-valgrind: no test programs found' >&2
	exit 1
fi
names=()
if [[ "${#patterns[@]}" -eq 0 ]]
then
	names=("${all[@]}")
fi
for pattern in "${patterns[@]}"
do
	found=0
	for name in "${all[@]}"
	do
		# shellcheck disable=SC2053 # a pattern, on purpose
		if [[ "$name" == $pattern ]]
		then
			names+=("$name")
			found=1
		fi
	done
	if [[ "$found" -eq 0 ]]
	then
		echo "lattice-valgrind: no test program matches $pattern (--list)" >&2
		exit 2
	fi
done
mapfile -t names < <(printf '%s\n' "${names[@]}" | sort -u)
# keys made from a passphrase, and poker's shuffling, take minutes: these
# start first, so that the rest runs beside them
first=()
rest=()
for name in "${names[@]}"
do
	case "$name" in
		app-lock|daemon|games) first+=("$name") ;;
		*) rest+=("$name") ;;
	esac
done
names=("${first[@]}" "${rest[@]}")
if [[ "$list" -eq 1 ]]
then
	printf '%s\n' "${names[@]}"
	exit 0
fi
if ! command -v valgrind > /dev/null
then
	echo 'lattice-valgrind: valgrind is not installed (Fedora: valgrind)' >&2
	exit 1
fi

# half the processors, and 3 GiB of free memory for each
if [[ -z "$jobs" ]]
then
	jobs=$(($(nproc) / 2))
	room="$(awk '/^MemAvailable:/ { print int($2 / 3145728) }' /proc/meminfo)"
	((room < jobs)) && jobs="$room"
	((jobs < 1)) && jobs=1
fi

mkdir -p "$logs" || exit 1
make -s DEBUG=1 valgrind-nojit || exit 1
if [[ "$build" -eq 1 ]]
then
	if ! make DEBUG=1 -j"$(($(nproc) / 2 + 1))" all "${names[@]/#/$out/tests/test-}" > "$logs/build.log" 2>&1
	then
		tail -n 20 "$logs/build.log" >&2
		echo "lattice-valgrind: the build failed: $logs/build.log" >&2
		exit 1
	fi
fi

# check NAME: one program; prints one line, and fails when something is wrong
check () {
	local name="$1" status=0 errors start="$SECONDS" known file wrapper
	local -a limit=()

	rm -f "$logs/$name".log "$logs/$name".[0-9]*.memcheck
	# a forked child ends with what its parent's threads held: not a leak
	wrapper="env LD_PRELOAD=$root/$out/tests/valgrind-nojit.so valgrind --child-silent-after-fork=yes"
	wrapper+=' --fair-sched=yes --num-callers=40 --track-origins=yes'
	wrapper+=' --leak-check=full --show-leak-kinds=definite --errors-for-leak-kinds=definite'
	wrapper+=' --error-exitcode=99 --gen-suppressions=all'
	wrapper+=" --suppressions=$root/tests/valgrind.supp --log-file=$logs/$name.%p.memcheck"
	for known in /usr/share/glib-2.0/valgrind/glib.supp /usr/share/gtk-4.0/valgrind/gtk.supp
	do
		[[ -r "$known" ]] && wrapper+=" --suppressions=$known"
	done
	# a runaway ends itself and not the desktop: `ulimit -v` would count
	# Valgrind's own shadow memory
	if command -v systemd-run > /dev/null && systemctl --user show-environment > /dev/null 2>&1
	then
		limit=(systemd-run --user --scope -q -p MemoryMax=6G -p MemorySwapMax=0)
	fi
	"${limit[@]}" timeout -k 10 "${LATTICE_VALGRIND_TIMEOUT:-3600}" \
		make --no-print-directory DEBUG=1 tests-built TEST_MEMORY_LIMIT=0 LATTICE_TEST_SLOW=40 \
		TEST_BINS="$out/tests/test-$name" TEST_WRAPPER="$wrapper" > "$logs/$name.log" 2>&1 || status=$?

	# the log is named by the process; a test that starts itself again has more
	errors=0
	for file in "$logs/$name".[0-9]*.memcheck
	do
		[[ -r "$file" ]] || continue
		errors=$((errors + $(sed -n 's/.*ERROR SUMMARY: \([0-9]*\) errors.*/\1/p' "$file" | tail -n 1 | grep . || echo 0)))
	done
	if [[ "$errors" -gt 0 ]]
	then
		echo "FAILED  $name: $errors memory errors ($((SECONDS - start)) s): $logs/$name.*.memcheck"
		return 1
	elif [[ "$status" -ne 0 ]]
	then
		echo "FAILED  $name: the test itself, no memory error ($((SECONDS - start)) s): $logs/$name.log"
		return 1
	elif ! compgen -G "$logs/$name.[0-9]*.memcheck" > /dev/null
	then
		echo "FAILED  $name: Valgrind did not run: $logs/$name.log"
		return 1
	fi
	echo "ok      $name ($((SECONDS - start)) s)"
}

echo "${#names[@]} test programs under $(valgrind --version), $jobs at a time"
running=0
failed=0
for name in "${names[@]}"
do
	if [[ "$running" -ge "$jobs" ]]
	then
		wait -n || failed=$((failed + 1))
		running=$((running - 1))
	fi
	check "$name" &
	running=$((running + 1))
done
while [[ "$running" -gt 0 ]]
do
	wait -n || failed=$((failed + 1))
	running=$((running - 1))
done

if [[ "$failed" -ne 0 ]]
then
	echo "valgrind: $failed of ${#names[@]} programs failed"
	exit 1
fi
echo "valgrind: all ${#names[@]} programs are clean ($((SECONDS / 60)) minutes)"
