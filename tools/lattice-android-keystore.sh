#!/usr/bin/env bash
# lattice-android-keystore.sh - make the release key of the Android app, once
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# `make ANDROID=1 keystore` runs this.  Android installs an update only
# when the key of the installed app signed it, so there is one key for the
# life of the app.  The password is asked for, never an argument.

set -euo pipefail

usage () {
	cat <<'EOF'
Usage: lattice-android-keystore.sh [--help] [--license] LIBREDROID CONFIG_DIR KEYSTORE CERT_FILE

Makes KEYSTORE (PKCS12, RSA 4096) with `libredroid keystore` from
CONFIG_DIR/libredroid.yaml, and writes the SHA-256 of its certificate,
which is public, to CERT_FILE.  An existing KEYSTORE is never replaced.

The password is asked for twice, or taken from ANDROID_KEYSTORE_PASSWORD.

Example:
  make ANDROID=1 LIBREDROID_DIR=~/libredroid keystore
EOF
}

case "${1:-}" in
	-h|--help) usage; exit 0 ;;
	--license) echo 'AGPL-3.0-or-later'; exit 0 ;;
esac
if [[ $# -ne 4 ]]
then
	usage >&2
	exit 2
fi

libredroid="${1}"
config_dir="${2}"
keystore="${3}"
cert_file="${4}"

if [[ -e "${keystore}" ]]
then
	echo "keystore: ${keystore} exists already; a signing key is never replaced" >&2
	exit 1
fi
if [[ -z "${ANDROID_KEYSTORE_PASSWORD:-}" ]]
then
	read -rsp 'Password for the new release key (6 characters or more): ' ANDROID_KEYSTORE_PASSWORD
	echo
	read -rsp 'Again: ' again
	echo
	if [[ "${ANDROID_KEYSTORE_PASSWORD}" != "${again}" ]]
	then
		echo 'keystore: the passwords differ' >&2
		exit 1
	fi
fi
if [[ ${#ANDROID_KEYSTORE_PASSWORD} -lt 6 ]]
then
	echo 'keystore: the password is too short (6 characters or more)' >&2
	exit 1
fi
export ANDROID_KEYSTORE_PASSWORD

(umask 077 && mkdir -p "$(dirname "${keystore}")")
log="$("${libredroid}" keystore --out "${keystore}" "${config_dir}" 2>&1)" || { echo "${log}" >&2; exit 1; }
chmod 600 "${keystore}"
cert="$(tr -d ':' <<< "${log}" | grep -oiE '[0-9a-f]{64}' | head -n 1 | tr '[:upper:]' '[:lower:]' || true)"
if [[ -z "${cert}" ]]
then
	echo "${log}" >&2
	echo 'keystore: libredroid printed no certificate SHA-256' >&2
	exit 1
fi
echo "${cert}" > "${cert_file}"
echo "The release key:  ${keystore}  (back it up with its password)"
echo "Its certificate:  ${cert_file}  (public; commit it)"
echo "For Forgejo:      base64 -w0 ${keystore}   ->  secret RELEASE_KEYSTORE_BASE64"
