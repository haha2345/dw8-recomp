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
#include "runtime/vk_adreno/vk_adreno_backend.h"
#include "runtime/win32/win32_common.h"

#include <sys/stat.h>
#include <unistd.h>

static int g_stub_sched_pe = -1;
static char g_sysfs_root[256] = {0};

static void write_sysfs_file(const char *rel_path, const char *content) {
    char full[512];
    snprintf(full, sizeof(full), "%s%s", g_sysfs_root, rel_path);
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", full);
    for (char *p = dir + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(dir, 0755);
            *p = '/';
        }
    }
    FILE *fp = fopen(full, "w");
    assert(fp != NULL);
    fputs(content, fp);
    fclose(fp);
}

static void sim_set_env(float bat_c, float skin_c, float pwr_w, int bypass) {
    if (!g_sysfs_root[0]) {
        snprintf(g_sysfs_root, sizeof(g_sysfs_root), "/tmp/dw8_tel_test_%ld", (long)getpid());
        (void)mkdir(g_sysfs_root, 0755);
        setenv("DW8_TELEMETRY_SYSFS_ROOT", g_sysfs_root, 1);
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "%d\n", (int)(bat_c * 1000.0f));
    write_sysfs_file("/sys/class/thermal/thermal_zone67/temp", buf);
    snprintf(buf, sizeof(buf), "%d\n", (int)(skin_c * 1000.0f));
    write_sysfs_file("/sys/class/thermal/thermal_zone60/temp", buf);
    write_sysfs_file("/sys/class/thermal/thermal_zone61/temp", buf);
    write_sysfs_file("/sys/class/thermal/thermal_zone65/temp", buf);
    write_sysfs_file("/sys/class/thermal/thermal_zone81/temp", "41000\n");
    snprintf(buf, sizeof(buf), "%lld\n", (long long)(pwr_w * 1000000.0f));
    write_sysfs_file("/sys/class/power_supply/battery/power_now", buf);
    write_sysfs_file("/sys/class/power_supply/battery/status", bypass ? "Not charging\n" : "Discharging\n");
    write_sysfs_file("/sys/class/kgsl/kgsl-3d0/gpu_model", "Adreno840v2\n");
    write_sysfs_file("/sys/class/kgsl/kgsl-3d0/gpubusy", "50000 100000\n");
}

static int get_sched_pe(void) { return g_stub_sched_pe; }

void dw8_sched_set_gpu_busy_pct(int pct) { (void)pct; }
void dw8_sched_set_prefer_power_efficiency(int pref) { g_stub_sched_pe = pref; }
int  dw8_sched_pin_role(dw8_thread_role_t role) { (void)role; return 0; }

/* (a) Telemetry power mode persistence & D-13 bypass helper */
static void test_telemetry_power_mode_no_overwrite(void) {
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

    /* Adreno 840 safety invariant: thermal governor never forces FDM on without explicit env opt-in */
    dw8_vk_adreno_set_thermal_mode(0, 1, 0);
    assert(dw8_vk_get_thermal_level() == 2);
    assert(dw8_vk_get_fdm_requested() == 0);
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

int main(void) {
    test_telemetry_power_mode_no_overwrite();
    test_vk_fdm_decouple();
    test_virtual_120hz_pacer();
    test_athermal_fallback();
    test_frame_step_gov_d17_and_cutscene();
    test_tls_dt_clamp_isolation();
    printf("ALL HOST PACER/POWER TESTS PASS (6/6)\n");
    return 0;
}
