# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This repository is its own Homebrew tap:
#
#   brew tap zachpodbielniak/lattice https://git.podbielniak.com/zachpodbielniak/lattice
#   brew install --HEAD zachpodbielniak/lattice/lattice
#
# Details: docs/development/macos.org

# The submodules are pinned by the commit that is built, so nothing is
# pinned twice here.  .gitmodules names them by their SSH addresses, which
# need a key; this fetches the ones a macOS build uses over HTTPS.
# ai-glib (AI=1 only) is left out.
class LatticeGitDownloadStrategy < GitDownloadStrategy
  SUBMODULES = %w[
    deps/htmx-glib
    deps/libre-query-language
    deps/matrix-glib
    deps/orm-glib
    deps/tallow
    deps/yaml-glib
  ].freeze

  HTTPS = [
    "-c", "url.https://git.podbielniak.com/.insteadOf=git@git-ssh.podbielniak.com:",
    "-c", "url.https://gitlab.com/.insteadOf=git@gitlab.com:"
  ].freeze

  private

  def update_submodules(timeout: nil)
    fetch_submodules(cached_location, SUBMODULES, timeout)
    fetch_submodules(cached_location/"deps/matrix-glib", ["deps/vodozemac"], timeout)
  end

  def fetch_submodules(directory, paths, timeout)
    command! "git",
             args:    [*HTTPS, "submodule", "update", "--init", "--", *paths],
             chdir:   directory,
             timeout: Utils::Timer.remaining(timeout)
  end
end

class Lattice < Formula
  desc "Matrix client with GTK, terminal and browser frontends"
  homepage "https://git.podbielniak.com/zachpodbielniak/lattice"
  license "AGPL-3.0-or-later"
  head "https://git.podbielniak.com/zachpodbielniak/lattice.git",
       using:  LatticeGitDownloadStrategy,
       branch: "master"

  depends_on "gobject-introspection" => :build
  depends_on "make" => :build # macOS has 3.81, the Makefile needs 4.3
  depends_on "pkgconf" => :build
  depends_on "rust" => :build

  depends_on "adwaita-icon-theme"
  depends_on "cmark"
  depends_on "enchant"
  depends_on "gdk-pixbuf"
  depends_on "glib"
  depends_on "gstreamer"
  depends_on "gtk4"
  depends_on "json-glib"
  depends_on "libadwaita"
  depends_on "libarchive"
  depends_on "libnice-gstreamer" # nicesrc: without it no call can be joined
  depends_on "libsecret"
  depends_on "libsoup"
  depends_on "libspelling"
  depends_on "libyaml"
  depends_on "luajit"
  depends_on :macos # on Linux use `make install`; the distribution has the libraries
  depends_on "ncurses" # ncursesw.pc and wide characters
  depends_on "openssl@4" # the one sqlcipher and gstreamer use
  depends_on "qrencode"
  depends_on "sqlcipher"
  depends_on "webp-pixbuf-loader"
  depends_on "zbar"

  def install
    # Named, not auto-detected: a library that is not found fails the build
    # instead of quietly dropping a feature
    features = %w[GTK TUI WEB GIR LUA SUET ARCHIVE PIXBUF QRENCODE ZBAR SPELL CALLS GST].map { |name| "#{name}=1" }
    args = ["PREFIX=#{prefix}", "SYSCONFDIR=#{etc}", *features]

    system "gmake", "all", *args
    system "gmake", "install", *args
  end

  def caveats
    <<~EOS
      macOS has no Secret Service for lattice to keep sign-ins in, so lattice
      encrypts them with a passphrase it asks for at start-up (the first time,
      it asks you to choose one). It cannot be recovered.

      `lattice --demo` opens an offline demo account and needs none of this.
    EOS
  end

  test do
    assert_match(/^lattice \d+\.\d+\.\d+/, shell_output("#{bin}/lattice --version"))
    assert_match "secret_backend:", shell_output("#{bin}/lattice --generate-yaml-config")
  end
end
