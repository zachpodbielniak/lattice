#!/usr/bin/env bash
# lattice-appimage.sh - lattice as one file for other Linux distributions
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
#   tools/lattice-appimage.sh [-jN]
#
# `make appimage` runs it.  It works in the image of ci/appimage/Containerfile,
# made the first time and when that folder changes; with
# LATTICE_APPIMAGE_NATIVE=1 it works right here (CI, which is in that system
# already).  A copy of the sources is built in build/appimage/src, so nothing
# of this computer's own build is mixed in.  build/appimage/AppDir is what is
# packed, build/appimage/dist has the result.
#
# It has every library the program needs, except those that must match the
# computer's C library, display server and graphics driver ("system" below).
set -euo pipefail
# with one set, cd prints the folder it chose, and the paths below hold two lines
unset CDPATH

root="$(cd "$(dirname "$0")/.." && pwd -P)"
cd "$root"

# The AppImage runtime: the start of the file, which mounts the rest.
# https://github.com/AppImage/type2-runtime
readonly runtime_tag=20251108
declare -rA runtime_sha256=(
	[x86_64]=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
	[aarch64]=00cbdfcf917cc6c0ff6d3347d59e0ca1f7f45a6df1a428a0d6d8a78664d87444
)

# the version's commit and its time, which no copy of the sources has
sha="${LATTICE_GIT_SHA:-$(git rev-parse --short HEAD 2> /dev/null || echo unknown)}"
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct 2> /dev/null || date +%s)}"

if [[ -z "${LATTICE_APPIMAGE_NATIVE:-}" ]]
then
	tag="$(cat ci/appimage/Containerfile ci/appimage/packages.txt | sha256sum | cut -c1-12)"
	image="${LATTICE_APPIMAGE_IMAGE:-localhost/lattice-appimage:$tag}"
	podman image exists "$image" || podman build -f ci/appimage/Containerfile -t "$image" ci/appimage
	mkdir -p build/appimage/cargo-home
	exec podman run --rm --security-opt label=disable -v "$root:$root" -w "$root" \
		-e LATTICE_APPIMAGE_NATIVE=1 -e LATTICE_GIT_SHA="$sha" -e SOURCE_DATE_EPOCH \
		-e CARGO_HOME="$root/build/appimage/cargo-home" "$image" tools/lattice-appimage.sh "$@"
fi

arch="$(uname -m)"
if [[ -z "${runtime_sha256[$arch]:-}" ]]
then
	echo "lattice-appimage: no AppImage runtime is pinned for $arch" >&2
	exit 1
fi
jobs=("${1:--j$(nproc)}")
# below a make -jN its job slots are shared; another -j would undo that,
# with a warning
if [[ "${MAKEFLAGS:-}" == *--jobserver* ]]
then
	jobs=()
fi
# Ubuntu puts a newer Rust beside its own, in a folder of its own
rust="$(find /usr/lib -maxdepth 1 -name 'rust-1.*' | sort -V | tail -1)"
export PATH="${rust:+$rust/bin:}$PATH"
work="$root/build/appimage"
usr="$work/AppDir/usr"
libs="/usr/lib/$(gcc -print-multiarch)"
# where Ubuntu has GLib's own description, for the Tallow compiler
export TALLOW_GIR_PATH="$libs/gir-1.0"

# ── build ───────────────────────────────────────────────────────────────
mkdir -p "$work/src" "$work/dist"
# what was built there before stays: the submodules' build folders too
rsync -a --delete --exclude=.git --exclude=/build --exclude=/trees --exclude='/deps/**/build' ./ "$work/src/"
rm -rf build/appimage/stage build/appimage/AppDir
make -C "$work/src" "${jobs[@]}" RELOCATABLE=1 GIT_SHA="$sha" PREFIX=/usr LIBDIR=/usr/lib SYSCONFDIR=/etc \
	DESTDIR="$work/stage" install
version="$(make -s -C "$work/src" version)"
# the program has liblattice in it; what else was installed is for building
# against it
mkdir -p "$usr/bin" "$usr/share"
cp "$work/stage/usr/bin/lattice" "$usr/bin/"
strip "$usr/bin/lattice"
cp -r "$work/stage/usr/share/lattice" "$work/stage/usr/share/applications" "$work/stage/usr/share/icons" "$usr/share/"

# ── what the libraries load by name, not by linking ─────────────────────
mkdir -p "$usr/lib/gio/modules" "$usr/lib/gstreamer-1.0" "$usr/lib/libheif" "$usr/libexec/lattice/bundled" "$usr/libexec/glycin-loaders" \
	"$usr/libexec/poppler" \
	"$usr/share/glib-2.0/schemas"
cp "$libs/gio/modules/libgiognutls.so" "$libs/gio/modules/libdconfsettings.so" "$usr/lib/gio/modules/"
# only what lattice records and calls with, and plays: the containers and
# codecs of files people send, HLS and DASH of video links.  A plugin reads
# data from strangers, so not simply all of them.
absent=0
for plugin in alsa app audioconvert audiomixer audioparsers audioresample audiotestsrc autodetect avi coreelements \
	dash deinterlace dtls flac flv gio hls id3demux isomp4 jpeg jpegformat level libav matroska mpegpsdemux \
	mpegtsdemux mpg123 nice ogg opus opusparse pbtypes pipewire playback pulseaudio rtp rtpmanager sctp soup srtp \
	theora typefindfunctions video4linux2 videoconvertscale videofilter videoparsersbad videorate \
	videotestsrc volume vorbis vpx wavenc wavparse webrtc webrtcdsp zbar
do
	if ! cp "$libs/gstreamer-1.0/libgst$plugin.so" "$usr/lib/gstreamer-1.0/"
	then
		absent=1
	fi
done
if [[ "$absent" = 1 ]]
then
	echo "lattice-appimage: GStreamer plugins are missing" >&2
	exit 1
fi
cp "$libs/gstreamer1.0/gstreamer-1.0/gst-plugin-scanner" "$usr/libexec/"
# typing Chinese, Japanese and the like with ibus or fcitx
mkdir -p "$usr/lib/gtk-4.0/immodules"
cp "$libs"/gtk-4.0/4.0.0/immodules/*.so "$usr/lib/gtk-4.0/immodules/"
# where enchant looks below its prefix
mkdir -p "$usr/lib/$(basename "$libs")/enchant-2"
cp "$libs/enchant-2/enchant_hunspell.so" "$usr/lib/$(basename "$libs")/enchant-2/"
# the image loaders, at the path data/appimage/bwrap gives them.  It
# starts with /usr so that glycin does not look for it outside the sandbox.
cp -r /usr/libexec/glycin-loaders/. "$usr/libexec/glycin-loaders/"
cp -r /usr/share/glycin-loaders "$usr/share/"
sed -i 's|^Exec=/usr/|Exec=/usr/../lattice-app/usr/|' "$usr"/share/glycin-loaders/*/conf.d/*.conf
# the codecs of AVIF and HEIC (iPhone photos)
cp "$libs"/libheif/plugins/libheif-{aomdec,libde265}.so "$usr/lib/libheif/"
# what reads a PDF, in the same kind of sandbox (lattice-document-sandbox.c)
cp /usr/bin/pdfinfo /usr/bin/pdftoppm /usr/bin/pdftotext "$usr/libexec/poppler/"
install -m 0755 data/appimage/bwrap "$usr/libexec/lattice/bwrap"
cp /usr/bin/bwrap "$usr/libexec/lattice/bundled/"

# ── libraries ───────────────────────────────────────────────────────────
# The computer's own: its C library, and what its display server, graphics
# driver, sound server and font configuration come with and must agree with.
readonly system='^(ld-linux.*|lib(c|m|dl|rt|pthread|resolv|util|mvec|anl|BrokenLocale|nss_.*|gcc_s|stdc\+\+|GL|EGL|GLX|OpenGL|GLdispatch|GLESv2|gbm|drm|drm_.*|X11|X11-xcb|xcb|xcb-.*|wayland-client|wayland-server|fontconfig|freetype|asound|pipewire-0\.3|z|expat|p11-kit))\.so(\..*)?$'

is_elf () {
	[[ "$(head -c 4 "$1" | tail -c 3)" = ELF ]]
}

programs=()
while IFS= read -r file
do
	if is_elf "$file"
	then
		programs+=("$file")
	fi
done < <(find "$usr/bin" "$usr/lib" "$usr/libexec" -type f)
ldd "${programs[@]}" > "$work/ldd.txt" 2>&1 || true
if grep 'not found' "$work/ldd.txt" >&2
then
	echo "lattice-appimage: libraries are missing" >&2
	exit 1
fi
awk '$2 == "=>" && $3 ~ /^\// { print $1, $3 }' "$work/ldd.txt" | sort -u > "$work/needed.txt"
: > "$work/system-libraries.txt"
: > "$work/packed.txt"
while read -r name path
do
	if [[ "$name" =~ $system ]]
	then
		echo "$name" >> "$work/system-libraries.txt"
	elif [[ ! -e "$usr/lib/$name" ]]
	then
		cp -L "$path" "$usr/lib/$name"
		programs+=("$usr/lib/$name")
		echo "$path" >> "$work/packed.txt"
	fi
done < "$work/needed.txt"

# each finds the others beside it, whatever LD_LIBRARY_PATH says
chmod -R u+w "$work/AppDir"
for file in "${programs[@]}"
do
	case "$file" in
		# the loaders run in a sandbox without /proc, which $ORIGIN needs
		"$usr"/libexec/glycin-loaders/* | "$usr"/libexec/poppler/* | "$usr"/lib/libheif/*) rpath=/lattice-app/usr/lib ;;
		*) rpath="\$ORIGIN/$(realpath --relative-to="$(dirname "$file")" "$usr/lib")" ;;
	esac
	patchelf --force-rpath --set-rpath "$rpath" "$file"
done

# ── data ────────────────────────────────────────────────────────────────
cp /usr/share/glib-2.0/schemas/*.xml "$usr/share/glib-2.0/schemas/"
glib-compile-schemas "$usr/share/glib-2.0/schemas"
rsync -a --exclude=/cursors --exclude=icon-theme.cache /usr/share/icons/Adwaita "$usr/share/icons/"
mkdir -p "$usr/share/icons/hicolor"
cp /usr/share/icons/hicolor/index.theme "$usr/share/icons/hicolor/"
find "$usr/share/icons" -name icon-theme.cache -delete
rsync -a --exclude=/packages /usr/share/mime "$usr/share/"
if [[ -d /usr/share/gtksourceview-5 ]]
then
	cp -r /usr/share/gtksourceview-5 "$usr/share/"
fi

# the licences of all that is packed, for whoever gets this
mkdir -p "$usr/share/licenses"
cp LICENSE "$usr/share/licenses/lattice.txt"
{
	while IFS= read -r file
	do
		file="$(readlink -f "$file")"
		# dpkg knows a file by its path before or after the merge of /usr
		dpkg -S "$file" 2> /dev/null || dpkg -S "${file#/usr}"
	done < "$work/packed.txt" | sed 's/:.*//'
	printf '%s\n' glib-networking dconf-gsettings-backend glycin-loaders libheif-plugin-{aomdec,libde265} poppler-utils bubblewrap adwaita-icon-theme hicolor-icon-theme \
		gsettings-desktop-schemas shared-mime-info libenchant-2-2 ibus-gtk4 fcitx5-frontend-gtk4 gstreamer1.0-plugins-{base,good,bad} \
		gstreamer1.0-{libav,nice,pipewire,alsa,pulseaudio}
} | sort -u > "$work/packages.txt"
while IFS= read -r package
do
	cp -L "/usr/share/doc/$package/copyright" "$usr/share/licenses/$package.txt"
	dpkg-query -W -f '${Package} ${Version}\n' "$package" | head -1
done < "$work/packages.txt" > "$usr/share/licenses/packages.txt"

# ── the AppImage ────────────────────────────────────────────────────────
desktop="$usr/share/applications/org.lattice.Client.desktop"
sed -i -e 's|^Exec=.*|Exec=lattice --backend gtk4|' -e '/^TryExec=/d' "$desktop"
desktop-file-validate "$desktop"
cp "$desktop" "$work/AppDir/"
cp data/logo-256x256.png "$work/AppDir/org.lattice.Client.png"
ln -s org.lattice.Client.png "$work/AppDir/.DirIcon"
# no script in between: lattice sets itself up (src/util/lattice-relocate.c)
ln -s usr/bin/lattice "$work/AppDir/AppRun"

runtime="$work/runtime-$runtime_tag-$arch"
if ! echo "${runtime_sha256[$arch]}  $runtime" | sha256sum -c --status > /dev/null 2>&1
then
	curl -fsSL --retry 3 -o "$runtime" \
		"https://github.com/AppImage/type2-runtime/releases/download/$runtime_tag/runtime-$arch"
	echo "${runtime_sha256[$arch]}  $runtime" | sha256sum -c --quiet
fi
name="lattice-$version-$arch.AppImage"
rm -f build/appimage/dist/*.AppImage
mksquashfs "$work/AppDir" "$work/lattice.squashfs" -root-owned -noappend -no-xattrs -comp zstd \
	-Xcompression-level 19 -b 256K -quiet -no-progress
cat "$runtime" "$work/lattice.squashfs" > "$work/dist/$name"
rm -f build/appimage/lattice.squashfs
chmod 0755 "$work/dist/$name"
ls -lh "$work/dist"
