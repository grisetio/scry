ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
BUILD_DIR := $(ROOT)/.work/build/core
OBJ_DIR := $(BUILD_DIR)/obj
TEST_OBJ_DIR := $(BUILD_DIR)/test_obj
LIB := $(BUILD_DIR)/libscry_core.a
TEST_BIN := $(BUILD_DIR)/scry_core_tests

SDK_CANDIDATE := $(if $(wildcard $(SDKROOT_FOR_BUILD)),$(SDKROOT_FOR_BUILD),$(if $(wildcard $(SDKROOT)),$(SDKROOT),))
SDK_VERSION := $(if $(SDK_CANDIDATE),$(shell python3 -c 'import json,os,sys; p=os.path.join(sys.argv[1],"SDKSettings.json"); d=json.load(open(p)) if os.path.exists(p) else {}; print(d.get("Version","0"))' "$(SDK_CANDIDATE)"),0)
SDK_OK := $(shell python3 -c 'import sys; parts=[int(x) for x in sys.argv[1].split(".") if x.isdigit()]; print("1" if parts and parts[0] >= 15 else "0")' "$(SDK_VERSION)")

ifneq ($(SDK_OK),1)
$(error Apple SDK >= 15.0 required, found '$(SDK_VERSION)' at '$(SDK_CANDIDATE)'. Enter the Nix devShell or pass SDKROOT_FOR_BUILD=<apple-sdk-15 MacOSX.sdk>)
endif

CC ?= clang
AR ?= ar
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Wpedantic -Werror -mmacosx-version-min=15.0 -isysroot $(SDK_CANDIDATE) -I$(ROOT)/include -I$(ROOT)/tests/core
LDFLAGS := -mmacosx-version-min=15.0 -isysroot $(SDK_CANDIDATE) -framework Accelerate -framework CoreGraphics -framework ImageIO -framework CoreFoundation -lm

CORE_SRCS := \
	$(ROOT)/src/core/causal_store.c \
	$(ROOT)/src/core/fidelity.c \
	$(ROOT)/src/core/stats_ddmin.c \
	$(ROOT)/src/core/temporal_dsp.c \
	$(ROOT)/src/core/spatial_dsp.c \
	$(ROOT)/src/core/design_lint.c \
	$(ROOT)/src/core/evidence_composer.c

CORE_OBJS := $(patsubst $(ROOT)/src/core/%.c,$(OBJ_DIR)/%.o,$(CORE_SRCS))

TEST_SRCS := \
	$(ROOT)/tests/core/test_main.c \
	$(ROOT)/tests/core/test_causal.c \
	$(ROOT)/tests/core/test_stats_ddmin.c \
	$(ROOT)/tests/core/test_temporal_dsp.c \
	$(ROOT)/tests/core/test_spatial_dsp.c \
	$(ROOT)/tests/core/test_design_lint.c \
	$(ROOT)/tests/core/test_evidence_composer.c

TEST_OBJS := $(patsubst $(ROOT)/tests/core/%.c,$(TEST_OBJ_DIR)/%.o,$(TEST_SRCS))

HEADERS := $(wildcard $(ROOT)/include/scry/*.h) $(ROOT)/tests/core/test_harness.h

.PHONY: all lib test test-verbose clean

all: lib $(TEST_BIN)

lib: $(LIB)

$(OBJ_DIR) $(TEST_OBJ_DIR):
	@mkdir -p $@

$(OBJ_DIR)/%.o: $(ROOT)/src/core/%.c $(HEADERS) | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB): $(CORE_OBJS)
	$(AR) rcs $@ $^

$(TEST_OBJ_DIR)/%.o: $(ROOT)/tests/core/%.c $(HEADERS) | $(TEST_OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(TEST_BIN): $(TEST_OBJS) $(LIB)
	$(CC) $(TEST_OBJS) $(LIB) $(LDFLAGS) -o $@

test: $(TEST_BIN)
	@$(TEST_BIN)

test-verbose: $(TEST_BIN)
	@$(TEST_BIN) --verbose

clean:
	@rm -rf $(BUILD_DIR)
