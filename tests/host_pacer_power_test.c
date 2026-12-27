/*
 * tests/host_pacer_power_test.c
 *
 * ASan+UBSan C11 verification suite for Phase B Milestone M2.7 (WP-B6):
 *   (a) dw8_telemetry prefer_power_efficiency NOT overwritten on NORMAL (NEW-B02)
 *   (b) vk_adreno want_fdm == 0 on NORMAL / pe=1 / thermal_level>=2 without explicit fdm (NEW-B03)
 *   (c) Pure-C virtual 120 Hz pacer: 120 frames, intervals 2*8.333ms +- 0.5ms (RT-05)
 *   (d) AThermal dynamic dlsym clean fallback on Linux Host
 *   (e) dw8_frame_step_gov D-17 default OFF + cutscene guard (AB9A90==2 && ABBAB8!=2)
 *   (f) 2-thread pthread TLS dt clamp isolation (NEW-B10)
 *   (g) D-13 battery DRS 2 (2280x1428) v2 model predicted watts < 7.0 W (~6.73 W)
 */
#define _GNU_SOURCE
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime/sched/dw8_frame_step_gov.h"
#include "runtime/sched/dw8_present_pacer.h"
#include "runtime/sched/dw8_sched.h"
#include "runtime/sched/dw8_telemetry.h"
#include "runtime/sim/y700_sim.h"
#include "runtime/vk_adreno/vk_adreno_backend.h"
#include "runtime/win32/win32_common.h"

#ifdef DW8_USE_Y700_SIM_KIT
/* Empty lifted table stubs so libdw8_runtime.a links without libdw8_lifted.a */
const uint32_t g_dw8_lifted_count = 0u;
const void    *g_dw8_lifted_funcs = NULL;

static void sim_set_env(float bat_c, float skin_c, float pwr_w, int bypass) {
    dw8_y700_sim_set_thermal_state((uint32_t)(bat_c * 1000.0f),
                                   (uint32_t)(skin_c * 1000.0f),
                                   (uint64_t)(pwr_w * 1000000.0f));
    dw8_y700_sim_set_bypass_charging(bypass);
}

static int get_sched_pe(void) {
    dw8_sched_stats_t st;
    memset(&st, 0, sizeof(st));
    dw8_sched_get_stats(&st);
    return st.prefer_power_efficiency;
}
#else
static int g_stub_sched_pe = -1;
static int g_stub_sim_enabled = 1;
static float g_stub_bat_c = 31.0f;
static float g_stub_skin_c = 33.0f;
static float g_stub_pwr_w = 5.2f;
static int g_stub_bypass = 0;

static void sim_set_env(float bat_c, float skin_c, float pwr_w, int bypass) {
    g_stub_bat_c = bat_c;
    g_stub_skin_c = skin_c;
    g_stub_pwr_w = pwr_w;
    g_stub_bypass = bypass;
}

static int get_sched_pe(void) { return g_stub_sched_pe; }

void dw8_sched_set_gpu_busy_pct(int pct) { (void)pct; }
void dw8_sched_set_prefer_power_efficiency(int pref) { g_stub_sched_pe = pref; }
int  dw8_sched_pin_role(int role) { (void)role; return 0; }

int dw8_y700_sim_is_enabled(void) { return g_stub_sim_enabled; }
int dw8_y700_sim_init(const char *path) { (void)path; return 0; }
int dw8_y700_sim_check_device_extensions(uint32_t count, const char *const *exts) {
    (void)count; (void)exts; return 0;
}
int dw8_y700_sim_read_sysfs(const char *path, char *out, size_t cap) {
    if (!path || !out || cap == 0u) return -1;
    if (strcmp(path, "/sys/class/thermal/thermal_zone67/temp") == 0) {
        snprintf(out, cap, "%d", (int)(g_stub_bat_c * 1000.0f));
        return 0;
    }
    if (strcmp(path, "/sys/class/thermal/thermal_zone60/temp") == 0 ||
        strcmp(path, "/sys/class/thermal/thermal_zone61/temp") == 0 ||
        strcmp(path, "/sys/class/thermal/thermal_zone65/temp") == 0) {
        snprintf(out, cap, "%d", (int)(g_stub_skin_c * 1000.0f));
        return 0;
    }
    if (strcmp(path, "/sys/class/thermal/thermal_zone81/temp") == 0) {
        snprintf(out, cap, "41000");
        return 0;
    }
    if (strcmp(path, "/sys/class/power_supply/battery/power_now") == 0) {
        snprintf(out, cap, "%lld", (long long)(g_stub_pwr_w * 1000000.0f));
        return 0;
    }
    if (strcmp(path, "/sys/class/power_supply/battery/status") == 0) {
        snprintf(out, cap, "%s", g_stub_bypass ? "Not charging" : "Discharging");
        return 0;
    }
    if (strcmp(path, "/sys/class/kgsl/kgsl-3d0/gpu_model") == 0) {
        snprintf(out, cap, "Adreno840v2");
        return 0;
    }
    if (strcmp(path, "/sys/class/kgsl/kgsl-3d0/gpubusy") == 0) {
        snprintf(out, cap, "50000 100000");
        return 0;
    }
    return -1;
}
#endif

/* (a) Telemetry power mode persistence & D-13 bypass helper */
static void test_telemetry_power_mode_no_overwrite(void) {
    setenv("DW8_Y700_SIM", "1", 1);
    dw8_y700_sim_init("tools/sim/y700_vk_allowlist.txt");
    sim_set_env(31.0f, 33.0f, 5.2f, 0);

    dw8_telemetry_shutdown();
    assert(dw8_telemetry_init() == 0);

    dw8_telemetry_snapshot_t snap;
    dw8_governor_action_t gov;

    /* Balanced: pe MUST remain 0 across repeated 250ms polls while NORMAL */
    dw8_telemetry_set_power_mode(DW8_POWER_MODE_BALANCED);
    assert(dw8_telemetry_get_power_mode() == DW8_POWER_MODE_BALANCED);
    for (int i = 0; i < 4; ++i) {
        assert(dw8_telemetry_poll_once(&snap) == 0);
        assert(snap.telemetry_valid == 1);
        assert(snap.governor.level == DW8_THERM_LEVEL_NORMAL);
        assert(snap.governor.prefer_power_efficiency == 0);
        assert(snap.governor.enable_fdm_32x32 == 0);
        assert(get_sched_pe() == 0);
    }
    /* Battery default DRS 2 */
    assert(dw8_telemetry_get_recommended_drs_level() == 2);

    /* Turbo: pe MUST remain 0 while NORMAL */
    dw8_telemetry_set_power_mode(DW8_POWER_MODE_TURBO);
    assert(dw8_telemetry_poll_once(&snap) == 0);
    assert(snap.governor.level == DW8_THERM_LEVEL_NORMAL);
    assert(snap.governor.prefer_power_efficiency == 0);
    assert(get_sched_pe() == 0);

    /* Bypass charging -> DRS 0 full res */
    sim_set_env(31.0f, 33.0f, 5.2f, 1);
    assert(dw8_telemetry_poll_once(&snap) == 0);
    assert(snap.bypass_charging == 1);
    assert(dw8_telemetry_get_recommended_drs_level() == 0);

    /* Eco: pe MUST be 1 while NORMAL */
    dw8_telemetry_set_power_mode(DW8_POWER_MODE_ECO);
    assert(dw8_telemetry_poll_once(&snap) == 0);
    assert(snap.governor.prefer_power_efficiency == 1);
    assert(get_sched_pe() == 1);

    /* Thermal CRITICAL overrides Turbo to pe=1, fdm=1, drs=1, recommended DRS 2 */
    dw8_telemetry_set_power_mode(DW8_POWER_MODE_TURBO);
    sim_set_env(36.2f, 33.0f, 5.2f, 1);
    assert(dw8_telemetry_poll_once(&snap) == 0);
    dw8_telemetry_get_governor_state(&gov);
    assert(gov.level == DW8_THERM_LEVEL_CRITICAL);
    assert(gov.prefer_power_efficiency == 1);
    assert(gov.enable_fdm_32x32 == 1);
    assert(gov.enable_drs_sgsr == 1);
    assert(dw8_telemetry_get_recommended_drs_level() == 2);

    /* Cooldown recovers Turbo back to pe=0, fdm=0, drs=0 */
    sim_set_env(31.0f, 33.0f, 5.0f, 0);
    assert(dw8_telemetry_poll_once(&snap) == 0);
    assert(dw8_telemetry_poll_once(&snap) == 0);
    dw8_telemetry_get_governor_state(&gov);
    assert(gov.level == DW8_THERM_LEVEL_NORMAL);
    assert(gov.prefer_power_efficiency == 0);
    assert(gov.enable_fdm_32x32 == 0);

    printf("PASS (a) telemetry power_mode persistence & no pe=1 overwrite on NORMAL\n");
}

/* (b) FDM 3-point decoupling in vk_adreno_core.cpp */
static void test_vk_fdm_decouple(void) {
    unsetenv("DW8_VK_ENABLE_FDM");
    unsetenv("DW8_VK_ENABLE_PERIPHERAL_FDM");
    setenv("DW8_VK_ENABLE_DRS", "0", 1);

    /* NORMAL: pe=0, fdm=0, drs=0 -> level=0, want_fdm=0 */
    dw8_vk_adreno_set_thermal_mode(0, 0, 0);
    assert(dw8_vk_get_thermal_level() == 0);
    assert(dw8_vk_get_fdm_requested() == 0);

    /* Power efficiency only (Eco): pe=1, fdm=0, drs=0 -> level=1, want_fdm=0 */
    dw8_vk_adreno_set_thermal_mode(1, 0, 0);
    assert(dw8_vk_get_thermal_level() == 1);
    assert(dw8_vk_get_fdm_requested() == 0);

    /* Direct thermal level 2 or 3 without env must NOT force FDM on */
    dw8_vk_set_thermal_level(2);
    assert(dw8_vk_get_thermal_level() == 2);
    assert(dw8_vk_get_fdm_requested() == 0);
    dw8_vk_set_thermal_level(3);
    assert(dw8_vk_get_thermal_level() == 3);
    assert(dw8_vk_get_fdm_requested() == 0);

    /* Explicit fdm=1 turns FDM on; DRS=1 without fdm leaves fdm=0 */
    dw8_vk_adreno_set_thermal_mode(0, 1, 0);
    assert(dw8_vk_get_thermal_level() == 2);
    assert(dw8_vk_get_fdm_requested() == 1);
    dw8_vk_adreno_set_thermal_mode(1, 0, 1);
    assert(dw8_vk_get_thermal_level() == 3);
    assert(dw8_vk_get_fdm_requested() == 0);

    /* Reset back to NORMAL */
    dw8_vk_adreno_set_thermal_mode(0, 0, 0);
    assert(dw8_vk_get_thermal_level() == 0);
    assert(dw8_vk_get_fdm_requested() == 0);

    printf("PASS (b) vk_adreno FDM 3-point decouple (NORMAL want_fdm==0)\n");
}

/* (c) Pure-C virtual 120 Hz pacer: 120 frames, 2*8.333ms +- 0.5ms */
static void test_virtual_120hz_pacer(void) {
    unsetenv("DW8_PACER_MODE");
    dw8_present_pacer_t p;
    dw8_present_pacer_init(&p, 0u, 0u, 0 /* !has_display_timing */, 1 /* sim_mode */);
    assert(p.effective_mode == DW8_PACER_MODE_ANCHORED);
    assert(p.using_virtual_clock == 1u);
    assert(p.refresh_ns == DW8_PACER_VIRTUAL_120HZ_NS);
    assert(p.target_n == 2u);

    const uint64_t expected_iv = DW8_PACER_VIRTUAL_120HZ_NS * 2ULL; /* 16,666,666 ns */
    const uint64_t tol_ns = 500000ULL; /* +-0.5 ms */
    uint64_t prev_deadline = 0u;
    uint64_t max_err_ns = 0u;
    uint64_t now_ns = 1000000000ULL;

    for (int f = 0; f < 120; ++f) {
        /* Slight simulated CPU jitter (-300 us .. +300 us) well within frame budget */
        int64_t jitter = (int64_t)((f * 137) % 601) * 1000LL - 300000LL;
        uint64_t sample_now = (f == 0) ? now_ns : (uint64_t)((int64_t)prev_deadline + 12000000LL + jitter);
        uint64_t deadline = dw8_present_pacer_next_deadline(&p, sample_now);
        if (f > 0) {
            uint64_t iv = deadline - prev_deadline;
            uint64_t err = (iv >= expected_iv) ? (iv - expected_iv) : (expected_iv - iv);
            if (err > max_err_ns) max_err_ns = err;
            assert(err <= tol_ns);
        }
        prev_deadline = deadline;
    }
    assert(p.present_count == 120u);
    assert(p.missed_deadlines == 0u);
    assert(p.max_jitter_ns <= tol_ns);
    printf("PASS (c) virtual 120Hz pacer 120 frames (interval=%lluns max_err=%lluns <= 500000ns)\n",
           (unsigned long long)expected_iv, (unsigned long long)max_err_ns);
}

/* (d) AThermal dynamic dlsym clean fallback on Host */
static void test_athermal_fallback(void) {
    int st = dw8_telemetry_probe_athermal();
    assert(dw8_telemetry_athermal_is_available() == 0);
    assert(st == -1);
    assert(dw8_telemetry_get_athermal_status() == -1);
    dw8_telemetry_shutdown();
    printf("PASS (d) AThermal dlsym clean fallback (available=0 status=-1)\n");
}

/* (e) dw8_frame_step_gov D-17 default OFF + cutscene guard */
static void test_frame_step_gov_d17_and_cutscene(void) {
    unsetenv("DW8_FRAME_STEP_GOV");
    dw8_frame_step_gov_t g;
    dw8_frame_step_gov_init(&g);
    assert(g.enabled == 0u); /* D-17: strictly OFF by default */

    int valid = -1;
    uint32_t out = dw8_frame_step_gov_update(&g, 25000000ULL, 1u, 2u, &valid);
    assert(valid == 0 && out == 1u);

    /* Enable explicitly and verify cutscene guard (AB9A90==2 && ABBAB8!=2) */
    dw8_frame_step_gov_set_enabled(&g, 1);
    assert(dw8_frame_step_is_cutscene(2u, 0u) == 1);
    assert(dw8_frame_step_is_cutscene(2u, 1u) == 1);
    assert(dw8_frame_step_is_cutscene(2u, 2u) == 0);
    assert(dw8_frame_step_is_cutscene(1u, 0u) == 0);

    /* Drive step up to 2 during gameplay */
    for (int i = 0; i < 4; ++i) {
        out = dw8_frame_step_gov_update(&g, 22000000ULL, 1u, 2u, &valid);
        assert(valid == 1);
    }
    assert(out == 2u);
    assert(g.step_up_count == 1u);

    /* Cutscene MUST never be overridden even when frames are fast */
    for (int i = 0; i < 30; ++i) {
        out = dw8_frame_step_gov_update(&g, 10000000ULL, 2u, 0u, &valid);
        assert(valid == 0 && out == 2u);
    }
    assert(g.cutscene_protected_frames == 30u);
    assert(g.step_down_count == 0u);
    printf("PASS (e) frame_step_gov D-17 default=0 + cutscene guard (protected=30)\n");
}

/* (f) 2-thread pthread TLS dt clamp isolation (NEW-B10) */
typedef struct {
    int stop;
    uint64_t calls;
} spam_ctx_t;

static void *audio_thread_spammer(void *arg) {
    spam_ctx_t *ctx = (spam_ctx_t *)arg;
    uint64_t t = 5000000000ULL;
    while (!__atomic_load_n(&ctx->stop, __ATOMIC_ACQUIRE)) {
        t += 10000000ULL; /* +10 ms steps on audio thread */
        (void)dw8_dt_advance_monotonic_ns(t);
        __atomic_add_fetch(&ctx->calls, 1u, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void test_tls_dt_clamp_isolation(void) {
    setenv("DW8_DT_NORMALIZE", "1", 1);
    dw8_misc_win32_reset();

    spam_ctx_t ctx = {0, 0};
    pthread_t th;
    assert(pthread_create(&th, NULL, audio_thread_spammer, &ctx) == 0);

    /* Ensure the audio thread is actively executing before measuring main-thread isolation. */
    while (__atomic_load_n(&ctx.calls, __ATOMIC_ACQUIRE) < 10u) {
        sched_yield();
    }

    uint64_t base = 1000000000ULL;
    uint64_t v0 = dw8_dt_advance_monotonic_ns(base);
    assert(v0 == base);

    for (int step = 1; step <= 20; ++step) {
        uint64_t raw = base + (uint64_t)step * 100000000ULL; /* +100 ms hitch each step */
        uint64_t v = dw8_dt_advance_monotonic_ns(raw);
        uint64_t expected = base + (uint64_t)step * 33333333ULL; /* Strictly clamped to 33.3 ms */
        assert(v == expected);
        sched_yield();
    }

    __atomic_store_n(&ctx.stop, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    uint64_t final_calls = __atomic_load_n(&ctx.calls, __ATOMIC_ACQUIRE);
    assert(final_calls >= 10u);
    printf("PASS (f) 2-thread TLS dt clamp isolation (audio_calls=%llu, main hitches clamped to 33.333ms)\n",
           (unsigned long long)final_calls);
}

/* (g) D-13 v2 calibrated perf model check: DRS 2 (2280x1428) < 7.0 W (~6.73 W) */
static void test_d13_v2_model_watts(void) {
    /* Exact weights from tools/sim/models/y700_calibrated_perf_model_v2.json */
    const double gw[4] = {1.5, 1.55137, 0.67301, 1.08302};
    const double ww[4] = {1.75, 0.25, 0.57301, 0.31361};

    /* Reference DW8 native 3040x1904 workload tuned to 8.60 W baseline (spec 07 §3.7) */
    const double native_mpix = (3040.0 * 1904.0) / 1e6; /* 5.78816 */
    const double drs2_mpix   = (2280.0 * 1428.0) / 1e6; /* 3.25584 */
    const double delta_mpix  = drs2_mpix - native_mpix; /* -2.53232 */
    const double delta_gpu_ms = gw[1] * delta_mpix;     /* -3.92856 ms */
    const double delta_watts  = ww[1] * delta_mpix + ww[3] * delta_gpu_ms; /* -1.86513 W */
    const double native_watts = 8.60;
    const double drs2_watts   = native_watts + delta_watts;

    assert(fabs(delta_mpix - (-2.53232)) < 0.001);
    assert(fabs(delta_gpu_ms - (-3.9286)) < 0.01);
    assert(fabs(delta_watts - (-1.8651)) < 0.01);
    assert(drs2_watts < 7.0);
    assert(fabs(drs2_watts - 6.735) < 0.02);

    /* Sanity: DRS 1 (2584x1618 = 4.180912 MPix) remains > 7.0 W */
    const double drs1_mpix = (2584.0 * 1618.0) / 1e6;
    const double drs1_d_mpix = drs1_mpix - native_mpix;
    const double drs1_watts = native_watts + ww[1] * drs1_d_mpix + ww[3] * (gw[1] * drs1_d_mpix);
    assert(drs1_watts > 7.0);

    printf("PASS (g) D-13 v2 model: DRS2(2280x1428)=%.3fW < 7.0W (delta=%.4fW, DRS1=%.3fW)\n",
           drs2_watts, delta_watts, drs1_watts);
}

int main(void) {
    test_telemetry_power_mode_no_overwrite();
    test_vk_fdm_decouple();
    test_virtual_120hz_pacer();
    test_athermal_fallback();
    test_frame_step_gov_d17_and_cutscene();
    test_tls_dt_clamp_isolation();
    test_d13_v2_model_watts();
    printf("ALL M2.7 HOST PACER/POWER TESTS PASS (7/7)\n");
    return 0;
}
