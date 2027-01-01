# rules.mk - Generic build rules for lattice
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later

# One mkdir behind one stamp: parallel per-object mkdirs race.
OBJ_DIRS       := $(sort $(dir $(LIB_OBJECTS) $(CLIENT_OBJECTS))) $(OUTDIR)/tests

# Also depends on the flags stamp: GTK=0|1 and TUI=0|1 change the
# directory list without touching the Makefile.
$(OBJ_DIRS_STAMP): Makefile config.mk $(BUILD_FLAGS_STAMP)
	@mkdir -p $(OBJ_DIRS)
	@touch $@

# Objects rebuild when the flags change, not only when sources do.
.PHONY: FORCE
FORCE:

$(BUILD_FLAGS_STAMP): FORCE
	@mkdir -p $(OUTDIR)
	@printf '%s\n' "CC=$(CC)" "LIB_CFLAGS=$(LIB_CFLAGS)" "CLIENT=$(CLIENT_ALL_CFLAGS)" \
		"GTK=$(GTK)" "TUI=$(TUI)" "WEB=$(WEB)" "GST=$(GST)" "CALLS=$(CALLS)" "SPELL=$(SPELL)" "AI=$(AI)" "LRG=$(LRG_BACKEND) $(LRG_CFLAGS)" > $@.tmp
	@if test -r $@ && cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

# Library objects: LATTICE_COMPILATION, private include paths, no toolkit.
$(OBJDIR)/lib/%.o: src/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP) $(YAML_GLIB_LIB) $(LQL_LIB) $(MATRIX_GLIB_BUILT) \
                    $(if $(filter 1,$(AI)),$(AI_GLIB_LIB))
	$(CC) $(LIB_CFLAGS) -MMD -MP -c $< -o $@

# Client objects: the public <lattice.h> and a toolkit, nothing else.
$(OBJDIR)/clients/%.o: clients/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP)
	$(CC) $(CLIENT_ALL_CFLAGS) -MMD -MP -c $< -o $@

# Tests link the shared library like any consumer, through the public
# API only.  They may also use matrix-glib directly (never clients/): the
# account and bridge suites run a real MatrixClient against matrix-glib's
# in-process mock homeserver (tests/mock-homeserver.c includes it) and
# inspect the in-memory secret store.
TEST_MATRIX_CFLAGS = -isystem $(MATRIX_GLIB_DIR)/src -isystem $(MATRIX_GLIB_OUT) -I$(MATRIX_GLIB_DIR)/tests
$(OUTDIR)/tests/%$(TEST_EXE): tests/%.c $(TEST_LIB) $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP)
	$(CC) $(CLIENT_ALL_CFLAGS) $(TEST_MATRIX_CFLAGS) $(TEST_EXTRA_CFLAGS) -MMD -MP -Itests \
		-DLATTICE_TEST_FIXTURES='"$(CURDIR)/tests/fixtures"' -DLATTICE_SRCDIR='"$(CURDIR)"' \
		$< -o $@ $(TEST_LINK) \
		$(call link_libs,$(LIB_PKG_LIBS) $(TEST_EXTRA_LIBS) -lm) $(LDFLAGS_SAN)

# test-web drives the real binary (`lattice --demo --backend web`) over HTTP
$(OUTDIR)/tests/test-web: TEST_EXTRA_CFLAGS = -DLATTICE_TEST_BIN='"$(abspath $(BIN_TARGET))"' \
                                              $(if $(filter 1,$(WEB)),-DLATTICE_TEST_WEB=1)
$(OUTDIR)/tests/test-web: $(if $(filter 1,$(WEB)),$(BIN_TARGET))

# test-web-signin drives `lattice --backend web` against lattice-mock-hs
$(OUTDIR)/tests/test-web-signin: TEST_EXTRA_CFLAGS = -DLATTICE_TEST_BIN='"$(abspath $(BIN_TARGET))"' \
                                                     -DLATTICE_TEST_MOCK_HS='"$(abspath $(MOCK_HS))"' \
                                                     $(if $(filter 1,$(WEB)),-DLATTICE_TEST_WEB=1)
$(OUTDIR)/tests/test-web-signin: $(if $(filter 1,$(WEB)),$(BIN_TARGET) $(MOCK_HS))

# test-media decodes a WebP picture: with PIXBUF=1 macOS has to be able to
$(OUTDIR)/tests/test-media$(TEST_EXE): TEST_EXTRA_CFLAGS = $(if $(filter 1,$(PIXBUF)),-DLATTICE_TEST_PIXBUF=1)

# test-daemon-start runs `lattice daemon start` by the binary's path
$(OUTDIR)/tests/test-daemon-start: TEST_EXTRA_CFLAGS = -DLATTICE_TEST_BIN='"$(abspath $(BIN_TARGET))"'
$(OUTDIR)/tests/test-daemon-start: $(BIN_TARGET)

# test-voice records through GStreamer (audiotestsrc, never a microphone) when GST=1
$(OUTDIR)/tests/test-voice$(TEST_EXE): TEST_EXTRA_LIBS = $(GST_TEST_LIBS)
# a call's pictures: the library's objects, for what only GStreamer calls
# (matrix-glib first: its SQLCipher has to be loaded before anything that
# brings plain SQLite)
# (and what the daemon says to the desktop: its notifier is internal; and
# how an account looks for the network: lattice-route-private.h; and the
# sign-in listener, also internal; and how the answers about a PDF are
# parsed: lattice-document-private.h)
CALL_TESTS = $(OUTDIR)/tests/test-daemon-calls$(TEST_EXE) $(OUTDIR)/tests/test-calls$(TEST_EXE) $(OUTDIR)/tests/test-daemon-notify$(TEST_EXE) \
             $(OUTDIR)/tests/test-account$(TEST_EXE) $(OUTDIR)/tests/test-loopback$(TEST_EXE) \
             $(OUTDIR)/tests/test-file-preview$(TEST_EXE)
$(CALL_TESTS): $(LIB_STATIC)
$(CALL_TESTS): TEST_EXTRA_CFLAGS = -DLATTICE_COMPILATION -Isrc $(OPT_CFLAGS)
$(CALL_TESTS): LINK_LATTICE = $(LIB_STATIC) $(LIB_PRIVATE_ARCHIVES) $(LINK_MATRIX) $(call link_libs,$(LIB_LDFLAGS))
$(OUTDIR)/tests/test-calls: TEST_EXTRA_LIBS = $(if $(filter 1,$(CALLS)),$(shell pkg-config --libs gstreamer-base-1.0 2>/dev/null))

# the terminal client's text helper, built into the test from its source
$(OUTDIR)/tests/test-tui-text: clients/tui/lattice-tui-text.c clients/tui/lattice-tui-private.h
$(OUTDIR)/tests/test-tui-text: TEST_EXTRA_CFLAGS = -Iclients/tui
$(OUTDIR)/tests/test-tui-text: TEST_EXTRA_LIBS = $(shell pkg-config --libs $(TUI_PKG_DEPS))

# the location portal's client, built into its test from its source
$(OUTDIR)/tests/test-locate-client: clients/lattice-locate-client.c clients/lattice-locate-client.h
$(OUTDIR)/tests/test-locate-client: TEST_EXTRA_CFLAGS = -Iclients

# the frontends' GStreamer clients, as the binary has them, on generated
# sound and pictures: never a microphone, a camera or the network
ifeq ($(GST),1)
MEDIA_CLIENT_OBJECTS = $(patsubst %,$(OBJDIR)/clients/lattice-%-client.o,voice video scan)
$(OUTDIR)/tests/test-media-clients: $(MEDIA_CLIENT_OBJECTS)
$(OUTDIR)/tests/test-media-clients: TEST_EXTRA_CFLAGS = -Iclients $(MEDIA_CLIENT_OBJECTS)
$(OUTDIR)/tests/test-media-clients: TEST_EXTRA_LIBS = $(shell pkg-config --libs $(GST_PKG_DEPS))
endif

# test-lrg-models #includes clients/lrg/*-model.c: no libregnum, every build
LRG_MODEL_FILES = $(wildcard clients/lrg/*-model.c) clients/lrg/lattice-lrg-models.h
$(OUTDIR)/tests/test-lrg-models: $(LRG_MODEL_FILES)
$(OUTDIR)/tests/test-lrg-models: TEST_EXTRA_CFLAGS = -Iclients/lrg

# test-lrgui* are linked like the binary, from the static archives: the
# frontend's objects, liblattice and libregnum with its yaml-glib.  After
# the binary, which builds every archive they need.  matrix-glib's public
# headers are for the mock homeserver only.
ifeq ($(LRG_BACKEND),1)
LRG_TEST_OBJECTS = $(patsubst clients/%.c,$(OBJDIR)/clients/%.o,clients/lattice-locate-client.c $(wildcard clients/lrg/*.c) \
	$(if $(filter 1,$(GST)),clients/lattice-voice-client.c clients/lattice-video-client.c clients/lattice-scan-client.c))
$(OUTDIR)/tests/test-lrgui $(OUTDIR)/tests/test-lrgui-live $(OUTDIR)/tests/test-lrgui-media: $(OUTDIR)/tests/%: tests/%.c $(LRG_TEST_OBJECTS) $(LIB_STATIC) $(LRG_LIB) $(BUILD_FLAGS_STAMP) | $(OBJ_DIRS_STAMP) $(BIN_TARGET)
	$(CC) $(CLIENT_ALL_CFLAGS) $(LRG_CFLAGS) $(TEST_MATRIX_CFLAGS) -Iclients/lrg -Itests -MMD -MP -o $@ $< $(LRG_TEST_OBJECTS) $(LDFLAGS_SAN) \
		$(HARDEN_LDFLAGS) $(BIN_PIE) $(BIN_STATIC_LIBS) $(call link_libs,$(BIN_SYSTEM_LIBS) $(LIB_PKG_LIBS) $(OPT_LIBS) \
		$(CLIENT_LIBS) $(MVZ_NATIVE_LIBS) -lm)
endif

# The integration test (tests/integration/) is a pure liblattice consumer:
# unlike the suites above it gets no matrix-glib include path, so only
# <lattice.h> can be used.  One directory deeper, hence $$ORIGIN/../..
# make ai-smoke: built like a test, never one of TEST_BINS
$(AI_SMOKE_BIN): tools/lattice-ai-smoke.c $(LIB_SHARED) $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CLIENT_ALL_CFLAGS) -MMD -MP $< -o $@ -Wl,-rpath,'$(RPATH_ORIGIN)/..' $(RPATH_LINK) -L$(OUTDIR) \
		$(LINK_LATTICE) $(LINK_MATRIX) $(LIB_PKG_LIBS) -lm $(LDFLAGS_SAN)

$(INTEGRATION_BIN): tests/integration/test-synapse.c $(LIB_SHARED) $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CLIENT_ALL_CFLAGS) $(INTEGRATION_PIXBUF_CFLAGS) -MMD -MP $< -o $@ -Wl,-rpath,'$(RPATH_ORIGIN)/../..' \
		$(RPATH_LINK) -L$(OUTDIR) $(LINK_LATTICE) $(LINK_MATRIX) $(LIB_PKG_LIBS) \
		$(INTEGRATION_PIXBUF_LIBS) $(LDFLAGS_SAN)

.PHONY: clean  ## Remove this build type's output (deps kept)
clean:
	rm -rf $(OUTDIR)

.PHONY: clean-deps  ## Clean the vendored dependencies
clean-deps:
	-$(MAKE) --no-print-directory -C $(YAML_GLIB_DIR) clean >/dev/null 2>&1
	-$(MAKE) --no-print-directory -C $(LQL_DIR) clean >/dev/null 2>&1
	-$(MAKE) --no-print-directory -C $(MATRIX_GLIB_DIR) clean-all >/dev/null 2>&1
	-$(MAKE) --no-print-directory -C $(TALLOW_DIR) clean >/dev/null 2>&1
	-$(MAKE) --no-print-directory -C $(HTMX_GLIB_DIR) clean >/dev/null 2>&1

.PHONY: clean-all  ## Remove every build artifact, deps included
clean-all: clean-deps
	rm -rf $(BUILDDIR)

.PHONY: help  ## Show this help
help:
	@echo "lattice $(VERSION) build system"
	@echo ""
	@echo "Targets:"
	@awk '/^\.PHONY:/ { line = $$0; desc = ""; i = index(line, "##"); \
		if (i > 0) { desc = substr(line, i + 2); line = substr(line, 1, i - 1); \
		sub(/^[ \t]+/, "", desc); } sub(/^\.PHONY:/, "", line); \
		n = split(line, t, "[ \t]+"); \
		for (j = 1; j <= n; j++) { if (t[j] == "" || t[j] ~ /\$$/ || seen[t[j]]++) continue; \
		printf "  %-17s %s\n", t[j], (desc == "" ? "(undocumented)" : desc); } }' Makefile rules.mk
	@echo ""
	@echo "Options: DEBUG=1 ASAN=1 UBSAN=1 GIR=0|1 GTK=0|1 TUI=0|1 WEB=0|1 LUA=0|1 SUET=0|1 ARCHIVE=0|1 PIXBUF=0|1 QRENCODE=0|1 ZBAR=0|1 GST=0|1 CALLS=0|1 SPELL=0|1 PREFIX=/path"
	@echo "         LRG_BACKEND=1 (the libregnum frontend) LRG_DIR=/path (its checkout; default ../libregnum)"

-include $(shell find $(OUTDIR) -type f -name '*.d' 2>/dev/null)
