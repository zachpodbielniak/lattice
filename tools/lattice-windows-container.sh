#!/usr/bin/env bash
# lattice-windows-container.sh - runs a command in the Windows toolchain image
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
#   tools/lattice-windows-container.sh make WINDOWS=1 -j8
#
# The image is ci/windows/Containerfile's, built the first time and again
# when that folder changes (its tag is a hash of it).  This tree
# is mounted where it is, so paths in what the compiler says are right.
set -euo pipefail
# with one set, cd prints the folder it chose, and the paths below hold two lines
unset CDPATH
root="$(cd "$(dirname "$0")/.." && pwd -P)"
tag="$(cat "$root/ci/windows/Containerfile" "$root/ci/windows/packages.txt" | sha256sum | cut -c1-12)"
image="${LATTICE_WINDOWS_IMAGE:-localhost/lattice-windows:$tag}"
podman image exists "$image" || podman build -f "$root/ci/windows/Containerfile" -t "$image" "$root/ci/windows"
mkdir -p "$root/build/cargo-home"
# a worktree's git data lies outside it: read-only, for the version's commit
git_dir="$(cd "$root" && cd "$(git rev-parse --git-common-dir)" && pwd -P)"
exec podman run --rm --security-opt label=disable -v "$root:$root" -v "$git_dir:$git_dir:ro" -w "$root" \
	-e CARGO_HOME="$root/build/cargo-home" -e LATTICE_MSYS2_MIRROR "$image" "$@"
