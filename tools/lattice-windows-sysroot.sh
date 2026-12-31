#!/usr/bin/env bash
# lattice-windows-sysroot.sh - the Windows libraries `make WINDOWS=1` links
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
#   tools/lattice-windows-sysroot.sh DIR
#
# Puts MSYS2's UCRT64 packages (GTK, libadwaita, SQLCipher, ...) and what
# they depend on under DIR/ucrt64, unpacked, never installed: no root, and
# nothing of this computer changes.  The package index is signed: it has to
# carry the signature of one of the keys pinned below, or nothing is used.
# It says the SHA-256 of each package, and every download is checked
# against that.  A package that is already there is not fetched again.
# DIR/packages.txt names the versions, for the notes of a build.
set -euo pipefail
# with one set, cd prints the folder it chose, and the paths below hold two lines
unset CDPATH

mirror="${LATTICE_MSYS2_MIRROR:-https://mirror.msys2.org/mingw/ucrt64}"
dir="${1:?usage: $0 DIR}"
packages=(gtk4 libadwaita glib2 libsoup3 glib-networking json-glib libyaml cmark openssl sqlcipher
          libsecret libarchive qrencode zbar gdk-pixbuf2 librsvg libwebp webp-pixbuf-loader
          adwaita-icon-theme hicolor-icon-theme ca-certificates)

mkdir -p "$dir/cache" "$dir/ucrt64"
dir="$(cd "$dir" && pwd -P)"

# Who may sign the index: MSYS2's packagers (https://www.msys2.org/dev/keyring/).
# ci/windows/msys2-keys.gpg has the keys; a key in it that is not named
# here counts for nothing.  How to change them: docs/development/windows.org.
signers=(5F944B027F7FE2091985AA2EFA11531AA0AA7F57   # Christoph Reiter (lazka)
         87771331B3F1FF5263856A6D974C8BE49078F532)  # David Macek (Elieux)
keyring="$(cd "$(dirname "$0")/.." && pwd -P)/ci/windows/msys2-keys.gpg"
command -v gpgv > /dev/null || { echo "windows sysroot: gpgv is not installed" >&2; exit 1; }

# index_is_signed: whether $dir/ucrt64.db.new has a good signature by one of
# the signers.  VALIDSIG ends with the fingerprint of the primary key; an
# expired or revoked key gives EXPKEYSIG or REVKEYSIG and no GOODSIG.
index_is_signed() {
	local status signer
	status="$(gpgv --keyring "$keyring" --status-fd 1 "$dir/ucrt64.db.sig" "$dir/ucrt64.db.new" 2>"$dir/gpgv.log")" \
		|| return 1
	grep -q '^\[GNUPG:\] GOODSIG ' <<< "$status" || return 1
	signer="$(sed -n 's/^\[GNUPG:\] VALIDSIG .* \([0-9A-F]\{40\}\)$/\1/p' <<< "$status")"
	[[ " ${signers[*]} " == *" $signer "* && ${#signer} -eq 40 ]]
}

# The mirrors behind the address are not all equally new, so the index and
# its signature may come from two different days: tried again, a few times.
rm -f "$dir/ucrt64.db"
for try in 1 2 3 4; do
	curl -fsSL --proto '=https' --retry 3 -o "$dir/ucrt64.db.new" "$mirror/ucrt64.db"
	curl -fsSL --proto '=https' --retry 3 -o "$dir/ucrt64.db.sig" "$mirror/ucrt64.db.sig"
	if index_is_signed; then
		mv "$dir/ucrt64.db.new" "$dir/ucrt64.db"
		break
	fi
	[ "$try" = 4 ] || sleep 5
done
if [ ! -e "$dir/ucrt64.db" ]; then
	echo "windows sysroot: the package index is not signed by a key of MSYS2 this tree knows; nothing was used" >&2
	cat "$dir/gpgv.log" >&2
	exit 1
fi

# name, file and checksum of every package needed, dependencies resolved
python3 -I - "$dir/ucrt64.db" "${packages[@]}" > "$dir/wanted.txt" <<'PY'
import re, subprocess, sys

PREFIX = "mingw-w64-ucrt-x86_64-"
# what a compiler or a shell brings, or programs of no use to lattice
SKIP = {PREFIX + n for n in ("python", "gcc", "binutils", "headers", "crt")}

raw = subprocess.run(["zstd", "-dcq", sys.argv[1]], capture_output=True)
if raw.returncode != 0:
    raw = subprocess.run(["gzip", "-dc", sys.argv[1]], capture_output=True, check=True)
import io, tarfile
packages, provides = {}, {}
with tarfile.open(fileobj=io.BytesIO(raw.stdout)) as tar:
    for member in tar:
        if not member.isfile() or not member.name.endswith("/desc"):
            continue
        fields, key = {}, None
        for line in tar.extractfile(member).read().decode().splitlines():
            if line.startswith("%") and line.endswith("%"):
                key = line.strip("%")
                fields[key] = []
            elif line and key:
                fields[key].append(line)
        name = fields["NAME"][0]
        packages[name] = fields
        for p in fields.get("PROVIDES", []):
            provides.setdefault(re.split("[<>=]", p)[0], name)

todo, seen = [PREFIX + n for n in sys.argv[2:]], set()
while todo:
    name = re.split("[<>=]", todo.pop())[0]
    if name not in packages:
        if name not in provides:
            sys.exit("no such package: " + name)
        name = provides[name]
    if name in seen or name in SKIP:
        continue
    seen.add(name)
    todo += packages[name].get("DEPENDS", [])
for name in sorted(seen):
    f = packages[name]
    file, digest = f["FILENAME"][0], f["SHA256SUM"][0]
    if not re.fullmatch(r"[A-Za-z0-9@._+~-]+", file) or not re.fullmatch("[0-9a-f]{64}", digest):
        sys.exit("odd index entry: " + name)
    print(digest, file)
PY

if cmp -s "$dir/wanted.txt" "$dir/packages.txt" 2>/dev/null; then
	echo "windows sysroot: up to date ($(wc -l < "$dir/packages.txt") packages)"
	exit 0
fi

rm -rf "$dir/ucrt64.new"
mkdir "$dir/ucrt64.new"
while read -r digest file; do
	if ! echo "$digest  $dir/cache/$file" | sha256sum -c --status 2>/dev/null; then
		echo "fetch $file"
		curl -fsSL --proto '=https' --retry 3 -o "$dir/cache/$file.part" "$mirror/${file//\~/%7E}"
		echo "$digest  $dir/cache/$file.part" | sha256sum -c --status \
			|| { echo "windows sysroot: $file does not have the index's checksum" >&2; exit 1; }
		mv "$dir/cache/$file.part" "$dir/cache/$file"
	fi
	bsdtar -xf "$dir/cache/$file" -C "$dir/ucrt64.new" --exclude '.*'
done < "$dir/wanted.txt"
rm -rf "$dir/ucrt64"
mv "$dir/ucrt64.new/ucrt64" "$dir/ucrt64"
rm -rf "$dir/ucrt64.new"
mv "$dir/wanted.txt" "$dir/packages.txt"
echo "windows sysroot: $(wc -l < "$dir/packages.txt") packages in $dir/ucrt64"
