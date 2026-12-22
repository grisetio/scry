SDK_PATH := $(or $(SDKROOT_FOR_BUILD),$(SDKROOT),/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)
export MACOSX_DEPLOYMENT_TARGET := 15.0
PLATFORM := -isysroot "$(SDK_PATH)" -mmacosx-version-min=15.0
COMPILE := $(PLATFORM) -I../../include -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -O2 -g
FRAMEWORKS := $(addprefix -framework ,AppKit CoreGraphics ImageIO ScreenCaptureKit CoreMedia CoreVideo ApplicationServices Foundation Security CoreFoundation)
BUILD := build
CORE_SOURCES := glass_core.c glass_probe_bridge.c glass_host_proto.c
AUTH_SOURCES := glass_peer_auth.c
ENGINE_SOURCES := glass_engine.m glass_hid.m glass_capture.m glass_ax.m
MAIN_SOURCES := glass_main.m
HEADERS := ../../include/scry/contracts.h ../../include/scry/ipc.h ../../include/scry/glass.h ../../include/scry/glass_host.h ../../include/scry/glass_engine.h glass_internal.h
CORE_OBJECTS := $(CORE_SOURCES:%.c=$(BUILD)/%.o)
AUTH_OBJECTS := $(AUTH_SOURCES:%.c=$(BUILD)/%.o)
ENGINE_OBJECTS := $(ENGINE_SOURCES:%.m=$(BUILD)/%.o)
MAIN_OBJECTS := $(MAIN_SOURCES:%.m=$(BUILD)/%.o)
STATIC := $(BUILD)/libscry_glass_core.a
AUTH := $(BUILD)/libscry_auth.a
ENGINE := $(BUILD)/libscry_glass_engine.a
DAEMON := $(BUILD)/scry-glassd
FRAMEWORK_SYMBOLS := _(CG|AX|NS|SC|CF|CV|CM|Sec|objc_)
WINDOWSERVER_SYMBOLS := _(CG|AX|NS|SC|CV|CM|objc_)

.DEFAULT_GOAL := all
.PHONY: all core auth engine daemon clean verify-macho verify-core-pure verify-auth-pure sdk-check

all: $(STATIC) $(AUTH) $(ENGINE) $(DAEMON) verify-core-pure verify-auth-pure

core: $(STATIC)

auth: $(AUTH)

engine: $(ENGINE)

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

$(AUTH): $(AUTH_OBJECTS) | sdk-check
	rm -f $@
	$(AR) rcs $@ $^

$(ENGINE): $(ENGINE_OBJECTS) | sdk-check
	rm -f $@
	$(AR) rcs $@ $^

$(DAEMON): $(MAIN_OBJECTS) $(ENGINE) $(STATIC) $(AUTH) | sdk-check
	$(CC) $(LDFLAGS) $(PLATFORM) $(MAIN_OBJECTS) $(ENGINE) $(STATIC) $(AUTH) -ljansson -lbsm $(FRAMEWORKS) -o $@

verify-core-pure: $(STATIC)
	@if nm -u $(STATIC) | grep -E '$(FRAMEWORK_SYMBOLS)' ; then echo "libscry_glass_core.a references framework symbols" >&2; exit 1; fi
	@echo "libscry_glass_core.a: framework-free"

verify-auth-pure: $(AUTH)
	@if nm -u $(AUTH) | grep -E '$(WINDOWSERVER_SYMBOLS)' ; then echo "libscry_auth.a references WindowServer or AppKit symbols" >&2; exit 1; fi
	@echo "libscry_auth.a: Security, CoreFoundation, libbsm and POSIX only"

verify-macho: $(DAEMON) $(STATIC) $(AUTH) $(ENGINE)
	@for f in $(DAEMON) $(CORE_OBJECTS) $(AUTH_OBJECTS) $(ENGINE_OBJECTS); do otool -l $$f | awk -v f="$$f" '/cmd LC_BUILD_VERSION/ { b=1; min=sdk=""; next } b && $$1=="minos" { min=$$2 } b && $$1=="sdk" { sdk=$$2 } b && min && sdk { b=0; print f ": LC_BUILD_VERSION minos=" min " sdk=" sdk; if (min+0 < 15 || sdk+0 < 15) bad=1; found=1 } END { exit (b || !found || bad) }' || exit 1; done

clean:
	rm -rf $(BUILD)
