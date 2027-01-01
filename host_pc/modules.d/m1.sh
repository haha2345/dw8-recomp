# host_pc/modules.d/m1.sh
# Milestone M1 additional runtime sources.
# Note: DW8_USE_FIXED_X28=1 is intentionally NOT exported globally here;
# it is applied PRIVATE to -ffixed-x28 runtime targets only.

MOD_C_SOURCES+=(
    "runtime/core/dw8_level_watch.c"
    "runtime/core/dw8_stub_tracker.c"
    "runtime/win32/steam_dlc_table.c"
    "runtime/win32/seh_unwinder.c"
    "runtime/win32/atomic_file.c"
    "runtime/win32/save_backup.c"
)
