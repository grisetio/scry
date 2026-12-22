ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
BUILD := $(ROOT)/build
HERE := $(ROOT)/tests/cli
TEST_BUILD := $(HERE)/build
TEST_OBJ := $(TEST_BUILD)/obj-test

CC ?= clang
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2 -mmacosx-version-min=15.0
PYTHON ?= python3

MOCK := $(BUILD)/mock_probe
INJECT := $(BUILD)/mock_inject.dylib
SCRY_TEST := $(TEST_BUILD)/scry-test
SCRYD_TEST := $(TEST_BUILD)/scryd-test

TEST_FLAGS :=
ifeq ($(VERBOSE),1)
TEST_FLAGS += --verbose
endif

.PHONY: all binaries test-binaries test clean

all: $(MOCK) $(INJECT) test-binaries

binaries:
	@$(MAKE) --no-print-directory -s -C "$(ROOT)/src/cli" all

test-binaries:
	@$(MAKE) --no-print-directory -s -C "$(ROOT)/src/cli" all \
		OBJ="$(TEST_OBJ)" \
		LIB_IPC="$(TEST_OBJ)/libscry_ipc.a" \
		LIB_WORLD="$(TEST_OBJ)/libscry_world.a" \
		BIN_SCRY="$(SCRY_TEST)" \
		BIN_SCRYD="$(SCRYD_TEST)" \
		VARIANT_DEFS=-DSCRY_TEST_BUILD=1

$(MOCK): $(HERE)/mock_probe.c
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) $< -o $@ -ljansson -lpthread

$(INJECT): $(HERE)/mock_inject.c
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) -dynamiclib $< -o $@

test: binaries all
	@PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -I "$(HERE)/run_tests.py" --build "$(BUILD)" --test-build "$(TEST_BUILD)" $(TEST_FLAGS) $(TESTS)

clean:
	rm -rf "$(MOCK)" "$(INJECT)" "$(TEST_BUILD)"
