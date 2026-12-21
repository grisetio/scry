SDK_PATH := $(or $(SDKROOT_FOR_BUILD),$(SDKROOT),/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)
export MACOSX_DEPLOYMENT_TARGET := 15.0
PLATFORM := -isysroot "$(SDK_PATH)" -mmacosx-version-min=15.0
COMPILE := $(PLATFORM) -I../../include -I../../src/probe -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -O2 -g
FRAMEWORKS := $(addprefix -framework ,AppKit QuartzCore CoreGraphics ImageIO ScreenCaptureKit CoreMedia CoreVideo ApplicationServices Foundation)
BUILD := build
C_SOURCES := probe_clock.c probe_sandbox_policy.c probe_ring.c probe_ipc.c
OBJC_SOURCES := probe_sandbox_hooks.m probe_instrument.m probe_capture.m probe_driver.m probe_entry.m
HEADERS := ../../include/scry/contracts.h ../../include/scry/probe.h ../../src/probe/probe_internal.h
DYLIB := $(BUILD)/libscry_probe.dylib
STATIC := $(BUILD)/libscry_probe.a
.PHONY: sdk-check
sdk-check:
	@test -f "$(SDK_PATH)/System/Library/Frameworks/ScreenCaptureKit.framework/Headers/SCRecordingOutput.h" || { echo "macOS SDK >= 15.0 required, got $(SDK_PATH)" >&2; exit 1; }

ifndef PROBE_TESTS
.DEFAULT_GOAL := all
.PHONY: all clean verify-macho test objc
all: $(DYLIB) $(STATIC)
objc: $(OBJC_SOURCES:%.m=$(BUILD)/dynamic/%.o) $(OBJC_SOURCES:%.m=$(BUILD)/static/%.o)
$(BUILD)/dynamic $(BUILD)/static:
	mkdir -p $@

define objects
$(BUILD)/$(1)/%.o: %.c $(HEADERS) Makefile | $(BUILD)/$(1) sdk-check
	$$(CC) $$(CPPFLAGS) $$(CFLAGS) $$(COMPILE) -DSCRY_PROBE_DYLIB=$(2) -c $$< -o $$@
$(BUILD)/$(1)/%.o: %.m $(HEADERS) Makefile | $(BUILD)/$(1) sdk-check
	$$(CC) $$(CPPFLAGS) $$(CFLAGS) $$(COMPILE) -fobjc-arc -DSCRY_PROBE_DYLIB=$(2) -c $$< -o $$@
endef
$(eval $(call objects,dynamic,1))
$(eval $(call objects,static,0))

$(DYLIB): $(C_SOURCES:%.c=$(BUILD)/dynamic/%.o) $(OBJC_SOURCES:%.m=$(BUILD)/dynamic/%.o) | sdk-check
	$(CC) $(LDFLAGS) $(PLATFORM) -dynamiclib -install_name @rpath/libscry_probe.dylib $^ -ljansson $(FRAMEWORKS) -o $@

$(STATIC): $(C_SOURCES:%.c=$(BUILD)/static/%.o) $(OBJC_SOURCES:%.m=$(BUILD)/static/%.o) | sdk-check
	$(AR) rcs $@ $^

verify-macho: $(DYLIB)
	@otool -l $< | awk '/cmd LC_BUILD_VERSION/ { b=1; min=sdk=""; next } b && $$1=="minos" { min=$$2 } b && $$1=="sdk" { sdk=$$2 } b && min && sdk { b=0; print "LC_BUILD_VERSION minos=" min " sdk=" sdk; if (min+0 < 15 || sdk+0 < 15) bad=1; found=1 } END { exit (b || !found || bad) }'

test:
	@../../tests/probe/run_tests.sh $(ARGS)

clean:
	rm -rf $(BUILD)
	$(MAKE) -C ../../tests/probe clean
endif
