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

SAN_FLAGS :=
ifneq ($(shell nm -u $(RUNTIME_LIB) 2>/dev/null | grep -q '__asan_' && echo yes),)
	SAN_FLAGS += -fsanitize=address
endif
ifneq ($(shell nm -u $(RUNTIME_LIB) 2>/dev/null | grep -q '__ubsan_' && echo yes),)
	SAN_FLAGS += -fsanitize=undefined
endif
ifneq ($(SAN_FLAGS),)
	CFLAGS += $(SAN_FLAGS)
	LDFLAGS += $(SAN_FLAGS)
endif

SIM_KIT_DIR := $(firstword $(wildcard $(Y700_SIM_KIT_DIR) $(HOME)/workspace/y700-sim-kit $(REPO_ROOT)/../y700-sim-kit /mnt/d/BaiduNetdiskDownload/y700_universal_sim_kit_bundle/y700-sim-kit))
SIM_KIT_INC :=
SIM_KIT_LIB :=
ifneq ($(wildcard $(SIM_KIT_DIR)/include/y700_sim.h),)
ifneq ($(wildcard $(SIM_KIT_DIR)/build/liby700_sim.a),)
	SIM_KIT_INC := -DDW8_USE_Y700_SIM_KIT=1 -I$(SIM_KIT_DIR)/include
	SIM_KIT_LIB := $(SIM_KIT_DIR)/build/liby700_sim.a
endif
endif

INCLUDES := \
	$(SIM_KIT_INC) \
	-I$(REPO_ROOT)/runtime/core \
	-I$(REPO_ROOT)/runtime/hooks \
	-I$(REPO_ROOT)/runtime/sim \
	-I$(REPO_ROOT)/runtime/win32

FEATURE_DEFS :=
ifneq ($(wildcard $(REPO_ROOT)/runtime/sched/dw8_sched.h),)
ifneq ($(wildcard $(REPO_ROOT)/runtime/sched/dw8_telemetry.h),)
	INCLUDES += -I$(REPO_ROOT)/runtime/sched
	FEATURE_DEFS += -DDW8_HAVE_M4_SCHED_TELEMETRY=1
endif
endif

ifneq ($(shell grep -q 'dw8_stream_pool_alloc' $(REPO_ROOT)/runtime/core/mem.h 2>/dev/null && echo yes),)
	FEATURE_DEFS += -DDW8_HAVE_M2_STREAM_POOL=1
endif

TARGET := $(BUILD_DIR)/test_y700_contracts

.PHONY: all clean test

all: $(TARGET)

$(TARGET): test_y700_contracts.c $(RUNTIME_LIB)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) $(FEATURE_DEFS) $< $(RUNTIME_LIB) $(SIM_KIT_LIB) \
		-o $@ $(LDFLAGS) -lstdc++ -lpthread -lm -ldl -lz

test: $(TARGET)
	DW8_Y700_SIM=1 \
	DW8_Y700_SIM_ALLOWLIST=$(REPO_ROOT)/tools/sim/y700_vk_allowlist.txt \
	$(TARGET) $(ARGS)

clean:
	rm -rf $(BUILD_DIR)
