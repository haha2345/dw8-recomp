# host_pc/modules.d/m4.sh
# Milestone M4: Oryon 2+6 heterogeneous scheduler, surface lease & Y700 power/thermal telemetry

MOD_C_SOURCES+=(
    "runtime/sched/dw8_sched.c"
    "runtime/sched/dw8_telemetry.c"
    "runtime/sched/dw8_surface_lease.c"
    "runtime/sched/dw8_present_pacer.c"
    "runtime/sched/dw8_frame_step_gov.c"
)

MOD_CFLAGS="${MOD_CFLAGS} -I${REPO_ROOT}/runtime/sched -DDW8_HAVE_Y700_SCHED=1 -DDW8_HAVE_Y700_TELEMETRY=1"
MOD_CXXFLAGS="${MOD_CXXFLAGS} -I${REPO_ROOT}/runtime/sched -DDW8_HAVE_Y700_SCHED=1 -DDW8_HAVE_Y700_TELEMETRY=1"
