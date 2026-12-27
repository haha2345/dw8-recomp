# M2 module hook: 12 GB Memory Governance & HLE Hardware-Accelerated Middleware
# Appends M2 compile definitions without duplicating sources already owned by M0.
list(APPEND DW8_MOD_COMPILE_DEFS
    DW8_M2_MEMORY_GOV=1
    DW8_M2_STREAM_POOL_MIB=640
    DW8_M2_ORYON_PERF_MASK=0x1E
)

list(APPEND DW8_MOD_RUNTIME_SOURCES
    "${DW8_REPO_ROOT}/runtime/d3d9_bridge/d3d9_fmt_table.c"
)
