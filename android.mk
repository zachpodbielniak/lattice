# android.mk - lattice as an Android app: make ANDROID=1
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# The Makefile includes this file, and nothing else of itself, for
# `make ANDROID=1`.  It writes libredroid's configuration and runs
# `libredroid build`, which copies the files git tracks (submodules
# included) into $(OUTDIR)/libredroid, starts this Makefile there again
# with the NDK's compilers and ANDROID_STAGE=program, and packs the program
# with the libraries it needs and GTK's Java glue into a signed APK.
#
# The copy is why deps/ needs no care: its submodules build in place, and
# an object for Android never lands among this computer's.
#
#   LIBREDROID_DIR  a libredroid checkout: built first, and used
#   LIBREDROID      the libredroid program (default: LIBREDROID_DIR's, else PATH's)
#   ANDROID_TOOLCHAIN  container (podman; nothing to install) or sdk
#                      (ANDROID_HOME and `toolchain/build.sh --rust`)

LIBREDROID_DIR    ?=
LIBREDROID        ?= $(if $(LIBREDROID_DIR),$(LIBREDROID_DIR)/build/release/libredroid,libredroid)
LIBREDROID_MIN     = 0.9.0
ANDROID_TOOLCHAIN ?= container
ANDROID_ABI        = $(if $(filter aarch64,$(ANDROID_ARCH)),arm64-v8a,x86_64)
ANDROID_YAML       = $(OUTDIR)/libredroid.yaml
ANDROID_WORK       = $(OUTDIR)/libredroid
ANDROID_ASSETS     = $(OUTDIR)/assets
ANDROID_APK        = $(OUTDIR)/lattice.apk
# with symbols, for llvm-symbolizer and ndk-stack; the APK's is stripped
ANDROID_PROGRAM    = $(ANDROID_WORK)/$(ANDROID_ABI)/src/$(BIN_TARGET)

.DEFAULT_GOAL := all

.PHONY: all  ## Build the APK: build/{release,debug}-android-ARCH/lattice.apk
all: $(ANDROID_YAML) android-check
	$(LIBREDROID) build --abi $(ANDROID_ABI) --config $(ANDROID_YAML) \
		--work-dir $(ANDROID_WORK) --output $(ANDROID_APK) .
	ln -f $(ANDROID_PROGRAM) $(OUTDIR)/liblattice-app.so

.PHONY: android-check  ## Build LIBREDROID_DIR, and check for libredroid and the submodules
android-check:
	$(if $(LIBREDROID_DIR),@$(MAKE) --no-print-directory -C $(LIBREDROID_DIR) all)
	@v=$$($(LIBREDROID) --version 2>/dev/null | awk '{ print $$2 }'); \
	if test -z "$$v"; then \
		echo "lattice: no libredroid program: $(LIBREDROID)" >&2; \
		echo "lattice: pass LIBREDROID_DIR=/path/to/libredroid (a checkout)" >&2; exit 1; fi; \
	if test "$$(printf '%s\n' $(LIBREDROID_MIN) "$$v" | sort -V | head -n 1)" != $(LIBREDROID_MIN); then \
		echo "lattice: libredroid $$v is too old, $(LIBREDROID_MIN) is needed (libadwaita, TLS, Rust)" >&2; exit 1; fi
	@for f in $(YAML_GLIB_DIR)/Makefile $(LQL_DIR)/Makefile $(ORM_GLIB_DIR)/Makefile $(MATRIX_GLIB_DIR)/Makefile \
		$(MATRIX_GLIB_DIR)/deps/vodozemac/Cargo.toml; do \
		test -f $$f || { echo "lattice: $$f missing; run: git submodule update --init --recursive" >&2; exit 1; }; done

# The version is config.mk's, so this is written, never kept in git.
$(ANDROID_YAML): data/android/libredroid.yaml.in config.mk android.mk FORCE
	@rm -rf $(ANDROID_ASSETS) && mkdir -p $(ANDROID_ASSETS)/share/lattice/themes
	@cp data/themes/*.css $(ANDROID_ASSETS)/share/lattice/themes/
	@sed -e 's|@VERSION@|$(VERSION)|' -e 's|@TARGET@|$(BIN_TARGET)|' -e 's|@ARCH@|$(ANDROID_ARCH)|' \
		-e 's|@DEBUG@|$(DEBUG)|' -e 's|@ASSETS@|$(ANDROID_ASSETS)|' -e 's|@TOOLCHAIN@|$(ANDROID_TOOLCHAIN)|' $< > $@

.PHONY: clean  ## Remove this Android build
clean:
	rm -rf $(OUTDIR)

.PHONY: version  ## Print the version
version:
	@echo $(VERSION)

.PHONY: help  ## Show this help
help:
	@echo "lattice $(VERSION) for Android: make ANDROID=1 [TARGET] [OPTION=VALUE]..."
	@awk -F'  ## ' '/^\.PHONY: .*  ## / { sub(/^\.PHONY: /, "", $$1); printf "  %-14s %s\n", $$1, $$2 }' android.mk
	@echo "Options: ANDROID_ARCH=aarch64|x86_64 DEBUG=1 LIBREDROID_DIR=/path LIBREDROID=/path ANDROID_TOOLCHAIN=container|sdk"

.PHONY: FORCE
FORCE:

# Anything else is for a build of this computer: say so, not "no rule".
# (tests is a folder too, which make would call up to date.)
.PHONY: tests
tests .DEFAULT:
	@echo "lattice: \`make ANDROID=1 $@' does not exist (make ANDROID=1 help)" >&2; exit 1
