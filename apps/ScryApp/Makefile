ARCH := $(shell uname -m)
APPLE := env -u SDKROOT -u DEVELOPER_DIR
SWIFT := $(APPLE) /usr/bin/swiftc -O -target $(ARCH)-apple-macosx15.0 -swift-version 6 -warnings-as-errors -parse-as-library
MODEL := Sources/Permissions.swift Sources/Doctor.swift Sources/SelfCheck.swift Sources/Palette.swift
TESTS := ../../tests/app

.PHONY: all test test-verbose test-ui clean
.DELETE_ON_ERROR:

ifeq ($(filter --verbose,$(ARGS)),)
.SILENT:
endif

all: build/Scry build/AppIcon.icns

build:
	mkdir -p $@

build/Scry: $(wildcard Sources/*.swift) Makefile | build
	$(SWIFT) Sources/*.swift -framework SwiftUI -framework AppKit -framework ApplicationServices -framework CoreGraphics -o $@
	/usr/bin/codesign --force --sign - $@

build/IconGenerator: Tools/IconGenerator.swift Makefile | build
	$(SWIFT) $< -framework CoreGraphics -framework ImageIO -o $@

build/AppIcon.icns: build/IconGenerator
	./build/IconGenerator build/AppIcon.iconset
	/usr/bin/iconutil -c icns -o $@ build/AppIcon.iconset

build/AppTests: $(MODEL) $(TESTS)/Tests.swift Makefile | build
	$(SWIFT) $(MODEL) $(TESTS)/Tests.swift -o $@

test: all build/AppTests
	@./build/AppTests $(ARGS)

test-verbose:
	@$(MAKE) test ARGS=--verbose

test-ui: all
	@python3 -I $(TESTS)/test_ui.py $(ARGS)

clean:
	rm -rf build
