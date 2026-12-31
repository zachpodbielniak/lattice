#!/usr/bin/env bash
# lattice-ci.sh - the CI jobs, one function each (.gitlab-ci.yml)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: ci/lattice-ci.sh <job>
#
# Jobs (run from the repository root, inside the Fedora image built from
# ci/Containerfile, or a plain registry.fedoraproject.org/fedora:latest
# where `deps` installs the same packages first):
#
#   deps          install the build packages (make list-deps DISTRO=fedora)
#                 plus the CI extras; a no-op in the prebuilt image
#   submodules    git submodule update --init --recursive
#   build-tests   make clean all, make tests            (zero warnings)
#   sanitizers    make DEBUG=1 ASAN=1 UBSAN=1 clean all tests
#   no-toolkit    make GTK=0 TUI=0 clean lib            (layering proof),
#                 then make GST=0 clean all             (frontends without GStreamer)
#   ai            make AI=1 clean all tests, and an AI=0 build without one
#                 ai-glib symbol (the AI features, docs/ai/building.org)
#   checks        make layering-check docs-check gir gi-check
#   screenshots   make screenshots (headless mutter; artifacts)
#   tui-smoke     make tui-smoke (private tmux server)
#   gui-smoke     make gui-smoke (headless mutter, mock homeserver)
#   web-smoke     make web-smoke (the web frontend over curl; headless WebKitGTK screenshot)
#   lrg           the libregnum frontend: libregnum at a fixed tag, make
#                 LRG_BACKEND=1 clean all tests, lrg-cli-check on both kinds
#                 of build, lrg-smoke, lrg-drive and daemon-smoke (headless mutter)
#   windows-deps  install the Windows toolchain (ci/windows/packages.txt);
#                 a no-op in the image of ci/windows/Containerfile
#   windows       make WINDOWS=1 all windows-package windows-check: the
#                 installer, the zip, and the test programs under Wine
#                 (after windows-deps, not deps)
#   appimage-deps install what the AppImage is made of (ci/appimage/packages.txt,
#                 Ubuntu); a no-op in the image of ci/appimage/Containerfile
#   appimage      make appimage, without a container in the container, and
#                 start the result once (after appimage-deps, not deps)
#   integration   make test-integration as an unprivileged user (rootless
#                 podman inside the container; needs a runner that allows
#                 nested user namespaces; pulls the pinned Synapse image)
#
# Every build job fails on any compiler warning (AGENTS.md: zero
# warnings): the log is scanned for "warning:".
#
# Examples:
#   ci/lattice-ci.sh deps && ci/lattice-ci.sh submodules && ci/lattice-ci.sh build-tests
#   podman run --rm -v "$PWD:/src:Z" -w /src lattice-ci ci/lattice-ci.sh sanitizers

set -euo pipefail

# The packages CI needs beyond the build: headless GUI runs, the terminal
# smoke test, gi-check, fonts for screenshots, nested podman.
readonly -a CI_EXTRA_PACKAGES=(
	mutter dbus-daemon mesa-dri-drivers mesa-libEGL tmux python3-gobject git findutils procps-ng which
	libasan libubsan bubblewrap
	shadow-utils util-linux podman fuse-overlayfs slirp4netns passt curl openssl
	dejavu-sans-fonts dejavu-sans-mono-fonts google-noto-color-emoji-fonts
)

# The marker the prebuilt image (ci/Containerfile) leaves behind.
readonly IMAGE_MARKER="/etc/lattice-ci-image"

readonly LOG_DIR="ci-logs"

# The libregnum the `lrg` job builds against; clients/lrg needs at least
# this one.  LATTICE_CI_LRG_DIR names a checkout to use instead.
readonly LRG_TAG="v0.38.2"
readonly LRG_URL="https://gitlab.com/copyleft-games/libregnum.git"

usage () {
	echo 'lattice-ci.sh requires 1 positional argument'
	echo 'lattice-ci.sh <deps|submodules|build-tests|sanitizers|no-toolkit|checks|screenshots|tui-smoke|gui-smoke|web-smoke|lrg|windows-deps|windows|appimage-deps|appimage|integration>'
	exit 2
}

ncpu () {
	nproc 2>/dev/null || echo 2
}

# run_logged: runs "$@" with its output in ci-logs/<name>.log and on
# stdout, then fails if the compiler warned anywhere in it.
run_logged () {
	if [[ $# -lt 2 ]]
	then
		echo 'run_logged() requires a log name and a command'
		exit 2
	fi

	local name="${1}"
	shift
	local log="${LOG_DIR}/${name}.log"

	mkdir -p "${LOG_DIR}"
	"$@" 2>&1 | tee "${log}"
	if grep -nE '(^|[^-])warning:' "${log}" | grep -v 'g-ir-scanner' > "${LOG_DIR}/${name}.warnings"
	then
		echo "lattice-ci: ${name}: compiler warnings (zero-warnings policy):" >&2
		cat "${LOG_DIR}/${name}.warnings" >&2
		exit 1
	fi
	rm -f "${LOG_DIR}/${name}.warnings"
}

job_deps () {
	if [[ -e "${IMAGE_MARKER}" ]]
	then
		echo "lattice-ci: prebuilt image, packages already installed"
		return 0
	fi
	local -a build_packages

	dnf -y install make bash
	read -r -a build_packages <<< "$(make -s LRG_BACKEND=1 list-deps DISTRO=fedora)"
	dnf -y install "${build_packages[@]}" "${CI_EXTRA_PACKAGES[@]}"
	dnf clean all
}

job_submodules () {
	git config --global --add safe.directory '*'
	git submodule sync --recursive
	git submodule update --init --recursive
}

# gdk-pixbuf decodes through glycin, which sandboxes every loader with
# bubblewrap, with a fresh /dev (a devpts mount).  Under SELinux a
# container's container_t label forbids that mount, and every image test
# then fails with "the image could not be read".  Say so up front; the fix
# is the runner's container option, never turning the decoder sandbox off.
# The probe uses the same mounts glycin does.
require_bwrap () {
	if ! bwrap --unshare-all --die-with-parent --ro-bind /usr /usr --dev /dev \
		--symlink /usr/lib64 /lib64 --symlink /usr/lib /lib /usr/bin/true 2>/dev/null
	then
		echo "lattice-ci: bubblewrap cannot build its sandbox here, so image decoding (glycin) fails." >&2
		echo "lattice-ci: run the job container with --security-opt label=disable (docs/development/ci.org)." >&2
		exit 1
	fi
}

job_build_tests () {
	require_bwrap
	run_logged build make clean all -j"$(ncpu)"
	run_logged tests make tests -j"$(ncpu)"
}

job_sanitizers () {
	require_bwrap
	run_logged sanitizers make DEBUG=1 ASAN=1 UBSAN=1 clean all tests -j"$(ncpu)"
}

job_no_toolkit () {
	run_logged no-toolkit make GTK=0 TUI=0 clean lib -j"$(ncpu)"
	# a toolkit-free library: nothing from GTK, libadwaita or ncurses linked in
	if ldd build/release/liblattice-1.0.so.* | grep -E 'libgtk|libadwaita|libncurses'
	then
		echo "lattice-ci: liblattice links a toolkit" >&2
		exit 1
	fi
	# the frontends without GStreamer (no voice messages, no camera, video
	# through an external player only) still build, warning-free
	run_logged no-gst make GST=0 clean all -j"$(ncpu)"
}

job_checks () {
	run_logged checks-build make all -j"$(ncpu)"
	make layering-check
	make encoding-check
	make docs-check
	run_logged gir make gir
	make gi-check
}

job_screenshots () {
	run_logged screenshots-build make all -j"$(ncpu)"
	make screenshots
}

job_tui_smoke () {
	run_logged tui-smoke-build make all -j"$(ncpu)"
	make tui-smoke
}

job_gui_smoke () {
	run_logged gui-smoke-build make all -j"$(ncpu)"
	make gui-smoke
}

job_web_smoke () {
	# WebKitGTK's web process runs in bubblewrap, like glycin's loaders
	require_bwrap
	run_logged web-smoke-build make all -j"$(ncpu)"
	make web-smoke
}

# libregnum with the two dependencies its library cannot do without, over
# https (its submodule URLs are ssh); the others are optional and skipped.
fetch_libregnum () {
	if [[ $# -ne 1 ]]
	then
		echo 'fetch_libregnum() requires a directory'
		exit 2
	fi

	rm -rf -- "${1}"
	git clone --depth 1 --branch "${LRG_TAG}" "${LRG_URL}" "${1}"
	git -C "${1}" -c url.https://gitlab.com/.insteadOf=git@gitlab.com: \
		submodule update --init --recursive deps/graylib deps/yaml-glib
}

job_lrg () {
	local dir="${LATTICE_CI_LRG_DIR:-}"
	local -a with

	require_bwrap
	if [[ -z "${dir}" ]]
	then
		dir="${PWD}/ci-libregnum"
		fetch_libregnum "${dir}"
	fi
	with=(LRG_BACKEND=1 "LRG_DIR=${dir}")
	# first a build without it, which must say so and need no checkout
	run_logged lrg0-build make clean all -j"$(ncpu)"
	make lrg-cli-check
	# libregnum by itself first: raylib's bundled code warns, and the
	# zero-warnings check is for ours
	make "${with[@]}" lrg-lib
	run_logged lrg-build make "${with[@]}" clean all -j"$(ncpu)"
	make "${with[@]}" lrg-cli-check
	run_logged lrg-tests make "${with[@]}" tests -j"$(ncpu)"
	make "${with[@]}" lrg-smoke
	make "${with[@]}" lrg-drive
	# the client behind a daemon: laid out in a test, and as programs
	tools/lattice-test-daemon.sh build/release lrgui-live
	make "${with[@]}" daemon-smoke
}

# The cross build has a toolchain of its own and none of the Linux libraries.
job_windows_deps () {
	local -a packages

	if command -v x86_64-w64-mingw32ucrt-gcc > /dev/null && command -v makensis > /dev/null && command -v wine > /dev/null
	then
		echo "lattice-ci: the Windows toolchain is already installed"
		return 0
	fi
	read -r -d '' -a packages < <(grep -v '^#' ci/windows/packages.txt; printf '\0')
	dnf -y install --setopt=install_weak_deps=False "${packages[@]}"
	dnf clean all
}

job_windows () {
	run_logged windows-build make WINDOWS=1 all windows-tests windows-package -j"$(ncpu)"
	# windows-package only warns when it cannot make the installer
	if ! ls build/release-win-x86_64/dist/*-setup.exe build/release-win-x86_64/dist/*.zip
	then
		echo "lattice-ci: the installer or the zip is missing" >&2
		exit 1
	fi
	make WINDOWS=1 windows-check 2>&1 | tee "${LOG_DIR}/windows-check.log"
}

# Built on Ubuntu, whose C library is older than Fedora's: the result runs on
# both.
job_appimage_deps () {
	local -a packages

	if command -v patchelf > /dev/null && command -v mksquashfs > /dev/null && [[ -d /usr/libexec/glycin-loaders ]]
	then
		echo "lattice-ci: what the AppImage is made of is already installed"
		return 0
	fi
	read -r -d '' -a packages < <(grep -v '^#' ci/appimage/packages.txt; printf '\0')
	apt-get update
	DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "${packages[@]}"
}

job_appimage () {
	local -a images

	export LATTICE_APPIMAGE_NATIVE=1
	run_logged appimage make appimage -j"$(ncpu)"
	# unpacked, not mounted: a job container has no /dev/fuse
	images=(build/appimage/dist/lattice-*.AppImage)
	"${images[0]}" --appimage-extract-and-run --version
}

# The integration test refuses root podman (rootless only), so it runs
# as an unprivileged user with its own subordinate ids.
job_integration () {
	local user="lattice-ci"

	run_logged integration-build make all integration-bin -j"$(ncpu)"
	if [[ "$(id -u)" -ne 0 ]]
	then
		make test-integration
		return 0
	fi
	if ! id "${user}" > /dev/null 2>&1
	then
		useradd --create-home "${user}"
	fi
	if ! grep -q "^${user}:" /etc/subuid
	then
		echo "${user}:200000:65536" >> /etc/subuid
		echo "${user}:200000:65536" >> /etc/subgid
	fi
	chown -R "${user}:${user}" .
	install -d -o "${user}" -g "${user}" -m 0700 "/tmp/${user}-runtime"
	runuser -u "${user}" -- env HOME="/home/${user}" XDG_RUNTIME_DIR="/tmp/${user}-runtime" make test-integration
}

job_ai () {
	require_bwrap
	run_logged ai-build make AI=1 clean all -j"$(ncpu)"
	if ! build/release/lattice --version | grep -qx 'ai: yes'
	then
		echo "lattice-ci: an AI=1 build does not report ai: yes" >&2
		exit 1
	fi
	run_logged ai-tests make AI=1 tests -j"$(ncpu)"
	run_logged ai0-build make AI=0 clean all -j"$(ncpu)"
	if ! build/release/lattice --version | grep -qx 'ai: no'
	then
		echo "lattice-ci: an AI=0 build does not report ai: no" >&2
		exit 1
	fi
	# AI=0 means none of ai-glib is in the library or the binary
	if nm -D --defined-only build/release/liblattice-1.0.so.* build/release/lattice | grep -E ' T ai_'
	then
		echo "lattice-ci: an AI=0 build exports ai-glib symbols" >&2
		exit 1
	fi
}

main () {
	if [[ $# -ne 1 ]]
	then
		usage
	fi

	local job="${1}"

	case "${job}" in
		deps) job_deps ;;
		submodules) job_submodules ;;
		build-tests) job_build_tests ;;
		sanitizers) job_sanitizers ;;
		no-toolkit) job_no_toolkit ;;
		ai) job_ai ;;
		checks) job_checks ;;
		screenshots) job_screenshots ;;
		tui-smoke) job_tui_smoke ;;
		gui-smoke) job_gui_smoke ;;
		web-smoke) job_web_smoke ;;
		lrg) job_lrg ;;
		windows-deps) job_windows_deps ;;
		windows) job_windows ;;
		appimage-deps) job_appimage_deps ;;
		appimage) job_appimage ;;
		integration) job_integration ;;
		*) usage ;;
	esac
}

main "$@"
