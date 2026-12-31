#!/usr/bin/env bash
# lattice-appimage-check.sh - the GUI smoke test, with the AppImage
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
#   tools/lattice-appimage-check.sh BUILD_DIR
#
# `make appimage-check` runs it.  tools/lattice-gui-smoke.sh takes a build
# folder; here that is build/appimage/check, where `lattice` is the AppImage
# and the mock homeserver is BUILD_DIR's.  Headless, as everything there.
set -euo pipefail
unset CDPATH

if [[ $# -ne 1 ]]
then
	echo 'lattice-appimage-check.sh requires a build directory' >&2
	exit 2
fi
images=(build/appimage/dist/lattice-*.AppImage)
if [[ ! -x "${images[0]}" ]]
then
	echo 'lattice-appimage-check: run make appimage first' >&2
	exit 1
fi
check=build/appimage/check
mkdir -p "$check/tests"
ln -sfn "$(realpath "${images[0]}")" "$check/lattice"
ln -sfn "$(realpath "$1/tests/lattice-mock-hs")" "$check/tests/lattice-mock-hs"
"$check/lattice" --version
exec tools/lattice-gui-smoke.sh "$check"
