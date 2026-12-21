SDK_PATH := $(or $(SDKROOT_FOR_BUILD),$(SDKROOT),/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)
export MACOSX_DEPLOYMENT_TARGET := 15.0
PLATFORM := -isysroot "$(SDK_PATH)" -mmacosx-version-min=15.0
COMPILE := $(PLATFORM) -I../../include -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -O2 -g
BUILD := build
GLASS := ../../src/glass
VM := ../../src/vm
GLASS_LIB := $(GLASS)/build/libscry_glass_core.a
VM_LIB := $(VM)/build/libscry_vm_core.a
FIDELITY_SRC := ../../src/core/fidelity.c
GLASS_HEADERS := ../../include/scry/contracts.h ../../include/scry/ipc.h ../../include/scry/glass.h $(GLASS)/glass_internal.h
VM_HEADERS := ../../include/scry/contracts.h ../../include/scry/glass.h $(VM)/vm_internal.h
UNIT_BINS := $(BUILD)/test_glass_unit $(BUILD)/test_fidelity_conformance $(BUILD)/test_vm_unit

.DEFAULT_GOAL := unit
.PHONY: unit libs verify-pure clean FORCE

unit: $(UNIT_BINS) verify-pure

libs: $(GLASS_LIB) $(VM_LIB)

FORCE:

$(GLASS_LIB): FORCE
	$(MAKE) -C $(GLASS) core

$(VM_LIB): FORCE
	$(MAKE) -C $(VM) build/libscry_vm_core.a

$(BUILD):
	mkdir -p $@

$(BUILD)/test_glass_unit: test_glass_unit.c $(GLASS_LIB) $(GLASS_HEADERS) Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) -I$(GLASS) test_glass_unit.c $(GLASS_LIB) $(LDFLAGS) -ljansson -lpthread -lm -o $@

$(BUILD)/test_fidelity_conformance: test_fidelity_conformance.c $(FIDELITY_SRC) $(GLASS_LIB) ../../include/scry/core_causal.h $(GLASS_HEADERS) Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) test_fidelity_conformance.c $(FIDELITY_SRC) $(GLASS_LIB) $(LDFLAGS) -ljansson -lm -o $@

$(BUILD)/test_vm_unit: test_vm_unit.c $(VM_LIB) $(VM_HEADERS) Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(COMPILE) -I$(VM) test_vm_unit.c $(VM_LIB) $(LDFLAGS) -ljansson -lpthread -o $@

verify-pure: $(UNIT_BINS)
	@for f in $(UNIT_BINS); do \
		if otool -L $$f | tail -n +2 | grep -E '\.framework/' ; then echo "$$f links an Apple framework; Tier 1 must stay framework-free" >&2; exit 1; fi; \
		if nm -u $$f | grep -E '^_(CG|AX|NS|SC|CF|CV|CM|VZ|objc_)' ; then echo "$$f references framework symbols" >&2; exit 1; fi; \
	done
	@echo "tier1 unit binaries: framework-free"

clean:
	rm -rf $(BUILD)
