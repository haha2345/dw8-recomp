# tests/acceptance/Makefile
#
# Independent black-box acceptance test build for dw8-recomp.
# Links against build/host_pc/libdw8_runtime.a without modifying CMakeLists.txt.

REPO_ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
BUILD_DIR := $(REPO_ROOT)/build/acceptance
HOST_PC_BUILD := $(REPO_ROOT)/build/host_pc
RUNTIME_LIB := $(HOST_PC_BUILD)/libdw8_runtime.a

ifeq ($(origin CC),default)
CC := clang
endif
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Werror=implicit-function-declaration

INCLUDES := \
	-I$(REPO_ROOT)/runtime/core \
	-I$(REPO_ROOT)/runtime/hooks \
	-I$(REPO_ROOT)/runtime/win32 \
	-I$(REPO_ROOT)/runtime/sched

TARGET := $(BUILD_DIR)/test_challenger_abi_mem

.PHONY: all clean test

all: $(TARGET)

$(TARGET): test_challenger_abi_mem.c $(RUNTIME_LIB)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) $< $(RUNTIME_LIB) \
		-o $@ $(LDFLAGS) -lstdc++ -lpthread -lm -ldl -lz

test: $(TARGET)
	$(TARGET) $(ARGS)

clean:
	rm -rf $(BUILD_DIR)
