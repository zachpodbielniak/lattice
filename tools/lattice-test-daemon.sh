#!/usr/bin/env bash
# lattice-test-daemon.sh - the tests of lattice's features, through a daemon
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# With LATTICE_TEST_DAEMON set, th_use_daemon() (tests/lattice-test-homeserver.h)
# gives every account store of a test a lattice daemon and makes the test
# its client: the same assertions, one socket further away.  Each case runs
# as its own process, in its own sandbox, several at a time.
#
# A case that is about what only the process with the account does is
# listed below with the reason, and not run.

set -u

usage () {
	cat <<'USAGE'
usage: lattice-test-daemon.sh [-j JOBS] OUTDIR [TEST...]

Runs the cases of OUTDIR/tests/test-TEST through a lattice daemon (all
that sign in to the mock homeserver by default).

  -j JOBS     cases at a time (default 6)
  -h, --help  this text
  --license   the license

Examples:
  lattice-test-daemon.sh build/release
  lattice-test-daemon.sh -j 2 build/release e2ee calls
USAGE
}

jobs=6
while [[ $# -gt 0 ]]
do
	case "${1}" in
		-j) jobs="${2:?-j needs a number}"; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		--license) echo 'AGPL-3.0-or-later <https://www.gnu.org/licenses/agpl-3.0.html>'; exit 0 ;;
		-*) usage >&2; exit 2 ;;
		*) break ;;
	esac
done
if [[ $# -lt 1 ]]
then
	usage >&2
	exit 2
fi

outdir="$(CDPATH='' cd -- "${1}" && pwd -P)" || exit 2
shift
srcdir="$(CDPATH='' cd -- "$(dirname -- "${0}")/.." && pwd -P)" || exit 2

tests=("$@")
if [[ ${#tests[@]} -eq 0 ]]
then
	tests=(account account-admin bridge calls dashboard dehydrated e2ee emotes games-bridge location moderation
	       notifications people polls qr-login room-addresses search-reach smart-folders spaces threads)
	# the libregnum frontend itself, in a build that has it
	if [[ -x "${outdir}/tests/test-lrgui-live" ]]
	then
		tests+=(lrgui-live)
	fi
fi

# the daemon stays on, or does it itself, by design
declare -A skip=(
	[/account/multi-account]="reads the account list file, which the daemon writes"
	[/account/password-login]="reads the session from the secret store, which no client has"
	[/account/restore]="signs in from the store, which is the daemon's start"
	[/account/sync-progress]="counts every step of the progress; a client gets the latest"
	[/account/sync-stop-stays]="looks at the sync loop within one turn of the main loop"
	[/bridge/notifications]="the daemon notifies, not its clients"
	[/bridge/receipts-and-typing]="the daemon withdraws notifications, not its clients"
	[/qr-login/cancel-importing]="cancels at a step that lasts one turn of the daemon; a client gets the latest"
	[/bridge/plugin-hooks]="message and room hooks run in the daemon's plugins"
	[/notifications/decisions]="the daemon notifies, not its clients"
	[/notifications/muted-room]="the daemon notifies, not its clients"
	[/notifications/muted-space]="the daemon notifies, not its clients"
	[/calls/rtc/disabled]="looks at a call before the daemon has described it"
	[/dehydrated/rehydrate-offline-message]="needs the account offline: the daemon stays on"
	[/dehydrated/toggle]="counts requests; the client and the daemon of the test share one configuration"
	[/e2ee/history-before-session]="asks at once whether a key can be fetched; a client hears it a moment later"
	[/e2ee/send-later-quit]="quits the program that has the account"
	[/search-reach/restart]="restarts the program that has the account"
	[/search-reach/skipped-while-fetching]="restarts the program that has the account"
	[/share/rooms]="orders by the event index, which no client has: there it is the last activity"
	[/account-admin/unified-push]="the Android app asks for it, which has no daemon: the daemon refuses it"
	[/account-admin/apple-pusher]="the iOS app asks for it, which has no daemon: the daemon refuses it"
	[/account-admin/muted-bridges]="the iOS app asks for it, which has no daemon: a client has no members of every room to look at"
	[/e2ee/previews]="exports room keys for the iOS notification helper: the daemon gives a client none"
)

work="$(mktemp -d "${TMPDIR:-/tmp}/lattice-daemon-tests.XXXXXX")" || exit 2
trap 'rm -rf -- "${work}"' EXIT

# one case in a sandbox of its own; prints a line only when it fails
run_case () {
	local binary="${1}" name="${2}" log box rc
	log="${LTD_WORK}/$(tr / _ <<<"${name}").log"
	box="$(mktemp -d "${LTD_WORK}/box.XXXXXX")" || return 1
	mkdir -p "${box}/home" "${box}/tmp"
	env -i PATH="${PATH}" HOME="${box}/home" TMPDIR="${box}/tmp" LATTICE_TEST_DAEMON=1 \
		XDG_CONFIG_HOME="${box}/home/.config" XDG_DATA_HOME="${box}/home/.local/share" \
		XDG_CACHE_HOME="${box}/home/.cache" XDG_CONFIG_DIRS="${box}/etc-xdg" XDG_RUNTIME_DIR="${box}/tmp" \
		G_DEBUG=fatal-criticals LSAN_OPTIONS="suppressions=${LTD_SRC}/tests/lsan.supp" \
		LATTICE_TEST_SRCDIR="${LTD_SRC}" timeout "${LTD_TIMEOUT:-120}" "${binary}" -p "${name}" > "${log}" 2>&1
	rc=$?
	rm -rf -- "${box}"
	if [[ ${rc} -ne 0 ]] || ! grep -q "^ok .*${name}" "${log}"
	then
		echo "FAIL: ${name} (exit ${rc}): $(grep -m1 -oE '(ERROR|CRITICAL|WARNING|Sanitizer).*' "${log}" | cut -c1-300)"
		echo "${name}" >> "${LTD_WORK}/failed"
	fi
}
export -f run_case
export LTD_WORK="${work}" LTD_SRC="${srcdir}"

list="${work}/list"
: > "${list}"
skipped=0
for name in "${tests[@]}"
do
	binary="${outdir}/tests/test-${name}"
	if [[ ! -x "${binary}" ]]
	then
		echo "lattice-test-daemon: no ${binary}" >&2
		exit 2
	fi
	while read -r path
	do
		if [[ -n "${skip[${path}]:-}" ]]
		then
			echo "skip: ${path}: ${skip[${path}]}"
			skipped=$((skipped + 1))
		else
			printf '%s\n%s\n' "${binary}" "${path}" >> "${list}"
		fi
	done < <(env HOME="${work}" XDG_DATA_HOME="${work}" LATTICE_TEST_SRCDIR="${srcdir}" "${binary}" -l 2>/dev/null |
		grep -oE '^# /[^ ]+' | cut -c3-)
done

ran=$(( $(wc -l < "${list}") / 2 ))
if [[ ${ran} -eq 0 ]]
then
	echo 'lattice-test-daemon: no cases found' >&2
	exit 1
fi
# the names are the inner shell's
# shellcheck disable=SC2016
xargs -a "${list}" -d '\n' -n 2 -P "${jobs}" bash -c 'run_case "$1" "$2"' _
failed=0
[[ -f "${work}/failed" ]] && failed="$(wc -l < "${work}/failed")"
echo "through the daemon: $((ran - failed)) of ${ran} cases passed, ${skipped} skipped"
[[ ${failed} -eq 0 ]]
