#!/usr/bin/env bash
# lattice-web-smoke.sh - drive `lattice --demo --backend web` over HTTP, then screenshot it headless
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-web-smoke.sh <build dir> [<lattice-web-shot binary>]
#
# Starts <build dir>/lattice --demo --backend web in a scratch HOME with
# web.port 0 (an ephemeral port on loopback only, named by a per-start
# <hex>.localhost host since 0.37.2), reads the address and
# the access token it prints, and checks with curl (never through a
# proxy):
#
#   - the page needs the token (401 without it, 421 for a foreign Host);
#   - the login link gives a session cookie and the page lists the rooms;
#   - a message sent with the session's CSRF token shows in the timeline;
#   - the same POST without the token is refused (403).
#
# With a lattice-web-shot binary (built when webkitgtk-6.0 is installed),
# the page is then rendered in a WebKitGTK view on the private headless
# display (tools/lattice-headless.sh, never the live one) to
# docs/screenshots/web-chat-demo.png.  The login link reaches the tool
# through its environment, not its command line.
#
# The server and the scratch HOME are removed on every exit path.
#
# Examples:
#   tools/lattice-web-smoke.sh build/release
#   tools/lattice-web-smoke.sh build/release build/release/lattice-web-shot
#   make web-smoke

set -euo pipefail

usage () {
	echo 'lattice-web-smoke.sh requires a build directory'
	echo 'lattice-web-smoke.sh <build dir> [<lattice-web-shot binary>]'
	exit 2
}

# cleanup:
# Stops the server and removes the scratch HOME.
cleanup () {
	if [[ -n "${server_pid:-}" ]]
	then
		kill "${server_pid}" 2>/dev/null || true
		wait "${server_pid}" 2>/dev/null || true
	fi
	if [[ -n "${scratch:-}" && -d "${scratch}" ]]
	then
		rm -rf "${scratch}"
	fi
}

# fail <message>:
# Prints the message and the server's stderr, then exits non-zero.
fail () {
	echo "web-smoke: ${1}" >&2
	if [[ -n "${scratch:-}" && -f "${scratch}/err.txt" ]]
	then
		sed 's/^/web-smoke: server: /' "${scratch}/err.txt" >&2
	fi
	exit 1
}

# http <curl args...>:
# curl on loopback only, quiet, never through a proxy from the environment.
http () {
	curl --silent --show-error --noproxy '*' --max-time 20 "$@"
}

main () {
	if [[ $# -lt 1 || $# -gt 2 ]]
	then
		usage
	fi

	local outdir="${1}"
	local shot="${2:-}"
	local bin="${outdir}/lattice"
	local link=""
	local origin=""
	local code=""
	local csrf=""
	local nonce=""
	local i

	if [[ ! -x "${bin}" ]]
	then
		fail "${bin} is not built"
	fi
	if ! command -v curl >/dev/null 2>&1
	then
		echo 'web-smoke: needs curl' >&2
		exit 77
	fi

	scratch="$(mktemp -d "${TMPDIR:-/tmp}/lattice-web-smoke.XXXXXX")"
	chmod 0700 "${scratch}"
	trap cleanup EXIT
	mkdir -p "${scratch}/home/.config/lattice"
	# AI on with the default local Ollama: the demo's echo backend answers
	# (LATTICE_AI_SMOKE_ECHO), nothing is sent anywhere
	printf 'web:\n  port: 0\nai:\n  enabled: true\n' > "${scratch}/home/.config/lattice/config.yaml"

	# the server, on an ephemeral loopback port, in the scratch HOME
	env -u DISPLAY -u WAYLAND_DISPLAY HOME="${scratch}/home" XDG_CONFIG_HOME="${scratch}/home/.config" \
		XDG_DATA_HOME="${scratch}/home/.local/share" XDG_STATE_HOME="${scratch}/home/.local/state" \
		XDG_CACHE_HOME="${scratch}/home/.cache" LATTICE_AI_SMOKE_ECHO=1 LATTICE_WEB_DEMO_PICKER=1 \
		"${bin}" --demo --backend web < /dev/null > "${scratch}/out.txt" 2> "${scratch}/err.txt" &
	server_pid=$!

	for i in $(seq 1 100)
	do
		# the address: 127.0.0.1, or (since 0.37.2) a host of its own
		# under .localhost for every start, which curl reaches on loopback
		link="$(sed -n -E 's#^lattice: open (http://(127\.0\.0\.1|[0-9a-f]+\.localhost):[0-9]+/login\?token=[0-9a-f]+)$#\1#p' \
			"${scratch}/out.txt")"
		if [[ -n "${link}" ]]
		then
			break
		fi
		if ! kill -0 "${server_pid}" 2>/dev/null
		then
			fail 'the server exited before printing its address'
		fi
		sleep 0.2
	done
	if [[ -z "${link}" ]]
	then
		fail "no address printed after ${i} tries"
	fi
	origin="${link%%/login*}"

	# 1. no token, no page; a foreign Host is refused
	code="$(http -o /dev/null -w '%{http_code}' "${origin}/")"
	[[ "${code}" == 401 ]] || fail "GET / without a session answered ${code}, not 401"
	code="$(http -o /dev/null -w '%{http_code}' -H 'Host: rebind.example:80' "${origin}/")"
	[[ "${code}" == 421 ]] || fail "a foreign Host answered ${code}, not 421"

	# 2. the link gives the cookie; the page lists the demo rooms
	http -o /dev/null -c "${scratch}/jar.txt" "${link}"
	http -b "${scratch}/jar.txt" -o "${scratch}/page.html" "${origin}/"
	grep -q 'Lattice Dev' "${scratch}/page.html" || fail 'the page does not list the demo rooms'
	# the list is drawn in groups, each under its heading
	grep -q 'class="room-group".*Favourites</button>' "${scratch}/page.html" ||
		fail 'the room list has no group headings'
	if grep -q "${link##*token=}" "${scratch}/page.html"
	then
		fail 'the page contains the access token'
	fi
	# ui.tab_width reaches the page: theme.css sets it, lattice.css reads it
	http -b "${scratch}/jar.txt" -o "${scratch}/theme.css" "${origin}/theme.css"
	grep -q -- '--lattice-tab-width: 4;' "${scratch}/theme.css" || fail 'theme.css does not carry ui.tab_width'
	csrf="$(sed -n 's/.*X-CSRF-Token&quot;:&quot;\([0-9a-f]*\)&quot;.*/\1/p' "${scratch}/page.html")"
	[[ -n "${csrf}" ]] || fail 'no CSRF token in the page'

	# 3. a send with the CSRF token round-trips
	nonce="web smoke $(date +%s)"
	code="$(http -o /dev/null -w '%{http_code}' -b "${scratch}/jar.txt" -H "X-CSRF-Token: ${csrf}" \
		-H 'HX-Request: true' --data-urlencode 'room=!lattice-dev:lattice.demo' \
		--data-urlencode "body=${nonce}" "${origin}/send")"
	[[ "${code}" == 200 ]] || fail "POST /send answered ${code}"
	http -b "${scratch}/jar.txt" -o "${scratch}/timeline.html" "${origin}/timeline?room=%21lattice-dev%3Alattice.demo"
	grep -q "${nonce}" "${scratch}/timeline.html" || fail 'the sent message is not in the timeline'

	# 3b. an animated GIF (ui.gif_autoplay always, the default): the page's
	# preview is the original, which is a GIF served inline
	http -b "${scratch}/jar.txt" -o "${scratch}/alice.html" "${origin}/timeline?room=%21dm-alice%3Alattice.demo"
	grep -q 'src="/media?room=%21dm-alice%3Alattice.demo&amp;event=%24a-4g"' "${scratch}/alice.html" ||
		fail 'the demo GIF is not shown as its original'
	http -b "${scratch}/jar.txt" -o "${scratch}/drift.gif" \
		"${origin}/media?room=%21dm-alice%3Alattice.demo&event=%24a-4g"
	[[ "$(head -c 6 "${scratch}/drift.gif")" == 'GIF89a' ]] || fail 'the demo GIF is not a GIF'

	# 3c. a plugin's media picker (the demo's, open: LATTICE_WEB_DEMO_PICKER):
	# the pane, a preview served same-origin
	http -b "${scratch}/jar.txt" -o "${scratch}/picker.html" "${origin}/picker"
	grep -q 'picker-grid' "${scratch}/picker.html" || fail 'the picker pane shows no pictures'
	http -b "${scratch}/jar.txt" -o "${scratch}/pick.gif" "${origin}/picker/preview?id=pick-demo&group=GifSnap&i=0"
	[[ "$(head -c 6 "${scratch}/pick.gif")" == 'GIF89a' ]] || fail 'the picker preview is not a GIF'

	# 4. without the CSRF token: refused
	code="$(http -o /dev/null -w '%{http_code}' -b "${scratch}/jar.txt" \
		--data-urlencode 'room=!lattice-dev:lattice.demo' --data-urlencode 'body=forged' "${origin}/send")"
	[[ "${code}" == 403 ]] || fail "a POST without the CSRF token answered ${code}, not 403"

	# 5. the panes: the dashboard, a chart query, an AI answer (echo backend)
	post () {
		http -o "${scratch}/post.html" -w '%{http_code}' -b "${scratch}/jar.txt" -H "X-CSRF-Token: ${csrf}" \
			-H 'HX-Request: true' "$@"
	}
	http -b "${scratch}/jar.txt" -o "${scratch}/dashboard.html" "${origin}/dashboard"
	grep -q 'class="widget-grid' "${scratch}/dashboard.html" || fail 'the dashboard has no widget grid'
	code="$(post --data-urlencode 'q=messages | summarize n = count(), by: {room} | sort n DESC | chart hbar, x: room, y: n' \
		"${origin}/query/run")"
	[[ "${code}" == 200 ]] || fail "POST /query/run answered ${code}"
	for i in $(seq 1 100)
	do
		http -b "${scratch}/jar.txt" -o "${scratch}/query.html" "${origin}/query?part=1"
		grep -q 'data-state="done"' "${scratch}/query.html" && break
		sleep 0.2
	done
	grep -q '<svg xmlns="http://www.w3.org/2000/svg" class="widget-chart hbar"' "${scratch}/query.html" ||
		fail 'the chart query drew no SVG chart'
	code="$(post --data-urlencode 'feature=summarize_range' --data-urlencode 'room=!weekend:lattice.demo' \
		--data-urlencode 'since=7d' "${origin}/ai/run")"
	[[ "${code}" == 200 ]] || fail "POST /ai/run answered ${code}"
	for i in $(seq 1 100)
	do
		http -b "${scratch}/jar.txt" -o "${scratch}/ai.html" "${origin}/ai?part=1"
		grep -q 'data-state="done"' "${scratch}/ai.html" && break
		sleep 0.2
	done
	grep -q 'id="ai-answer"' "${scratch}/ai.html" || fail 'the AI pane shows no answer'

	# 6. the screenshots, on the private headless display only
	if [[ -n "${shot}" ]]
	then
		local name
		local next

		mkdir -p docs/screenshots
		for name in chat dashboard query ai
		do
			next="/?pane=${name}"
			[[ "${name}" == chat ]] && next='/?room=%21lattice-dev%3Alattice.demo'
			tools/lattice-headless.sh --size 1280x800 env LATTICE_WEB_SHOT_URL="${link}" LATTICE_WEB_SHOT_NEXT="${next}" \
				HOME="${scratch}/home" XDG_CACHE_HOME="${scratch}/home/.cache" \
				XDG_DATA_HOME="${scratch}/home/.local/share" \
				"${shot}" -W 1280 -H 800 -o "$(pwd)/docs/screenshots/web-${name}-demo.png" \
				|| fail "the headless screenshot of ${name} failed"
			echo "web-smoke: wrote docs/screenshots/web-${name}-demo.png"
		done
	else
		echo 'web-smoke: no lattice-web-shot (webkitgtk-6.0 missing); screenshot skipped'
	fi
	echo 'web-smoke: passed'
}

main "$@"
