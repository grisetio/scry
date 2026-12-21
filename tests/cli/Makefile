ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
BUILD := $(ROOT)/build
HERE := $(ROOT)/tests/cli

CC ?= clang
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2 -mmacosx-version-min=15.0
PYTHON ?= python3

MOCK := $(BUILD)/mock_probe
INJECT := $(BUILD)/mock_inject.dylib

TEST_FLAGS :=
ifeq ($(VERBOSE),1)
TEST_FLAGS += --verbose
endif

.PHONY: all binaries test clean

all: $(MOCK) $(INJECT)

binaries:
	@$(MAKE) --no-print-directory -s -C "$(ROOT)/src/cli" all

$(MOCK): $(HERE)/mock_probe.c
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) $< -o $@ -ljansson -lpthread

$(INJECT): $(HERE)/mock_inject.c
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) -dynamiclib $< -o $@

test: binaries all
	@PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -I "$(HERE)/run_tests.py" --build "$(BUILD)" $(TEST_FLAGS) $(TESTS)

clean:
	rm -f "$(MOCK)" "$(INJECT)"
