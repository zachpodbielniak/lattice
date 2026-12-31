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
#   ANDROID_KEYSTORE   the release key's file: signs with it instead of the
#                      debug key; its password is ANDROID_KEYSTORE_PASSWORD
#                      in the environment, never an argument

LIBREDROID_DIR    ?=
LIBREDROID        ?= $(if $(LIBREDROID_DIR),$(LIBREDROID_DIR)/build/release/libredroid,libredroid)
LIBREDROID_MIN     = 0.14.0
ANDROID_TOOLCHAIN ?= container
ANDROID_ABI        = $(if $(filter aarch64,$(ANDROID_ARCH)),arm64-v8a,x86_64)
ANDROID_YAML       = $(OUTDIR)/libredroid.yaml
ANDROID_WORK       = $(OUTDIR)/libredroid
ANDROID_ASSETS     = $(OUTDIR)/assets
ANDROID_APK        = $(OUTDIR)/lattice.apk
# the release key: where `keystore` makes it, and its certificate's SHA-256
# (public, in git), which `verify` and every signed build check
ANDROID_KEYSTORE     ?=
ANDROID_KEYSTORE_OUT ?= $(HOME)/.local/share/lattice-android/release.p12
ANDROID_CERT_FILE     = data/android/release-cert.sha256
ANDROID_CERT          = $(shell cat $(ANDROID_CERT_FILE) 2>/dev/null)
ANDROID_DIST          = $(OUTDIR)/dist/lattice-$(VERSION)-$(ANDROID_ARCH).apk
# the image the Forgejo job runs in (ci/android/Containerfile)
ANDROID_CI_IMAGE     ?= git.podbielniak.com/zachpodbielniak/lattice-android:libredroid-$(LIBREDROID_MIN)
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
		echo "lattice: libredroid $$v is too old, $(LIBREDROID_MIN) is needed (push, and the picture of the screen)" >&2; exit 1; fi
	@for f in $(YAML_GLIB_DIR)/Makefile $(LQL_DIR)/Makefile $(ORM_GLIB_DIR)/Makefile $(MATRIX_GLIB_DIR)/Makefile \
		$(MATRIX_GLIB_DIR)/deps/vodozemac/Cargo.toml $(TALLOW_DIR)/Makefile $(LUAJIT_DIR)/Makefile; do \
		test -f $$f || { echo "lattice: $$f missing; run: git submodule update --init --recursive" >&2; exit 1; }; done

# The version is config.mk's, so this is written, never kept in git.
$(ANDROID_YAML): data/android/libredroid.yaml.in config.mk android.mk FORCE
	@rm -rf $(ANDROID_ASSETS) && mkdir -p $(ANDROID_ASSETS)/share/lattice/themes
	@cp data/themes/*.css $(ANDROID_ASSETS)/share/lattice/themes/
	@# the built-in plugins, all off until the user turns one on, and Tallow's standard library
	@cp -r data/plugins/builtin $(ANDROID_ASSETS)/share/lattice/plugins
	@cp -r $(TALLOW_DIR)/std $(ANDROID_ASSETS)/share/lattice/tallow-std
	@mkdir -p $(ANDROID_ASSETS)/share/mime && cp data/android/globs2 $(ANDROID_ASSETS)/share/mime/
	@sed -e 's|@VERSION@|$(VERSION)|' -e 's|@TARGET@|$(BIN_TARGET)|' -e 's|@ARCH@|$(ANDROID_ARCH)|' \
		-e 's|@DEBUG@|$(DEBUG)|' -e 's|@ASSETS@|$(ANDROID_ASSETS)|' -e 's|@TOOLCHAIN@|$(ANDROID_TOOLCHAIN)|' $< > $@
	@$(if $(ANDROID_KEYSTORE)$(ANDROID_SIGNING),printf '%s\n' 'signing:' '  keystore_env: ANDROID_KEYSTORE' \
		'  alias: lattice' '  password_env: ANDROID_KEYSTORE_PASSWORD' \
		$(if $(ANDROID_CERT),'  cert_sha256: $(ANDROID_CERT)') >> $@,:)

# libredroid reads the path from the environment
export ANDROID_KEYSTORE

.PHONY: keystore  ## Make the release key, once (asks for a password)
keystore: ANDROID_SIGNING = 1
keystore: ANDROID_KEYSTORE = $(ANDROID_KEYSTORE_OUT)
keystore: ANDROID_CERT =
keystore: $(ANDROID_YAML) android-check
	@tools/lattice-android-keystore.sh $(LIBREDROID) $(OUTDIR) $(ANDROID_KEYSTORE_OUT) $(ANDROID_CERT_FILE)

.PHONY: verify  ## Check that the APK is this version, signed by the release key
verify: ANDROID_SIGNING = 1
verify: $(ANDROID_YAML)
	@test -n "$(ANDROID_CERT)" || { echo "lattice: no $(ANDROID_CERT_FILE); make ANDROID=1 keystore writes it" >&2; exit 1; }
	$(LIBREDROID) verify $(ANDROID_APK) $(OUTDIR)

.PHONY: dist  ## Build the APK as build/.../dist/lattice-VERSION-ARCH.apk, with its .sha256
dist: all
	@rm -rf $(dir $(ANDROID_DIST)) && mkdir -p $(dir $(ANDROID_DIST))
	cp $(ANDROID_APK) $(ANDROID_DIST)
	cd $(dir $(ANDROID_DIST)) && sha256sum $(notdir $(ANDROID_DIST)) > $(notdir $(ANDROID_DIST)).sha256

# The committed state of both, so that the image says what is in it.
.PHONY: ci-image  ## Build the image of the Forgejo job (after one build with LIBREDROID_DIR)
ci-image: android-check
	$(if $(LIBREDROID_DIR),,$(error ci-image needs LIBREDROID_DIR=/path/to/libredroid))
	@test -z "$$(git -C $(LIBREDROID_DIR) status --porcelain)" || { \
		echo "lattice: $(LIBREDROID_DIR) has changes that are not committed" >&2; exit 1; }
	@rm -rf $(OUTDIR)/ci-image && mkdir -p $(OUTDIR)/ci-image/src/libredroid $(OUTDIR)/ci-image/src/yaml-glib
	git -C $(LIBREDROID_DIR) archive HEAD | tar -x -C $(OUTDIR)/ci-image/src/libredroid
	git -C $(YAML_GLIB_DIR) archive HEAD | tar -x -C $(OUTDIR)/ci-image/src/yaml-glib
	@t=$$(podman images --filter label=org.libredroid.toolchain=1 --filter dangling=false \
		--format '{{.Repository}}:{{.Tag}}' | grep /libredroid-toolchain: | head -n 1); \
	test -n "$$t" || { echo "lattice: no toolchain image yet; run make ANDROID=1 all first" >&2; exit 1; }; \
	set -x; podman build -f ci/android/Containerfile --build-arg TOOLCHAIN="$$t" \
		--build-arg LIBREDROID_COMMIT="$$(git -C $(LIBREDROID_DIR) rev-parse HEAD)" \
		-t $(ANDROID_CI_IMAGE) $(OUTDIR)/ci-image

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
	@echo "Options: ANDROID_ARCH=aarch64|x86_64 DEBUG=1 LIBREDROID_DIR=/path LIBREDROID=/path ANDROID_TOOLCHAIN=container|sdk ANDROID_KEYSTORE=/path"

.PHONY: FORCE
FORCE:

# Anything else is for a build of this computer: say so, not "no rule".
# (tests is a folder too, which make would call up to date.)
.PHONY: tests
tests .DEFAULT:
	@echo "lattice: \`make ANDROID=1 $@' does not exist (make ANDROID=1 help)" >&2; exit 1
