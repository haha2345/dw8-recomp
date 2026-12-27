# cmake/m4_sources.cmake
# Milestone M4: Oryon 2+6 heterogeneous scheduler, surface lease & Y700 power/thermal telemetry
list(APPEND DW8_MOD_RUNTIME_SOURCES
    "${DW8_REPO_ROOT}/runtime/sched/dw8_sched.c"
    "${DW8_REPO_ROOT}/runtime/sched/dw8_telemetry.c"
    "${DW8_REPO_ROOT}/runtime/sched/dw8_surface_lease.c"
    "${DW8_REPO_ROOT}/runtime/sched/dw8_present_pacer.c"
    "${DW8_REPO_ROOT}/runtime/sched/dw8_frame_step_gov.c"
)

list(APPEND DW8_MOD_INCLUDE_DIRS
    "${DW8_REPO_ROOT}/runtime/sched"
)

list(APPEND DW8_MOD_COMPILE_DEFS
    DW8_HAVE_Y700_SCHED=1
    DW8_HAVE_Y700_TELEMETRY=1
)
