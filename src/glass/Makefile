SDK_PATH := $(or $(SDKROOT_FOR_BUILD),$(SDKROOT),/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)
export MACOSX_DEPLOYMENT_TARGET := 15.0
PLATFORM := -isysroot "$(SDK_PATH)" -mmacosx-version-min=15.0
COMPILE := $(PLATFORM) -I../../include -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -O2 -g
FRAMEWORKS := $(addprefix -framework ,AppKit CoreGraphics ImageIO ScreenCaptureKit CoreMedia CoreVideo ApplicationServices Foundation)
BUILD := build
CORE_SOURCES := glass_core.c glass_probe_bridge.c
OBJC_SOURCES := glass_hid.m glass_capture.m glass_ax.m glass_main.m
HEADERS := ../../include/scry/contracts.h ../../include/scry/ipc.h ../../include/scry/glass.h glass_internal.h
CORE_OBJECTS := $(CORE_SOURCES:%.c=$(BUILD)/%.o)
OBJC_OBJECTS := $(OBJC_SOURCES:%.m=$(BUILD)/%.o)
STATIC := $(BUILD)/libscry_glass_core.a
DAEMON := $(BUILD)/scry-glassd

.DEFAULT_GOAL := all
.PHONY: all core daemon clean verify-macho verify-core-pure sdk-check

all: $(STATIC) $(DAEMON) verify-core-pure

core: $(STATIC)

daemon: $(DAEMON)

sdk-check:
	@test -f "$(SDK_PATH)/System/Library/Frameworks/ScreenCaptureKit.framework/Headers/SCRecordingOutput.h" || { echo "macOS SDK >= 15.0 required, got $(SDK_PATH)" >&2; exit 1; }

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: %.c $(HEADERS) Makefile | $(BUILD) sdk-check
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) -c $< -o $@

$(BUILD)/%.o: %.m $(HEADERS) Makefile | $(BUILD) sdk-check
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) -fobjc-arc -c $< -o $@

$(STATIC): $(CORE_OBJECTS) | sdk-check
	rm -f $@
	$(AR) rcs $@ $^

$(DAEMON): $(OBJC_OBJECTS) $(STATIC) | sdk-check
	$(CC) $(LDFLAGS) $(PLATFORM) $(OBJC_OBJECTS) $(STATIC) -ljansson $(FRAMEWORKS) -o $@

verify-core-pure: $(STATIC)
	@if nm -u $(STATIC) | grep -E '_(CG|AX|NS|SC|CF|CV|CM|objc_)' ; then echo "libscry_glass_core.a references framework symbols" >&2; exit 1; fi
	@echo "libscry_glass_core.a: framework-free"

verify-macho: $(DAEMON) $(STATIC)
	@for f in $(DAEMON) $(CORE_OBJECTS); do otool -l $$f | awk -v f="$$f" '/cmd LC_BUILD_VERSION/ { b=1; min=sdk=""; next } b && $$1=="minos" { min=$$2 } b && $$1=="sdk" { sdk=$$2 } b && min && sdk { b=0; print f ": LC_BUILD_VERSION minos=" min " sdk=" sdk; if (min+0 < 15 || sdk+0 < 15) bad=1; found=1 } END { exit (b || !found || bad) }' || exit 1; done

clean:
	rm -rf $(BUILD)
