ARCH := $(shell uname -m)
APPLE := env -u SDKROOT -u DEVELOPER_DIR
SWIFT := $(APPLE) /usr/bin/swiftc -O -whole-module-optimization -target $(ARCH)-apple-macosx15.0 -swift-version 6 -warnings-as-errors -parse-as-library
GLASS := ../../src/glass
BUNDLE_ID := $(shell awk '$$2 == "SCRY_DEFAULT_BUNDLE_ID" {gsub(/"/, "", $$3); print $$3}' ../../include/scry/glass_host.h)
ARCHIVES := $(addprefix $(GLASS)/build/,libscry_glass_engine.a libscry_glass_core.a libscry_auth.a)
BRIDGE := -I../../include -import-objc-header Sources/ScryGlassBridge.h
FRAMEWORKS := $(addprefix -framework ,SwiftUI AppKit ApplicationServices CoreGraphics ImageIO ScreenCaptureKit CoreMedia CoreVideo Foundation Security)
JANSSON_DIRS := $(shell pkg-config --variable=libdir jansson 2>/dev/null) $(patsubst -L%,%,$(filter -L%,$(NIX_LDFLAGS))) $(subst :, ,$(LIBRARY_PATH))
JANSSON_DYLIB ?= $(firstword $(foreach dir,$(JANSSON_DIRS),$(wildcard $(dir)/libjansson.4.dylib $(dir)/libjansson.dylib)))
JANSSON := $(realpath $(JANSSON_DYLIB))
MODEL := Sources/HostAuthorization.swift Sources/Permissions.swift Sources/Doctor.swift Sources/SelfCheck.swift Sources/Palette.swift
TESTS := ../../tests/app

.PHONY: all test test-verbose test-ui clean
.DELETE_ON_ERROR:

ifeq ($(filter --verbose,$(ARGS)),)
.SILENT:
endif

all: build/Scry build/AppIcon.icns

build:
	mkdir -p $@

$(ARCHIVES): glass ; @:

.PHONY: glass
glass:
	$(MAKE) --no-print-directory $(if $(filter --verbose,$(ARGS)),,-s) -C $(GLASS) core auth engine

build/Scry: $(wildcard Sources/*.swift Sources/*.h) Makefile $(ARCHIVES) | build
	test -f "$(JANSSON)" || { echo "Set JANSSON_DYLIB to the path to libjansson.4.dylib" >&2; exit 1; }
	$(SWIFT) $(BRIDGE) Sources/*.swift $(ARCHIVES) "$(JANSSON)" -lbsm $(FRAMEWORKS) -o $@
	/usr/bin/otool -L $@ | awk '/@rpath\// {print; bad=1} /^[[:space:]]*\/.*\/libjansson.*dylib/ {found=1} END {exit (bad || !found)}'
	/usr/bin/codesign --force --sign - --identifier $(BUNDLE_ID) $@

build/IconGenerator: Tools/IconGenerator.swift Makefile | build
	$(SWIFT) $< -framework CoreGraphics -framework ImageIO -o $@

build/AppIcon.icns: build/IconGenerator
	./build/IconGenerator build/AppIcon.iconset
	/usr/bin/iconutil -c icns -o $@ build/AppIcon.iconset

build/AppTests: $(MODEL) $(TESTS)/Tests.swift Makefile Sources/ScryGlassBridge.h $(GLASS)/build/libscry_glass_core.a | build
	$(SWIFT) $(BRIDGE) $(MODEL) $(TESTS)/Tests.swift $(GLASS)/build/libscry_glass_core.a -o $@

HOST := $(filter-out Sources/Companion.swift Sources/ReadinessView.swift,$(wildcard Sources/*.swift))
HOST_TEST := build/host-test/scryd

$(HOST_TEST): $(HOST) Sources/ScryGlassBridge.h $(TESTS)/Tests.swift Makefile $(ARCHIVES) | build
	mkdir -p $(@D)
	$(SWIFT) -DHOST_TEST $(BRIDGE) $(HOST) $(TESTS)/Tests.swift $(ARCHIVES) "$(JANSSON)" -lbsm $(FRAMEWORKS) -o $@
	/usr/bin/codesign --force --sign - --identifier $(BUNDLE_ID) $@

test: all build/AppTests $(if $(filter --host,$(ARGS)),$(HOST_TEST))
	@./build/AppTests $(filter-out --host,$(ARGS))
ifneq ($(filter --host,$(ARGS)),)
	@./$(HOST_TEST) $(filter --verbose,$(ARGS))
endif

test-verbose:
	@$(MAKE) test ARGS=--verbose

test-ui: all
	$(MAKE) --no-print-directory $(if $(filter --verbose,$(ARGS)),,-s) -C ../../src/probe BUILD="$(CURDIR)/build/probe" "$(CURDIR)/build/probe/libscry_probe.dylib"
	@python3 -I $(TESTS)/test_ui.py $(ARGS)

clean:
	rm -rf build
