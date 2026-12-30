#!/usr/bin/env bash
# lattice-windows-package.sh - the zip and the installer for Windows
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
#   tools/lattice-windows-package.sh OUTDIR SYSROOT VERSION
#
# `make WINDOWS=1 windows-package` runs it.  OUTDIR/stage becomes what is
# installed: bin/ with lattice.exe and every library it needs (found by
# reading the import tables, so none is forgotten or carried along for
# nothing), GTK's data, lattice's themes.  OUTDIR/dist gets the zip and,
# where makensis is, the installer.
set -euo pipefail
# with one set, cd prints the folder it chose, and the paths below hold two lines
unset CDPATH

out="${1:?usage: $0 OUTDIR SYSROOT VERSION}"
root="$(cd "${2:?}" && pwd -P)/ucrt64"
version="${3:?}"
objdump=x86_64-w64-mingw32ucrt-objdump
strip=x86_64-w64-mingw32ucrt-strip
here="$(cd "$(dirname "$0")/.." && pwd -P)"
stage="$out/stage"

rm -rf "$stage"
mkdir -p "$stage/bin" "$stage/lib/gio/modules" "$stage/lib/gdk-pixbuf-2.0/2.10.0/loaders" \
	"$stage/share/glib-2.0/schemas" "$stage/share/icons" "$stage/share/lattice" "$stage/etc" "$out/dist"

$strip -o "$stage/bin/lattice.exe" "$out/lattice.exe"
# TLS for every connection
cp "$root/lib/gio/modules/libgiognutls.dll" "$stage/lib/gio/modules/"
# the pictures lattice shows, and no other decoder: each one reads files
# from strangers.  data/windows/loaders.cache names exactly these.
for l in png jpeg gif webp bmp; do
	cp "$root/lib/gdk-pixbuf-2.0/2.10.0/loaders/libpixbufloader-$l.dll" "$stage/lib/gdk-pixbuf-2.0/2.10.0/loaders/"
done
cp "$root/lib/gdk-pixbuf-2.0/2.10.0/loaders/pixbufloader_svg.dll" "$stage/lib/gdk-pixbuf-2.0/2.10.0/loaders/"
cp "$here/data/windows/loaders.cache" "$stage/lib/gdk-pixbuf-2.0/2.10.0/"
# opens a link in the browser
cp "$root/bin/gspawn-win64-helper.exe" "$root/bin/gspawn-win64-helper-console.exe" "$stage/bin/"

# every library those need, and what these need in turn
imports() { $objdump -p "$@" | sed -n 's/^\s*DLL Name: //p' | sort -u; }
while :; do
	new=0
	mapfile -t files < <(find "$stage" -name '*.dll' -o -name '*.exe')
	while read -r dll; do
		[ -e "$stage/bin/$dll" ] && continue
		if [ -e "$root/bin/$dll" ]; then
			cp "$root/bin/$dll" "$stage/bin/"
			new=1
		elif [ -e "/usr/x86_64-w64-mingw32ucrt/sys-root/mingw/bin/$dll" ]; then
			cp "/usr/x86_64-w64-mingw32ucrt/sys-root/mingw/bin/$dll" "$stage/bin/"
			new=1
		else
			echo "$dll" >> "$out/system-dlls.tmp"
		fi
	done < <(imports "${files[@]}")
	[ "$new" = 1 ] || break
done
sort -uf "$out/system-dlls.tmp" > "$out/system-dlls.txt"
rm -f "$out/system-dlls.tmp"

cp "$root"/share/glib-2.0/schemas/*.xml "$stage/share/glib-2.0/schemas/"
glib-compile-schemas "$stage/share/glib-2.0/schemas"
cp -r "$root/share/icons/Adwaita" "$root/share/icons/hicolor" "$stage/share/icons/"
rm -rf "$stage/share/icons/Adwaita/cursors"
cp -r "$root/etc/fonts" "$stage/etc/"
mkdir -p "$stage/etc/ssl"
cp -L "$root/etc/ssl/cert.pem" "$stage/etc/ssl/"
if [ -d "$root/share/fontconfig" ]; then cp -r "$root/share/fontconfig" "$stage/share/"; fi
cp -r "$here/data/themes" "$stage/share/lattice/"
cp "$here/LICENSE" "$stage/LICENSE.txt"
# the libraries' own licences, for whoever gets this
mkdir -p "$stage/share/licenses"
cp -r "$root/share/licenses/." "$stage/share/licenses/"
cp "$(dirname "$root")/packages.txt" "$stage/share/licenses/msys2-packages.txt"
find "$stage" -name '*.dll.a' -delete

name="lattice-$version-windows-x86_64"
rm -f "$out/dist/$name".*
rm -rf "${out:?}/${name:?}"
cp -r "$stage" "$out/$name"
(cd "$out" && bsdtar -a -cf "dist/$name.zip" "$name")
rm -rf "${out:?}/$name"
if command -v makensis >/dev/null; then
	makensis -V2 -DVERSION="$version" -DSTAGE="$(cd "$stage" && pwd -P)" -DICON="$(cd "$out" && pwd -P)/lattice.ico" \
		-DOUTFILE="$(cd "$out/dist" && pwd -P)/$name-setup.exe" "$here/data/windows/lattice.nsi"
fi
ls -lh "$out/dist"
