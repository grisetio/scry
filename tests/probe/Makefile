PROBE_TESTS := 1
include ../../src/probe/Makefile
.DEFAULT_GOAL := all
PROBE := ../../src/probe
CLT_SDK := /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk
SWIFT_SDK := $(if $(wildcard $(CLT_SDK)),$(CLT_SDK),$(SDK_PATH))
.PHONY: all unit hosts clean library
all: unit hosts
unit: $(BUILD)/test_probe_unit
hosts: $(BUILD)/test_host_appkit $(BUILD)/test_host_appkit_static $(BUILD)/test_host_swiftui
library:
	$(MAKE) -C $(PROBE) all
$(BUILD):
	mkdir -p $@
$(BUILD)/test_probe_unit: test_probe_unit.c $(addprefix $(PROBE)/,$(C_SOURCES)) $(HEADERS) Makefile $(PROBE)/Makefile | $(BUILD) sdk-check
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) $(filter %.c,$^) $(LDFLAGS) -ljansson -o $@
$(BUILD)/test_host_appkit: test_host_appkit.m $(HEADERS) Makefile $(PROBE)/Makefile | $(BUILD) sdk-check
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) -fobjc-arc $< $(LDFLAGS) -framework AppKit -framework QuartzCore -framework ApplicationServices -o $@
	/usr/bin/codesign --force --sign - $@
$(BUILD)/test_host_appkit_static: test_host_appkit.m library $(HEADERS) Makefile | $(BUILD) sdk-check
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) -fobjc-arc -DSCRY_STATIC=1 $< $(PROBE)/$(STATIC) $(LDFLAGS) -ljansson $(FRAMEWORKS) -o $@
	/usr/bin/codesign --force --sign - $@
$(BUILD)/test_host_swiftui: test_host_swiftui.swift Makefile | $(BUILD) sdk-check
	/usr/bin/swiftc -sdk "$(SWIFT_SDK)" -target $$(uname -m)-apple-macosx15.0 -module-cache-path $(BUILD)/swift-cache -parse-as-library $< -o $@
	/usr/bin/codesign --force --sign - $@
clean:
	rm -rf $(BUILD)
