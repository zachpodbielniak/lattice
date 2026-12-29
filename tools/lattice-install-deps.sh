#!/usr/bin/env bash
# lattice-install-deps.sh - install or list lattice build packages
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: lattice-install-deps.sh <install|list> [fedora|debian|arch|macos]
#
# The distribution is detected from /etc/os-release (ID, then ID_LIKE),
# macOS from uname, unless given.  `install` refuses on an ostree/bootc host (Silverblue,
# Immutablue, ...): there the packages belong in the image build, and
# `list` prints them for that purpose.  With LRG_BACKEND=1 in the
# environment the libregnum frontend's packages are included.

# macOS runs this with bash 3.2: no associative arrays.

set -euo pipefail

packages_for () {
	case "${1}" in
		fedora) echo "gcc make pkgconf-pkg-config git glib2-devel gtk4-devel libadwaita-devel ncurses-devel libsoup3-devel json-glib-devel libyaml-devel cmark-devel openssl-devel libsecret-devel sqlcipher-devel luajit-devel libffi-devel libarchive-devel gdk-pixbuf2-devel glycin-devel gobject-introspection-devel cargo rust qrencode-devel zbar-devel gstreamer1-devel gstreamer1-plugins-base-devel gstreamer1-plugins-bad-free-devel gstreamer1-plugins-good gstreamer1-plugins-bad-free libnice-gstreamer1 pipewire-gstreamer vte291-gtk4-devel enchant2-devel libspelling-devel gtksourceview5-devel hunspell-en-US webkitgtk6.0-devel curl yt-dlp gstreamer1-plugin-libav ffmpeg-free libdex-devel libxml2-devel" ;;
		debian) echo "gcc make pkg-config git libglib2.0-dev libgtk-4-dev libadwaita-1-dev libncurses-dev libsoup-3.0-dev libjson-glib-dev libyaml-dev libcmark-dev libssl-dev libsecret-1-dev libsqlcipher-dev libluajit-5.1-dev libffi-dev libarchive-dev libgdk-pixbuf-2.0-dev libglycin-2-dev gobject-introspection libgirepository1.0-dev libgirepository-2.0-dev cargo rustc libqrencode-dev libzbar-dev libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-nice gstreamer1.0-pipewire libvte-2.91-gtk4-dev libenchant-2-dev libspelling-1-dev libgtksourceview-5-dev hunspell-en-us libwebkitgtk-6.0-dev curl yt-dlp gstreamer1.0-libav ffmpeg libdex-dev libxml2-dev" ;;
		arch) echo "gcc make pkgconf git glib2 gtk4 libadwaita ncurses libsoup3 json-glib libyaml cmark openssl libsecret sqlcipher luajit libffi libarchive gdk-pixbuf2 glycin gobject-introspection rust qrencode zbar gstreamer gst-plugins-base gst-plugins-good gst-plugins-bad libnice gst-plugin-pipewire vte4 enchant libspelling gtksourceview5 hunspell-en_us webkitgtk-6.0 curl yt-dlp gst-libav ffmpeg libdex libxml2" ;;
		# Homebrew; the runtime half is also in Formula/lattice.rb
		macos) echo "make pkgconf rust gobject-introspection adwaita-icon-theme cmark enchant gdk-pixbuf glib gstreamer gtk4 json-glib libadwaita libarchive libnice-gstreamer libsecret libsoup libspelling libyaml luajit ncurses openssl@4 qrencode sqlcipher webp-pixbuf-loader zbar" ;;
		*) return 1 ;;
	esac
}

# lrg_packages_for: what LRG_BACKEND=1 needs beyond that, to build libregnum
# (another checkout, LRG_DIR) and to link its archive into the binary.  It
# finds python3, gjs and OpenXR by itself and links them when they are there.
lrg_packages_for () {
	case "${1}" in
		fedora) echo "zlib-ng-compat-devel libpq-devel sqlite-devel fribidi-devel harfbuzz-devel readline-devel wayland-devel wayland-protocols-devel libxkbcommon-devel libX11-devel libXcursor-devel libXext-devel libXfixes-devel libXi-devel libXinerama-devel libXrandr-devel mesa-libGL-devel alsa-lib-devel python3-devel" ;;
		debian) echo "zlib1g-dev libpq-dev libsqlite3-dev libfribidi-dev libharfbuzz-dev libreadline-dev libwayland-dev wayland-protocols libxkbcommon-dev libx11-dev libxcursor-dev libxext-dev libxfixes-dev libxi-dev libxinerama-dev libxrandr-dev libgl-dev libasound2-dev python3-dev" ;;
		arch) echo "zlib postgresql-libs sqlite fribidi harfbuzz readline wayland wayland-protocols libxkbcommon libx11 libxcursor libxext libxfixes libxi libxinerama libxrandr mesa alsa-lib python" ;;
		*) return 1 ;;
	esac
}

detect_distro () {
	local id=""
	local id_like=""

	if [[ "$(uname -s)" == Darwin ]]
	then
		echo macos
		return 0
	fi

	if [[ -r /etc/os-release ]]
	then
		# shellcheck disable=SC1091
		. /etc/os-release
		id="${ID:-}"
		id_like="${ID_LIKE:-}"
	fi

	for candidate in ${id} ${id_like}
	do
		case "${candidate}" in
			fedora|rhel|centos|rocky|almalinux) echo fedora; return 0 ;;
			debian|ubuntu|linuxmint|pop) echo debian; return 0 ;;
			arch|manjaro|endeavouros|cachyos) echo arch; return 0 ;;
		esac
	done
	return 1
}

# Homebrew's brew: on PATH, else where its installer puts it (Apple
# Silicon, Intel) when the shell profile has not run `brew shellenv` yet.
find_brew () {
	local candidate

	if command -v brew > /dev/null 2>&1
	then
		command -v brew
		return 0
	fi
	for candidate in /opt/homebrew/bin/brew /usr/local/bin/brew
	do
		if [[ -x "${candidate}" ]]
		then
			echo "${candidate}"
			return 0
		fi
	done
	return 1
}

# macOS: the compiler comes from Apple, everything else from Homebrew.
# Neither is installed from here: both are a person's decision (Xcode's
# licence, Homebrew's installer script), so a missing one is named with
# the command that installs it.
install_macos () {
	if [[ $# -ne 1 ]]
	then
		echo 'install_macos() requires 1 positional argument'
		echo 'install_macos <packages>'
		exit 1
	fi

	local packages="${1}"
	local brew

	if ! xcode-select -p > /dev/null 2>&1
	then
		echo 'install-deps: no compiler; run "xcode-select --install", then "make install-deps" again' >&2
		exit 1
	fi
	if ! brew="$(find_brew)"
	then
		echo 'install-deps: Homebrew is not installed; install it from https://brew.sh, then run "make install-deps" again' >&2
		exit 1
	fi
	# already installed packages are left as they are
	# shellcheck disable=SC2086
	"${brew}" install ${packages}
	echo 'install-deps: done; next: git submodule update --init --recursive && make'
	if ! command -v brew > /dev/null 2>&1
	then
		echo "install-deps: ${brew} is not on PATH; the build finds it, but for your shell add: eval \"\$(${brew} shellenv)\"" >&2
	fi
}

main () {
	if [[ $# -lt 1 || $# -gt 2 ]]
	then
		echo 'lattice-install-deps.sh requires 1 or 2 positional arguments'
		echo 'lattice-install-deps.sh <install|list> [fedora|debian|arch|macos]'
		exit 1
	fi

	local action="${1}"
	local distro="${2:-}"

	if [[ -z "${distro}" ]]
	then
		if ! distro="$(detect_distro)"
		then
			echo "install-deps: unsupported distribution; pass DISTRO=fedora|debian|arch|macos" >&2
			exit 1
		fi
	fi

	local packages
	if ! packages="$(packages_for "${distro}")"
	then
		echo "install-deps: unknown distribution '${distro}' (fedora|debian|arch|macos)" >&2
		exit 1
	fi

	# make hands its command line on: `make LRG_BACKEND=1 list-deps`
	if [[ "${LRG_BACKEND:-0}" == 1 ]]
	then
		local more
		if ! more="$(lrg_packages_for "${distro}")"
		then
			echo "install-deps: the libregnum frontend (LRG_BACKEND=1) is not available on ${distro}" >&2
			exit 1
		fi
		packages="${packages} ${more}"
	fi

	case "${action}" in
		list)
			echo "${packages}"
			;;
		install)
			# Homebrew refuses to run as root and needs no sudo
			if [[ "${distro}" == macos ]]
			then
				install_macos "${packages}"
				return
			fi
			if [[ -e /run/ostree-booted ]]
			then
				echo "install-deps: this is an ostree/bootc host; add these to the image instead:" >&2
				echo "  ${packages}" >&2
				exit 1
			fi
			# root installs directly (containers, chroots: often no sudo);
			# anyone else goes through sudo
			local -a as_root=()
			if [[ ${EUID} -ne 0 ]]
			then
				if ! command -v sudo > /dev/null 2>&1
				then
					echo 'install-deps: not root and no sudo; run as root or install sudo' >&2
					exit 1
				fi
				as_root=(sudo)
			fi
			# shellcheck disable=SC2086
			case "${distro}" in
				fedora) "${as_root[@]}" dnf install -y ${packages} ;;
				debian) "${as_root[@]}" apt-get update && "${as_root[@]}" apt-get install -y ${packages} ;;
				# a full upgrade with the install: Arch does not support partial upgrades
				arch) "${as_root[@]}" pacman -Syu --needed --noconfirm ${packages} ;;
			esac
			;;
		*)
			echo "install-deps: unknown action '${action}' (install|list)" >&2
			exit 1
			;;
	esac
}

main "$@"
