# Makefile - lattice: a Matrix client (liblattice + the `lattice` binary)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# `make` builds deps, liblattice and lattice; `make tests` builds and runs
# the hermetic suite; `make help` lists every target.

ifneq ($(filter install-deps list-deps,$(MAKECMDGOALS)),)
.PHONY: install-deps  ## Install build packages (fedora/debian/arch/macos; refuses on ostree hosts)
install-deps:
	bash tools/lattice-install-deps.sh install $(DISTRO)
.PHONY: list-deps  ## Print the build packages for this (or DISTRO=) distribution
list-deps:
	bash tools/lattice-install-deps.sh list $(DISTRO)
else ifeq ($(filter grouped-target,$(.FEATURES)),)
# ── a make older than 4.3 (macOS ships 3.81) ───────────────────────────
#
# The rest of this file needs grouped targets (&:), so an older make reads
# none of it: it hands the whole command line (goals, VAR=value, -j) to a
# GNU make 4.3+ installed as `gmake` (Homebrew's `make`, which `make
# install-deps` installs).  `make` is then the same command on every
# platform.  The first goal runs gmake once with all of them; the others
# are already done by then.
LATTICE_GMAKE := $(shell command -v gmake 2>/dev/null)
LATTICE_GOALS := $(if $(MAKECMDGOALS),$(MAKECMDGOALS),all)
# (LATTICE_HANDED_OFF: a `gmake` that is itself too old stops here
# instead of handing the run to itself for ever)
ifneq ($(LATTICE_GMAKE),)
ifneq ($(LATTICE_HANDED_OFF),)
LATTICE_GMAKE :=
endif
endif
ifeq ($(LATTICE_GMAKE),)
$(error lattice needs GNU make 4.3 or newer, this is $(MAKE_VERSION); run `make install-deps` (it installs Homebrew's make as gmake), then `make` again)
endif
.PHONY: $(LATTICE_GOALS)
$(firstword $(LATTICE_GOALS)):
	+@LATTICE_HANDED_OFF=1 $(LATTICE_GMAKE) --no-print-directory $(MAKECMDGOALS)
$(filter-out $(firstword $(LATTICE_GOALS)),$(LATTICE_GOALS)):
	@:
else ifeq ($(ANDROID)$(ANDROID_STAGE),1)
# ── an APK: libredroid runs this Makefile again, in its own copy ───────
include config.mk
include android.mk
else ifeq ($(WINDOWS)$(LATTICE_WINDOWS_READY),1)
# ── Windows: the libraries first, then this Makefile again ─────────────
#
# Both in the toolchain container when this computer lacks the cross
# compiler, otherwise right here.  The first goal runs it once with all of them.
LATTICE_GOALS := $(if $(MAKECMDGOALS),$(MAKECMDGOALS),all)
LATTICE_WINDOWS_IN := $(if $(shell command -v x86_64-w64-mingw32ucrt-gcc 2>/dev/null),,tools/lattice-windows-container.sh)
.PHONY: $(LATTICE_GOALS)
$(firstword $(LATTICE_GOALS)):
	@test -f build/windows-sysroot/packages.txt || test -n "$(WINDOWS_SYSROOT)" || \
		$(LATTICE_WINDOWS_IN) tools/lattice-windows-sysroot.sh build/windows-sysroot
	+@$(LATTICE_WINDOWS_IN) $(if $(LATTICE_WINDOWS_IN),make,$(MAKE)) --no-print-directory \
		$(if $(LATTICE_WINDOWS_IN),$(filter -j%,$(MAKEFLAGS))) LATTICE_WINDOWS_READY=1 $(MAKEOVERRIDES) $(MAKECMDGOALS)
$(filter-out $(firstword $(LATTICE_GOALS)),$(LATTICE_GOALS)):
	@:
else

include config.mk

GIT_SHA := $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)$(shell \
             git diff --quiet HEAD 2>/dev/null || echo -UNSTAGED)

# ── liblattice sources (all logic lives here) ──────────────────────────
LIB_SOURCES = \
	src/core/lattice-error.c \
	src/core/lattice-version.c \
	src/core/lattice-log.c \
	src/core/lattice-app.c \
	src/core/lattice-app-groups.c \
	src/core/lattice-app-share.c \
	src/core/lattice-instance.c \
	src/tray/lattice-tray.c \
	src/tray/lattice-tray-icon.c \
	src/ipc/lattice-ipc-codec.c \
	src/ipc/lattice-ipc-link.c \
	src/ipc/lattice-daemon.c \
	src/ipc/lattice-daemon-watch.c \
	src/ipc/lattice-daemon-methods.c \
	src/ipc/lattice-daemon-security.c \
	src/ipc/lattice-daemon-account.c \
	src/ipc/lattice-daemon-search.c \
	src/ipc/lattice-daemon-calls.c \
	src/ipc/lattice-daemon-host.c \
	src/ipc/lattice-daemon-qr.c \
	src/ipc/lattice-daemon-desktop.c \
	src/ipc/lattice-daemon-client.c \
	src/ipc/lattice-remote.c \
	src/ipc/lattice-remote-secrets.c \
	src/util/lattice-file.c \
	src/util/lattice-relocate.c \
	src/util/lattice-io.c \
	src/util/lattice-editor.c \
	src/util/lattice-net.c \
	src/util/lattice-desktop.c \
	src/util/lattice-feed.c \
	src/util/lattice-when.c \
	src/keys/lattice-key.c \
	src/keys/lattice-keymap.c \
	src/keys/lattice-minibuffer.c \
	src/keys/lattice-commands.c \
	src/keys/lattice-commands-ai.c \
	src/config/lattice-config-schema.c \
	src/config/lattice-config-search.c \
	src/config/lattice-config.c \
	src/theme/lattice-scene.c \
	src/theme/lattice-theme.c \
	src/theme/lattice-theme-json.c \
	src/theme/lattice-theme-import.c \
	src/backend/lattice-backend.c \
	src/backend/lattice-backend-registry.c \
	src/plugin/lattice-plugin.c \
	src/plugin/lattice-plugin-runtime.c \
	src/plugin/lattice-plugin-host.c \
	src/plugin/lattice-media-picker.c \
	src/plugin/lattice-lua-runtime.c \
	src/plugin/lattice-suet-runtime.c \
	src/plugin/lattice-plugin-manager.c \
	src/sticker/lattice-sticker.c \
	src/sticker/lattice-sticker-pack.c \
	src/sticker/lattice-sticker-store.c \
	src/sticker/lattice-builtin-emoji.c \
	src/render/lattice-rich-text.c \
	src/render/lattice-html-sanitizer.c \
	src/render/lattice-markdown.c \
	src/render/lattice-org.c \
	src/render/lattice-text.c \
	src/render/lattice-blurhash.c \
	src/render/lattice-emoji.c \
	src/render/lattice-location.c \
	src/render/lattice-message-format.c \
	src/render/lattice-spell.c \
	src/render/lattice-emoji-table.c \
	src/model/lattice-list-diff.c \
	src/model/lattice-chat-run.c \
	src/model/lattice-follow.c \
	src/model/lattice-event-data.c \
	src/model/lattice-url-preview.c \
	src/model/lattice-timeline-item.c \
	src/model/lattice-timeline-model.c \
	src/model/lattice-timeline-cursor.c \
	src/model/lattice-timeline-journal.c \
	src/model/lattice-composer-completion.c \
	src/model/lattice-people.c \
	src/model/lattice-draft-store.c \
	src/model/lattice-room-group.c \
	src/render/lattice-code-highlight.c \
	src/render/lattice-render-style.c \
	src/model/lattice-room-list-item.c \
	src/model/lattice-room-list-model.c \
	src/model/lattice-member.c \
	src/model/lattice-poll.c \
	src/model/lattice-held.c \
	src/model/lattice-scheduled.c \
	src/game/lattice-chess.c \
	src/game/lattice-cards.c \
	src/game/lattice-game.c \
	src/game/lattice-game-chess.c \
	src/game/lattice-game-battleship.c \
	src/game/lattice-game-deck.c \
	src/game/lattice-game-cards.c \
	src/model/lattice-thread.c \
	src/model/lattice-demo-threads.c \
	src/model/lattice-chat-controller.c \
	src/model/lattice-chat-actions.c \
	src/model/lattice-demo-source.c \
	src/model/lattice-pinned-messages.c \
	src/model/lattice-demo-polls.c \
	src/model/lattice-demo-games.c \
	src/media/lattice-media.c \
	src/media/lattice-media-scrub.c \
	src/media/lattice-file-preview.c \
	src/media/lattice-document.c \
	src/media/lattice-document-sandbox.c \
	src/media/lattice-document-android.c \
	src/media/lattice-animation.c \
	src/media/lattice-animation-darwin.c \
	src/media/lattice-voice.c \
	src/media/lattice-video.c \
	src/media/lattice-external-player.c \
	src/security/lattice-qr.c \
	src/security/lattice-device.c \
	src/security/lattice-verification-session.c \
	src/security/lattice-security-center.c \
	src/security/lattice-app-lock.c \
	src/account/lattice-secret-prompt.c \
	src/account/lattice-system-key.c \
	src/account/lattice-notifier.c \
	src/account/lattice-notification-settings.c \
	src/account/lattice-homeserver.c \
	src/account/lattice-room.c \
	src/account/lattice-room-addresses.c \
	src/account/lattice-loopback.c \
	src/account/lattice-account.c \
	src/account/lattice-route.c \
	src/account/lattice-account-manager.c \
	src/account/lattice-account-admin.c \
	src/account/lattice-account-data.c \
	src/account/lattice-account-saver.c \
	src/account/lattice-previews.c \
	src/account/lattice-pushers.c \
	src/account/lattice-qr-login.c \
	src/account/lattice-account-emoji.c \
	src/account/lattice-account-emotes.c \
	src/account/lattice-account-people.c \
	src/account/lattice-space.c \
	src/account/lattice-room-preview.c \
	src/account/lattice-moderation.c \
	src/account/lattice-account-threads.c \
	src/export/lattice-export.c \
	src/query/lattice-query-result.c \
	src/query/lattice-query-data.c \
	src/query/lattice-query-sources.c \
	src/query/lattice-query-engine.c \
	src/query/lattice-query-reveal.c \
	src/query/lattice-search-reach.c \
	src/query/lattice-query-pane.c \
	src/query/lattice-smart-folders.c \
	src/ai/lattice-ai-policy.c \
	src/ai/lattice-ai-prompts.c \
	src/ai/lattice-ai-transcribe.c \
	src/ai/lattice-ai-backend.c \
	src/ai/lattice-ai-glib.c \
	src/ai/lattice-ai.c \
	src/ai/lattice-ai-triage.c \
	src/widget/lattice-widget-action.c \
	src/widget/lattice-widget-data.c \
	src/widget/lattice-widget-type.c \
	src/widget/lattice-widget-provider.c \
	src/widget/lattice-widget-instance.c \
	src/widget/lattice-widget-registry.c \
	src/widget/lattice-dashboard.c \
	src/widget/lattice-widget-lql.c \
	src/widget/lattice-widget-matrix.c \
	src/widget/lattice-widget-plugin.c \
	src/model/lattice-room-sidebar.c \
	src/bridge/lattice-bridge-threads.c \
	src/bridge/lattice-bridge-polls.c \
	src/bridge/lattice-bridge-scheduled.c \
	src/bridge/lattice-bridge-games.c \
	src/bridge/lattice-event-convert.c \
	src/bridge/lattice-matrix-bridge.c \
	src/call/lattice-call-device.c \
	src/call/lattice-call-participant.c \
	src/call/lattice-call.c \
	src/call/lattice-call-remote.c \
	src/call/lattice-call-rtc.c \
	src/call/lattice-call-android.c \
	src/call/lattice-call-demo.c \
	src/call/lattice-call-recorder.c \
	src/call/lattice-screen-android.c \
	src/call/lattice-screen-cast.c \
	$(if $(filter 1,$(WINDOWS)),src/compat/lattice-windows.c)

PUBLIC_HEADERS = \
	src/lattice.h \
	src/core/lattice-types.h \
	src/core/lattice-version.h \
	src/core/lattice-error.h \
	src/core/lattice-log.h \
	src/core/lattice-app.h \
	src/core/lattice-instance.h \
	src/tray/lattice-tray.h \
	src/ipc/lattice-daemon.h \
	src/ipc/lattice-daemon-client.h \
	src/util/lattice-file.h \
	src/util/lattice-relocate.h \
	src/util/lattice-io.h \
	src/util/lattice-editor.h \
	src/util/lattice-net.h \
	src/util/lattice-desktop.h \
	src/util/lattice-feed.h \
	src/util/lattice-when.h \
	src/keys/lattice-key.h \
	src/keys/lattice-keymap.h \
	src/keys/lattice-minibuffer.h \
	src/keys/lattice-commands.h \
	src/config/lattice-config-schema.h \
	src/config/lattice-config-search.h \
	src/config/lattice-config.h \
	src/theme/lattice-scene.h \
	src/theme/lattice-theme.h \
	src/backend/lattice-backend.h \
	src/backend/lattice-backend-registry.h \
	src/plugin/lattice-plugin.h \
	src/plugin/lattice-plugin-runtime.h \
	src/plugin/lattice-lua-runtime.h \
	src/plugin/lattice-suet-runtime.h \
	src/plugin/lattice-plugin-manager.h \
	src/plugin/lattice-media-picker.h \
	src/sticker/lattice-sticker.h \
	src/sticker/lattice-sticker-pack.h \
	src/sticker/lattice-sticker-store.h \
	src/render/lattice-rich-text.h \
	src/render/lattice-html-sanitizer.h \
	src/render/lattice-markdown.h \
	src/render/lattice-org.h \
	src/render/lattice-text.h \
	src/render/lattice-blurhash.h \
	src/render/lattice-emoji.h \
	src/render/lattice-location.h \
	src/render/lattice-message-format.h \
	src/render/lattice-spell.h \
	src/model/lattice-chat-run.h \
	src/model/lattice-follow.h \
	src/model/lattice-event-data.h \
	src/model/lattice-poll.h \
	src/model/lattice-presence.h \
	src/model/lattice-held.h \
	src/model/lattice-scheduled.h \
	src/game/lattice-chess.h \
	src/game/lattice-cards.h \
	src/game/lattice-game.h \
	src/model/lattice-thread.h \
	src/model/lattice-url-preview.h \
	src/model/lattice-timeline-item.h \
	src/model/lattice-timeline-model.h \
	src/model/lattice-timeline-cursor.h \
	src/model/lattice-composer-completion.h \
	src/model/lattice-people.h \
	src/model/lattice-draft-store.h \
	src/model/lattice-room-group.h \
	src/render/lattice-render-style.h \
	src/model/lattice-room-list-item.h \
	src/model/lattice-room-list-model.h \
	src/model/lattice-member.h \
	src/model/lattice-chat-controller.h \
	src/model/lattice-demo-source.h \
	src/model/lattice-pinned-messages.h \
	src/media/lattice-media.h \
	src/media/lattice-file-preview.h \
	src/media/lattice-document.h \
	src/media/lattice-animation.h \
	src/media/lattice-voice.h \
	src/media/lattice-video.h \
	src/media/lattice-external-player.h \
	src/security/lattice-qr.h \
	src/security/lattice-device.h \
	src/security/lattice-verification-session.h \
	src/security/lattice-security-center.h \
	src/security/lattice-app-lock.h \
	src/account/lattice-secret-prompt.h \
	src/account/lattice-system-key.h \
	src/account/lattice-notifier.h \
	src/account/lattice-notification-settings.h \
	src/account/lattice-homeserver.h \
	src/account/lattice-room.h \
	src/account/lattice-account.h \
	src/account/lattice-account-manager.h \
	src/account/lattice-account-admin.h \
	src/account/lattice-previews.h \
	src/account/lattice-pushers.h \
	src/account/lattice-account-threads.h \
	src/account/lattice-qr-login.h \
	src/account/lattice-account-emotes.h \
	src/account/lattice-space.h \
	src/account/lattice-room-preview.h \
	src/account/lattice-moderation.h \
	src/export/lattice-export.h \
	src/query/lattice-query-result.h \
	src/query/lattice-query-engine.h \
	src/query/lattice-query-pane.h \
	src/query/lattice-search-reach.h \
	src/query/lattice-smart-folders.h \
	src/ai/lattice-ai-backend.h \
	src/ai/lattice-ai.h \
	src/widget/lattice-widget-action.h \
	src/widget/lattice-widget-data.h \
	src/widget/lattice-widget-type.h \
	src/widget/lattice-widget-instance.h \
	src/widget/lattice-widget-provider.h \
	src/widget/lattice-widget-registry.h \
	src/widget/lattice-dashboard.h \
	src/model/lattice-room-sidebar.h \
	src/call/lattice-call-device.h \
	src/call/lattice-call-participant.h \
	src/call/lattice-screen-cast.h \
	src/call/lattice-call.h

GENERATED_HEADERS = $(OUTDIR)/lattice-version-generated.h \
                    $(OUTDIR)/lattice-tallow-host.h $(OUTDIR)/lattice-scenes.h \
                    $(OUTDIR)/lattice-builtin-emoji-data.h

# ── the binary: presentation only ──────────────────────────────────────
CLIENT_SOURCES = clients/main.c clients/lattice-daemon-main.c clients/lattice-locate-client.c \
	$(if $(filter 1,$(GST)),clients/lattice-voice-client.c clients/lattice-video-client.c clients/lattice-scan-client.c) \
	$(if $(filter 1,$(GTK)),$(wildcard clients/gtk/*.c)) \
	$(if $(filter 1,$(TUI)),$(wildcard clients/tui/*.c)) \
	$(if $(filter 1,$(WEB)),$(wildcard clients/web/*.c)) \
	$(if $(filter 1,$(LRG_BACKEND)),$(wildcard clients/lrg/*.c))

LIB_OBJECTS    = $(patsubst src/%.c,$(OBJDIR)/lib/%.o,$(LIB_SOURCES))
CLIENT_OBJECTS = $(patsubst clients/%.c,$(OBJDIR)/clients/%.o,$(CLIENT_SOURCES)) \
                 $(if $(filter 1,$(WEB)),$(OBJDIR)/clients/web/lattice-web-resources.o) \
                 $(if $(filter 110,$(DARWIN)$(GTK)$(IOS)),$(OBJDIR)/clients/gtk/lattice-gtk-menu-bar.o) \
                 $(if $(filter 1,$(IOS)),$(OBJDIR)/clients/ios/lattice-ios-key.o \
                 $(OBJDIR)/clients/ios/lattice-ios-notify.o \
                 $(if $(filter 1,$(GTK)),$(OBJDIR)/clients/ios/lattice-ios-push.o \
                 $(OBJDIR)/clients/ios/lattice-ios-heic.o))
# test-tui-text compiles the terminal client's text helper: only with TUI=1
# tests/test-lrgui*.c lay out the real libregnum frontend: only with LRG_BACKEND=1
# Windows: not those of what is not built there (the daemon, plugins, the
# web and terminal frontends, calls, AI), nor those that need FIFOs, alarm()
# or programs of a Unix system
WINDOWS_NO_TEST = test-daemon% test-web% test-lrg% test-tui% test-calls test-screen-cast test-plugin% test-ai% \
                  test-locate-client test-media-clients test-docs-widgets test-media-picker test-file-hash \
                  test-theme-import test-editor test-video test-voice
TEST_SOURCES   = $(filter-out $(if $(filter 1,$(WINDOWS)),$(patsubst %,tests/%.c,$(WINDOWS_NO_TEST))) $(if $(filter 1,$(TUI)),,tests/test-tui-text.c) $(if $(filter 1,$(LRG_BACKEND)),,$(wildcard tests/test-lrgui*.c)),$(wildcard tests/test-*.c))
MOCK_HS        = $(OUTDIR)/tests/lattice-mock-hs
# The opt-in real-homeserver test: not a tests/test-*.c, so never in TEST_BINS.
INTEGRATION_BIN = $(OUTDIR)/tests/integration/test-synapse
AI_SMOKE_BIN    = $(OUTDIR)/tools/lattice-ai-smoke
TEST_BINS      = $(patsubst tests/%.c,$(OUTDIR)/tests/%$(TEST_EXE),$(TEST_SOURCES))

.DEFAULT_GOAL := all

ifneq ($(filter clean clean-all,$(MAKECMDGOALS)),)
ifneq ($(filter-out clean clean-all clean-deps,$(MAKECMDGOALS)),)
.NOTPARALLEL:
endif
endif

.PHONY: all  ## Build deps, liblattice (static, shared, .pc, GIR) and the lattice binary
all: check-deps $(if $(filter 1,$(ANDROID) $(WINDOWS)),$(BIN_TARGET),$(LIB_STATIC) $(LIB_SHARED) $(PC_FILE) $(BIN_TARGET) \
     $(if $(filter 1,$(GIR)),$(TYPELIB_FILE)))

.PHONY: lib  ## Build liblattice only
lib: $(LIB_STATIC) $(LIB_SHARED) $(PC_FILE)

# ── generated headers ──────────────────────────────────────────────────
$(OUTDIR)/lattice-version-generated.h: config.mk $(BUILD_FLAGS_STAMP) | $(OBJ_DIRS_STAMP)
	@printf '%s\n' '/* Generated from config.mk -- do not edit. */' \
		'#define LATTICE_MAJOR_VERSION ($(VERSION_MAJOR))' \
		'#define LATTICE_MINOR_VERSION ($(VERSION_MINOR))' \
		'#define LATTICE_MICRO_VERSION ($(VERSION_MICRO))' \
		'#define LATTICE_VERSION_STRING "$(VERSION)"' \
		'#define LATTICE_GIT_SHA "$(GIT_SHA)"' > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

# src/plugin/lattice-tallow-host.tlw, the `lattice` module a Tallow plugin
# imports, embedded as a C string: an installed library needs no file for it.
$(OUTDIR)/lattice-tallow-host.h: src/plugin/lattice-tallow-host.tlw | $(OBJ_DIRS_STAMP)
	@echo '/* Generated from $< -- do not edit. */' > $@.tmp
	@echo 'static const gchar lattice_tallow_host_source[] =' >> $@.tmp
	@sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$$/\\n"/' $< >> $@.tmp
	@echo ';' >> $@.tmp
	@mv -f $@.tmp $@

# data/scenes/*.yaml, the libregnum frontend's looks, embedded: a copied
# binary has them all, and each is a commented file to start one's own
# from.  The default comes first.
SCENE_FILES = data/scenes/deep-space.yaml data/scenes/holographic.yaml data/scenes/aurora.yaml data/scenes/underwater.yaml
$(OUTDIR)/lattice-scenes.h: $(SCENE_FILES) tools/lattice-embed-scenes.sh | $(OBJ_DIRS_STAMP)
	@tools/lattice-embed-scenes.sh $(SCENE_FILES) > $@.tmp
	@mv -f $@.tmp $@

# data/emoji/builtin/, the custom emoji every lattice has, embedded too
$(OUTDIR)/lattice-builtin-emoji-data.h: $(wildcard data/emoji/builtin/*) tools/lattice-embed-emoji.sh | $(OBJ_DIRS_STAMP)
	@tools/lattice-embed-emoji.sh data/emoji/builtin/index.tsv > $@.tmp
	@mv -f $@.tmp $@

# ── dependencies ───────────────────────────────────────────────────────
.PHONY: check-deps  ## Name any missing package or submodule instead of failing obscurely
check-deps:
	@missing=""; for p in $(LIB_PKG_DEPS); do pkg-config --exists $$p || missing="$$missing $$p"; done; \
	if [ -n "$$missing" ]; then echo "lattice: missing pkg-config packages:$$missing" >&2; \
		echo "lattice: 'make list-deps' prints the distribution package names" >&2; exit 1; fi
	@for d in $(YAML_GLIB_DIR) $(LQL_DIR) $(MATRIX_GLIB_DIR) $(if $(filter 1,$(SUET)),$(TALLOW_DIR)) $(DEPS_DIR)/orm-glib $(if $(filter 1,$(WEB)),$(HTMX_GLIB_DIR)) \
		$(if $(filter 1,$(AI)),$(AI_GLIB_DIR) $(AI_GLIB_DIR)/deps/mcp-glib); do \
		test -f $$d/Makefile || { echo "lattice: $$d missing; run: git submodule update --init --recursive" >&2; exit 1; }; done

# The dependency sub-makes always run (FORCE): they are incremental, so an
# up-to-date dependency costs a no-op, and a submodule bump (new sources,
# new version) is rebuilt instead of linking a stale library -- which
# otherwise fails at link time with undefined matrix_* symbols far from
# the cause.
$(YAML_GLIB_LIB): FORCE
	$(MAKE) --no-print-directory -C $(YAML_GLIB_DIR) $(DEP_MAKEFLAGS) $(if $(filter 1,$(DEPS_STATIC)),$(YAML_GLIB_LIB:$(YAML_GLIB_DIR)/%=%),lib)

$(LQL_LIB): FORCE
	$(MAKE) --no-print-directory -C $(LQL_DIR) $(LQL_MAKEFLAGS) static

# ai-glib (AI=1) builds against our yaml-glib, so that sub-make goes first:
# two sub-makes in one yaml-glib tree at once would race.  Its own
# mcp-glib is built by the same sub-make.
$(AI_GLIB_LIB): FORCE | $(YAML_GLIB_LIB)
	$(MAKE) --no-print-directory -C $(AI_GLIB_DIR) $(AI_GLIB_MAKEFLAGS) static
$(AI_MCP_GLIB_LIB): $(AI_GLIB_LIB)

# One sub-make builds both libraries (the MatrixRTC one with CALLS=1, as
# RTC=1); as a grouped target make looks at both files again afterwards.
# With the RTC library only a prerequisite-only target, make kept the time
# it saw before the sub-make, and a change to matrix-glib's RTC code alone
# was neither copied here nor linked (an old call library ran).
ifeq ($(DEPS_STATIC),0)
$(MATRIX_GLIB_SO) $(MATRIX_GLIB_A) $(if $(filter 1,$(CALLS)),$(MATRIX_GLIB_RTC_SO) $(MATRIX_GLIB_RTC_A)) &: FORCE
	$(MAKE) --no-print-directory -C $(MATRIX_GLIB_DIR) $(MATRIX_GLIB_MAKEFLAGS) all
else
# macOS, Android and Windows: the archives only (config.mk, DEPS_STATIC).  orm-glib goes first,
# with the flags matrix-glib builds it with: its own `lib` goal would link an
# ELF library, and matrix-glib takes an archive that exists as it is.
# Its -Werror is tuned to gcc's warnings, not clang's: they stay warnings.
$(ORM_GLIB_LIB): FORCE
	$(MAKE) --no-print-directory -C $(ORM_GLIB_DIR) $(DEP_MAKEFLAGS) ENABLE_SQLITE=1 ENABLE_SQLCIPHER=1 \
		ENABLE_POSTGRES=0 ENABLE_MYSQL=0 EXTRA_CFLAGS="-Wno-unknown-warning-option -Wno-error" \
		$(ORM_GLIB_LIB:$(ORM_GLIB_DIR)/%=%)

$(MATRIX_GLIB_A) $(if $(filter 1,$(CALLS)),$(MATRIX_GLIB_RTC_A)) $(MVZ_LIB) &: FORCE | $(ORM_GLIB_LIB)
	$(MAKE) --no-print-directory -C $(MATRIX_GLIB_DIR) $(MATRIX_GLIB_MAKEFLAGS) check-deps deps \
		$(MATRIX_GLIB_A:$(MATRIX_GLIB_DIR)/%=%) $(if $(filter 1,$(CALLS)),$(MATRIX_GLIB_RTC_A:$(MATRIX_GLIB_DIR)/%=%))
endif

# The Tallow runtime and the suet VM archives (SUET=1 only), always built
# release and without the runtime's optional features (GMP, libdex, Lua,
# libgccjit), so the archives need nothing but GLib, libffi and girepository.
ifeq ($(ANDROID),1)
# Two sub-makes: the compiler for this computer (its own compiler and
# pkg-config, not the NDK's), then the two archives with it.  -o: the
# finished compiler is a tool here, not something to build for Android.
# The runtime wipes secrets with the call that Android's libc lacks.
$(TALLOW_SUET_LIB) $(TALLOW_RT_LIB) &: FORCE
	env -u PKG_CONFIG_LIBDIR -u PKG_CONFIG_PATH -u PKG_CONFIG_SYSROOT_DIR MAKEFLAGS= MAKEOVERRIDES= \
		$(MAKE) --no-print-directory -j$(shell nproc) -C $(TALLOW_DIR) CC=gcc AR=ar PKG_CONFIG=pkg-config \
		$(TALLOW_SUBMAKE) OUTDIR=$(TALLOW_HOST_OUT) compiler
	$(MAKE) --no-print-directory -C $(TALLOW_DIR) $(DEP_MAKEFLAGS) $(TALLOW_SUBMAKE) OUTDIR=build/release \
		CC="$(CC) $(ANDROID_COMPAT)" TALLOW=$(TALLOW_HOST_OUT)/tallow -o $(TALLOW_HOST_OUT)/tallow \
		build/release/libtallow-rt-1.0.a build/release/libtallow-suet-1.0.a

# LuaJIT runs small programs of its own while it builds: HOST_CC makes them
# for this computer, with XCFLAGS too, so what only the NDK's compiler knows
# goes into STATIC_CC.  luajit.h is written by the build as well.
$(LUAJIT_LIB): FORCE
	$(MAKE) --no-print-directory -C $(LUAJIT_DIR)/src HOST_CC=gcc HOST_SYS=Linux TARGET_SYS=Linux CROSS= \
		STATIC_CC="$(CC) -fPIC $(HARDEN_CFLAGS)" DYNAMIC_CC="$(CC) -fPIC $(HARDEN_CFLAGS)" TARGET_LD="$(CC)" TARGET_AR="$(AR) rcus" TARGET_STRIP=: \
		BUILDMODE=static XCFLAGS="-DLUAJIT_DISABLE_JIT -DLUAJIT_DISABLE_FFI" libluajit.a
$(OBJDIR)/lib/plugin/lattice-lua-runtime.o: | $(LUAJIT_LIB)
else
$(TALLOW_SUET_LIB) $(TALLOW_RT_LIB) &: FORCE
	$(MAKE) --no-print-directory -C $(TALLOW_DIR) $(DEP_MAKEFLAGS) $(TALLOW_SUBMAKE) runtime suet
endif

# The shared dependency lives beside our outputs so `$ORIGIN` finds it.
ifeq ($(DARWIN),0)
$(OUTDIR)/$(MATRIX_LOCAL): $(MATRIX_GLIB_SO) | $(OBJ_DIRS_STAMP)
	cp -L $< $@

$(OUTDIR)/$(MATRIX_RTC_LOCAL): $(MATRIX_GLIB_RTC_SO) | $(OBJ_DIRS_STAMP)
	cp -L $< $@
else
# macOS: linked here from the whole archives, orm-glib and the vodozemac
# shim inside and not exported, as matrix-glib's own shared library has it.
$(OUTDIR)/$(MATRIX_LOCAL): $(MATRIX_GLIB_A) $(ORM_GLIB_LIB) $(MVZ_LIB) | $(OBJ_DIRS_STAMP)
	$(CC) -dynamiclib -Wl,-install_name,@rpath/$(@F) -o $@ -Wl,-force_load,$(MATRIX_GLIB_A) \
		-Wl,-load_hidden,$(ORM_GLIB_LIB) -Wl,-load_hidden,$(MVZ_LIB) \
		$(LDFLAGS_SAN) $(HARDEN_LDFLAGS) $(call link_libs,$(MATRIX_GLIB_SYSTEM_LIBS) $(MVZ_NATIVE_LIBS))

$(OUTDIR)/$(MATRIX_RTC_LOCAL): $(MATRIX_GLIB_RTC_A) $(OUTDIR)/$(MATRIX_LOCAL) | $(OBJ_DIRS_STAMP)
	$(CC) -dynamiclib -Wl,-install_name,@rpath/$(@F) -Wl,-rpath,$(RPATH_ORIGIN) -o $@ \
		-Wl,-force_load,$(MATRIX_GLIB_RTC_A) $(LINK_MATRIX) $(LDFLAGS_SAN) $(HARDEN_LDFLAGS) \
		$(call link_libs,$(shell pkg-config --libs $(CALLS_PKG_DEPS) 2>/dev/null) $(MATRIX_GLIB_SYSTEM_LIBS))
endif

# ── the web frontend: htmx-glib and the compiled-in static files ───────
#
# htmx-glib is a static archive linked into the binary only (WEB=1); its
# generated headers (htmx-version.h, config.h) live in its build dir, so
# the web frontend's objects wait for it.  data/web/ becomes a GResource.
$(HTMX_GLIB_LIB): FORCE
	$(MAKE) --no-print-directory -C $(HTMX_GLIB_DIR) $(HTMX_GLIB_MAKEFLAGS) static

$(WEB_RESOURCES_C): data/web/lattice-web.gresource.xml data/web/htmx.min.js data/web/lattice.js \
                    data/web/lattice.css | $(OBJ_DIRS_STAMP)
	$(GLIB_COMPILE_RESOURCES) --sourcedir=data/web --generate-source --c-name lattice_web \
		--target=$@ data/web/lattice-web.gresource.xml

$(OBJDIR)/clients/web/lattice-web-resources.o: $(WEB_RESOURCES_C) $(BUILD_FLAGS_STAMP) | $(OBJ_DIRS_STAMP)
	$(CC) $(CLIENT_ALL_CFLAGS) -c $< -o $@

$(OBJDIR)/clients/web/%.o: clients/web/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP) $(HTMX_GLIB_LIB)
	$(CC) $(CLIENT_ALL_CFLAGS) -MMD -MP -c $< -o $@

# the iOS Keychain and Face ID (IOS=1)
$(OBJDIR)/clients/ios/%.o: clients/ios/%.m $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP)
	$(CC) $(CLIENT_ALL_CFLAGS) -fobjc-arc -MMD -MP -c $< -o $@

# the menu bar of macOS
$(OBJDIR)/clients/gtk/%.o: clients/gtk/%.m $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP)
	$(CC) $(CLIENT_ALL_CFLAGS) -fobjc-arc -MMD -MP -c $< -o $@

# ── libregnum (LRG_BACKEND=1) ──────────────────────────────────────────
#
# Not a submodule (config.mk).  `lrg-lib` rebuilds the checkout's archive
# when it is missing, older than its sources or lacks a symbol we link;
# order-only with an empty rule, so a fresh archive relinks the binary and
# an untouched one does not.
ifeq ($(LRG_BACKEND),1)
.PHONY: lrg-lib  ## Rebuild LRG_DIR's libregnum archive when missing or stale (LRG_BACKEND=1)
lrg-lib: lrg-yaml-check
	@LRG_LIB="$(LRG_LIB)" LRG_DIR="$(LRG_DIR)" LRG_SYMBOLS="$(LRG_REQUIRED_SYMBOLS)" \
		MAKE_CMD="$(MAKE)" tools/lattice-lrg-lib.sh

.PHONY: lrg-yaml-check  ## Refuse a libregnum whose yaml-glib does not contain ours (LRG_BACKEND=1)
lrg-yaml-check:
	@tools/lattice-lrg-lib.sh --yaml-check "$(YAML_GLIB_DIR)" "$(LRG_YAML_DIR)"

.PHONY: lrg-check  ## Compile one clients/lrg file and keep nothing: make LRG_BACKEND=1 lrg-check F=<file>
lrg-check: $(GENERATED_HEADERS)
	$(CC) $(CLIENT_ALL_CFLAGS) $(LRG_CFLAGS) -c -o /dev/null $(F)

$(LRG_LIB): | lrg-lib ;

$(OBJDIR)/clients/lrg/%.o: clients/lrg/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP) lrg-lib
	$(CC) $(CLIENT_ALL_CFLAGS) $(LRG_CFLAGS) -MMD -MP -c $< -o $@
endif

.PHONY: deps  ## Build the vendored dependencies
deps: $(YAML_GLIB_LIB) $(LQL_LIB) $(MATRIX_GLIB_BUILT) $(if $(filter 1,$(SUET)),$(TALLOW_SUET_LIB)) $(if $(filter 1,$(WEB)),$(HTMX_GLIB_LIB)) \
      $(if $(filter 1,$(AI)),$(AI_GLIB_LIB))

# ── liblattice ─────────────────────────────────────────────────────────
$(LIB_STATIC): $(LIB_OBJECTS)
	@rm -f $@
	$(AR) rcs $@ $^

# yaml-glib, liblql and (AI=1) ai-glib with its mcp-glib are linked in
# privately (--exclude-libs) so they never clash with a consumer's own copy;
# matrix-glib stays a shared library so the Matrix GTypes exist once per
# process.
$(LIB_SHARED): $(LIB_OBJECTS) $(YAML_GLIB_LIB) $(LQL_LIB) $(OUTDIR)/$(MATRIX_LOCAL) \
               $(if $(filter 1,$(CALLS)),$(OUTDIR)/$(MATRIX_RTC_LOCAL)) \
               $(if $(filter 1,$(SUET)),$(TALLOW_SUET_LIB) $(TALLOW_RT_LIB)) $(AI_LINK)
	$(CC) $(LIB_LINK_FLAGS) \
		-Wl,-rpath,'$(RPATH_ORIGIN)' -o $@ $(LIB_OBJECTS) $(LIB_PRIVATE_ARCHIVES) $(call link_libs,$(LIB_LDFLAGS))
	@ln -sf $(notdir $@) $(OUTDIR)/$(LIB_SONAME)
	@ln -sf $(LIB_SONAME) $(OUTDIR)/$(LIB_DEVLINK)

$(PC_FILE): lattice.pc.in config.mk | $(OBJ_DIRS_STAMP)
	sed -e 's|@PREFIX@|$(PREFIX)|' -e 's|@LIBDIR@|$(LIBDIR)|' -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|' \
	    -e 's|@VERSION@|$(VERSION)|' -e 's|@API_VERSION@|$(API_VERSION)|' $< > $@

# ── the binary ─────────────────────────────────────────────────────────
#
# Self-contained: our libraries and deps/ from their static archives, only
# system libraries shared (config.mk, "The binary is self-contained").
# No rpath: nothing of ours is looked up at run time.
ifeq ($(WINDOWS),1)
# the icon, the version and the manifest inside lattice.exe
$(OUTDIR)/lattice.ico: data/logo.png | $(OBJ_DIRS_STAMP)
	magick $< -define icon:auto-resize=256,128,64,48,32,24,16 $@
$(WINDOWS_RES): data/windows/lattice.rc data/windows/lattice.manifest $(OUTDIR)/lattice.ico config.mk | $(OBJ_DIRS_STAMP)
	$(WINDRES) -I$(OUTDIR) -Idata/windows -DVER_MAJOR=$(VERSION_MAJOR) -DVER_MINOR=$(VERSION_MINOR) \
		-DVER_MICRO=$(VERSION_MICRO) $< $@

.PHONY: windows-tests  ## Build the test programs for Windows, to run there or under Wine (WINDOWS=1)
windows-tests: $(TEST_BINS)

.PHONY: windows-package  ## The Windows installer and zip in build/release-win-x86_64/dist (WINDOWS=1)
windows-package: $(BIN_TARGET)
	tools/lattice-windows-package.sh $(OUTDIR) $(WINDOWS_SYSROOT) $(VERSION)

.PHONY: windows-check  ## Run the Windows test programs under Wine, in a prefix of their own (WINDOWS=1)
windows-check: windows-tests windows-package
	tools/lattice-windows-tests.sh $(OUTDIR)
endif

.PHONY: appimage  ## One file that runs on other Linux distributions, in build/appimage/dist (built in a podman container)
appimage:
	+@tools/lattice-appimage.sh $(filter -j%,$(MAKEFLAGS))

.PHONY: appimage-check  ## Run the GUI smoke test with the AppImage in build/appimage/dist (headless)
appimage-check: $(OUTDIR)/tests/lattice-mock-hs
	tools/lattice-appimage-check.sh $(OUTDIR)

$(BIN_TARGET): $(CLIENT_OBJECTS) $(WINDOWS_RES) $(LIB_STATIC) $(YAML_GLIB_LIB) $(LQL_LIB) $(MATRIX_GLIB_A) $(AI_LINK) \
               $(if $(filter 1,$(CALLS)),$(MATRIX_GLIB_RTC_A)) \
               $(if $(filter 1,$(SUET)),$(TALLOW_SUET_LIB) $(TALLOW_RT_LIB)) $(if $(filter 1,$(ANDROID)),$(LUAJIT_LIB)) $(WEB_LINK) $(if $(filter 1,$(LRG_BACKEND)),$(LRG_LIB))
	$(CC) -o $@ $(CLIENT_OBJECTS) $(WINDOWS_RES) $(WEB_LINK) $(LDFLAGS_SAN) $(HARDEN_LDFLAGS) $(BIN_PIE) \
		$(BIN_STATIC_LIBS) $(call link_libs,$(BIN_SYSTEM_LIBS) $(LIB_PKG_LIBS) $(OPT_LIBS) $(CLIENT_LIBS) \
		$(MVZ_NATIVE_LIBS) -lm)

# ── generated config files ─────────────────────────────────────────────
$(GENCONFIG): tools/lattice-genconfig.c $(OBJDIR)/lib/config/lattice-config-schema.o \
              $(OBJDIR)/lib/core/lattice-error.o | $(OBJ_DIRS_STAMP)
	$(CC) $(LIB_CFLAGS) -o $@ $^ $(LIB_PKG_LIBS)

# the installed default config: without the options of other systems
$(OUTDIR)/default-config.yaml: $(GENCONFIG)
	$(GENCONFIG) --system-yaml $@

.PHONY: emoji-table  ## Regenerate src/render/lattice-emoji-table.c from data/emoji/ (needs yq, gawk, iconv)
emoji-table:
	tools/lattice-gen-emoji-table.sh

.PHONY: config-files  ## Regenerate data/default-config.yaml and docs/configuration/options.org from the schema
config-files: $(GENCONFIG)
	$(GENCONFIG) --yaml data/default-config.yaml --org docs/configuration/options.org

# ── introspection ──────────────────────────────────────────────────────
$(GIR_FILE): $(LIB_SHARED) $(PUBLIC_HEADERS) $(LIB_SOURCES)
	LD_LIBRARY_PATH=$(OUTDIR) $(GIR_SCANNER) --quiet --warn-all --warn-error \
		--namespace=$(GIR_NAMESPACE) --nsversion=$(API_VERSION) \
		--identifier-prefix=Lattice --symbol-prefix=lattice \
		--library=lattice-$(API_VERSION) --library-path=$(OUTDIR) \
		--include=GLib-2.0 --include=GObject-2.0 --include=Gio-2.0 \
		--pkg=glib-2.0 --pkg=gobject-2.0 --pkg=gio-2.0 --pkg=gio-unix-2.0 \
		--c-include=lattice.h -DLATTICE_COMPILATION -DLATTICE_SYSCONFDIR=\"$(SYSCONFDIR)\" \
		-Isrc -I$(OUTDIR) -I$(YAML_GLIB_DIR)/src -I$(LQL_DIR)/src -I$(LQL_OUT)/include \
		--output=$@ $(PUBLIC_HEADERS) $(LIB_SOURCES)

$(TYPELIB_FILE): $(GIR_FILE)
	$(GIR_COMPILER) --output=$@ $<

.PHONY: gir  ## Build Lattice-1.0.gir and .typelib
gir: $(TYPELIB_FILE)

# ── tests ──────────────────────────────────────────────────────────────
#
# Builds AND runs every tests/test-*.c in a private HOME/XDG/TMPDIR (no
# display, no keyring, no network), then checks every binary ran.
#
# Each binary also runs under an address-space cap (TEST_MEMORY_LIMIT, in
# KiB; 0 = none): a test that runs away fails on its own instead of
# driving the machine into the kernel's OOM killer, which kills whatever
# else shares the session's cgroup with it.  ASan reserves terabytes of
# address space by design, so sanitizer builds run uncapped.
#
# The sandbox goes by its real path: macOS keeps TMPDIR under /var, a link
# to /private/var, and lattice resolves a plugin's folder before naming it.
ifeq ($(ASAN),1)
TEST_MEMORY_LIMIT ?= 0
else ifeq ($(DARWIN),1)
# macOS refuses `ulimit -v`
TEST_MEMORY_LIMIT ?= 0
else
TEST_MEMORY_LIMIT ?= 4194304
endif

# TEST_WRAPPER goes before each program, inside its sandbox (make valgrind).
TEST_WRAPPER ?=

.PHONY: tests test tests-built  ## Build and run the hermetic test suite (test is an alias)
tests test: $(TEST_BINS)
# tests-built: the same run of programs that are built already.  It builds
# nothing, so several can go side by side.
tests test tests-built:
	@ran=0; failed=0; \
	for t in $(TEST_BINS); do \
		sandbox=$$(mktemp -d "$${TMPDIR:-/tmp}/lattice-test.XXXXXX") && \
		sandbox=$$(CDPATH= cd "$$sandbox" && pwd -P) && test -n "$$sandbox" || exit 1; \
		mkdir -p "$$sandbox/home" "$$sandbox/tmp"; \
		if ( if [ "$(TEST_MEMORY_LIMIT)" != 0 ]; then ulimit -v $(TEST_MEMORY_LIMIT); fi; \
		     exec env -i PATH="$$PATH" HOME="$$sandbox/home" TMPDIR="$$sandbox/tmp" \
			XDG_CONFIG_HOME="$$sandbox/home/.config" XDG_DATA_HOME="$$sandbox/home/.local/share" \
			XDG_CACHE_HOME="$$sandbox/home/.cache" XDG_CONFIG_DIRS="$$sandbox/etc-xdg" \
			XDG_RUNTIME_DIR="$$sandbox/tmp" G_DEBUG=fatal-criticals \
			$(if $(LATTICE_TEST_SLOW),LATTICE_TEST_SLOW="$(LATTICE_TEST_SLOW)") \
			LSAN_OPTIONS="suppressions=$(CURDIR)/tests/lsan.supp" \
			LATTICE_TEST_SRCDIR="$(CURDIR)" $(TEST_WRAPPER) $$t ); then :; else failed=$$((failed + 1)); echo "FAIL: $$t"; fi; \
		ran=$$((ran + 1)); rm -rf "$$sandbox"; \
	done; \
	expected=$(words $(TEST_BINS)); \
	if [ $$ran -ne $$expected ]; then echo "tests: only $$ran of $$expected binaries ran" >&2; exit 1; fi; \
	if [ $$failed -ne 0 ]; then echo "tests: $$failed of $$ran binaries failed" >&2; exit 1; fi; \
	echo "tests: all $$ran binaries passed"

# The test programs under Valgrind's memcheck, which also sees reads of
# memory nobody wrote and the insides of libraries, unlike ASan.  Slow, so
# not a part of release-check: docs/development/valgrind.org.
VALGRIND_NOJIT = $(OUTDIR)/tests/valgrind-nojit.so
$(VALGRIND_NOJIT): tests/valgrind-nojit.c
	@mkdir -p $(@D)
	$(CC) -std=gnu89 -Wall -Wextra -Wmissing-prototypes -O1 -g -fPIC -shared $< -o $@

.PHONY: valgrind-nojit
valgrind-nojit: $(VALGRIND_NOJIT)

.PHONY: valgrind  ## Test programs under Valgrind: all, or T="account plugin-*" (slow)
valgrind:
	tools/lattice-valgrind.sh $(if $(JOBS),-j $(JOBS)) $(foreach t,$(T),'$(t)')

# ── checks ─────────────────────────────────────────────────────────────
#
# Library first, enforced: the binary may not reach past liblattice into
# matrix-glib, and the library may not touch a toolkit.
# UTF-8 that was encoded twice (an em dash or an ellipsis read as
# Latin-1 and written back: "Invitation â\x80\x94 y accept" on screen).
# The pattern is the double-encoded form of a three-byte character,
# C3 xx C2 xx, so ordinary accented text never matches.
ENCODING_CHECK_FILES = $(shell git ls-files 'src/*.[ch]' 'clients/*.[ch]' 'tests/*.[ch]' 'tools/*' 'data/*' \
                         'docs/*.org' 'ci/*' AGENTS.md README.org roadmap.org 2>/dev/null)
.PHONY: encoding-check  ## Fail on double-encoded UTF-8 in sources and docs
encoding-check:
	@perl -ne 'if (/\xC3[\x80-\xBF]\xC2[\x80-\xBF]/) { print "$$ARGV:$$.: double-encoded UTF-8\n"; $$bad = 1 } \
		close ARGV if eof; END { exit($$bad ? 1 : 0) }' $(ENCODING_CHECK_FILES) \
		&& echo "encoding-check: no double-encoded UTF-8"

.PHONY: layering-check  ## Fail if clients/ uses matrix-glib or liblql, or src/ uses a toolkit
layering-check:
	@bad=0; \
	if grep -rnE '#include *[<"](matrix-glib|core/matrix-|crypto/matrix-)' clients/; then \
		echo "layering-check: clients/ must include only <lattice.h> and its toolkit" >&2; bad=1; fi; \
	if grep -rnE '\bmatrix_[a-z_]+ *\(' clients/; then \
		echo "layering-check: clients/ must not call matrix_* directly; add it to liblattice" >&2; bad=1; fi; \
	if grep -rnE '#include *[<"]lql[.-]|\blql_[a-z_]+ *\(' clients/; then \
		echo "layering-check: clients/ must not use liblql; queries go through liblattice (src/query)" >&2; bad=1; fi; \
	if grep -rnE '#include *[<"](ai-glib|core/ai-|providers/ai-)|\bai_[a-z_]+_(new|async|finish|get|set)[a-z_]* *\(' clients/; then \
		echo "layering-check: clients/ must not use ai-glib; AI goes through liblattice (src/ai)" >&2; bad=1; fi; \
	if grep -rnE '#include *[<"]ai-glib' $(PUBLIC_HEADERS); then \
		echo "layering-check: public headers must not expose ai-glib (it is linked privately)" >&2; bad=1; fi; \
	if grep -rlE '#include *[<"]ai-glib' src/ | grep -v '^src/ai/'; then \
		echo "layering-check: only src/ai/ may include ai-glib" >&2; bad=1; fi; \
	if grep -rnE '#include *[<"]lql[.-]' $(PUBLIC_HEADERS); then \
		echo "layering-check: public headers must not expose liblql (it is linked privately)" >&2; bad=1; fi; \
	if grep -rnE '#include *<(gtk|adwaita|ncurses|curses)' src/; then \
		echo "layering-check: src/ (liblattice) must not include a toolkit header" >&2; bad=1; fi; \
	if grep -rn 'LATTICE_COMPILATION' clients/; then \
		echo "layering-check: clients/ must not define LATTICE_COMPILATION" >&2; bad=1; fi; \
	if grep -rnE '#include *[<"]htmx-' src/; then \
		echo "layering-check: src/ (liblattice) must not use htmx-glib; it belongs to clients/web" >&2; bad=1; fi; \
	if grep -rnE '#include *<(gtk|adwaita|ncurses|curses)' clients/web/; then \
		echo "layering-check: clients/web/ must not include a toolkit header" >&2; bad=1; fi; \
	if grep -rnE '#include *[<"](libregnum|graylib|raylib|rlgl)' src/ clients/gtk clients/tui clients/web; then \
		echo "layering-check: libregnum belongs to clients/lrg only" >&2; bad=1; fi; \
	if grep -rnE '#include *<(gtk|adwaita|ncurses|curses|htmx)' clients/lrg/; then \
		echo "layering-check: clients/lrg/ must not include another frontend's toolkit" >&2; bad=1; fi; \
	if grep -lE '#include *[<"](libregnum|graylib|raylib)' clients/lrg/*-model.c clients/lrg/*-model.h 2>/dev/null; then \
		echo "layering-check: clients/lrg/*-model.[ch] are tested without libregnum and must not include it" >&2; bad=1; fi; \
	test -d clients/web || { echo "layering-check: clients/web is missing" >&2; bad=1; }; \
	exit $$bad

# The scratch HOME is a fixed path inside this build tree (never a shell
# variable), recreated empty on each run.
GI_HOME = $(OUTDIR)/gi-home
.PHONY: gi-check  ## Exercise Lattice-1.0.typelib from python3-gobject (no display)
gi-check: $(TYPELIB_FILE)
	@test -n "$(OUTDIR)" && rm -rf "$(GI_HOME)" && mkdir -p "$(GI_HOME)/config"
	env -u DISPLAY -u WAYLAND_DISPLAY HOME=$(abspath $(GI_HOME)) XDG_CONFIG_HOME=$(abspath $(GI_HOME))/config \
		GI_TYPELIB_PATH=$(CURDIR)/$(OUTDIR) LD_LIBRARY_PATH=$(CURDIR)/$(OUTDIR) \
		python3 -I tests/gi/gi-smoke.py

.PHONY: docs-check  ## Fail if a public header is not mentioned anywhere in docs/
docs-check:
	@bad=0; for h in $(PUBLIC_HEADERS); do b=$$(basename $$h); \
		grep -rqF "$$b" docs || { echo "docs-check: $$b is not documented in docs/" >&2; bad=1; }; done; \
	for f in clients/gtk/*.c; do b=$$(basename $$f); \
		grep -qF "=$$b=" docs/frontends/lrg/index.org || \
		{ echo "docs-check: docs/frontends/lrg/index.org has no row for $$b" >&2; bad=1; }; done; \
	exit $$bad

.PHONY: check-submodules  ## Warn when a submodule is not at the recorded commit
check-submodules:
	@git submodule status | awk '/^[+-]/ { print "warning: submodule " $$2 " is not at the recorded commit" }'

# GUI runs NEVER touch the developer's live display: every one goes
# through tools/lattice-headless.sh (headless mutter, private Wayland
# socket, private runtime dir and service-less session bus; nothing is
# exported to systemd or D-Bus activation environments).
# HOME is the scratch dir too, so paths shown in the UI render as ~/...
# and no developer path ends up in a committed image.
SHOT_TMP = $(OUTDIR)/screenshot-home
SHOT_ENV = HOME=$(abspath $(SHOT_TMP)) XDG_CONFIG_HOME=$(abspath $(SHOT_TMP))/.config \
           XDG_STATE_HOME=$(abspath $(SHOT_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SHOT_TMP))/.local/share \
           XDG_CACHE_HOME=$(abspath $(SHOT_TMP))/.cache
SHOT_CONFIG = $(SHOT_TMP)/.config/lattice/config.yaml
.PHONY: screenshots  ## Render docs/screenshots/*.png on a private headless display (and the TUI capture)
screenshots: $(BIN_TARGET)
	@rm -rf $(SHOT_TMP) && mkdir -p $(SHOT_TMP)/.config/lattice docs/screenshots
	tools/lattice-headless.sh env $(SHOT_ENV) \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-welcome.png $(BIN_TARGET)
	$(BIN_TARGET) --generate-yaml-config | sed -e 's/^  theme: "system"/  theme: "catppuccin-mocha"/' -e 's/^  keymap: none$$/  keymap: doom/' > $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_PREFS=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-preferences-mocha.png $(BIN_TARGET)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-chat-demo.png $(BIN_TARGET) --demo
	# a plugin's media picker (the demo's generated GIFs)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x760 LATTICE_SCREENSHOT_GIF_PICKER=1 \
		LATTICE_SCREENSHOT_WAIT_MS=3500 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-gif-picker.png $(BIN_TARGET) --demo
	# /sticker: the picker, inside the window
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=900x640 LATTICE_SCREENSHOT_STICKERS=1 \
		LATTICE_SCREENSHOT_WAIT_MS=3000 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-stickers.png $(BIN_TARGET) --demo
	# ui.gif_autoplay click: the demo GIF in Alice's room with its play badge
	sed -i 's/^  gif_autoplay: always/  gif_autoplay: click/' $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1000x600 \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' LATTICE_SCREENSHOT_WAIT_MS=3000 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-gif-click.png $(BIN_TARGET) --demo
	sed -i 's/^  gif_autoplay: click/  gif_autoplay: always/' $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x860 LATTICE_SCREENSHOT_PREFS=1 \
		LATTICE_SCREENSHOT_PREFS_PAGE=notifications LATTICE_SCREENSHOT_NOTIFICATIONS=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-notifications-settings.png $(BIN_TARGET) --demo
	$(BIN_TARGET) --generate-yaml-config | sed 's/^  theme: "system"/  theme: "catppuccin-latte"/' > $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-chat-demo-latte.png $(BIN_TARGET) --demo
	$(BIN_TARGET) --generate-yaml-config | sed 's/^  compact: false/  compact: true/' > $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-chat-compact.png $(BIN_TARGET) --demo
	@rm -f $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x760 LATTICE_SCREENSHOT_LOGIN=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-login.png $(BIN_TARGET)
	tools/lattice-headless.sh --size 1280x1000 env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x1000 \
		LATTICE_SCREENSHOT_ROOM='!games:lattice.demo' LATTICE_SCREENSHOT_WAIT_MS=7000 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-game-room.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh --size 1280x1000 env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x1000 \
		LATTICE_SCREENSHOT_ROOM='!games:lattice.demo' LATTICE_SCREENSHOT_GAME=chess LATTICE_SCREENSHOT_WAIT_MS=4000 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-game-chess.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh --size 1280x1000 env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x1000 \
		LATTICE_SCREENSHOT_ROOM='!games:lattice.demo' LATTICE_SCREENSHOT_GAME=battleship LATTICE_SCREENSHOT_WAIT_MS=7000 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-game-battleship.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x860 LATTICE_SCREENSHOT_ROOM_SETTINGS=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-room-settings.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh --size 1400x860 env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1400x860 LATTICE_SCREENSHOT_DASHBOARD=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-dashboard.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh --size 1400x860 env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1400x860 LATTICE_SCREENSHOT_ROOM_INFO=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-room-info.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x860 LATTICE_SCREENSHOT_PREFS=1 \
		LATTICE_SCREENSHOT_PREFS_PAGE=security \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-preferences-all.png $(BIN_TARGET)
	$(BIN_TARGET) --generate-yaml-config | sed -e 's/^  theme: "system"/  theme: "catppuccin-mocha"/' -e 's/^  keymap: none$$/  keymap: doom/' > $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x760 LATTICE_SCREENSHOT_VERIFICATION=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-verification-sas.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x860 LATTICE_SCREENSHOT_SECURITY=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-security.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x860 LATTICE_SCREENSHOT_SECURITY=restore \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-security-restore.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x860 LATTICE_SCREENSHOT_QR_LOGIN=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-qr-login.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x760 LATTICE_SCREENSHOT_UNVERIFIED=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-unverified-warning.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-chat-media.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x760 LATTICE_SCREENSHOT_EXPORT=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-export.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT_SPACE='!space-lattice:lattice.demo' \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-spaces.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT_SPACE='!space-lattice:lattice.demo' LATTICE_SCREENSHOT_SPACE_BROWSE=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-space-browser.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh --size 1400x860 env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1400x860 LATTICE_SCREENSHOT_THREADS=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-threads.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_SCREENSHOT_SCROLL=top \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-reactions.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-poll.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT_ROOM='!design:lattice.demo' LATTICE_SCREENSHOT_CALL=video \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-call-video.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x860 \
		LATTICE_SCREENSHOT_ROOM='!design:lattice.demo' LATTICE_SCREENSHOT_CALL=screenshare \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-call-screen-share.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_SCREENSHOT_CALL=incoming \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-call-incoming.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT_ROOM='!design:lattice.demo' \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-call-join-banner.png $(BIN_TARGET) --demo
	@rm -f $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT_ROOM='!dm-alice:lattice.demo' \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-voice-message.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x760 LATTICE_SCREENSHOT_APP_LOCK=1 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-app-lock.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-mention-pills.png $(BIN_TARGET) --demo
	$(BIN_TARGET) --generate-yaml-config | sed 's/^  url_previews: false/  url_previews: true/' > $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 \
		LATTICE_SCREENSHOT_ROOM='!releases:lattice.demo' \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-url-preview.png $(BIN_TARGET) --demo
	@mkdir -p $(SHOT_TMP)/.local/share/lattice/plugins && cp -r data/plugins/builtin/. $(SHOT_TMP)/.local/share/lattice/plugins/
	@printf 'plugins:\n  enable:\n    - "hello-lua"\n    - "org-capture"\n    - "glab-issue"\n  grants:\n    - "hello-lua:commands"\n    - "glab-issue:commands"\n    - "glab-issue:notify"\n  settings:\n    - "glab-issue:host=https://gitlab.example.org"\n    - "glab-issue:labels=true"\n' > $(SHOT_CONFIG)
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1100x860 LATTICE_SCREENSHOT_PREFS=1 \
		LATTICE_SCREENSHOT_PREFS_PAGE=plugins \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-plugins-grants.png $(BIN_TARGET) --demo
	@rm -rf $(SHOT_CONFIG) $(SHOT_TMP)/.local/share/lattice/plugins
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_KEYS='C-c S h i k e' \
		LATTICE_GUI_SMOKE_WAIT_MS=400 LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-search.png $(BIN_TARGET) --demo
	tools/lattice-headless.sh env $(SHOT_ENV) LATTICE_SCREENSHOT_SIZE=1280x800 LATTICE_GUI_SMOKE_KEYS='C-g' \
		LATTICE_GUI_SMOKE_WAIT_MS=300 \
		LATTICE_GUI_SMOKE_QUERY='messages | summarize n = count(), by: {room} | sort n DESC | chart bar, x: room, y: n' \
		LATTICE_SCREENSHOT=$(CURDIR)/docs/screenshots/gtk-query.png $(BIN_TARGET) --demo
	tools/lattice-tui-capture.sh --size 120x36 --keys 'C-c' --keys 'S' --text 'from:alice' docs/screenshots/tui-search.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'C-c' --keys 'q' \
		--text 'messages | summarize n = count(), by: {sender_name} | sort n DESC | chart hbar, x: sender_name, y: n' \
		--keys 'Enter' docs/screenshots/tui-query.txt -- env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'Escape j j' docs/screenshots/tui-voice.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'Escape V' docs/screenshots/tui-verification.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'Escape E' --keys 'R' docs/screenshots/tui-security-restore.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'Escape N' docs/screenshots/tui-notifications.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'Escape P j j Enter' --keys 'P j j b' \
		docs/screenshots/tui-spaces.txt -- env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'Escape T' --keys 'Enter' docs/screenshots/tui-threads.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 docs/screenshots/tui-chat-demo.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x40 docs/screenshots/tui-poll.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 docs/screenshots/tui-login.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'Escape j j j j' --keys 'i' --text '/videocall' \
		--keys 'Enter Enter' --keys 'Escape' docs/screenshots/tui-call.txt -- \
		env $(SHOT_ENV) $(abspath $(BIN_TARGET)) --demo --backend tui
	@rm -rf $(SHOT_TMP)
	@if [ "$(VTE)" = "1" ]; then $(MAKE) --no-print-directory tui-screenshots; \
	else echo "screenshots: VTE=0 (no vte-2.91-gtk4), terminal PNGs skipped; text captures written"; fi

# ── terminal screenshots as images ──────────────────────────────────────
#
# The text captures above are for tests and diffs; these are real images
# of the terminal frontend.  lattice-tui-shot runs the TUI inside a VTE
# terminal widget (truecolor, fixed grid), types the scripted keys, and
# snapshots the window -- always on the private headless display, like
# every GUI run.  Escape is followed by a pause so ncurses does not read
# the next key as Alt+key.
VTE ?= $(shell pkg-config --exists vte-2.91-gtk4 gtk4 2>/dev/null && echo 1 || echo 0)
TUI_SHOT = $(OUTDIR)/lattice-tui-shot
TUI_SHOT_TMP = $(OUTDIR)/tui-shot-home
TUI_SHOT_ENV = HOME=$(abspath $(TUI_SHOT_TMP)) XDG_CONFIG_HOME=$(abspath $(TUI_SHOT_TMP))/.config \
               XDG_STATE_HOME=$(abspath $(TUI_SHOT_TMP))/.local/state \
               XDG_DATA_HOME=$(abspath $(TUI_SHOT_TMP))/.local/share \
               XDG_CACHE_HOME=$(abspath $(TUI_SHOT_TMP))/.cache
TUI_SHOT_RUN = tools/lattice-headless.sh --size 1440x960 env $(TUI_SHOT_ENV) $(abspath $(TUI_SHOT)) -c 130 -r 38

$(TUI_SHOT): tools/lattice-tui-shot.c | $(OBJ_DIRS_STAMP)
	$(CC) $(CFLAGS_BASE) $(CFLAGS_OPT) $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags gtk4 vte-2.91-gtk4)) \
		-o $@ $< $(HARDEN_LDFLAGS) $(shell pkg-config --libs gtk4 vte-2.91-gtk4)

.PHONY: tui-screenshots  ## Render the terminal frontend to docs/screenshots/tui-*.png (headless, needs VTE)
tui-screenshots: $(BIN_TARGET) $(TUI_SHOT)
	@rm -rf $(TUI_SHOT_TMP) && mkdir -p $(TUI_SHOT_TMP)/.config/lattice docs/screenshots
	$(BIN_TARGET) --generate-yaml-config | sed -e 's/^  theme: "system"/  theme: "catppuccin-mocha"/' -e 's/^  keymap: none$$/  keymap: doom/' \
		> $(TUI_SHOT_TMP)/.config/lattice/config.yaml
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-chat-demo.png \
		-- $(abspath $(BIN_TARGET)) --demo --backend tui
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-login.png \
		-- $(abspath $(BIN_TARGET)) --backend tui
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-threads.png -s 'keys:\e;wait:300;keys:T;wait:600;keys:\r' \
		-- $(abspath $(BIN_TARGET)) --demo --backend tui
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-voice.png -s 'keys:\e;wait:300;keys:jj;wait:600' \
		-- $(abspath $(BIN_TARGET)) --demo --backend tui
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-verification.png -s 'keys:\e;wait:300;keys:V' \
		-- $(abspath $(BIN_TARGET)) --demo --backend tui
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-security-restore.png -s 'keys:\e;wait:300;keys:E;wait:300;keys:R;wait:1200' \
		-- $(abspath $(BIN_TARGET)) --demo --backend tui
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-notifications.png -s 'keys:\e;wait:300;keys:N' \
		-- $(abspath $(BIN_TARGET)) --demo --backend tui
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-spaces.png \
		-s 'keys:\e;wait:300;keys:Pjj\r;wait:600;keys:Pjjb' \
		-- $(abspath $(BIN_TARGET)) --demo --backend tui
	$(TUI_SHOT_RUN) -o $(CURDIR)/docs/screenshots/tui-call.png \
		-s 'keys:\e;wait:300;keys:jjjj;wait:400;keys:i;wait:300;keys:/videocall;wait:300;keys:\r\r;wait:1200;keys:\e' \
		-- $(abspath $(BIN_TARGET)) --demo --backend tui
	@rm -rf $(TUI_SHOT_TMP)

# The terminal frontend, driven in a private tmux server (tmux -L, its own
# socket; never the user's): the demo must draw its rooms and rows, a
# typed message must appear, and the settings overlay (every schema
# option), the room info overlay and /directory must draw, and /export
# must ask before writing the encrypted room's plaintext, then write a
# 0600 file; an incoming demo call is answered (a), muted and hung up.
# Opt-in: needs tmux.
SMOKE_TMP = $(OUTDIR)/tui-smoke-home
.PHONY: tui-smoke  ## Drive `lattice --demo --backend tui` in a private tmux and check what it draws
tui-smoke: $(BIN_TARGET)
	@rm -rf $(SMOKE_TMP) $(SMOKE_TMP)-dash $(SMOKE_TMP)-ai $(SMOKE_TMP)-lock && mkdir -p $(SMOKE_TMP)/.config/lattice $(SMOKE_TMP)-dash/.config/lattice \
		$(SMOKE_TMP)-ai/.config/lattice
	@printf 'ui:\n  keymap: doom\n' > $(SMOKE_TMP)-dash/.config/lattice/config.yaml
	@printf 'ui:\n  start_page: first-room\n  keymap: doom\n' > $(SMOKE_TMP)/.config/lattice/config.yaml
	@printf 'ui:\n  start_page: first-room\n  keymap: doom\nai:\n  enabled: true\n' > $(SMOKE_TMP)-ai/.config/lattice/config.yaml
	# the dashboard (the default start page): its cards, a card's rows
	# (RET), the add list (a); a room's info column (I): its entries and
	# widgets, Files (f); M-x dashboard goes home
	tools/lattice-tui-capture.sh --size 140x40 --expect 'Unread rooms' --expect 'At a glance' \
		--expect 'Messages this week' --keys 'Enter' --expect 'matrix.inbox' --keys 'Escape' \
		--keys 'a' --expect 'Add a widget to the dashboard' --expect 'lql.query' --keys 'Escape' \
		--keys 'J' --keys 'I' --expect 'Favourite' --expect 'Leave room' --expect 'Who talks here' \
		--keys 'f' --expect 'matrix.files' --keys 'Escape' --keys 'I I' \
		--keys 'M-x' --text 'dashboard' --keys 'Enter' --expect '⌂ Home  1/1' \
		$(SMOKE_TMP)-dash/capture.txt -- \
		env HOME=$(abspath $(SMOKE_TMP))-dash XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))-dash/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))-dash/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))-dash/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# every run below starts in the first room (ui.start_page first-room)
	tools/lattice-tui-capture.sh --size 120x36 --type 'hello from the smoke test' \
		--keys 'Escape S NPage NPage NPage NPage NPage NPage' --keys 'q I p' --keys 'Escape I I i' --text '/directory' --keys 'Enter Enter' \
		--expect 'Lattice Dev' --expect 'Alice Chen' --expect 'Weekend plans' --expect 'New messages' \
		--expect '[file: lattice-0.2.0.tar.xz' --expect 'not sent' --expect '(edited)' \
		--expect 'hello from the smoke test' --expect 'Demo account' --expect 'Offline' \
		--expect 'Settings (every option' --expect 'Sync timeout' --expect 'Who can read history' \
		--expect 'Members (6)' --expect 'needs a signed-in account' \
		--keys 'Escape Escape E' --expect 'Security & Privacy' --expect 'Sessions (3)' \
		--keys 'Escape V' --expect 'they match' --expect 'Horse' \
		--keys 'Escape Escape i' --text '/export org ~/smoke-export.org' --keys 'Enter' \
		--expect 'Export an encrypted room' --keys 'y' --expect 'events written' \
		--expect ' Favourites' --expect ' People' --expect ' Low priority' \
		--keys 'Escape Escape i' --text '/group Work' --keys 'Enter' --expect 'Moved to Work' --expect ' Work' \
		--keys 'Escape Escape i' --text '/groups collapse low priority' --keys 'Enter' \
		--expect '▸ Low priority 1' \
		--expect 'Pinned 1/2' --keys 'Escape Escape M-x' --text 'pinned-messages' --keys 'Enter' \
		--expect 'Pinned message:' --keys 'Enter' \
		--keys 'Escape Escape M-x' --text 'message-actions' --keys 'Enter' --expect 'Message:' \
		--text 'Reviews welcome' --keys 'Enter' --expect 'Reply in thread' --text 'source' --keys 'Enter' \
		--expect 'Message source' --expect 'event_id:  $$dev-02' --keys 'Escape' \
		--keys 'M-x' --text 'message-actions' --keys 'Enter' --text 'Reviews welcome' --keys 'Enter' \
		--text 'Copy as org' --keys 'Enter' --expect 'Copied as org' \
		--keys 'Escape Escape g g j' --expect '┃18:01 Reviews welcome' --keys 'l' --expect 'thread: j / k move' \
		--keys 'j h' --expect '┃18:01 Reviews welcome' --keys 'y' --expect 'Copied as Markdown' \
		--keys 'r' --expect 'Replying to Alice Chen: Reviews welcome' \
		$(SMOKE_TMP)/capture.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# /read: the newest text file of a room, Markdown made readable
	tools/lattice-tui-capture.sh --size 120x36 --keys '/' --text 'Release notes' --keys 'Enter' \
		--expect '[file: release-notes.md' --keys 'i' --text '/read' --keys 'Enter Enter' \
		--expect 'What is new' --expect 'The second release' --expect 'y copy' --keys 'Escape' \
		$(SMOKE_TMP)/capture-read.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# a GIF in a terminal: its first frame (kitty/sixel) and the word "GIF"
	tools/lattice-tui-capture.sh --size 120x36 --keys '/' --text 'Alice' --keys 'Enter' \
		--expect '[GIF: lattice-drift.gif' \
		$(SMOKE_TMP)/capture-gif.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# a plugin's media picker (the demo's): tabs, the pictures, Tab to the
	# next provider, Enter sends the selected one
	tools/lattice-tui-capture.sh --size 120x36 --expect 'GIFs: lattice' --expect 'GifSnap' \
		--keys 'Tab' --expect 'Paper lanterns' --keys 'Tab' --expect 'Lattice drift' --keys 'Enter' --expect 'Sent.' \
		$(SMOKE_TMP)/capture-picker.txt -- \
		env LATTICE_SCREENSHOT_GIF_PICKER=1 HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# stickers: M-x sticker-picker in the minibuffer (C-c i s); /sticker's
	# list with doom's keys: j moves, / filters, Escape back to the list, q
	tools/lattice-tui-capture.sh --size 120x36 --keys 'C-c' --keys 'i s' --expect 'Sticker:' \
		--expect 'The lattice logo' --keys 'C-g' --keys 'Escape i' --text '/sticker' --keys 'Enter Enter' \
		--expect 'h j k l move' --keys 'j /' --text 'shi' --expect 'Filter: shi_' --expect ':ship:' \
		--expect 'back to the stickers' --keys 'Escape q' \
		$(SMOKE_TMP)/capture-stickers.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	@test "$$(stat -c %a $(SMOKE_TMP)/smoke-export.org 2>/dev/null || stat -f %Lp $(SMOKE_TMP)/smoke-export.org)" = 600 \
		|| { echo "tui-smoke: /export wrote no 0600 file" >&2; exit 1; }
	# a plugin's cards (the demo's films): the list, a card with what can be
	# done with it, its number does it, and the list says so
	tools/lattice-tui-capture.sh --size 120x36 --expect 'The Lattice' --expect '2021 · Available' --expect 'Enter open' \
		--keys 'Enter' --expect 'a map that nobody drew' --expect '1  Request' --keys '1' --expect 'Requested' \
		--keys 'Escape' --keys 'Tab' --expect 'Kite Season' --keys 'Enter' --expect '3  Latest season' --keys 'Escape Escape' \
		$(SMOKE_TMP)/capture-cards.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		LATTICE_SCREENSHOT_GIF_PICKER=cards $(abspath $(BIN_TARGET)) --demo --backend tui
	# the app lock and the mouse: a PIN (in memory: no keyring in tmux),
	# /lock, a click on Matrix HQ's row, then the PIN.  The click must be
	# dropped while locked: unlocked, Lattice Dev is still the open room
	# (unlocked, the same click opens Matrix HQ)
	@mkdir -p $(SMOKE_TMP)-lock/.config/lattice
	@printf 'ui:\n  start_page: first-room\n  keymap: doom\n' > $(SMOKE_TMP)-lock/.config/lattice/config.yaml
	tools/lattice-tui-capture.sh --size 120x36 --keys 'i' --text '/lockpin' --keys 'Enter Enter' \
		--text '2468' --keys 'Enter' --text '2468' --keys 'Enter' --keys 'Escape i' --text '/lock' \
		--keys 'Enter Enter' --expect 'App lock' --mouse 5,21 --text '2468' --keys 'Enter' \
		$(SMOKE_TMP)-lock/capture.txt -- \
		env HOME=$(abspath $(SMOKE_TMP))-lock XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))-lock/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))-lock/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))-lock/.local/share \
		LATTICE_TUI_SMOKE_MEMORY_SECRETS=1 $(abspath $(BIN_TARGET)) --demo --backend tui
	@sed -n '/^----- final/,$$p' $(SMOKE_TMP)-lock/capture.txt | grep -q 'Lattice Dev —' \
		&& ! grep -q 'Matrix HQ —' $(SMOKE_TMP)-lock/capture.txt \
		|| { echo "tui-smoke: a mouse click reached the rooms behind the app lock" >&2; exit 1; }
	# AI (AI=1 builds; the demo's echo backend, no model): M-x ai-catch-up opens the AI
	# overlay, the answer streams in, its keys are offered, Esc closes
	@if [ "$(AI)" = 1 ]; then \
		tools/lattice-tui-capture.sh --size 120x36 --keys 'M-x' --text 'ai-catch-up' --keys 'Enter' \
		--expect 'What did I miss' --expect 'Echo backend: this is where' --expect 'y copy' --expect '(local)' \
		--keys 'Escape Escape S /' --text 'ai.unencrypted.provider' --keys 'Enter Enter' \
		--expect 'Choose ai.unencrypted.provider' --expect 'claude-code' --expect 'opencode' --expect 'grok-build' --text 'gem' --expect 'gemini' \
		--keys 'Escape /' --text 'ai.unencrypted.model' --keys 'Enter Enter' \
		--expect 'Choose ai.unencrypted.model' --expect "Default (the provider's)" --keys 'Escape Escape' \
		$(SMOKE_TMP)-ai/capture.txt -- \
		env HOME=$(abspath $(SMOKE_TMP))-ai XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))-ai/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))-ai/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))-ai/.local/share \
		LATTICE_AI_SMOKE_ECHO=1 $(abspath $(BIN_TARGET)) --demo --backend tui; \
	else echo 'tui-smoke: AI checks need make AI=1 tui-smoke'; fi
	# a paste of several lines is one text: no line is sent by itself, none
	# is run as a command (/directory would say it needs an account); Enter
	# sends it, as one message
	tools/lattice-tui-capture.sh --size 120x36 --keys 'i' --paste 'pasted first\n/directory\npasted last\n' \
		--expect 'pasted first' --keys 'Enter' --keys 'Escape' --expect 'pasted last' \
		$(SMOKE_TMP)/paste.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	@! grep -q 'needs a signed-in account' $(SMOKE_TMP)/paste.txt \
		|| { echo "tui-smoke: a pasted line was run as a command" >&2; exit 1; }
	# /threads opens the threads overlay
	tools/lattice-tui-capture.sh --size 120x36 --keys 'i' --text '/threads' --keys 'Enter Enter' \
		--expect 'Threads' --expect '3 replies' $(SMOKE_TMP)/threads.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# the room info's Invite leaves a typed message alone and says so, on the
	# whole status line; an edit left for another room has its text again
	tools/lattice-tui-capture.sh --size 120x36 --keys 'i' --text 'half written' --keys 'Escape' --keys 'I' --keys 'i' \
		--expect 'The composer holds a message' --expect 'half written' $(SMOKE_TMP)/compose.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys '/' --text 'Weekend' --keys 'Enter' --keys 'i' \
		--text 'my own words' --keys 'Enter' --keys 'Escape' --keys 'e' --text ' and more' --keys 'Escape' \
		--keys 'J' --keys 'K' --expect 'my own words and more' $(SMOKE_TMP)/edit.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# a room with an unverified session: the question, "y" sends it anyway;
	# M-x review-identities: the member whose identity changed
	tools/lattice-tui-capture.sh --size 120x36 --keys '/' --text 'Bob' --keys 'Enter' --keys 'i' \
		--text 'to bob anyway' --keys 'Enter' --expect 'y send anyway' --keys 'y' --keys 'Escape' \
		--keys 'M-x' --text 'review-identities' --keys 'Enter' --expect 'identity changed' \
		$(SMOKE_TMP)/unverified.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	tools/lattice-tui-capture.sh --size 120x36 --keys 'a' --expect 'In call (video' \
		--keys 'i' --text '/mute' --keys 'Enter Enter' --expect 'You [muted]' \
		--keys 'Escape i' --text '/screenshare' --keys 'Enter Enter' --expect 'You are sharing your' \
		--expect 'sharing screen]' \
		--keys 'Escape i' --text '/hangup' --keys 'Enter Enter' --expect 'Left the call' \
		$(SMOKE_TMP)/call.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		LATTICE_TUI_CALL_RING=1 $(abspath $(BIN_TARGET)) --demo --backend tui
	# keys (ui.keymap doom): C-x b, C-j C-j C-k (Ctrl+J is \n, Ctrl+K up)
	# and RET open the second room; C-x lists what follows; C-x b, a few
	# letters and RET switch rooms; C-x C-z is undefined; M-w says how a
	# terminal copies
	tools/lattice-tui-capture.sh --size 120x36 --keys 'C-x' --keys 'b' --keys 'C-j' --keys 'C-j' --keys 'C-k' \
		--keys 'Enter' --expect 'The Official Matrix HQ' \
		--keys 'M-w' --expect 'hold Shift, drag to select' \
		--keys 'C-x' --expect 'C-f find-file' --expect 'b switch-room' \
		--keys 'b' --text 'week' --expect 'Switch to room: week' --keys 'Enter' --expect 'Weekend plans' \
		--keys 'Escape' --keys 'C-x' --keys 'C-z' --expect 'C-x C-z is undefined' \
		$(SMOKE_TMP)/keys.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# search (ui.keymap doom): C-c S searches every room as it is typed;
	# Enter jumps to the result (Alice's photo, in her room, marked); C-c q
	# opens the query pane, which runs LQL and draws a chart as text bars
	tools/lattice-tui-capture.sh --size 120x36 --keys 'C-c' --keys 'S' --text 'hike' \
		--expect 'Search all rooms: hike' --expect 'From the hike last weekend' \
		--keys 'Enter' --expect 'found' --expect 'ridge-at-dusk.png' \
		--keys 'C-c' --keys 'q' --expect 'Query' \
		--text 'messages | summarize n = count(), by: {room} | sort n DESC | chart hbar, x: room, y: n' \
		--keys 'Enter' --expect '8 rows' --expect 'Lattice Dev' --expect '█' \
		$(SMOKE_TMP)/search.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	# smart folders: C-c C-f in the query pane makes one of its query; it
	# shows above the groups in the room list, and C-c F opens it in the
	# query pane with its rows
	tools/lattice-tui-capture.sh --size 120x36 --keys 'C-c' --keys 'q' --expect 'Query' \
		--text 'attachments | filter kind == "image" | sort ts DESC' --keys 'Enter' --expect '3 rows' \
		--keys 'C-c' --keys 'C-f' --expect 'Smart folder name:' --text 'Photos' --keys 'Enter' \
		--expect 'Smart folder “Photos” added' --keys 'Escape' --expect 'Smart folders' \
		--keys 'C-c' --keys 'F' --expect 'Smart folder:' --text 'Photos' --keys 'Enter' \
		--expect 'timeline-redesign.png' \
		$(SMOKE_TMP)/folders.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		$(abspath $(BIN_TARGET)) --demo --backend tui
	@awk '/^----- final$$/{s=1;next} s' $(SMOKE_TMP)/folders.txt | grep -qF 'attachments | filter kind == "image"' \
		&& awk '/^----- final$$/{s=1;next} s' $(SMOKE_TMP)/folders.txt | grep -qF '3 rows' \
		|| { echo "tui-smoke: the smart folder did not open in the query pane with its query and rows" >&2; exit 1; }
	# an incoming verification request opens its prompt at once (keys are
	# ignored for half a second, so F12 then a lands on the second key)
	tools/lattice-tui-capture.sh --size 120x36 --expect 'wants to verify you' \
		--keys 'F12' --keys 'a' --expect 'Both sides are ready' \
		$(SMOKE_TMP)/verify.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		LATTICE_TUI_VERIFY_REQUEST=1 $(abspath $(BIN_TARGET)) --demo --backend tui
	# a declined request is never reopened: V afterwards starts a new one
	# (the demo's, at the emoji) instead of showing the cancelled request
	tools/lattice-tui-capture.sh --size 120x36 --expect 'wants to verify you' \
		--keys 'F12' --keys 'Escape' --keys 'V' --expect 'they match' \
		$(SMOKE_TMP)/verify-again.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		LATTICE_TUI_VERIFY_REQUEST=1 $(abspath $(BIN_TARGET)) --demo --backend tui
	# ... but not while the user is typing: the status line asks, and the
	# prompt opens once they leave insert mode
	tools/lattice-tui-capture.sh --size 120x36 --keys 'i' --text 'draft for later' --keys 'End' \
		--expect 'asks to verify you: press V' --keys 'Escape' --expect 'wants to verify you' \
		$(SMOKE_TMP)/verify-busy.txt -- \
		env HOME=$(abspath $(SMOKE_TMP)) XDG_CONFIG_HOME=$(abspath $(SMOKE_TMP))/.config \
		XDG_STATE_HOME=$(abspath $(SMOKE_TMP))/.local/state XDG_DATA_HOME=$(abspath $(SMOKE_TMP))/.local/share \
		LATTICE_TUI_VERIFY_REQUEST=typing $(abspath $(BIN_TARGET)) --demo --backend tui
	@awk '/^----- after: End$$/{s=1;next} /^----- /{s=0} s' $(SMOKE_TMP)/verify-busy.txt | grep -q 'wants to verify you' \
		&& { echo "tui-smoke: the verification prompt interrupted typing" >&2; exit 1; } || true
	@echo "tui-smoke: passed"
	@rm -rf $(SMOKE_TMP)

.PHONY: release-check  ## Every check a release needs, of the last commit, in copies of this tree (about an hour)
release-check:
	tools/lattice-release-check.sh

.PHONY: test-through-daemon  ## Run the feature tests again with a lattice daemon between them and the account
test-through-daemon: $(TEST_BINS)
	tools/lattice-test-daemon.sh $(OUTDIR)

# The GTK frontend signs in to a scripted homeserver on 127.0.0.1 (the
# lattice-mock-hs helper) on a private headless display, never the real
# one, and must reach the room list.  Opt-in: needs mutter and GTK.
.PHONY: daemon-smoke  ## Run the daemon with two terminals, a window and a script as clients, headless, against a mock homeserver
daemon-smoke: $(BIN_TARGET) $(MOCK_HS)
	tools/lattice-headless.sh tools/lattice-daemon-smoke.sh $(OUTDIR)

.PHONY: gui-smoke  ## Sign the GTK frontend in to a mock homeserver, headless, and check the room list
gui-smoke: $(BIN_TARGET) $(MOCK_HS)
	tools/lattice-gui-smoke.sh $(OUTDIR)

# The GTK frontend clicked through over AT-SPI on the private headless
# display: send, vote, threads, switch rooms, room settings (each step
# checks what the window then shows; GTK warnings fail it).
.PHONY: gui-drive  ## Click through the GTK demo headless via its accessibility tree
gui-drive: $(BIN_TARGET)
	tools/lattice-gui-drive.sh $(OUTDIR)

# The libregnum frontend's headless runs (clients/lrg/lattice-lrg-script.c),
# always under tools/lattice-headless.sh.  They need LRG_BACKEND=1; the
# command-line check runs with either build, and should on both.
.PHONY: lrg-cli-check  ## Check every way to ask for the libregnum frontend, and a build without its checkout
lrg-cli-check: $(BIN_TARGET)
	tools/lattice-lrg-cli-check.sh $(BIN_TARGET)

ifeq ($(LRG_BACKEND),1)
lrg-cli-check: lrg-nogst-check

.PHONY: lrg-nogst-check  ## The libregnum frontend's sources as a build without GStreamer (GST=0) compiles them (LRG_BACKEND=1)
lrg-nogst-check:
	$(CC) $(CLIENT_ALL_CFLAGS) $(LRG_CFLAGS) -ULATTICE_HAVE_GST -Werror -fsyntax-only $(shell grep -l LATTICE_HAVE_GST clients/lrg/*.c)
	@echo "lrg-nogst-check: passed"

.PHONY: lrg-smoke  ## Sign the libregnum frontend in to a mock homeserver, headless: send and receive (LRG_BACKEND=1)
lrg-smoke: $(BIN_TARGET) $(MOCK_HS)
	tools/lattice-lrg-smoke.sh $(OUTDIR)

.PHONY: lrg-drive  ## Click and type through the libregnum frontend's demo, headless (LRG_BACKEND=1)
lrg-drive: $(BIN_TARGET)
	tools/lattice-lrg-drive.sh $(OUTDIR)

.PHONY: lrg-screenshots  ## Render docs/screenshots/lrg-*.png on private headless displays (LRG_BACKEND=1)
lrg-screenshots: $(BIN_TARGET)
	tools/lattice-lrg-screenshots.sh $(OUTDIR) docs/screenshots
else
.PHONY: lrg-smoke lrg-drive lrg-screenshots
lrg-smoke lrg-drive lrg-screenshots:
	@echo '$@: needs a build with the libregnum frontend: make LRG_BACKEND=1 $@' >&2; exit 1
endif

# ── the web frontend's smoke test and screenshot ───────────────────────
#
# `lattice --demo --backend web` on an ephemeral 127.0.0.1 port in a
# scratch HOME, driven with curl (token, Host, CSRF, a send round-trip);
# then, when webkitgtk-6.0 is installed, the page rendered in a WebKitGTK
# view on the private headless display to docs/screenshots/web-chat-demo.png.
# lattice-web-shot is a build tool, never linked into lattice.  Opt-in.
WEBKIT ?= $(shell pkg-config --exists webkitgtk-6.0 gtk4 2>/dev/null && echo 1 || echo 0)
WEB_SHOT = $(OUTDIR)/lattice-web-shot

$(WEB_SHOT): tools/lattice-web-shot.c | $(OBJ_DIRS_STAMP)
	$(CC) $(CFLAGS_BASE) $(CFLAGS_OPT) $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags gtk4 webkitgtk-6.0)) \
		-o $@ $< $(HARDEN_LDFLAGS) $(shell pkg-config --libs gtk4 webkitgtk-6.0)

.PHONY: web-smoke  ## Drive `lattice --demo --backend web` over HTTP and screenshot it headless (opt-in; needs curl)
web-smoke: $(BIN_TARGET) $(if $(filter 1,$(WEBKIT)),$(WEB_SHOT))
	@test "$(WEB)" = 1 || { echo "web-smoke: built with WEB=0" >&2; exit 1; }
	tools/lattice-web-smoke.sh $(OUTDIR) $(if $(filter 1,$(WEBKIT)),$(abspath $(WEB_SHOT)))

# The integration test against a real Synapse (tests/integration/
# test-synapse.c) in a throwaway rootless podman container on 127.0.0.1.
# Opt-in, never part of `make tests`: it needs podman and, the first time,
# the network to pull the pinned image (SYNAPSE_IMAGE in the script).
# Skips (exit 77) without podman.  INTEGRATION_ARGS=--dry-run prints the
# podman commands instead of running them.  See docs/development/integration.org.
.PHONY: ai-smoke  ## The AI features against a real local Ollama (opt-in; needs AI=1; skips without one)
ai-smoke: $(LIB_SHARED) $(AI_SMOKE_BIN)
	@ulimit -v 16000000 2>/dev/null; $(AI_SMOKE_BIN); rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "ai-smoke: skipped"; exit 0; fi; exit $$rc

.PHONY: test-integration  ## Run the E2EE integration test against a real Synapse in rootless podman (opt-in, pulls an image)
test-integration: $(LIB_SHARED) $(INTEGRATION_BIN)
	tools/lattice-integration.sh $(INTEGRATION_ARGS) $(OUTDIR)

.PHONY: integration-bin  ## Build the integration test binary only (no container, no network)
integration-bin: $(INTEGRATION_BIN)

.PHONY: version  ## Print the version from config.mk
version:
	@echo $(VERSION)

.PHONY: run  ## Build and run lattice for interactive use on YOUR display (ARGS="--backend tui")
run: all
	$(BIN_TARGET) $(ARGS)

# ── install ────────────────────────────────────────────────────────────
#
# `install -D -m <mode> <file> <destination>`, which BSD install lacks
INSTALL_FILE = sh $(CURDIR)/tools/lattice-install-file.sh

.PHONY: install-plugins  ## Install the built-in plugins: ~/.local/share/lattice/plugins, or /usr/share/lattice/plugins as root
install-plugins:
	@if [ "$$(id -u)" = 0 ]; then dest="$(DESTDIR)/usr/share/lattice/plugins"; \
	else dest="$${XDG_DATA_HOME:-$$HOME/.local/share}/lattice/plugins"; fi; \
	cd ./data/plugins/builtin >/dev/null && find . -type f -exec $(INSTALL_FILE) 0644 {} "$$dest/{}" \; && \
	echo "install-plugins: the built-in plugins are in $$dest (all off until you turn them on)"

# The desktop entry: data/org.lattice.Client.desktop.in with @BIN@ replaced
# by the absolute path of the installed binary, written to $(2) through a
# temporary file and a rename.  $(1) is a shell word that expands to that path
# (the caller quotes it).  A path holding a character the Exec key would have
# to escape (" ` $ \ %, a newline) is refused rather than half-escaped; '|' and
# '&' are escaped for sed.  The file and icon names are the GTK application
# id, so the shell matches the running window to its launcher.
# Refresh the hicolor icon theme under $(1) after an icon was added or
# removed.  GTK and GNOME Shell trust an icon-theme.cache that is newer than
# the theme directory itself, and adding a file under 256x256/apps does not
# change that directory's time: a stale cache hides the new icon.  Touch the
# directory (any cache becomes stale) and, when a cache exists, rebuild it.
define lattice_icon_cache
	-@dir="$(1)/icons/hicolor"; [ -d "$$dir" ] || exit 0; touch "$$dir"; \
	if [ -f "$$dir/icon-theme.cache" ]; then \
		for t in gtk4-update-icon-cache gtk-update-icon-cache; do \
			command -v $$t >/dev/null 2>&1 && { $$t -q -f -t "$$dir" || true; break; }; \
		done; \
	fi
endef

define lattice_desktop_file
	@bin=$(1); nl=$$(printf '\nx'); nl=$${nl%x}; \
	case "$$bin" in *[\"\`\$$\\%]*|*"$$nl"*) \
		echo "lattice: cannot write a desktop entry for '$$bin': the path holds a character the Exec key cannot carry" >&2; exit 1;; \
	esac; \
	esc=$$(printf '%s' "$$bin" | sed 's/[|&]/\\&/g'); \
	install -d "$$(dirname "$(2)")" && \
	sed "s|@BIN@|$$esc|g" data/$(if $(3),$(3),org.lattice.Client.desktop).in > "$(2).tmp" && \
	chmod 0644 "$(2).tmp" && mv -f "$(2).tmp" "$(2)" && \
	echo "desktop entry: $(2) -> $$bin"
endef

# "Lattice (lrg2d)", the libregnum frontend's own entry: $(1) the binary, $(2)
# the data directory.  A binary without that frontend cannot start it, so the
# one of an earlier install goes.
LRG_DESKTOP = org.lattice.Client.lrg2d.desktop
define lattice_lrg_desktop_file
	$(if $(filter 1,$(LRG_BACKEND)),$(call lattice_desktop_file,$(1),$(2)/applications/$(LRG_DESKTOP),$(LRG_DESKTOP)),rm -f "$(2)/applications/$(LRG_DESKTOP)")
endef

# The systemd user unit, the same way: $(1) the binary, $(2) the unit file.
define lattice_unit_file
	@bin=$(1); nl=$$(printf '\nx'); nl=$${nl%x}; \
	case "$$bin" in *[\"\`\$$\\%]*|*"$$nl"*) \
		echo "lattice: cannot write a systemd unit for '$$bin': the path holds a character ExecStart cannot carry" >&2; exit 1;; \
	esac; \
	esc=$$(printf '%s' "$$bin" | sed 's/[|&]/\\&/g'); \
	install -d "$$(dirname "$(2)")" && \
	sed "s|@BIN@|$$esc|g" data/lattice-daemon.service.in > "$(2).tmp" && \
	chmod 0644 "$(2).tmp" && mv -f "$(2).tmp" "$(2)" && \
	echo "systemd user unit: $(2) -> $$bin (not enabled)"
endef

# macOS takes the Dock's and Cmd-Tab's icon and the name from a bundle; a
# bare program shows a generic one.  Homebrew's libraries stay where they
# are, so the bundle is for this computer.  Signed last (ad hoc).
APP_BUNDLE = $(OUTDIR)/Lattice.app
APP_ICONSET = $(OUTDIR)/lattice.iconset

.PHONY: app  ## macOS: build/release/Lattice.app, with the icon for the Dock and Cmd-Tab
app: $(BIN_TARGET)
ifeq ($(DARWIN),1)
	rm -rf "$(APP_BUNDLE)" "$(APP_ICONSET)"
	mkdir -p "$(APP_BUNDLE)/Contents/MacOS" "$(APP_BUNDLE)/Contents/Resources" "$(APP_ICONSET)"
	set -e; for s in 16 32 128 256 512; do \
		sips -z $$s $$s data/logo.png --out "$(APP_ICONSET)/icon_$${s}x$${s}.png" >/dev/null; \
		sips -z $$((s * 2)) $$((s * 2)) data/logo.png --out "$(APP_ICONSET)/icon_$${s}x$${s}@2x.png" >/dev/null; \
	done
	iconutil -c icns -o "$(APP_BUNDLE)/Contents/Resources/lattice.icns" "$(APP_ICONSET)"
	rm -rf "$(APP_ICONSET)"
	sed 's|@VERSION@|$(VERSION)|g' data/macos/Info.plist.in > "$(APP_BUNDLE)/Contents/Info.plist"
	plutil -lint -s "$(APP_BUNDLE)/Contents/Info.plist"
	install -m 0755 $(BIN_TARGET) "$(APP_BUNDLE)/Contents/MacOS/lattice"
	codesign --force --sign - "$(APP_BUNDLE)"
	@echo "app: $(APP_BUNDLE)"
else
	@echo "make app is for macOS; use make install-local here" >&2; exit 1
endif

# The app's version is config.mk's, so its description is written, never kept
# in git.  libreios runs this Makefile again, in its own copy of the tree, and
# hears nothing of this make's flags.
LIBREIOS     ?= libreios
IOS_COMMAND  ?= build
IOS_TARGET   ?=
IOS_ID       ?= org.lattice.Client
IOS_PROFILE  ?=
IOS_IDENTITY ?=
# development or production: the profile must have Push Notifications then
IOS_PUSH     ?=
# an App Group, for notifications.push_previews: the app then has a helper,
# IOS_ID.notify, with a profile of its own
IOS_GROUP    ?=
IOS_HELPER_PROFILE ?=
IOS_YAML      = $(BUILDDIR)/ios/$(IOS_FRONTEND).yaml

.PHONY: ios  ## macOS: the iOS app, with libreios (IOS_COMMAND=run, IOS_TARGET=iphoneos-arm64, IOS_FRONTEND=web)
ios: $(IOS_YAML)
	env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL $(LIBREIOS) $(IOS_COMMAND) \
		$(if $(IOS_TARGET),-t $(IOS_TARGET)) -c $(IOS_YAML) .

$(IOS_YAML): data/ios/$(IOS_FRONTEND).yaml.in config.mk FORCE
	@mkdir -p $(@D)
	@sed -e 's|@VERSION@|$(VERSION)|' -e 's|@TOP@|$(CURDIR)|' -e 's|@ID@|$(IOS_ID)|' \
		-e 's|^@PUSH@$$|$(if $(IOS_PUSH),  push: $(IOS_PUSH))|' \
		-e 's|^@GROUP@$$|$(if $(IOS_GROUP),  group: $(IOS_GROUP))|' \
		-e 's|^@HELPER@$$|$(if $(IOS_GROUP),  push_helper: $(IOS_ID).notify)|' $< > $@
	@$(if $(IOS_PROFILE)$(IOS_IDENTITY),printf '%s\n' 'signing:' $(if $(IOS_IDENTITY),'  identity: $(IOS_IDENTITY)') \
		$(if $(IOS_PROFILE),'  profile: $(IOS_PROFILE)') \
		$(if $(IOS_HELPER_PROFILE),'  push_helper_profile: $(IOS_HELPER_PROFILE)') >> $@,:)

.PHONY: install-local  ## Install the lattice binary to ~/bin (LOCAL_BINDIR=...) with a desktop entry, icon and the built-in plugins, no libraries
install-local: all install-plugins
	install -d "$(LOCAL_BINDIR)"
	install -m 0755 $(BIN_TARGET) "$(LOCAL_BINDIR)/lattice"
	$(call lattice_desktop_file,"$$(CDPATH= cd -- "$(LOCAL_BINDIR)" && pwd -P)/lattice",$(LOCAL_DATADIR)/applications/org.lattice.Client.desktop)
	$(call lattice_lrg_desktop_file,"$$(CDPATH= cd -- "$(LOCAL_BINDIR)" && pwd -P)/lattice",$(LOCAL_DATADIR))
	$(if $(filter 1,$(DARWIN)),,$(call lattice_unit_file,"$$(CDPATH= cd -- "$(LOCAL_BINDIR)" && pwd -P)/lattice",$(LOCAL_DATADIR)/systemd/user/lattice-daemon.service))
	$(INSTALL_FILE) 0644 data/logo-256x256.png "$(LOCAL_DATADIR)/icons/hicolor/256x256/apps/org.lattice.Client.png"
	$(call lattice_icon_cache,$(LOCAL_DATADIR))
	-@command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database -q "$(LOCAL_DATADIR)/applications" || true
	@echo "install-local: $(LOCAL_BINDIR)/lattice, $(LOCAL_DATADIR)/applications/org.lattice.Client.desktop"

.PHONY: uninstall-local  ## Remove what install-local put in LOCAL_BINDIR and LOCAL_DATADIR
uninstall-local:
	rm -f "$(LOCAL_BINDIR)/lattice" "$(LOCAL_DATADIR)/applications/org.lattice.Client.desktop" \
		"$(LOCAL_DATADIR)/applications/$(LRG_DESKTOP)" \
		"$(LOCAL_DATADIR)/systemd/user/lattice-daemon.service" \
		"$(LOCAL_DATADIR)/icons/hicolor/256x256/apps/org.lattice.Client.png"
	$(call lattice_icon_cache,$(LOCAL_DATADIR))
	-@command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database -q "$(LOCAL_DATADIR)/applications" || true

.PHONY: install  ## Install lattice, liblattice, headers, .pc, GIR and data under PREFIX
install: all $(OUTDIR)/default-config.yaml
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR) $(DESTDIR)$(PKGCONFIGDIR) \
		$(DESTDIR)$(INCLUDEDIR)/lattice-$(API_VERSION) $(DESTDIR)$(DATADIR)/lattice
	install -m 0755 $(BIN_TARGET) $(DESTDIR)$(BINDIR)/
	install -m 0755 $(LIB_SHARED) $(DESTDIR)$(LIBDIR)/
	ln -sf $(notdir $(LIB_SHARED)) $(DESTDIR)$(LIBDIR)/$(LIB_SONAME)
	ln -sf $(LIB_SONAME) $(DESTDIR)$(LIBDIR)/$(LIB_DEVLINK)
	install -m 0755 $(OUTDIR)/$(MATRIX_LOCAL) $(DESTDIR)$(LIBDIR)/
ifeq ($(CALLS),1)
	install -m 0755 $(OUTDIR)/$(MATRIX_RTC_LOCAL) $(DESTDIR)$(LIBDIR)/
endif
	install -m 0644 $(LIB_STATIC) $(PC_FILE:%=%) $(DESTDIR)$(LIBDIR)/
	mv -f $(DESTDIR)$(LIBDIR)/$(notdir $(PC_FILE)) $(DESTDIR)$(PKGCONFIGDIR)/
	cd src && for h in $(patsubst src/%,%,$(PUBLIC_HEADERS)); do \
		$(INSTALL_FILE) 0644 $$h $(DESTDIR)$(INCLUDEDIR)/lattice-$(API_VERSION)/$$h; done
	install -m 0644 $(OUTDIR)/lattice-version-generated.h $(DESTDIR)$(INCLUDEDIR)/lattice-$(API_VERSION)/
	install -m 0644 $(OUTDIR)/default-config.yaml $(DESTDIR)$(DATADIR)/lattice/
	install -d $(DESTDIR)$(DATADIR)/lattice/themes
	install -m 0644 data/themes/*.css $(DESTDIR)$(DATADIR)/lattice/themes/
	# the built-in plugins: installed, never on until the user turns one on
	cd ./data/plugins/builtin >/dev/null && find . -type f -exec $(INSTALL_FILE) 0644 {} $(DESTDIR)$(DATADIR)/lattice/plugins/{} \;
ifeq ($(SUET),1)
	cd $(TALLOW_DIR)/std && find . -name '*.tlw' -exec $(INSTALL_FILE) 0644 {} $(DESTDIR)$(DATADIR)/lattice/tallow-std/{} \;
endif
ifeq ($(GIR),1)
	$(INSTALL_FILE) 0644 $(GIR_FILE) $(DESTDIR)$(GIRDIR)/$(notdir $(GIR_FILE))
	$(INSTALL_FILE) 0644 $(TYPELIB_FILE) $(DESTDIR)$(TYPELIBDIR)/$(notdir $(TYPELIB_FILE))
endif
	# the desktop entry points at $(BINDIR) (without DESTDIR: where it runs)
	$(call lattice_desktop_file,"$(BINDIR)/lattice",$(DESTDIR)$(DATADIR)/applications/org.lattice.Client.desktop)
	$(call lattice_lrg_desktop_file,"$(BINDIR)/lattice",$(DESTDIR)$(DATADIR))
	$(if $(filter 1,$(DARWIN)),,$(call lattice_unit_file,"$(BINDIR)/lattice",$(DESTDIR)$(PREFIX)/lib/systemd/user/lattice-daemon.service))
	$(INSTALL_FILE) 0644 data/logo-256x256.png $(DESTDIR)$(DATADIR)/icons/hicolor/256x256/apps/org.lattice.Client.png
	$(call lattice_icon_cache,$(DESTDIR)$(DATADIR))

.PHONY: uninstall  ## Remove what install put under PREFIX
uninstall:
	rm -f $(DESTDIR)$(PREFIX)/lib/systemd/user/lattice-daemon.service
	rm -f $(DESTDIR)$(BINDIR)/lattice $(DESTDIR)$(LIBDIR)/$(LIB_BASENAME).* \
		$(DESTDIR)$(LIBDIR)/$(MATRIX_LOCAL) $(DESTDIR)$(LIBDIR)/$(MATRIX_RTC_LOCAL) \
		$(DESTDIR)$(PKGCONFIGDIR)/$(notdir $(PC_FILE))
	rm -rf $(DESTDIR)$(INCLUDEDIR)/lattice-$(API_VERSION) $(DESTDIR)$(DATADIR)/lattice
	rm -f $(DESTDIR)$(GIRDIR)/$(notdir $(GIR_FILE)) $(DESTDIR)$(TYPELIBDIR)/$(notdir $(TYPELIB_FILE))
	rm -f $(DESTDIR)$(DATADIR)/applications/org.lattice.Client.desktop \
		$(DESTDIR)$(DATADIR)/applications/$(LRG_DESKTOP) \
		$(DESTDIR)$(DATADIR)/icons/hicolor/256x256/apps/org.lattice.Client.png
	$(call lattice_icon_cache,$(DESTDIR)$(DATADIR))

include rules.mk

endif
