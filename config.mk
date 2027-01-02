# config.mk - Build configuration for lattice
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Three-file layout: this file describes the build, rules.mk holds the
# generic rules, the Makefile lists sources and targets.  Library first:
# nearly everything is liblattice-1.0.so; the `lattice` binary is the GTK
# and terminal presentation layers plus main.c.

# ── Project ────────────────────────────────────────────────────────────
PROJECT_NAME  = lattice
VERSION_MAJOR = 0
VERSION_MINOR = 78
VERSION_MICRO = 0
VERSION       = $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_MICRO)
API_VERSION   = 1.0

# ── Platform ───────────────────────────────────────────────────────────
#
# Linux, or macOS with Homebrew's libraries (DARWIN=1;
# docs/development/macos.org), detected here: nothing to pass.  The make
# macOS ships is 3.81, which cannot read our grouped targets (&:); the
# Makefile hands such a run to Homebrew's `gmake` before this file is read.
DARWIN := $(if $(filter Darwin,$(shell uname -s)),1,0)
ifeq ($(filter grouped-target,$(.FEATURES)),)
    $(error lattice needs GNU make 4.3 or newer, this is $(MAKE_VERSION); on macOS: make install-deps, then make)
endif

# Android (ANDROID=1; docs/development/android.org): the GTK frontend as an
# APK, cross-built with libredroid's toolchain for ANDROID_ARCH.  Never
# detected, always asked for.  It runs in two stages:
#   (none)   what `make ANDROID=1` starts: android.mk, which runs libredroid
#   program  the make libredroid starts, in its own copy of this tree, with
#            CC, AR, CARGO and pkg-config set to the NDK's: the rest of this
#            file and the Makefile, for the program alone
ANDROID       ?= 0
ANDROID_ARCH  ?= aarch64
ANDROID_STAGE ?=
ifeq ($(ANDROID),1)
    ifeq ($(filter aarch64 x86_64,$(ANDROID_ARCH)),)
        $(error ANDROID_ARCH is aarch64 or x86_64, not "$(ANDROID_ARCH)")
    endif
endif

# Windows (WINDOWS=1; docs/development/windows.org): the GTK frontend as
# lattice.exe, cross-built on Linux with the toolchain of
# ci/windows/Containerfile against MSYS2's UCRT64 libraries, which
# tools/lattice-windows-sysroot.sh puts in WINDOWS_SYSROOT.  Never detected,
# always asked for, 64-bit x86 only.  The Makefile fetches the libraries and
# enters the container by itself.  pkg-config answers for those libraries
# alone.
WINDOWS         ?= 0
WINDOWS_ARCH    := x86_64
WINDOWS_SYSROOT ?= $(abspath build/windows-sysroot)
ifeq ($(WINDOWS),1)
    WINDOWS_CROSS := x86_64-w64-mingw32ucrt-
    export PKG_CONFIG_SYSROOT_DIR := $(WINDOWS_SYSROOT)
    export PKG_CONFIG_LIBDIR      := $(WINDOWS_SYSROOT)/ucrt64/lib/pkgconfig:$(WINDOWS_SYSROOT)/ucrt64/share/pkgconfig
    export PKG_CONFIG_PATH        :=
endif

# iOS (IOS=1; docs/development/ios.org): one frontend as an app, GTK or with
# IOS_FRONTEND=web the web one.  Never
# detected: libreios runs this make in its own copy of the tree, with CC and
# pkg-config set for iOS and CARGO_BUILD_TARGET in the environment.  iOS is a
# Darwin, so everything below that says DARWIN holds for it too.
IOS ?= 0
IOS_FRONTEND ?= gtk
ifeq ($(IOS),1)
    ifeq ($(filter gtk web,$(IOS_FRONTEND)),)
        $(error IOS_FRONTEND is gtk or web, not "$(IOS_FRONTEND)")
    endif
    ifeq ($(CARGO_BUILD_TARGET),)
        $(error IOS=1 is for libreios, which sets CARGO_BUILD_TARGET: see docs/development/ios.org)
    endif
endif

# Whether deps/ gives static archives alone.  Its shared libraries are for
# Linux (-soname and versioned names): not for macOS, and Android wants one
# program with everything of ours inside.
DEPS_STATIC := $(if $(filter 1,$(DARWIN) $(ANDROID) $(WINDOWS)),1,0)

# Homebrew keeps some libraries out of its prefix ("keg-only"), where
# pkg-config does not look: they are added to PKG_CONFIG_PATH here, so no
# export is needed before `make`.  Only folders that exist are added, after
# any the caller set, and never twice (sub-makes read this again).
# Homebrew's make is 4.4 or newer, which passes an exported variable to
# $(shell) as well as to recipes.
#
# brew is looked for on PATH, then where Homebrew installs it (Apple
# Silicon, Intel); found only there, its bin folder joins PATH, so gmake,
# pkg-config and clang's tools resolve without `brew shellenv` first.
# Not for iOS: Homebrew's libraries are the Mac's.
ifeq ($(DARWIN)$(IOS),10)
    BREW := $(firstword $(shell command -v brew 2>/dev/null) $(wildcard /opt/homebrew/bin/brew /usr/local/bin/brew))
    ifneq ($(BREW),)
        ifeq ($(shell command -v brew 2>/dev/null),)
            export PATH := $(patsubst %/,%,$(dir $(BREW))):$(PATH)
        endif
    endif
    BREW_PREFIX := $(if $(BREW),$(shell $(BREW) --prefix 2>/dev/null))
    BREW_KEG_ONLY = ncurses libarchive openssl@4
    BREW_PKG_CONFIG := $(wildcard $(BREW_KEG_ONLY:%=$(BREW_PREFIX)/opt/%/lib/pkgconfig))
    ifneq ($(and $(BREW_PREFIX),$(BREW_PKG_CONFIG)),)
        lattice_empty :=
        export PKG_CONFIG_PATH := $(subst $(lattice_empty) ,:,$(strip $(PKG_CONFIG_PATH) \
                                  $(filter-out $(subst :, ,$(PKG_CONFIG_PATH)),$(BREW_PKG_CONFIG))))
    endif
endif

# ── Install paths ──────────────────────────────────────────────────────
PREFIX     ?= /usr/local
BINDIR     ?= $(PREFIX)/bin
LIBDIR     ?= $(PREFIX)/$(if $(filter 1,$(DARWIN)),lib,lib64)
INCLUDEDIR ?= $(PREFIX)/include
DATADIR    ?= $(PREFIX)/share
# make install-local: the binary only (self-contained, no libraries) into the
# user's own bin directory, the desktop entry and icon into XDG_DATA_HOME
LOCAL_BINDIR  ?= $(HOME)/bin
LOCAL_DATADIR ?= $(or $(XDG_DATA_HOME),$(HOME)/.local/share)
SYSCONFDIR ?= /etc
PKGCONFIGDIR = $(LIBDIR)/pkgconfig
GIRDIR       = $(DATADIR)/gir-1.0
TYPELIBDIR   = $(LIBDIR)/girepository-1.0

# ── Toolchain and hardening ────────────────────────────────────────────
CC       = gcc
AR       = ar
CSTD     = -std=gnu89
WARNINGS = -Wall -Wextra -Wformat=2 -Wformat-security -Wshadow \
           -Wmissing-prototypes -Wstrict-prototypes -Wnull-dereference \
           -Wno-unused-parameter

# A Matrix client renders untrusted text, images and files from strangers
# on every sync.  Hardening is not optional and never removed to silence
# something; see AGENTS.md, Security.
ARCH := $(if $(filter 1,$(ANDROID)),$(ANDROID_ARCH),$(shell uname -m))
HARDEN_CFLAGS  = -fstack-protector-strong -fstack-clash-protection
HARDEN_LDFLAGS = -Wl,-z,relro,-z,now -Wl,-z,noexecstack
ifeq ($(ARCH),x86_64)
    HARDEN_CFLAGS += -fcf-protection=full
endif
ifeq ($(ARCH),aarch64)
    HARDEN_CFLAGS += -mbranch-protection=standard
endif

# macOS: clang, and the Mach-O counterparts of the flags above.  The linker
# makes every executable position independent, its stack and heap
# non-executable and its bound pointers read-only (__DATA_CONST) without
# being asked, and has no -z.  clang has no -fstack-clash-protection for
# macOS, whose kernel puts a guard page below every stack; CET and BTI are
# not available to programs there.
#
# DARWIN_COMPAT stands in for the libc calls macOS lacks, in our objects
# and in those of deps/, so no submodule is patched.
ifeq ($(DARWIN),1)
    CC             = clang
    # gcc takes a repeated identical typedef in gnu89 (lattice-types.h and
    # each type's own header); clang calls it C11.  gcc keeps the code gnu89.
    CSTD           = -std=gnu11
    HARDEN_CFLAGS  = -fstack-protector-strong
    HARDEN_LDFLAGS =
    DARWIN_COMPAT  = $(if $(filter 1,$(IOS)),-isystem $(abspath src/compat/ios)) -include $(abspath src/compat/lattice-darwin.h)
endif

# Android: the NDK's clang, given by libredroid (CC, on its command line),
# behind a wrapper that links the program as the shared object Android
# loads.  The flags above hold as they are.  ANDROID_COMPAT stands in for
# the libc call bionic lacks, in our objects and Tallow's; the rest of
# deps/ does not use it.
ifeq ($(ANDROID),1)
    ANDROID_COMPAT = -include $(abspath src/compat/lattice-android.h)
endif

# Windows: mingw's gcc.  What -z asks of an ELF linker the PE linker has
# under other names: a relocated, randomised, non-executable image.  CET
# needs unwind data mingw does not write; -fstack-clash-protection is what
# every Windows compiler does already (the guard page is touched in order).
# WINDOWS_COMPAT stands in for the calls Windows lacks, here and in deps/.
# SQLCipher's <sqlite3.h> goes before the plain one beside it, which does
# not declare sqlite3_key(); undeclared calls are refused for that reason.
ifeq ($(WINDOWS),1)
    CC             = $(WINDOWS_CROSS)gcc
    AR             = $(WINDOWS_CROSS)ar
    HARDEN_CFLAGS  = -fstack-protector-strong
    HARDEN_LDFLAGS = -Wl,--dynamicbase,--nxcompat,--high-entropy-va,--wrap=exit
    WINDOWS_COMPAT = -D_WIN32_WINNT=0x0A00 -D__USE_MINGW_ANSI_STDIO=1 -D_FILE_OFFSET_BITS=64 \
                     -Werror=implicit-function-declaration \
                     -isystem $(abspath src/compat/windows) \
                     -isystem $(WINDOWS_SYSROOT)/ucrt64/include/sqlcipher \
                     $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags glib-2.0)) \
                     -include $(abspath src/compat/lattice-windows.h)
endif

# $(call link_libs,FLAGS): FLAGS, on macOS with each -l once.  Several
# pkg-config lists meet on one link line, ld64 warns about every repeat and
# needs none (it searches a library again by itself).
link_libs = $(1)
ifeq ($(DARWIN),1)
    link_libs = $(eval _seen :=)$(foreach w,$(1),$(if $(filter -l%,$(w)),$(if $(filter $(w),$(_seen)),,$(w)),$(w))$(eval _seen += $(w)))
endif

CFLAGS_BASE = $(CSTD) $(WARNINGS) $(HARDEN_CFLAGS) -fPIC $(DARWIN_COMPAT) $(ANDROID_COMPAT) $(WINDOWS_COMPAT)

# RELOCATABLE=1: lattice finds its files beside itself, not in $(DATADIR),
# and its libraries' modules too (src/util/lattice-relocate.c).  For
# `make appimage` (docs/development/appimage.org), never detected.
RELOCATABLE ?= 0

DEBUG ?= 0
ASAN  ?= 0
UBSAN ?= 0

ifeq ($(DEBUG),1)
    BUILD_TYPE = debug
    CFLAGS_OPT = -O0 -g3 -DLATTICE_DEBUG
else
    BUILD_TYPE = release
    CFLAGS_OPT = -O2 -g -DNDEBUG -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3
endif

ifeq ($(ASAN),1)
    CFLAGS_SAN  += -fsanitize=address -fno-omit-frame-pointer
    LDFLAGS_SAN += -fsanitize=address
endif
ifeq ($(UBSAN),1)
    CFLAGS_SAN  += -fsanitize=undefined -fno-sanitize-recover=undefined
    LDFLAGS_SAN += -fsanitize=undefined
endif

BUILDDIR = build
OUTDIR   = $(BUILDDIR)/$(BUILD_TYPE)$(if $(filter 1,$(ANDROID)),-android-$(ANDROID_ARCH))$(if $(filter 1,$(IOS)),-ios)$(if $(filter 1,$(WINDOWS)),-win-$(WINDOWS_ARCH))
OBJDIR   = $(OUTDIR)/obj
BUILD_FLAGS_STAMP = $(OUTDIR)/.build-flags
# Defined here, not in rules.mk: the Makefile names it as an order-only
# prerequisite before rules.mk is included, and a prerequisite list is
# expanded when it is read -- so a later definition left it empty and a
# fresh `make -j` raced to write into build/ before it existed.
OBJ_DIRS_STAMP = $(OBJDIR)/.dirs-stamp

# ── Library dependencies (no toolkit here, ever) ───────────────────────
LIB_PKG_DEPS = glib-2.0 gobject-2.0 gio-2.0 $(if $(filter 1,$(WINDOWS)),,gio-unix-2.0) gmodule-2.0 json-glib-1.0 yaml-0.1 \
               libsoup-3.0 libcmark libcrypto

LIB_PKG_CFLAGS := $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags $(LIB_PKG_DEPS) 2>/dev/null))
LIB_PKG_LIBS   := $(shell pkg-config --libs $(LIB_PKG_DEPS) 2>/dev/null)

# the integration test makes its burst images with gdk-pixbuf when it is there
INTEGRATION_PIXBUF_CFLAGS = $(if $(filter 1,$(PIXBUF)),-DLATTICE_HAVE_PIXBUF=1 $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags $(PIXBUF_PKG_DEPS) 2>/dev/null)))
INTEGRATION_PIXBUF_LIBS   = $(if $(filter 1,$(PIXBUF)),$(shell pkg-config --libs $(PIXBUF_PKG_DEPS) 2>/dev/null))

# ── Vendored dependencies (deps/, git submodules) ──────────────────────
#
# Always built release, sanitizers off: their trees are theirs to debug.
DEPS_DIR        = deps
# Windows builds a copy: a submodule has one build/ folder, and what is in
# it for this computer must never be linked into lattice.exe, or the other
# way round.  Only what changed is copied, its own build/ is kept.
ifeq ($(WINDOWS),1)
ifeq ($(filter clean clean-all help version,$(MAKECMDGOALS)),)
    DEPS_DIR    = build/windows-deps
    ifneq ($(shell mkdir -p build/windows-deps && rsync -a --delete --exclude=.git --exclude='/*/build' \
                   --exclude='/*/deps/*/build' deps/ build/windows-deps/ && echo ok),ok)
        $(error cannot copy deps/ to build/windows-deps (is rsync installed?))
    endif
endif
endif
DEP_MAKEFLAGS   = DEBUG=0 ASAN=0 UBSAN=0
# The shared libraries of deps/ are ELF only (-soname); on macOS their
# sub-makes build the static archives alone, with our compiler.
ifeq ($(DARWIN),1)
    DEP_CC         = CC="$(CC) $(DARWIN_COMPAT)"
    DEP_MAKEFLAGS += $(DEP_CC) CSTD="$(CSTD)"
endif

# Windows: the same, and WINDOWS=0 for yaml-glib, which would take it for its
# own cross build with another toolchain
ifeq ($(WINDOWS),1)
    DEP_CC         = CC="$(CC) $(WINDOWS_COMPAT)" AR="$(AR)" PKG_CONFIG=pkg-config WINDOWS=0
    DEP_MAKEFLAGS += $(DEP_CC)
endif

YAML_GLIB_DIR   = $(DEPS_DIR)/yaml-glib
YAML_GLIB_LIB   = $(YAML_GLIB_DIR)/build/release/libyaml-glib-1.0.a

# liblql (LQL, the query language behind search) needs only GLib; its own
# programs' dependencies are not built (the `static` goal).  Linked into
# liblattice privately, like yaml-glib.
LQL_DIR         = $(DEPS_DIR)/libre-query-language
LQL_OUT         = $(LQL_DIR)/build/release
LQL_LIB         = $(LQL_OUT)/liblql-1.0.a
LQL_MAKEFLAGS   = DEBUG=0 SANITIZE=0 GIR=0 $(DEP_CC)

# matrix-glib links into its own shared library; it builds against our
# deps/orm-glib so there is exactly one orm-glib in the tree.
MATRIX_GLIB_DIR = $(DEPS_DIR)/matrix-glib
MATRIX_GLIB_OUT = $(MATRIX_GLIB_DIR)/build/release
MATRIX_GLIB_SO  = $(MATRIX_GLIB_OUT)/libmatrix-glib-1.0.so.0
# what says that matrix-glib is built (macOS and Android: only the archive)
MATRIX_GLIB_BUILT = $(if $(filter 1,$(DEPS_STATIC)),$(MATRIX_GLIB_A),$(MATRIX_GLIB_SO))
MATRIX_GLIB_MAKEFLAGS = $(DEP_MAKEFLAGS) ORM_GLIB_DIR=$(abspath $(DEPS_DIR)/orm-glib) GIR=0
ifeq ($(DARWIN),1)
    MATRIX_GLIB_MAKEFLAGS += HARDEN_CFLAGS="$(HARDEN_CFLAGS)" HARDEN_LDFLAGS=
endif
# Android: it asks `uname` for the hardening flags, which names this
# computer, so it is given ours.  cargo puts what it builds for another
# system in a folder of that name (CARGO_BUILD_TARGET, set by libredroid).
ifeq ($(ANDROID),1)
    MATRIX_GLIB_MAKEFLAGS += HARDEN_CFLAGS="$(HARDEN_CFLAGS)" MVZ_LIB="$(abspath $(MVZ_LIB))"
endif
ifeq ($(IOS),1)
    MATRIX_GLIB_MAKEFLAGS += MVZ_LIB="$(abspath $(MVZ_LIB))"
endif

ifeq ($(WINDOWS),1)
    MATRIX_GLIB_MAKEFLAGS += HARDEN_CFLAGS="$(HARDEN_CFLAGS)" MVZ_LIB="$(abspath $(MVZ_LIB))"
    export CARGO_BUILD_TARGET := x86_64-pc-windows-gnu
    export CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER := $(CC)
endif

TALLOW_DIR      = $(DEPS_DIR)/tallow
TALLOW_OUT      = $(TALLOW_DIR)/build/release
TALLOW_SUBMAKE  = HAVE_GMP=0 HAVE_DEX=0 LUA=none GCCJIT=0
TALLOW_RT_LIB   = $(TALLOW_OUT)/libtallow-rt-1.0.a
TALLOW_SUET_LIB = $(TALLOW_OUT)/libtallow-suet-1.0.a
# Tallow is written in Tallow: for Android its compiler is built for this
# computer first, and writes the C that the NDK's compiler then takes.
# The plugins get no GObject Introspection, so the VM needs none either.
ifeq ($(ANDROID),1)
    TALLOW_SUBMAKE += HAVE_GIREPO=0
    TALLOW_HOST_OUT = build/host
endif

# LuaJIT for Android, where no package gives it (elsewhere it is the
# system's).  Plugins run without its JIT and its FFI: neither is built.
LUAJIT_DIR = $(DEPS_DIR)/luajit
LUAJIT_LIB = $(LUAJIT_DIR)/src/libluajit.a

# ── Plugin runtimes and sticker import (M4) ────────────────────────────
#
# Auto-detected feature switches; each turns one optional part of
# liblattice on or off without changing its API (a runtime missing from
# the build refuses plugins with LATTICE_ERROR_NOT_SUPPORTED).
#
#   LUA=0|1      LuaJIT plugins (pkg-config luajit)
#   SUET=0|1     Tallow plugins on the suet VM from deps/tallow (needs
#                libffi, gmodule-2.0 and girepository-2.0)
#   ARCHIVE=0|1  .zip sticker pack import through libarchive
# Android has the GTK frontend alone, and none of what needs another
# program, a session bus or a library libredroid does not ship.
ifeq ($(ANDROID),1)
    LUA := 1
    SUET := 1
    ARCHIVE := 0
    GLYCIN := 0
    ZBAR := 0
    SPELL := 0
    CALLS := 1
    AI := 0
    GTK := 1
    TUI := 0
    WEB := 0
    GST := 0
    LRG_BACKEND := 0
    GIR := 0
endif
# Windows has the GTK frontend.  Not yet: calls, plugins, the terminal and web
# frontends, GStreamer.  glycin's sandbox is Linux's alone.
ifeq ($(WINDOWS),1)
    LUA := 0
    SUET := 0
    GLYCIN := 0
    SPELL := 0
    CALLS := 0
    AI := 0
    GTK := 1
    TUI := 0
    WEB := 0
    GST := 0
    LRG_BACKEND := 0
    GIR := 0
endif
# iOS has one frontend alone, for the same reasons.
ifeq ($(IOS),1)
    LUA := 0
    SUET := 0
    ARCHIVE := 0
    PIXBUF := $(if $(filter gtk,$(IOS_FRONTEND)),1,0)
    GLYCIN := 0
    ZBAR := 0
    SPELL := 0
    CALLS := 0
    AI := 0
    GTK := $(if $(filter gtk,$(IOS_FRONTEND)),1,0)
    TUI := 0
    WEB := $(if $(filter web,$(IOS_FRONTEND)),1,0)
    GST := 0
    LRG_BACKEND := 0
    GIR := 0
endif
LUA_PKG_DEPS     = $(if $(filter 1,$(ANDROID)),,luajit)
LUA ?= $(shell pkg-config --exists $(LUA_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)
TALLOW_SUET_PKGS = libffi gmodule-2.0 $(if $(filter 1,$(ANDROID)),,girepository-2.0)
SUET ?= $(shell pkg-config --exists $(TALLOW_SUET_PKGS) 2>/dev/null && echo 1 || echo 0)
ARCHIVE_PKG_DEPS = libarchive
ARCHIVE ?= $(shell pkg-config --exists $(ARCHIVE_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)

# PIXBUF=0|1  image decoding for outgoing attachments (dimensions,
#             BlurHash, media.compress_images) through gdk-pixbuf; an
#             image library, not a toolkit.  Without it uploads still
#             strip metadata and read dimensions from the headers.
PIXBUF_PKG_DEPS  = gdk-pixbuf-2.0
PIXBUF ?= $(shell pkg-config --exists $(PIXBUF_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)

# GLYCIN=0|1  animated images (GIF, animated WebP, APNG) decoded frame by
#             frame through glycin-2, whose loaders run in a sandbox; an
#             image library, not a toolkit.  Without it animated images
#             show their first frame (lattice_media_decode_animation()
#             fails with LATTICE_ERROR_NOT_SUPPORTED).  Auto-detected.
GLYCIN_PKG_DEPS = glycin-2
GLYCIN ?= $(shell pkg-config --exists $(GLYCIN_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)
# macOS has no glycin: the system's ImageIO, in a sandboxed process
IMAGEIO     := $(if $(filter 1,$(DARWIN)),$(if $(filter 1,$(GLYCIN)),0,1),0)
IMAGEIO_LIBS :=
ifeq ($(IMAGEIO),1)
    IMAGEIO_LIBS := -Wl,-framework,ImageIO -Wl,-framework,CoreGraphics -Wl,-framework,CoreFoundation
endif

# QRENCODE=0|1  QR codes for verification (libqrencode); without it the
#               verification dialogs offer emoji comparison only.
QRENCODE_PKG_DEPS = libqrencode
QRENCODE ?= $(shell pkg-config --exists $(QRENCODE_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)

# ZBAR=0|1  QR code decoding for verification (zbar, binary mode):
#           scanning the other side's code from an image file or a camera
#           frame; without it only showing a code and emoji are offered.
ZBAR_PKG_DEPS = zbar
ZBAR ?= $(shell pkg-config --exists $(ZBAR_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)

# SPELL=0|1  spell checking: liblattice's checker over enchant-2 (the
#            terminal composer underlines misspelled words); the GTK
#            composer uses libspelling-1 (GtkSourceView) when GTK=1 and it
#            is installed.  Auto-detected from enchant-2.
SPELL_PKG_DEPS = enchant-2
SPELL ?= $(shell pkg-config --exists $(SPELL_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)

OPT_PKG_DEPS = $(if $(filter 1,$(SPELL)),$(SPELL_PKG_DEPS)) $(if $(filter 1,$(QRENCODE)),$(QRENCODE_PKG_DEPS)) $(if $(filter 1,$(ZBAR)),$(ZBAR_PKG_DEPS)) $(if $(filter 1,$(PIXBUF)),$(PIXBUF_PKG_DEPS)) $(if $(filter 1,$(GLYCIN)),$(GLYCIN_PKG_DEPS)) $(if $(filter 1,$(LUA)),$(LUA_PKG_DEPS)) $(if $(filter 1,$(SUET)),$(TALLOW_SUET_PKGS)) \
               $(if $(filter 1,$(ARCHIVE)),$(ARCHIVE_PKG_DEPS))
OPT_CFLAGS  := $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags $(OPT_PKG_DEPS) 2>/dev/null)) \
               $(if $(filter 1,$(LUA)),-DLATTICE_HAVE_LUA=1) \
               $(if $(filter 1,$(PIXBUF)),-DLATTICE_HAVE_PIXBUF=1) \
               $(if $(filter 1,$(GLYCIN)),-DLATTICE_HAVE_GLYCIN=1) \
               $(if $(filter 1,$(IMAGEIO)),-DLATTICE_HAVE_IMAGEIO=1) \
               $(if $(filter 1,$(QRENCODE)),-DLATTICE_HAVE_QRENCODE=1) \
               $(if $(filter 1,$(ZBAR)),-DLATTICE_HAVE_ZBAR=1) \
               $(if $(filter 1,$(ARCHIVE)),-DLATTICE_HAVE_ARCHIVE=1) \
               $(if $(filter 1,$(SPELL)),-DLATTICE_HAVE_SPELL=1)
OPT_LIBS    := $(shell pkg-config --libs $(OPT_PKG_DEPS) 2>/dev/null)
OPT_LIBS    += $(IMAGEIO_LIBS)
ifeq ($(ANDROID),1)
    OPT_CFLAGS += -isystem $(LUAJIT_DIR)/src
endif

# suet resolves the Tallow runtime's functions with g_module_open(NULL),
# so the runtime archive is linked WHOLE into liblattice.so and exported
# (never hidden with --exclude-libs): one runtime per process, as tallow
# requires.  The standard library is read at run time: the installed copy
# under $(DATADIR)/lattice/tallow-std, else the source tree's.
ifeq ($(SUET),1)
    OPT_CFLAGS += -DLATTICE_HAVE_SUET=1 \
                  -isystem $(TALLOW_DIR)/src/libtallow-suet -isystem $(TALLOW_DIR)/src/runtime \
                  -DLATTICE_TALLOW_DEV_STD_DIR=\"$(abspath $(TALLOW_DIR))/std\"
    TALLOW_LINK = $(TALLOW_SUET_LIB) $(if $(filter 1,$(DARWIN)),-Wl$(comma)-force_load$(comma)$(TALLOW_RT_LIB),-Wl$(comma)--whole-archive $(TALLOW_RT_LIB) -Wl$(comma)--no-whole-archive)
endif

# CALLS=0|1  MatrixRTC voice and video calls (LatticeCall) through
#            deps/matrix-glib's optional libmatrix-glib-rtc-1.0, built
#            with RTC=1 (GStreamer, webrtcbin, OpenSSL).  GStreamer is a
#            media framework, not a toolkit: liblattice may link it, only
#            behind this switch.  Without it the LatticeCall API stays and
#            joining fails with LATTICE_ERROR_NOT_SUPPORTED.  Auto-detected.
CALLS_PKG_DEPS = gstreamer-1.0 gstreamer-base-1.0 gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-rtp-1.0 \
                 gstreamer-sdp-1.0 gstreamer-webrtc-1.0 libcrypto
CALLS ?= $(shell pkg-config --exists $(CALLS_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)
MATRIX_GLIB_RTC_SO = $(MATRIX_GLIB_OUT)/libmatrix-glib-rtc-1.0.so.0
MATRIX_GLIB_MAKEFLAGS += RTC=$(CALLS)
ifeq ($(CALLS),1)
    # Android: the plugins are linked in, and the camera is the NDK's
    # (src/call/lattice-call-android.c)
    CALLS_LIB_PKGS = gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 \
                     $(if $(filter 1,$(ANDROID)),gstreamer-base-1.0 gst-webrtc-plugins libredroid-gio)
    OPT_CFLAGS += -DLATTICE_HAVE_CALLS=1 -isystem $(MATRIX_GLIB_DIR)/src/rtc \
                  $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags $(CALLS_LIB_PKGS) 2>/dev/null))
    CALLS_LIBS  = $(LINK_MATRIX_RTC) $(shell pkg-config --libs $(CALLS_LIB_PKGS) 2>/dev/null)
endif

# AI=0|1  AI features (src/ai/: summaries, rephrasing, media summaries,
#         history questions, triage, ...) through deps/ai-glib, linked
#         into liblattice privately like liblql.  An explicit opt-in, never
#         auto-detected: `make AI=1`.  Without it the LatticeAi API stays,
#         lattice_ai_is_supported() is FALSE and every request fails with
#         LATTICE_ERROR_NOT_SUPPORTED.  ai-glib builds against our
#         deps/yaml-glib, so there is one yaml-glib in the tree; its own
#         mcp-glib comes along (nothing else here uses one).
AI ?= 0
AI_GLIB_DIR      = $(DEPS_DIR)/ai-glib
AI_GLIB_OUT      = $(AI_GLIB_DIR)/build/release
AI_GLIB_LIB      = $(AI_GLIB_OUT)/libai-glib-1.0.a
AI_MCP_GLIB_LIB  = $(AI_GLIB_DIR)/deps/mcp-glib/build/libmcp-glib-1.0.a
AI_GLIB_MAKEFLAGS = DEBUG=0 ASAN=0 UBSAN=0 GIR=0 HAVE_ONNXRUNTIME=0 \
                    YAML_GLIB_DIR=$(abspath $(YAML_GLIB_DIR))
AI_PKG_DEPS      = libxml-2.0 libdex-1 gstreamer-1.0 gstreamer-app-1.0 yaml-0.1
ifeq ($(AI),1)
    OPT_CFLAGS += -DLATTICE_HAVE_AI=1 -isystem $(AI_GLIB_DIR)/src -isystem $(AI_GLIB_OUT) \
                  -isystem $(AI_GLIB_DIR)/deps/mcp-glib/src \
                  $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags $(AI_PKG_DEPS) 2>/dev/null))
    AI_LINK     = $(AI_GLIB_LIB) $(AI_MCP_GLIB_LIB)
    AI_LIBS     = $(shell pkg-config --libs $(AI_PKG_DEPS) 2>/dev/null)
endif

# ── Frontends (binary only) ────────────────────────────────────────────
#
# Auto-detected; GTK=0 / TUI=0 turn one off.  A build with both off still
# produces liblattice and is part of the release gate (layering proof).
GTK_PKG_DEPS = gtk4 libadwaita-1 $(if $(filter 1,$(ANDROID)),libredroid-gio fontconfig)
GTK ?= $(shell pkg-config --exists $(GTK_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)
TUI_PKG_DEPS = ncursesw
TUI ?= $(shell pkg-config --exists $(TUI_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)

# GST=0|1  GStreamer in the binary: the GTK frontend's "Scan with camera"
#          (a camera source into an appsink; frames are decoded by
#          liblattice, or by gst-plugins-bad's `zbar` element in binary
#          mode when it is installed) and voice messages in both
#          frontends (recording: autoaudiosrc -> opusenc -> oggmux with a
#          level element for the waveform; playback with playbin in the
#          terminal, GtkMediaFile in GTK).  Needs GTK=1 or TUI=1;
#          auto-detected.  Without it the verification dialog offers
#          "Scan from image file" only and voice messages are shown but
#          not recorded (nor played in the terminal).
GST_PKG_DEPS = gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0
ifneq ($(GTK)$(TUI),00)
    GST ?= $(shell pkg-config --exists $(GST_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)
else
    GST := 0
endif
# tests that drive the recording pipeline from audiotestsrc (test-voice)
GST_TEST_LIBS := $(if $(filter 1,$(GST)),$(shell pkg-config --libs gstreamer-1.0 2>/dev/null))

# The GTK composer's spell checking (libspelling-1, on a GtkSourceBuffer):
# with SPELL=1, GTK=1 and libspelling installed.
GTK_SPELLING_PKG_DEPS = libspelling-1
ifeq ($(GTK)$(SPELL),11)
    GTK_SPELLING := $(shell pkg-config --exists $(GTK_SPELLING_PKG_DEPS) 2>/dev/null && echo 1 || echo 0)
else
    GTK_SPELLING := 0
endif

CLIENT_PKG_DEPS = $(if $(filter 1,$(GTK)),$(GTK_PKG_DEPS)) $(if $(filter 1,$(TUI)),$(TUI_PKG_DEPS)) \
                  $(if $(filter 1,$(GST)),$(GST_PKG_DEPS)) $(if $(filter 1,$(GTK_SPELLING)),$(GTK_SPELLING_PKG_DEPS))
CLIENT_CFLAGS  := $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags $(CLIENT_PKG_DEPS) 2>/dev/null)) \
                  $(if $(filter 1,$(GTK)),-DLATTICE_HAVE_GTK=1) $(if $(filter 1,$(TUI)),-DLATTICE_HAVE_TUI=1) \
                  $(if $(filter 1,$(GST)),-DLATTICE_HAVE_GST=1) \
                  $(if $(filter 1,$(GTK_SPELLING)),-DLATTICE_HAVE_LIBSPELLING=1)
CLIENT_LIBS    := $(shell pkg-config --libs $(CLIENT_PKG_DEPS) 2>/dev/null)

# ── the web frontend (WEB=0|1) ─────────────────────────────────────────
#
# `lattice --backend web` (alias htmx): a server-rendered HTMX interface on
# a loopback port, built on htmx-glib (deps/htmx-glib, linked statically
# into the binary only; liblattice never sees it).  htmx-glib needs only
# libsoup-3.0 and json-glib-1.0, which liblattice already requires, and
# glib-compile-resources compiles data/web/ (htmx.min.js, lattice.js,
# lattice.css) into the binary.  Auto: on when the submodule is checked
# out and glib-compile-resources exists.  The sub-make builds it release,
# sanitizers off, with our hardening flags: it parses requests from the
# network.
HTMX_GLIB_DIR = $(DEPS_DIR)/htmx-glib
HTMX_GLIB_OUT = $(HTMX_GLIB_DIR)/build/release
HTMX_GLIB_LIB = $(HTMX_GLIB_OUT)/libhtmx-glib-1.0.a
HTMX_GLIB_MAKEFLAGS = $(DEP_MAKEFLAGS) \
                      CFLAGS_OPT="-O2 -DNDEBUG $(HARDEN_CFLAGS) -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3"
GLIB_COMPILE_RESOURCES ?= glib-compile-resources
WEB ?= $(shell test -f $(HTMX_GLIB_DIR)/Makefile && command -v $(GLIB_COMPILE_RESOURCES) >/dev/null 2>&1 \
               && echo 1 || echo 0)
WEB_RESOURCES_C = $(OUTDIR)/lattice-web-resources.c
ifeq ($(WEB),1)
    CLIENT_CFLAGS += -DLATTICE_HAVE_WEB=1 -isystem $(HTMX_GLIB_DIR)/src -isystem $(HTMX_GLIB_OUT)
    WEB_LINK       = $(HTMX_GLIB_LIB)
endif

# ── the libregnum frontend (LRG_BACKEND=1) ─────────────────────────────
#
# `lattice --lrg` (`--backend libregnum`, alias lrg): the interface drawn
# on the GPU by libregnum (clients/lrg).  Never auto-detected.  libregnum
# is NOT a submodule: with everything it carries (graylib, raylib, crispy,
# ...) it is enormous, so the frontend builds against a checkout beside
# this one, named by LRG_DIR.  Its archive is built in place when it is
# missing or older than its sources, with libregnum's own default options
# (tools/lattice-lrg-lib.sh), so what other projects link stays theirs.
#
# One yaml-glib, not two.  liblibregnum.a has yaml-glib merged into it; two
# copies in one process register YamlParser and friends twice.  The binary
# then takes libregnum's instead of deps/yaml-glib's (BIN_YAML_LIB), which
# is only sound while libregnum's descends from our pin: `lrg-yaml-check`
# refuses the build otherwise.  liblattice.so keeps its own, private copy.
LRG_BACKEND ?= 0
LRG_DIR     ?= $(abspath $(CURDIR)/../libregnum)
LRG_LIB      = $(LRG_DIR)/build/release/lib/liblibregnum.a
LRG_YAML_DIR = $(LRG_DIR)/deps/yaml-glib
# checked with nm before a link: an older archive would fail obscurely
LRG_REQUIRED_SYMBOLS = lrg_canvas_new lrg_text_layout_new lrg_text_area_new lrg_flow_list_new \
                       lrg_particle_system_paint lrg_paint_effect_register lrg_paint_effect_update \
                       lrg_paint_renderer_check_effect lrg_post_processor_new
ifeq ($(LRG_BACKEND),1)
    ifeq ($(DARWIN),1)
        $(error LRG_BACKEND=1 is for Linux; the libregnum frontend is not ported to macOS)
    endif
    ifeq ($(wildcard $(LRG_DIR)/src/libregnum.h),)
        ifeq ($(filter clean clean-all help list-deps install-deps version,$(MAKECMDGOALS)),)
            $(error LRG_BACKEND=1 needs a libregnum checkout, and there is none at LRG_DIR=$(LRG_DIR). \
Clone it there (git clone --recursive https://gitlab.com/copyleft-games/libregnum), or pass LRG_DIR=/path)
        endif
    endif
    # must say what the archive was built with, or <libregnum.h> declares
    # another library than the one linked (libregnum's own detection)
    LRG_HAS_DEFS := -DLRG_PLATFORM_LINUX=1 -DLRG_BUILD_EDITOR=1 -DLRG_BUILD_EDITOR_UI=1 \
                    $(if $(shell pkg-config --exists libdex-1 && echo y),-DLRG_HAS_LIBDEX=1) \
                    $(if $(shell pkg-config --exists luajit && echo y),-DLRG_HAS_LUAJIT=1) \
                    $(if $(shell pkg-config --exists fribidi && echo y),-DLRG_HAS_FRIBIDI=1) \
                    $(if $(shell pkg-config --exists 'harfbuzz >= 7.0' && echo y),-DLRG_HAS_HARFBUZZ=1) \
                    $(if $(shell pkg-config --exists python3-embed && echo y),-DLRG_HAS_PYTHON=1) \
                    $(if $(wildcard $(LRG_DIR)/deps/crispy/src/crispy.h),-DLRG_HAS_CRISPY=1)
    # -include stdbool.h: in gnu89 <raylib.h> declares bool as an int-sized
    # enum while raylib stores one byte, and mouse buttons read as held for
    # ever.  Only clients/lrg gets these flags.
    LRG_CFLAGS   := -include stdbool.h $(LRG_HAS_DEFS) -isystem $(LRG_DIR)/src \
                    -isystem $(LRG_DIR)/deps/graylib/src -isystem $(LRG_DIR)/deps/graylib/deps/raylib/src \
                    -isystem $(LRG_YAML_DIR)/src \
                    $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags libdex-1 json-glib-1.0 2>/dev/null))
    LRG_PKG_DEPS  = zlib libpq openssl sqlite3 fribidi wayland-client wayland-cursor wayland-egl xkbcommon \
                    $(foreach p,harfbuzz libdex-1 luajit python3-embed girepository-2.0 gjs-1.0 openxr alsa,$(if \
                    $(shell pkg-config --exists $(p) && echo y),$(p)))
    LRG_SYS_LIBS := $(foreach p,$(LRG_PKG_DEPS),$(shell pkg-config --libs $(p) 2>/dev/null)) \
                    -lGL -lX11 -lreadline -lm -lpthread -ldl -lrt
    CLIENT_CFLAGS += -DLATTICE_HAVE_LRG=1
    # hidden: with SUET=1 the binary exports its symbols, and raylib's and
    # GLFW's must not answer for the libraries GTK loads
    LRG_LINK      = $(LRG_LIB) -Wl,--exclude-libs,liblibregnum.a
endif

# ── Library and binary names ───────────────────────────────────────────
LIB_BASENAME = liblattice-$(API_VERSION)
LIB_STATIC   = $(OUTDIR)/$(LIB_BASENAME).a
LIB_SONAME   = $(LIB_BASENAME).so.$(VERSION_MAJOR)
LIB_SHARED   = $(OUTDIR)/$(LIB_BASENAME).so.$(VERSION)
LIB_DEVLINK  = $(LIB_BASENAME).so
# matrix-glib's shared libraries, beside ours
MATRIX_LOCAL     = libmatrix-glib-1.0.so.0
MATRIX_RTC_LOCAL = libmatrix-glib-rtc-1.0.so.0
# how the linker names, finds and exports them
LINK_LATTICE    = -l:$(LIB_SONAME)
LINK_MATRIX     = -l:$(MATRIX_LOCAL)
LINK_MATRIX_RTC = -l:$(MATRIX_RTC_LOCAL)
RPATH_ORIGIN    = $$ORIGIN
RPATH_LINK      = -Wl,-rpath-link,$(OUTDIR)
LIB_LINK_FLAGS  = -shared -Wl,-soname,$(LIB_SONAME) \
                  -Wl,--exclude-libs,libyaml-glib-1.0.a:liblql-1.0.a:libai-glib-1.0.a:libmcp-glib-1.0.a
LIB_PRIVATE_ARCHIVES = $(AI_LINK) $(YAML_GLIB_LIB) $(LQL_LIB)
ifeq ($(DARWIN),1)
    LIB_SONAME   = $(LIB_BASENAME).$(VERSION_MAJOR).dylib
    LIB_SHARED   = $(OUTDIR)/$(LIB_BASENAME).$(VERSION).dylib
    LIB_DEVLINK  = $(LIB_BASENAME).dylib
    MATRIX_LOCAL     = libmatrix-glib-1.0.0.dylib
    MATRIX_RTC_LOCAL = libmatrix-glib-rtc-1.0.0.dylib
    LINK_LATTICE    = $(OUTDIR)/$(LIB_SONAME)
    LINK_MATRIX     = $(OUTDIR)/$(MATRIX_LOCAL)
    LINK_MATRIX_RTC = $(OUTDIR)/$(MATRIX_RTC_LOCAL)
    RPATH_ORIGIN    = @loader_path
    RPATH_LINK      =
    LIB_LINK_FLAGS  = -dynamiclib -Wl,-install_name,@rpath/$(LIB_SONAME)
    # -load_hidden is --exclude-libs: the archive's symbols are not exported
    LIB_PRIVATE_ARCHIVES = $(foreach a,$(AI_LINK) $(YAML_GLIB_LIB) $(LQL_LIB),-Wl,-load_hidden,$(a))
endif
# what a test links, and the system it is for: the shared library, on
# Windows the archives lattice.exe is made of
TEST_LIB      = $(LIB_SHARED)
TEST_LINK     = -Wl,-rpath,'$(RPATH_ORIGIN)/..' $(RPATH_LINK) -L$(OUTDIR) $(LINK_LATTICE) $(LINK_MATRIX)
TEST_EXE      =
ifeq ($(WINDOWS),1)
    TEST_LIB  = $(BIN_TARGET)
    # the manifest too: without it file names are not UTF-8
    TEST_LINK = $(HARDEN_LDFLAGS) $(WINDOWS_RES) $(BIN_STATIC_LIBS) $(BIN_SYSTEM_LIBS) $(LIB_PKG_LIBS) $(OPT_LIBS) $(MVZ_NATIVE_LIBS)
    TEST_EXE  = .exe
endif
PC_FILE      = $(OUTDIR)/lattice-$(API_VERSION).pc
BIN_TARGET   = $(OUTDIR)/lattice$(if $(filter 1,$(WINDOWS)),.exe)

# ── The binary is self-contained ───────────────────────────────────────
#
# `lattice` carries our own code and everything built from deps/: it is
# linked from the static archives (liblattice, yaml-glib, matrix-glib and
# its MatrixRTC library, orm-glib, the vodozemac shim, the Tallow
# runtime), so a copy of build/release/lattice runs from anywhere (~/bin)
# with nothing beside it.  Only system libraries stay shared.
# liblattice.so and libmatrix-glib-1.0.so are still built and installed,
# for other programs, GI and the tests; the binary needs neither.
#
# One copy of each library in the process, as the shared build had: the
# archives replace the .so files, never sit beside them, so every GType
# registers once.  A group, because the archives call each other both
# ways (liblattice -> matrix-glib -> orm-glib, the shim -> matrix-glib's
# callbacks).
#
# sqlcipher comes first among the system libraries: libsoup and GTK pull
# in the plain libsqlite3, and whichever is loaded first binds the
# sqlite3_* symbols.  With plain SQLite first, SQLCipher's allocator is
# never initialised and opening the encrypted store crashes.
#
# suet resolves the Tallow runtime's functions with g_module_open(NULL):
# with SUET=1 the binary exports its symbols (--export-dynamic) and
# carries the whole runtime archive (TALLOW_LINK).  Suet plugins run with
# GI restricted, so none can load liblattice.so as a second copy.
ORM_GLIB_DIR       = $(DEPS_DIR)/orm-glib
ORM_GLIB_API       = $(shell sed -n 's/^VERSION_MAJOR *:= *//p' $(ORM_GLIB_DIR)/config.mk 2>/dev/null).$(shell sed -n 's/^VERSION_MINOR *:= *//p' $(ORM_GLIB_DIR)/config.mk 2>/dev/null)
ORM_GLIB_LIB       = $(ORM_GLIB_DIR)/build/release/liborm-glib-$(ORM_GLIB_API).a
MATRIX_GLIB_A      = $(MATRIX_GLIB_OUT)/libmatrix-glib-1.0.a
MATRIX_GLIB_RTC_A  = $(MATRIX_GLIB_OUT)/libmatrix-glib-rtc-1.0.a
MVZ_LIB            = $(MATRIX_GLIB_DIR)/build/cargo/$(if $(filter 1,$(ANDROID) $(IOS) $(WINDOWS)),$(CARGO_BUILD_TARGET)/)release/libmvz.a
MVZ_NATIVE_LIBS    = $(if $(filter 1,$(WINDOWS)),-lkernel32 -lntdll -luserenv -lws2_32 -ldbghelp -lbcrypt -ladvapi32 -lsynchronization -lshell32 -lole32,$(if $(filter 1,$(DARWIN)),,$(if $(filter 1,$(ANDROID)),-landroid -ljnigraphics -lcamera2ndk -lmediandk -lnativewindow -llog -lm -ldl -lc,-lgcc_s -lutil -lrt -lpthread -lm -ldl -lc)))
MATRIX_GLIB_PKGS   = sqlcipher libsecret-1 gmodule-2.0 libsoup-3.0 json-glib-1.0 libcrypto
# libregnum's archive carries yaml-glib (LRG_BACKEND=1, above)
BIN_YAML_LIB       = $(if $(filter 1,$(LRG_BACKEND)),$(LRG_LINK),$(YAML_GLIB_LIB))
BIN_EXPORT_DYNAMIC = $(if $(filter 1,$(DARWIN)),-Wl$(comma)-export_dynamic,-Wl$(comma)--export-dynamic)
BIN_STATIC_LIBS    = $(if $(filter 1,$(SUET)),$(BIN_EXPORT_DYNAMIC)) \
                     $(ARCHIVES_BEGIN) $(LIB_STATIC) $(BIN_YAML_LIB) $(LQL_LIB) $(AI_LINK) \
                     $(if $(filter 1,$(CALLS)),$(MATRIX_GLIB_RTC_A)) $(MATRIX_GLIB_A) $(ORM_GLIB_LIB) $(MVZ_LIB) \
                     $(TALLOW_LINK) $(if $(filter 1,$(ANDROID)),$(LUAJIT_LIB)) $(ARCHIVES_END)
# ld64 searches every archive again by itself and has no groups; its clang
# takes -pie as given.  Android's program is a shared object, never -pie
comma := ,
# Android: the program is a library there, and one with a symbol missing links
# without a word and only fails on the phone: refused here
BIN_PIE            = $(if $(filter 1,$(DARWIN) $(ANDROID)),$(if $(filter 1,$(ANDROID)),-Wl$(comma)--no-undefined),-pie)
ARCHIVES_BEGIN     = $(if $(filter 1,$(DARWIN)),,-Wl,--start-group)
ARCHIVES_END       = $(if $(filter 1,$(DARWIN)),,-Wl,--end-group)
MATRIX_GLIB_SYSTEM_LIBS := $(shell pkg-config --libs $(MATRIX_GLIB_PKGS) 2>/dev/null)
BIN_SYSTEM_LIBS   := $(MATRIX_GLIB_SYSTEM_LIBS) \
                     $(if $(filter 1,$(CALLS)),$(shell pkg-config --libs $(CALLS_PKG_DEPS) $(if $(filter 1,$(ANDROID)),gst-webrtc-plugins) 2>/dev/null)) \
                     $(AI_LIBS) $(LRG_SYS_LIBS)
ifeq ($(DARWIN),1)
    # GTK: whether this login has the desktop (gtk_backend_is_available()),
    # and the icon in the menu bar
    BIN_SYSTEM_LIBS += $(if $(filter 1,$(GTK)),-framework Security $(if $(filter 1,$(IOS)),,-framework Cocoa))
endif
ifeq ($(WINDOWS),1)
    # a program with a window: no terminal opens beside it
    BIN_PIE     += -mwindows
    WINDRES      = $(WINDOWS_CROSS)windres
    WINDOWS_RES  = $(OBJDIR)/lattice-resource.o
endif
ifeq ($(IOS),1)
    # GIO's TLS backend, which an app cannot load as a module (ios_init())
    CLIENT_CFLAGS   += $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags libreios-tls 2>/dev/null))
    BIN_SYSTEM_LIBS += $(shell pkg-config --libs libreios-tls 2>/dev/null)
    ifeq ($(GTK),1)
        # notifications through Apple, for GTK apps alone
        CLIENT_CFLAGS   += $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags libreios-push 2>/dev/null))
        BIN_SYSTEM_LIBS += $(shell pkg-config --libs libreios-push 2>/dev/null)
        # GtkMediaFile plays what iOS cannot with it: Matroska, WebM, Ogg
        BIN_SYSTEM_LIBS += $(shell pkg-config --libs libreios-media 2>/dev/null)
        # its process decodes HEIC (clients/ios/lattice-ios-heic.m)
        BIN_SYSTEM_LIBS += -framework WebKit
    endif
    # the Keychain, Face ID and notifications (clients/ios/)
    BIN_SYSTEM_LIBS += -framework Foundation -framework LocalAuthentication -framework Security -framework UIKit \
                       -framework UserNotifications
endif
GENCONFIG    = $(OUTDIR)/lattice-genconfig

# ── Introspection ──────────────────────────────────────────────────────
GIR_SCANNER  = g-ir-scanner
GIR_COMPILER = g-ir-compiler
ifeq ($(origin GIR),undefined)
    ifneq ($(filter 1,$(ASAN) $(UBSAN)),)
        GIR := 0
    else ifeq ($(shell command -v $(GIR_SCANNER) 2>/dev/null),)
        GIR := 0
    else
        GIR := 1
    endif
endif
GIR_NAMESPACE = Lattice
GIR_FILE      = $(OUTDIR)/$(GIR_NAMESPACE)-$(API_VERSION).gir
TYPELIB_FILE  = $(OUTDIR)/$(GIR_NAMESPACE)-$(API_VERSION).typelib

# ── Combined flags ─────────────────────────────────────────────────────
GIT_SHA ?= unknown

LIB_CFLAGS = $(CFLAGS_BASE) $(CFLAGS_OPT) $(CFLAGS_SAN) $(LIB_PKG_CFLAGS) $(OPT_CFLAGS) \
             -isystem $(YAML_GLIB_DIR)/src \
             -isystem $(LQL_DIR)/src -isystem $(LQL_OUT)/include \
             -isystem $(MATRIX_GLIB_DIR)/src -isystem $(MATRIX_GLIB_OUT) \
             -DLATTICE_COMPILATION -DG_LOG_DOMAIN=\"Lattice\" \
             -DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_80 \
             -DLATTICE_SYSCONFDIR=\"$(SYSCONFDIR)\" -DLATTICE_DATADIR=\"$(DATADIR)/lattice\" \
             $(if $(filter 1,$(RELOCATABLE)),-DLATTICE_RELOCATABLE=1) \
             $(if $(filter 1,$(ANDROID) $(IOS) $(WINDOWS) $(RELOCATABLE)),,-DLATTICE_DEV_THEMES_DIR=\"$(abspath data/themes)\") \
             -Isrc -I$(OUTDIR)

# Clients see only <lattice.h> plus their toolkit; no LATTICE_COMPILATION,
# no matrix-glib include path (make layering-check enforces the rest).
CLIENT_ALL_CFLAGS = $(CFLAGS_BASE) $(CFLAGS_OPT) $(CFLAGS_SAN) $(LIB_PKG_CFLAGS) $(CLIENT_CFLAGS) \
                    -DG_LOG_DOMAIN=\"LatticeClient\" -DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_80 \
                    -Isrc -I$(OUTDIR)

LIB_LDFLAGS = $(LDFLAGS_SAN) $(HARDEN_LDFLAGS) $(TALLOW_LINK) $(LIB_PKG_LIBS) $(OPT_LIBS) \
              -L$(OUTDIR) $(LINK_MATRIX) $(CALLS_LIBS) $(AI_LIBS) -lm
