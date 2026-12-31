#!/usr/bin/env bash
# attach-release.sh - attach files to the Forgejo release of a tag
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Finds the release of the tag, or makes it, and uploads the files; one
# of the same name is replaced, so a job can run again.  The token goes to
# curl in a file, never on a command line, and is never printed.

set -euo pipefail

usage () {
	cat <<'EOF'
Usage: attach-release.sh [--help] [--license] TAG FILE...

Environment (a Forgejo job sets the last two):
  RELEASE_TOKEN      a token with the write:repository scope
  GITHUB_SERVER_URL  e.g. https://git.podbielniak.com
  GITHUB_REPOSITORY  e.g. zachpodbielniak/lattice

Example:
  ci/android/attach-release.sh v0.63.0 build/release-android-aarch64/dist/*
EOF
}

case "${1:-}" in
	-h|--help) usage; exit 0 ;;
	--license) echo 'AGPL-3.0-or-later'; exit 0 ;;
esac
if [[ $# -lt 2 ]]
then
	usage >&2
	exit 2
fi

: "${RELEASE_TOKEN:?set RELEASE_TOKEN (a token with write:repository)}"
api="${GITHUB_SERVER_URL:?}/api/v1/repos/${GITHUB_REPOSITORY:?}"
tag="${1}"
shift

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
(umask 077 && printf 'Authorization: token %s\n' "${RELEASE_TOKEN}" > "${work}/auth")

# request METHOD URL [CURL OPTION...]: the reply is in ${work}/reply, the
# HTTP status in ${code}
request () {
	local method="${1}"
	local url="${2}"
	shift 2
	code="$(curl -sS -o "${work}/reply" -w '%{http_code}' -X "${method}" -H "@${work}/auth" "$@" "${url}")"
}

# must WHAT: stop with Forgejo's own message unless the request worked
must () {
	if [[ "${code}" == 2?? ]]
	then
		return 0
	fi
	echo "attach-release: ${1}: HTTP ${code}" >&2
	# Forgejo can quote a refused token back
	sed "s|${RELEASE_TOKEN}|***|g" "${work}/reply" >&2
	echo >&2
	case "${code}" in
		401) echo 'attach-release: RELEASE_TOKEN was refused' >&2 ;;
		403) echo 'attach-release: the token needs the write:repository scope' >&2 ;;
	esac
	exit 1
}

request GET "${api}/releases/tags/${tag}"
if [[ "${code}" == 404 ]]
then
	jq -n --arg tag "${tag}" '{tag_name: $tag, name: ("lattice " + $tag)}' > "${work}/new"
	request POST "${api}/releases" -H 'Content-Type: application/json' --data-binary "@${work}/new"
	# the APK, the AppImage and the installer are built at the same time:
	# another job may have made it in between
	if [[ "${code}" != 2?? ]]
	then
		cp "${work}/reply" "${work}/refused"
		refused="${code}"
		request GET "${api}/releases/tags/${tag}"
		if [[ "${code}" != 2?? ]]
		then
			cp "${work}/refused" "${work}/reply"
			code="${refused}"
		fi
	fi
fi
must "the release of ${tag}"
cp "${work}/reply" "${work}/release"
id="$(jq -r '.id' "${work}/release")"

for file in "$@"
do
	name="$(basename "${file}")"
	while read -r old
	do
		request DELETE "${api}/releases/${id}/assets/${old}"
		must "replace ${name}"
	done < <(jq -r --arg name "${name}" '.assets[]? | select(.name == $name) | .id' "${work}/release")
	request POST "${api}/releases/${id}/assets?name=${name}" -F "attachment=@${file}"
	must "attach ${name}"
	echo "attached ${name} to ${tag}"
done
