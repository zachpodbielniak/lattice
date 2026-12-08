#!/usr/bin/env bash
# lattice-integration.sh - run the E2EE integration test against a throwaway Synapse in rootless podman
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Starts a real Synapse homeserver (the pinned SYNAPSE_IMAGE below) in a
# rootless podman container that publishes its client port on 127.0.0.1
# only, on a port podman picks, with a generated homeserver.yaml in a
# scratch directory under the build tree: server_name localhost-test, no
# open registration, a random registration_shared_secret per run, relaxed
# rate limits, no federation listener and no federation at all, no key
# servers, no stats reporting.  It registers @alice and @bob with random
# passwords through the shared-secret admin API (HMAC-SHA1 nonce flow),
# runs <build dir>/tests/integration/test-synapse with a private HOME and
# XDG directories, keeps the logs on failure, and removes the container
# and the scratch directory on every exit path.  It never touches another
# container.
#
# Exit status: the test binary's, 77 (skipped) without podman, curl or
# openssl, 2 for usage errors, 1 for any other failure.

set -euo pipefail

# The one pin: bump deliberately (and record it in
# docs/development/integration.org).  Overridable from the environment.
SYNAPSE_IMAGE="${SYNAPSE_IMAGE:-docker.io/matrixdotorg/synapse:v1.166.0}"

# Seconds to wait for /_matrix/client/versions, and for each step of the test.
LATTICE_IT_STARTUP_TIMEOUT="${LATTICE_IT_STARTUP_TIMEOUT:-120}"
LATTICE_IT_WAIT_SECONDS="${LATTICE_IT_WAIT_SECONDS:-90}"

readonly SERVER_NAME='localhost-test'
readonly CONTAINER_PORT='8008'
readonly EXIT_SKIP=77

# State the teardown trap reads.
dry_run=0
container=""
container_started=0
hs_url=""
run_dir=""
log_dir=""

usage () {
	cat <<-'EOF'
	lattice-integration.sh - the E2EE integration test against a throwaway Synapse (rootless podman)

	Usage: lattice-integration.sh [--dry-run] <build dir>

	Options:
	  --dry-run    print the podman and curl commands (and the generated
	               homeserver.yaml, secrets elided) instead of running them
	  -h, --help   show this help
	  --license    show the license

	Environment:
	  SYNAPSE_IMAGE               the image (default: the pinned tag in this script)
	  LATTICE_IT_STARTUP_TIMEOUT  seconds to wait for Synapse to answer (default 120)
	  LATTICE_IT_WAIT_SECONDS     seconds the test waits for any one step (default 90)

	Exit status: the test's; 77 when podman, curl or openssl is missing (skipped).

	Examples:
	  make test-integration
	  make test-integration INTEGRATION_ARGS=--dry-run
	  tools/lattice-integration.sh build/release
	  tools/lattice-integration.sh --dry-run build/release
	  SYNAPSE_IMAGE=docker.io/matrixdotorg/synapse:v1.166.0 tools/lattice-integration.sh build/debug
	EOF
}

show_license () {
	cat <<-'EOF'
	lattice-integration.sh - part of lattice
	Copyright (C) 2026 Zach Podbielniak

	This program is free software: you can redistribute it and/or modify it
	under the terms of the GNU Affero General Public License as published by
	the Free Software Foundation, either version 3 of the License, or (at
	your option) any later version.

	This program is distributed in the hope that it will be useful, but
	WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Affero
	General Public License for more details.

	You should have received a copy of the GNU Affero General Public License
	along with this program.  If not, see <https://www.gnu.org/licenses/>.
	EOF
}

# log <message...>: progress on stderr, prefixed.
log () {
	if [[ $# -lt 1 ]]
	then
		echo 'log() requires at least 1 positional argument' >&2
		echo 'log <message...>' >&2
		exit 1
	fi

	echo "integration: $*" >&2
}

# die <message...>: an error on stderr, then exit 1 (the trap tears down).
die () {
	if [[ $# -lt 1 ]]
	then
		echo 'die() requires at least 1 positional argument' >&2
		echo 'die <message...>' >&2
		exit 1
	fi

	echo "integration: error: $*" >&2
	exit 1
}

# show_cmd <argv...>: prints a command shell-quoted, as a dry run shows it.
show_cmd () {
	if [[ $# -lt 1 ]]
	then
		echo 'show_cmd() requires at least 1 positional argument' >&2
		echo 'show_cmd <argv...>' >&2
		exit 1
	fi

	local quoted
	printf -v quoted '%q ' "$@"
	echo "+ ${quoted% }"
}

# random_hex <bytes>: <bytes> random bytes from openssl, hex encoded.
random_hex () {
	if [[ $# -ne 1 ]]
	then
		echo 'random_hex() requires 1 positional argument' >&2
		echo 'random_hex <bytes>' >&2
		exit 1
	fi

	local bytes="${1}"

	if [[ ${dry_run} -eq 1 ]]
	then
		echo '<random>'
		return 0
	fi
	openssl rand -hex "${bytes}"
}

# teardown: the EXIT trap.  Collects logs on failure, removes exactly our
# container (by its unique name) and the scratch directory, keeps the status.
teardown () {
	local status=$?

	trap - EXIT INT TERM HUP
	if [[ ${dry_run} -eq 1 ]]
	then
		exit "${status}"
	fi

	if [[ ${container_started} -eq 1 ]]
	then
		if [[ ${status} -ne 0 && -n "${log_dir}" ]]
		then
			podman logs "${container}" > "${log_dir}/synapse.log" 2>&1 || true
			log "synapse log kept in ${log_dir}/synapse.log"
		fi
		podman rm --force --ignore --time 5 "${container}" "${container}-keys" > /dev/null 2>&1 \
			|| log "could not remove container ${container}; remove it with: podman rm -f ${container}"
	fi

	if [[ -n "${run_dir}" && -d "${run_dir}" ]]
	then
		# files Synapse wrote belong to the container's root, which
		# rootless podman maps to us; unshare covers any other subuid
		rm -rf -- "${run_dir}" 2> /dev/null \
			|| podman unshare rm -rf -- "${run_dir}" 2> /dev/null \
			|| log "could not remove ${run_dir}"
	fi

	if [[ ${status} -ne 0 && -n "${log_dir}" ]]
	then
		log "failed (status ${status}); logs in ${log_dir}"
	fi
	exit "${status}"
}

# on_signal <signal>: turns INT/TERM/HUP into an exit so teardown runs.
on_signal () {
	if [[ $# -ne 1 ]]
	then
		echo 'on_signal() requires 1 positional argument' >&2
		echo 'on_signal <signal>' >&2
		exit 1
	fi

	log "interrupted by SIG${1}"
	exit 130
}

# check_tools: podman, curl and openssl, or skip with 77.
check_tools () {
	local tool

	for tool in podman curl openssl
	do
		if ! command -v "${tool}" > /dev/null 2>&1
		then
			log "${tool} is not installed: skipping (exit ${EXIT_SKIP})"
			exit "${EXIT_SKIP}"
		fi
	done
	if [[ "$(podman info --format '{{.Host.Security.Rootless}}' 2> /dev/null || true)" != 'true' ]]
	then
		die 'podman is not running rootless; refusing to start a container as root'
	fi
}

# write_config <path> <shared secret> <macaroon secret> <form secret>:
# the whole homeserver.yaml, written by us (no `generate`).
write_config () {
	if [[ $# -ne 4 ]]
	then
		echo 'write_config() requires 4 positional arguments' >&2
		echo 'write_config <path> <shared secret> <macaroon secret> <form secret>' >&2
		exit 1
	fi

	local path="${1}"
	local shared_secret="${2}"
	local macaroon_secret="${3}"
	local form_secret="${4}"

	cat > "${path}" <<-EOF
	# Generated by tools/lattice-integration.sh for one test run; deleted afterwards.
	server_name: "${SERVER_NAME}"
	pid_file: /data/homeserver.pid
	report_stats: false
	signing_key_path: "/data/${SERVER_NAME}.signing.key"
	media_store_path: /data/media_store
	database:
	  name: sqlite3
	  args:
	    database: /data/homeserver.db

	# one client listener (the client API and /_synapse/admin); no federation
	# listener.  0.0.0.0 inside the container only: podman publishes it on
	# 127.0.0.1 of the host and nowhere else.
	listeners:
	  - port: ${CONTAINER_PORT}
	    type: http
	    tls: false
	    bind_addresses: ["0.0.0.0"]
	    x_forwarded: false
	    resources:
	      - names: [client]
	        compress: false

	# no federation at all, no notary key servers, nothing phoning home
	federation_domain_whitelist: []
	trusted_key_servers: []
	suppress_key_server_warning: true
	allow_public_rooms_over_federation: false
	url_preview_enabled: false
	enable_metrics: false
	presence:
	  enabled: false

	# accounts only through the shared-secret admin API, random per run
	enable_registration: false
	registration_shared_secret: "${shared_secret}"
	macaroon_secret_key: "${macaroon_secret}"
	form_secret: "${form_secret}"
	password_config:
	  enabled: true
	max_upload_size: 50M

	# two test users talking fast: relax every limit they can hit
	rc_message:
	  per_second: 1000
	  burst_count: 1000
	rc_registration:
	  per_second: 1000
	  burst_count: 1000
	rc_login:
	  address:
	    per_second: 1000
	    burst_count: 1000
	  account:
	    per_second: 1000
	    burst_count: 1000
	  failed_attempts:
	    per_second: 1000
	    burst_count: 1000
	rc_admin_redaction:
	  per_second: 1000
	  burst_count: 1000
	rc_joins:
	  local:
	    per_second: 1000
	    burst_count: 1000
	  remote:
	    per_second: 1000
	    burst_count: 1000
	rc_joins_per_room:
	  per_second: 1000
	  burst_count: 1000
	rc_invites:
	  per_room:
	    per_second: 1000
	    burst_count: 1000
	  per_user:
	    per_second: 1000
	    burst_count: 1000
	  per_issuer:
	    per_second: 1000
	    burst_count: 1000
	rc_key_requests:
	  per_second: 1000
	  burst_count: 1000
	rc_media_create:
	  per_second: 1000
	  burst_count: 1000
	EOF
}

# podman_base <name>: the hardening every container of this run shares,
# printed one argument per line for mapfile.
podman_base () {
	if [[ $# -ne 1 ]]
	then
		echo 'podman_base() requires 1 positional argument' >&2
		echo 'podman_base <name>' >&2
		exit 1
	fi

	local name="${1}"

	printf '%s\n' \
		--name "${name}" \
		--label io.lattice.integration=1 \
		--pull=missing \
		--cap-drop=all \
		--security-opt=no-new-privileges \
		--pids-limit=1024 \
		--volume "${run_dir}/synapse:/data:Z" \
		--entrypoint python
}

# generate_keys: Synapse writes its signing key into /data and exits.
generate_keys () {
	local -a base
	local -a cmd

	mapfile -t base < <(podman_base "${container}-keys")
	cmd=(podman run --rm "${base[@]}" "${SYNAPSE_IMAGE}"
	     -m synapse.app.homeserver --config-path /data/homeserver.yaml --generate-keys)
	if [[ ${dry_run} -eq 1 ]]
	then
		show_cmd "${cmd[@]}"
		return 0
	fi
	log "generating the signing key (${SYNAPSE_IMAGE}; pulled once if missing)"
	container_started=1
	"${cmd[@]}" > "${log_dir}/synapse-keys.log" 2>&1 \
		|| { tail -20 "${log_dir}/synapse-keys.log" >&2; die 'Synapse could not generate its keys'; }
}

# start_server: the homeserver, detached, client port on 127.0.0.1:<random>.
start_server () {
	local -a base
	local -a cmd

	mapfile -t base < <(podman_base "${container}")
	cmd=(podman run --detach "${base[@]}" --publish "127.0.0.1::${CONTAINER_PORT}/tcp"
	     "${SYNAPSE_IMAGE}" -m synapse.app.homeserver --config-path /data/homeserver.yaml)
	if [[ ${dry_run} -eq 1 ]]
	then
		show_cmd "${cmd[@]}"
		return 0
	fi
	log "starting ${container}"
	container_started=1
	"${cmd[@]}" > /dev/null
}

# find_url: sets hs_url to the http://127.0.0.1:<port> podman published,
# after checking that the mapping is loopback only.
find_url () {
	local mapping

	if [[ ${dry_run} -eq 1 ]]
	then
		show_cmd podman port "${container}" "${CONTAINER_PORT}/tcp"
		hs_url='http://127.0.0.1:<port>'
		return 0
	fi
	mapping="$(podman port "${container}" "${CONTAINER_PORT}/tcp" | head -n 1)"
	if [[ ! "${mapping}" =~ ^127\.0\.0\.1:[0-9]+$ ]]
	then
		die "unexpected port mapping '${mapping}' (must be 127.0.0.1 only)"
	fi
	hs_url="http://${mapping}"
}

# wait_ready <url>: polls /_matrix/client/versions until it answers, the
# container dies or LATTICE_IT_STARTUP_TIMEOUT passes.
wait_ready () {
	if [[ $# -ne 1 ]]
	then
		echo 'wait_ready() requires 1 positional argument' >&2
		echo 'wait_ready <url>' >&2
		exit 1
	fi

	local url="${1}"
	local deadline

	if [[ ${dry_run} -eq 1 ]]
	then
		show_cmd curl -fsS --max-time 2 "${url}/_matrix/client/versions"
		return 0
	fi
	deadline=$(( SECONDS + LATTICE_IT_STARTUP_TIMEOUT ))
	until curl -fsS --max-time 2 "${url}/_matrix/client/versions" > /dev/null 2>&1
	do
		if [[ "$(podman container inspect --format '{{.State.Running}}' "${container}" 2> /dev/null)" != 'true' ]]
		then
			die 'Synapse exited during start-up'
		fi
		if (( SECONDS >= deadline ))
		then
			die "Synapse did not answer within ${LATTICE_IT_STARTUP_TIMEOUT} s"
		fi
		sleep 1
	done
	log "Synapse is up at ${url}"
}

# register_user <url> <shared secret> <localpart> <password>: the
# shared-secret admin registration (GET a nonce, POST with an HMAC-SHA1
# of nonce NUL user NUL password NUL notadmin).  The body goes over
# stdin, never argv; the response (it holds an access token) is dropped.
register_user () {
	if [[ $# -ne 4 ]]
	then
		echo 'register_user() requires 4 positional arguments' >&2
		echo 'register_user <url> <shared secret> <localpart> <password>' >&2
		exit 1
	fi

	local url="${1}"
	local shared_secret="${2}"
	local user="${3}"
	local password="${4}"
	local endpoint="${url}/_synapse/admin/v1/register"
	local nonce
	local mac
	local response
	local status

	if [[ ${dry_run} -eq 1 ]]
	then
		show_cmd curl -fsS "${endpoint}"
		printf '%s\n' "+ printf '%s\\0%s\\0%s\\0notadmin' <nonce> ${user} <password> | openssl dgst -sha1 -hmac <shared secret>"
		echo "+ curl -sS -X POST -H 'Content-Type: application/json' --data-binary @- ${endpoint}  # {nonce, username: ${user}, password, admin: false, mac}"
		return 0
	fi

	nonce="$(curl -fsS --max-time 10 "${endpoint}" | sed -n 's/.*"nonce"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p')"
	[[ -n "${nonce}" ]] || die "no registration nonce from ${endpoint}"
	mac="$(printf '%s\0%s\0%s\0notadmin' "${nonce}" "${user}" "${password}" \
		| openssl dgst -sha1 -hmac "${shared_secret}" | sed 's/^.*= *//')"
	[[ "${mac}" =~ ^[0-9a-f]{40}$ ]] || die 'computing the registration HMAC failed'

	# nonce, user, password and mac are all [0-9a-zA-Z] here: safe in JSON
	response="$(printf '{"nonce":"%s","username":"%s","password":"%s","admin":false,"mac":"%s"}' \
		"${nonce}" "${user}" "${password}" "${mac}" \
		| curl -sS --max-time 30 -X POST -H 'Content-Type: application/json' --data-binary @- \
			-o /dev/null -w '%{http_code}' "${endpoint}")" || die "registering @${user} failed"
	status="${response}"
	[[ "${status}" == '200' ]] || die "registering @${user} failed with HTTP ${status}"
	log "registered @${user}:${SERVER_NAME}"
}

# run_test <binary> <url> <alice password> <bob password>: the test binary
# under env -i with a private HOME, XDG directories and TMPDIR (memory-only
# secrets: no keyring, no display, no session bus).
run_test () {
	if [[ $# -ne 4 ]]
	then
		echo 'run_test() requires 4 positional arguments' >&2
		echo 'run_test <binary> <url> <alice password> <bob password>' >&2
		exit 1
	fi

	local binary="${1}"
	local url="${2}"
	local alice_password="${3}"
	local bob_password="${4}"
	local sandbox="${run_dir}/sandbox"
	local status=0

	if [[ ${dry_run} -eq 1 ]]
	then
		echo "+ env -i PATH=... HOME=<run dir>/sandbox/home TMPDIR=<run dir>/sandbox/tmp XDG_*=<run dir>/sandbox/... \\"
		echo "    G_DEBUG=fatal-criticals HS_URL=${url} LATTICE_IT_SERVER_NAME=${SERVER_NAME} \\"
		echo "    LATTICE_IT_ALICE_PASSWORD=<random> LATTICE_IT_BOB_PASSWORD=<random> \\"
		echo "    LATTICE_IT_WAIT_SECONDS=${LATTICE_IT_WAIT_SECONDS} ${binary}"
		return 0
	fi

	mkdir -p "${sandbox}/home" "${sandbox}/tmp" "${sandbox}/runtime"
	chmod 0700 "${sandbox}/runtime"
	log "running $(basename "${binary}") (log: ${log_dir}/test-synapse.log)"
	env -i PATH="${PATH}" HOME="${sandbox}/home" TMPDIR="${sandbox}/tmp" \
		XDG_CONFIG_HOME="${sandbox}/home/.config" XDG_DATA_HOME="${sandbox}/home/.local/share" \
		XDG_CACHE_HOME="${sandbox}/home/.cache" XDG_STATE_HOME="${sandbox}/home/.local/state" \
		XDG_CONFIG_DIRS="${sandbox}/etc-xdg" XDG_RUNTIME_DIR="${sandbox}/runtime" \
		G_DEBUG=fatal-criticals HS_URL="${url}" LATTICE_IT_SERVER_NAME="${SERVER_NAME}" \
		LATTICE_IT_ALICE_PASSWORD="${alice_password}" LATTICE_IT_BOB_PASSWORD="${bob_password}" \
		LATTICE_IT_WAIT_SECONDS="${LATTICE_IT_WAIT_SECONDS}" \
		"${binary}" 2>&1 | tee "${log_dir}/test-synapse.log" || status=$?
	return "${status}"
}

main () {
	local build=""
	local binary
	local shared_secret
	local macaroon_secret
	local form_secret
	local alice_password
	local bob_password
	local url

	# ── options ──
	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			--dry-run) dry_run=1 ;;
			-h|--help) usage; exit 0 ;;
			--license) show_license; exit 0 ;;
			-*) echo "lattice-integration.sh: unknown option ${1}" >&2; usage >&2; exit 2 ;;
			*)
				if [[ -n "${build}" ]]
				then
					echo 'lattice-integration.sh: only one build directory' >&2
					usage >&2
					exit 2
				fi
				build="${1}"
				;;
		esac
		shift
	done
	if [[ -z "${build}" ]]
	then
		echo 'lattice-integration.sh requires a build directory' >&2
		echo 'lattice-integration.sh [--dry-run] <build dir>' >&2
		exit 2
	fi
	if [[ ! "${LATTICE_IT_STARTUP_TIMEOUT}" =~ ^[1-9][0-9]*$ || ! "${LATTICE_IT_WAIT_SECONDS}" =~ ^[1-9][0-9]*$ ]]
	then
		echo 'lattice-integration.sh: timeouts must be positive integers (seconds)' >&2
		exit 2
	fi
	binary="$(realpath -m "${build}/tests/integration/test-synapse")"
	container="lattice-it-$(date +%Y%m%d%H%M%S)-$$-${RANDOM}"

	# ── tools and the binary ──
	trap teardown EXIT
	trap 'on_signal INT' INT
	trap 'on_signal TERM' TERM
	trap 'on_signal HUP' HUP
	if [[ ${dry_run} -eq 0 ]]
	then
		check_tools
		[[ -x "${binary}" ]] || die "${binary} is not built (make integration-bin)"
	else
		echo "# dry run: nothing is pulled, started, written or registered"
		echo "# image: ${SYNAPSE_IMAGE}"
		echo "# container: ${container}"
	fi

	# ── scratch directories: data under the build tree, logs beside it ──
	if [[ ${dry_run} -eq 0 ]]
	then
		mkdir -p "${build}"
		log_dir="$(realpath -m "${build}/integration-logs")"
		rm -rf -- "${log_dir}"
		mkdir -p "${log_dir}"
		run_dir="$(mktemp -d "$(realpath -m "${build}")/integration-run.XXXXXX")"
		mkdir -m 0700 "${run_dir}/synapse"
	else
		run_dir="<run dir>"
	fi

	# ── per-run secrets ──
	shared_secret="$(random_hex 32)"
	macaroon_secret="$(random_hex 32)"
	form_secret="$(random_hex 32)"
	alice_password="$(random_hex 16)"
	bob_password="$(random_hex 16)"

	# ── the homeserver ──
	if [[ ${dry_run} -eq 1 ]]
	then
		echo "# ${run_dir}/synapse/homeserver.yaml:"
		write_config /dev/stdout "${shared_secret}" "${macaroon_secret}" "${form_secret}" | sed 's/^/#   /; s/ *$//'
	else
		write_config "${run_dir}/synapse/homeserver.yaml" "${shared_secret}" "${macaroon_secret}" "${form_secret}"
		chmod 0600 "${run_dir}/synapse/homeserver.yaml"
	fi
	generate_keys
	start_server
	find_url
	url="${hs_url}"
	wait_ready "${url}"

	# ── the users ──
	register_user "${url}" "${shared_secret}" alice "${alice_password}"
	register_user "${url}" "${shared_secret}" bob "${bob_password}"

	# ── the test ──
	run_test "${binary}" "${url}" "${alice_password}" "${bob_password}"
	if [[ ${dry_run} -eq 1 ]]
	then
		show_cmd podman rm --force --ignore --time 5 "${container}" "${container}-keys"
		echo "+ rm -rf -- ${run_dir}"
	else
		log 'passed'
	fi
}

main "$@"
