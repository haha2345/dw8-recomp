# cmake/m1_sources.cmake
# Milestone M1 additional runtime sources.
# Note: DW8_USE_FIXED_X28=1 MUST be set PRIVATE on dw8_runtime ONLY (never PUBLIC,
# so non-x28 targets like jni_bridge.cpp, dw8_crash_handler.c, dw8_ring_log.c stay clean).

list(APPEND DW8_MOD_RUNTIME_SOURCES
    "${DW8_REPO_ROOT}/runtime/core/dw8_level_watch.c"
    "${DW8_REPO_ROOT}/runtime/core/dw8_stub_tracker.c"
    "${DW8_REPO_ROOT}/runtime/win32/steam_dlc_table.c"
    "${DW8_REPO_ROOT}/runtime/win32/seh_unwinder.c"
    "${DW8_REPO_ROOT}/runtime/win32/atomic_file.c"
    "${DW8_REPO_ROOT}/runtime/win32/save_backup.c"
)
