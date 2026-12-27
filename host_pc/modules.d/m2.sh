# M2 module hook: 12 GB Memory Governance & HLE Hardware-Accelerated Middleware
# Sourced by host_pc/build_host.sh (and checked by host builds).
MOD_CFLAGS="${MOD_CFLAGS:-} -DDW8_M2_MEMORY_GOV=1 -DDW8_M2_STREAM_POOL_MIB=640 -DDW8_M2_ORYON_PERF_MASK=0x1E"
MOD_CXXFLAGS="${MOD_CXXFLAGS:-} -DDW8_M2_MEMORY_GOV=1 -DDW8_M2_STREAM_POOL_MIB=640 -DDW8_M2_ORYON_PERF_MASK=0x1E"

MOD_C_SOURCES+=(
    "runtime/d3d9_bridge/d3d9_fmt_table.c"
)
