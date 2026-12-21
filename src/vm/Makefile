SDK_PATH := $(or $(SDKROOT_FOR_BUILD),$(SDKROOT),/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)
export MACOSX_DEPLOYMENT_TARGET := 15.0
PLATFORM := -isysroot "$(SDK_PATH)" -mmacosx-version-min=15.0
COMPILE := $(PLATFORM) -I../../include -I. -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -O2 -g
FRAMEWORKS := -framework Virtualization -framework Foundation -framework Security
BUILD := build
CORE_OBJS := $(BUILD)/vm_core.o $(BUILD)/vm_vsock.o
DAEMON_OBJS := $(BUILD)/vm_vz.o $(BUILD)/vm_main.o
HEADERS := ../../include/scry/contracts.h ../../include/scry/ipc.h ../../include/scry/glass.h vm_internal.h
CORE_LIB := $(BUILD)/libscry_vm_core.a
DAEMON_BIN := $(BUILD)/scry-vmd
ENTITLEMENTS := scry-vmd.entitlements

.DEFAULT_GOAL := all
.PHONY: all clean sdk-check verify-macho

all: $(CORE_LIB) $(DAEMON_BIN)

sdk-check:
	@test -f "$(SDK_PATH)/System/Library/Frameworks/Virtualization.framework/Headers/VZUSBController.h" || { echo "macOS SDK >= 15.0 with Virtualization.framework required, got $(SDK_PATH)" >&2; exit 1; }

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: %.c $(HEADERS) Makefile | $(BUILD) sdk-check
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) -c $< -o $@

$(BUILD)/%.o: %.m $(HEADERS) Makefile | $(BUILD) sdk-check
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) -fobjc-arc -c $< -o $@

$(CORE_LIB): $(CORE_OBJS) | sdk-check
	$(AR) rcs $@ $^

$(DAEMON_BIN): $(DAEMON_OBJS) $(CORE_LIB) $(ENTITLEMENTS) | sdk-check
	$(CC) $(LDFLAGS) $(PLATFORM) $(DAEMON_OBJS) $(CORE_LIB) -ljansson $(FRAMEWORKS) -o $@
	@if command -v codesign >/dev/null 2>&1; then \
		codesign --force --sign - --entitlements "$(ENTITLEMENTS)" "$@" || echo "warning: ad-hoc codesign with entitlements failed" >&2; \
	else \
		echo "warning: codesign unavailable; binary left unsigned" >&2; \
	fi

verify-macho: $(DAEMON_BIN) $(CORE_LIB)
	@otool -l $(DAEMON_BIN) | awk '/cmd LC_BUILD_VERSION/ { b=1; min=sdk=""; next } b && $$1=="minos" { min=$$2 } b && $$1=="sdk" { sdk=$$2 } b && min && sdk { b=0; print "LC_BUILD_VERSION minos=" min " sdk=" sdk; if (min+0 < 15 || sdk+0 < 15) bad=1; found=1 } END { exit (b || !found || bad) }'
	@! nm -u $(CORE_LIB) | grep -E '(OBJC_CLASS_._VZ|OBJC_CLASS_._NS|WindowServer|CGEvent|SCStream)' >/dev/null

clean:
	rm -rf $(BUILD)
