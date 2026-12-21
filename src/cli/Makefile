ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
BUILD := $(ROOT)/build
OBJ := $(BUILD)/obj

CC ?= clang
AR ?= ar
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2 -mmacosx-version-min=15.0
DEPFLAGS := -MMD -MP
CPPFLAGS += -I$(ROOT)/include -I$(ROOT)/src/world
LDFLAGS += -ljansson -lpthread -lm

IPC_SRC := $(ROOT)/src/daemon/ipc_common.c
IPC_OBJ := $(OBJ)/ipc/ipc_common.o

WORLD_SRCS := $(wildcard $(ROOT)/src/world/*.c)
WORLD_OBJS := $(patsubst $(ROOT)/src/world/%.c,$(OBJ)/world/%.o,$(WORLD_SRCS))

DAEMON_SRCS := $(filter-out %/ipc_common.c,$(wildcard $(ROOT)/src/daemon/*.c))
DAEMON_OBJS := $(patsubst $(ROOT)/src/daemon/%.c,$(OBJ)/daemon/%.o,$(DAEMON_SRCS))

CLI_SRCS := $(wildcard $(ROOT)/src/cli/*.c)
CLI_OBJS := $(patsubst $(ROOT)/src/cli/%.c,$(OBJ)/cli/%.o,$(CLI_SRCS))

ALL_OBJS := $(IPC_OBJ) $(WORLD_OBJS) $(DAEMON_OBJS) $(CLI_OBJS)
ALL_DEPS := $(ALL_OBJS:.o=.d)

CORE_LIB := $(ROOT)/.work/build/core/libscry_core.a
CORE_LDFLAGS := -framework Accelerate -framework CoreGraphics -framework ImageIO -framework CoreFoundation -lm

LIB_IPC := $(BUILD)/libscry_ipc.a
LIB_WORLD := $(BUILD)/libscry_world.a
BIN_SCRYD := $(BUILD)/scryd
BIN_SCRY := $(BUILD)/scry

.PHONY: all scryd scry test clean core-lib

all: scryd scry

scryd: $(BIN_SCRYD)

scry: $(BIN_SCRY)

$(OBJ)/ipc/%.o: $(ROOT)/src/daemon/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(DEPFLAGS) $(CFLAGS) -c $< -o $@

$(OBJ)/world/%.o: $(ROOT)/src/world/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(DEPFLAGS) $(CFLAGS) -c $< -o $@

$(OBJ)/daemon/%.o: $(ROOT)/src/daemon/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(DEPFLAGS) $(CFLAGS) -c $< -o $@

$(OBJ)/cli/%.o: $(ROOT)/src/cli/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(DEPFLAGS) $(CFLAGS) -c $< -o $@

core-lib:
	@$(MAKE) --no-print-directory -s -C "$(ROOT)/src/core" lib

$(CORE_LIB): core-lib

$(LIB_IPC): $(IPC_OBJ)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(LIB_WORLD): $(WORLD_OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(BIN_SCRYD): $(DAEMON_OBJS) $(LIB_WORLD) $(LIB_IPC) core-lib
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DAEMON_OBJS) $(LIB_WORLD) $(LIB_IPC) $(CORE_LIB) -o $@ $(LDFLAGS) $(CORE_LDFLAGS)

$(BIN_SCRY): $(CLI_OBJS) $(LIB_IPC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CLI_OBJS) $(LIB_IPC) -o $@ $(LDFLAGS)

test: all
	@if [ -f "$(ROOT)/tests/cli/Makefile" ]; then \
		$(MAKE) -C "$(ROOT)/tests/cli" test; \
	elif [ -x "$(ROOT)/tests/cli/run_tests.sh" ]; then \
		"$(ROOT)/tests/cli/run_tests.sh"; \
	else \
		echo "no tests/cli runner found"; \
	fi

clean:
	rm -rf "$(OBJ)" "$(LIB_IPC)" "$(LIB_WORLD)" "$(BIN_SCRYD)" "$(BIN_SCRY)"

-include $(ALL_DEPS)
