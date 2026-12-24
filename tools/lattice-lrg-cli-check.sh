#!/usr/bin/env bash
# lattice-lrg-cli-check.sh - every way to ask for the libregnum frontend, and what it answers
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-lrg-cli-check.sh <lattice binary>
#
# Runs the binary with no display and a scratch HOME, so nothing is ever
# shown: a build with the frontend says there is no display (it was
# chosen), a build without it names the option to build it with.  Which of
# the two this is comes from `lattice --version`; run it on both.  Then a
# build with LRG_BACKEND=1 and no checkout must stop with a reason, and
# one without the option must not look for a checkout.
#
# Example (what `make lrg-cli-check` runs):
#   tools/lattice-lrg-cli-check.sh build/release/lattice

set -euo pipefail

readonly NO_DISPLAY='backend "libregnum" (from'
readonly NOT_BUILT='make LRG_BACKEND=1'

checks=0

cleanup () {
	if [[ -n "${home:-}" && -d "${home}" ]]
	then
		rm -rf -- "${home}"
	fi
}

fail () {
	echo "lrg-cli-check: ${1}" >&2
	exit 1
}

# refuses <words expected> <lattice arguments...>:
# The run must fail and say the words.
refuses () {
	local words="${1}"
	local out
	local rc=0

	shift
	out="$(env -i PATH="${PATH}" HOME="${home}" XDG_RUNTIME_DIR="${home}" "${extra[@]}" timeout 20 "${binary}" "$@" 2>&1 < /dev/null)" || rc=$?
	(( rc == 1 )) || fail "lattice $*: exit status ${rc}, not 1: ${out}"
	[[ "${out}" == *"${words}"* ]] || fail "lattice $*: expected \"${words}\", got: ${out}"
	checks=$(( checks + 1 ))
}

main () {
	if [[ $# -ne 1 ]]
	then
		echo 'lattice-lrg-cli-check.sh requires 1 positional argument'
		echo 'lattice-lrg-cli-check.sh <lattice binary>'
		exit 2
	fi

	local binary="${1}"
	local chosen="${NOT_BUILT}"
	local mode
	local out
	local -a extra=()

	home="$(mktemp -d)"
	trap cleanup EXIT
	if "${binary}" --version | grep -qx 'libregnum: yes'
	then
		chosen="${NO_DISPLAY}"
	fi

	refuses "${chosen}" --lrg
	refuses "${chosen}" --lrg 2d
	refuses "${chosen}" --lrg=2d
	refuses "${chosen}" --lrg --demo
	refuses "${chosen}" -b lrg
	refuses "${chosen}" -b libregnum
	refuses "${chosen}" --backend LRG
	refuses "${chosen}" --lrg -b lrg
	for mode in 3d 3dvr vr
	do
		refuses "--lrg ${mode} is reserved for a later version" --lrg "${mode}"
		refuses "--lrg ${mode} is reserved for a later version" "--lrg=${mode}"
	done
	refuses 'unknown --lrg mode "4d"' --lrg 4d
	refuses 'ask for two frontends' --lrg --backend tui
	# the environment asks for it too
	extra=(LATTICE_BACKEND=lrg)
	refuses "${chosen}" --demo
	extra=()
	# and the configuration, which the command line goes over
	mkdir -p "${home}/.config/lattice"
	printf 'ui:\n  backend: libregnum\n' > "${home}/.config/lattice/config.yaml"
	refuses "${chosen}" --demo
	refuses 'backend "tui" (from --backend) cannot run here' --demo --backend tui
	rm -- "${home}/.config/lattice/config.yaml"

	# the build: no checkout is an error, but only for those who asked
	if out="$(make -n LRG_BACKEND=1 LRG_DIR="${home}/nowhere" lib 2>&1)"
	then
		fail 'make LRG_BACKEND=1 went on without a libregnum checkout'
	fi
	[[ "${out}" == *"there is none at LRG_DIR=${home}/nowhere"* ]] || fail "make without a checkout said: ${out}"
	make -n LRG_BACKEND=0 LRG_DIR="${home}/nowhere" version > /dev/null || fail 'LRG_BACKEND=0 looked at LRG_DIR'
	checks=$(( checks + 2 ))
	echo "lrg-cli-check: ${checks} checks passed ($("${binary}" --version | grep '^libregnum'))"
}

main "$@"
