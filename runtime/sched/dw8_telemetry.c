/*
 * runtime/sched/dw8_telemetry.c
 *
 * Lenovo Legion Y700 Gen 5 (TB323FU) exact sysfs telemetry poller & thermal
 * governor. Reads direct paths from y700_extra_dump/sys/thermal_power_kgsl.txt
 * and delegates to dw8_y700_sim_read_sysfs() under DW8_Y700_SIM=1.
 */
#define _GNU_SOURCE
#include "dw8_telemetry.h"
#include "dw8_sched.h"
#include "../sim/y700_sim.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

static pthread_mutex_t g_tel_mtx = PTHREAD_MUTEX_INITIALIZER;
static int             g_tel_inited = 0;
static dw8_telemetry_snapshot_t g_latest;
static dw8_governor_action_t    g_gov_state = { 1, 0, 0, DW8_THERM_LEVEL_NORMAL };
static int             g_cooldown_streak = 0;

static uint64_t        g_prev_kgsl_busy = 0ull;
static uint64_t        g_prev_kgsl_total = 0ull;

static dw8_telemetry_governor_cb_t g_gov_cb = NULL;
static void                       *g_gov_user = NULL;

static pthread_t       g_poll_thread;
static int             g_poll_running = 0;
static int             g_poll_stop = 0;
static uint32_t        g_poll_interval_ms = DW8_TELEMETRY_DEFAULT_POLL_MS;
static uint64_t        g_last_tel_log_ns = 0ull;

static uint64_t tel_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int read_direct_sysfs_str(const char *path, char *out, size_t cap) {
    if (!path || !out || cap == 0u) return -1;
    if (dw8_y700_sim_is_enabled()) {
        if (dw8_y700_sim_read_sysfs(path, out, cap) == 0) {
            size_t len = strlen(out);
            while (len > 0u && (out[len - 1u] == '\n' || out[len - 1u] == '\r' || out[len - 1u] == ' ')) {
                out[--len] = '\0';
            }
            return 0;
        }
        /* Under DW8_Y700_SIM=1, never fall through to arbitrary host sysfs thermal zones */
        return -1;
    }

    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    if (!fgets(out, (int)cap, fp)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    size_t len = strlen(out);
    while (len > 0u && (out[len - 1u] == '\n' || out[len - 1u] == '\r' || out[len - 1u] == ' ')) {
        out[--len] = '\0';
    }
    return 0;
}

static int read_direct_sysfs_i64(const char *path, int64_t *out_val) {
    char buf[64];
    if (read_direct_sysfs_str(path, buf, sizeof(buf)) != 0) return -1;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf) return -1;
    if (out_val) *out_val = (int64_t)v;
    return 0;
}

static float read_tz_celsius(int zone, int *ok_flag) {
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", zone);
    int64_t mc = 0;
    if (read_direct_sysfs_i64(path, &mc) != 0) {
        if (ok_flag) *ok_flag = 0;
        return 0.0f;
    }
    if (ok_flag) *ok_flag = 1;
    return (float)((double)mc * 0.001);
}

static float read_max_tz_range(int start_zone, int end_zone, float fallback_c) {
    float max_c = -1000.0f;
    int any = 0;
    for (int z = start_zone; z <= end_zone; ++z) {
        int ok = 0;
        float c = read_tz_celsius(z, &ok);
        if (ok) {
            if (!any || c > max_c) max_c = c;
            any = 1;
        }
    }
    return any ? max_c : fallback_c;
}

static dw8_governor_action_t evaluate_governor_locked(const dw8_telemetry_snapshot_t *snap) {
    dw8_governor_action_t next = g_gov_state;
    next.prefer_power_efficiency = 1; /* Default on Y700 */

    int critical = (snap->battery_temp_c >= DW8_THERM_CRIT_BATTERY_C) ||
                   (snap->skin_max_c     >= DW8_THERM_CRIT_SKIN_C);
    int elevated = (snap->battery_temp_c >= DW8_THERM_WARN_BATTERY_C) ||
                   (snap->skin_max_c     >= DW8_THERM_WARN_SKIN_C) ||
                   (snap->power_w        >  DW8_POWER_LIMIT_WATTS);

    if (critical) {
        g_cooldown_streak = 0;
        next.level            = DW8_THERM_LEVEL_CRITICAL;
        next.enable_fdm_32x32 = 1;
        next.enable_drs_sgsr  = 1;
    } else if (elevated) {
        g_cooldown_streak = 0;
        /* Keep DRS+SGSR until critical band recovers below elevated hysteresis */
        if (g_gov_state.level == DW8_THERM_LEVEL_CRITICAL &&
            (snap->battery_temp_c >= (DW8_THERM_CRIT_BATTERY_C - 0.5f) ||
             snap->skin_max_c     >= (DW8_THERM_CRIT_SKIN_C - 0.5f))) {
            next.level            = DW8_THERM_LEVEL_CRITICAL;
            next.enable_fdm_32x32 = 1;
            next.enable_drs_sgsr  = 1;
        } else {
            next.level            = DW8_THERM_LEVEL_ELEVATED;
            next.enable_fdm_32x32 = 1;
            next.enable_drs_sgsr  = 0;
        }
    } else {
        int below_recover = (snap->battery_temp_c <= (DW8_THERM_WARN_BATTERY_C - 0.8f)) &&
                            (snap->skin_max_c     <= (DW8_THERM_WARN_SKIN_C - 1.0f)) &&
                            (snap->power_w        <= (DW8_POWER_LIMIT_WATTS - 0.5f));
        if (g_gov_state.level == DW8_THERM_LEVEL_NORMAL) {
            next.level            = DW8_THERM_LEVEL_NORMAL;
            next.enable_fdm_32x32 = 0;
            next.enable_drs_sgsr  = 0;
        } else if (below_recover) {
            g_cooldown_streak++;
            if (g_cooldown_streak >= 2) {
                next.level            = DW8_THERM_LEVEL_NORMAL;
                next.enable_fdm_32x32 = 0;
                next.enable_drs_sgsr  = 0;
                g_cooldown_streak     = 0;
            }
        } else {
            g_cooldown_streak = 0;
        }
    }
    return next;
}

int dw8_telemetry_init(void) {
    pthread_mutex_lock(&g_tel_mtx);
    if (!g_tel_inited) {
        memset(&g_latest, 0, sizeof(g_latest));
        snprintf(g_latest.gpu_model, sizeof(g_latest.gpu_model), "Adreno840v2");
        snprintf(g_latest.battery_status, sizeof(g_latest.battery_status), "Unknown");
        g_gov_state.prefer_power_efficiency = 1;
        g_gov_state.enable_fdm_32x32        = 0;
        g_gov_state.enable_drs_sgsr         = 0;
        g_gov_state.level                   = DW8_THERM_LEVEL_NORMAL;
        g_cooldown_streak                   = 0;
        g_prev_kgsl_busy                    = 0ull;
        g_prev_kgsl_total                   = 0ull;
        g_tel_inited                        = 1;
    }
    pthread_mutex_unlock(&g_tel_mtx);
    return 0;
}

void dw8_telemetry_shutdown(void) {
    dw8_telemetry_stop_poller();
    pthread_mutex_lock(&g_tel_mtx);
    g_gov_cb = NULL;
    g_gov_user = NULL;
    g_tel_inited = 0;
    pthread_mutex_unlock(&g_tel_mtx);
}

int dw8_telemetry_poll_once(dw8_telemetry_snapshot_t *out_snap) {
    (void)dw8_telemetry_init();

    dw8_telemetry_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.timestamp_ns = tel_monotonic_ns();
    snap.simulated    = dw8_y700_sim_is_enabled();

    /* Battery temperature: thermal_zone67 (0.001 C) or power_supply/battery/temp (0.1 C) */
    int ok_bat = 0;
    float bat_c = read_tz_celsius(67, &ok_bat);
    if (!ok_bat) {
        int64_t decideg = 0;
        if (read_direct_sysfs_i64("/sys/class/power_supply/battery/temp", &decideg) == 0) {
            bat_c = (float)((double)decideg * 0.1);
            ok_bat = 1;
        }
    }
    snap.battery_temp_c = ok_bat ? bat_c : 0.0f;

    /* Skin temperatures: tz60 (front), tz61 (back), tz65 (user) */
    int ok_f = 0, ok_b = 0, ok_u = 0;
    snap.skin_front_c = read_tz_celsius(60, &ok_f);
    snap.skin_back_c  = read_tz_celsius(61, &ok_b);
    snap.skin_user_c  = read_tz_celsius(65, &ok_u);
    float smax = 0.0f;
    if (ok_f && snap.skin_front_c > smax) smax = snap.skin_front_c;
    if (ok_b && snap.skin_back_c  > smax) smax = snap.skin_back_c;
    if (ok_u && snap.skin_user_c  > smax) smax = snap.skin_user_c;
    snap.skin_max_c = smax;

    /* SoC / Prime CPU / GPU thermal zones (skip non-temp zones like tz59/tz74/bcl) */
    int ok_ap = 0;
    snap.soc_ap_c        = read_tz_celsius(81, &ok_ap);
    snap.cpu_prime_max_c = read_max_tz_range(24, 27, snap.soc_ap_c);
    snap.gpu_max_c       = read_max_tz_range(36, 46, snap.soc_ap_c);

    /* Device power & bypass charging via /sys/class/power_supply/battery/ */
    int64_t volt_uv = 0, curr_ua = 0, pwr_uw = 0;
    int has_volt = (read_direct_sysfs_i64("/sys/class/power_supply/battery/voltage_now", &volt_uv) == 0);
    int has_curr = (read_direct_sysfs_i64("/sys/class/power_supply/battery/current_now", &curr_ua) == 0);
    int has_pwr  = (read_direct_sysfs_i64("/sys/class/power_supply/battery/power_now",   &pwr_uw)  == 0);
    if (read_direct_sysfs_str("/sys/class/power_supply/battery/status",
                              snap.battery_status, sizeof(snap.battery_status)) != 0) {
        snprintf(snap.battery_status, sizeof(snap.battery_status), "Unknown");
    }
    snap.bypass_charging = (strcasecmp(snap.battery_status, "Not charging") == 0) ? 1 : 0;
    snap.voltage_v       = has_volt ? (float)((double)volt_uv / 1000000.0) : 0.0f;
    snap.current_ma      = has_curr ? (float)((double)curr_ua / 1000.0) : 0.0f;

    if (has_pwr && pwr_uw != 0) {
        double abs_uw = fabs((double)pwr_uw);
        snap.power_w = (float)(abs_uw / 1000000.0);
    } else if (has_volt && has_curr) {
        double abs_pw = fabs((double)volt_uv) * fabs((double)curr_ua) / 1e12;
        snap.power_w = (float)abs_pw;
    } else {
        snap.power_w = 0.0f;
    }

    /* KGSL GPU model & busy ratio (direct paths only; never opendir kgsl-3d0) */
    if (read_direct_sysfs_str("/sys/class/kgsl/kgsl-3d0/gpu_model",
                              snap.gpu_model, sizeof(snap.gpu_model)) != 0) {
        snprintf(snap.gpu_model, sizeof(snap.gpu_model), "Adreno840v2");
    }
    char gpubusy_str[64] = "";
    int busy_pct = 0;
    if (read_direct_sysfs_str("/sys/class/kgsl/kgsl-3d0/gpubusy",
                              gpubusy_str, sizeof(gpubusy_str)) == 0) {
        unsigned long long b_us = 0ull, t_us = 0ull;
        if (sscanf(gpubusy_str, "%llu %llu", &b_us, &t_us) == 2) {
            snap.kgsl_busy_us  = (uint64_t)b_us;
            snap.kgsl_total_us = (uint64_t)t_us;
            pthread_mutex_lock(&g_tel_mtx);
            uint64_t db = (snap.kgsl_busy_us  >= g_prev_kgsl_busy)  ? (snap.kgsl_busy_us  - g_prev_kgsl_busy)  : snap.kgsl_busy_us;
            uint64_t dt = (snap.kgsl_total_us >= g_prev_kgsl_total) ? (snap.kgsl_total_us - g_prev_kgsl_total) : snap.kgsl_total_us;
            if (g_prev_kgsl_total == 0ull || dt == 0ull) {
                db = snap.kgsl_busy_us;
                dt = snap.kgsl_total_us;
            }
            g_prev_kgsl_busy  = snap.kgsl_busy_us;
            g_prev_kgsl_total = snap.kgsl_total_us;
            pthread_mutex_unlock(&g_tel_mtx);
            if (dt > 0ull) {
                busy_pct = (int)((db * 100ull + (dt / 2ull)) / dt);
                if (busy_pct < 0) busy_pct = 0;
                if (busy_pct > 100) busy_pct = 100;
            }
        }
    }
    snap.gpu_busy_pct = busy_pct;

    dw8_telemetry_governor_cb_t cb = NULL;
    void *cb_user = NULL;
    int gov_changed = 0;
    dw8_governor_action_t new_gov;

    pthread_mutex_lock(&g_tel_mtx);
    snap.sample_count = g_latest.sample_count + 1ull;
    new_gov = evaluate_governor_locked(&snap);
    gov_changed = (memcmp(&new_gov, &g_gov_state, sizeof(new_gov)) != 0) || (snap.sample_count == 1ull);
    g_gov_state = new_gov;
    snap.governor = new_gov;
    g_latest = snap;
    cb = g_gov_cb;
    cb_user = g_gov_user;
    int should_log_tel = 0;
    if (g_last_tel_log_ns == 0ull ||
        (snap.timestamp_ns > g_last_tel_log_ns && (snap.timestamp_ns - g_last_tel_log_ns) >= 1000000000ull)) {
        g_last_tel_log_ns = snap.timestamp_ns;
        should_log_tel = 1;
    }
    pthread_mutex_unlock(&g_tel_mtx);

    dw8_sched_set_gpu_busy_pct(snap.gpu_busy_pct);
    dw8_sched_set_prefer_power_efficiency(new_gov.prefer_power_efficiency);

    if (should_log_tel) {
        const char *lvl = "NORMAL";
        if (new_gov.level == DW8_THERM_LEVEL_ELEVATED) lvl = "ELEVATED";
        else if (new_gov.level == DW8_THERM_LEVEL_CRITICAL) lvl = "CRITICAL";
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "DW8Telemetry",
                            "Pwr=%.2fW power_w=%.2f Bat=%.1fC bat_c=%.1f Skin=%.1fC skin_c=%.1f SoC=%.1fC gpu=%s busy=%d%% (%s) gov=%s pe=%d fdm=%d drs=%d",
                            snap.power_w, snap.power_w,
                            snap.battery_temp_c, snap.battery_temp_c,
                            snap.skin_max_c, snap.skin_max_c,
                            snap.soc_ap_c, snap.gpu_model, snap.gpu_busy_pct,
                            snap.bypass_charging ? "Bypass" : snap.battery_status,
                            lvl, new_gov.prefer_power_efficiency,
                            new_gov.enable_fdm_32x32, new_gov.enable_drs_sgsr);
#else
        if (snap.simulated) {
            fprintf(stderr,
                    "[DW8Telemetry] Pwr=%.2fW power_w=%.2f Bat=%.1fC bat_c=%.1f Skin=%.1fC skin_c=%.1f SoC=%.1fC gpu=%s busy=%d%% (%s) gov=%s pe=%d fdm=%d drs=%d\n",
                    snap.power_w, snap.power_w,
                    snap.battery_temp_c, snap.battery_temp_c,
                    snap.skin_max_c, snap.skin_max_c,
                    snap.soc_ap_c, snap.gpu_model, snap.gpu_busy_pct,
                    snap.bypass_charging ? "Bypass" : snap.battery_status,
                    lvl, new_gov.prefer_power_efficiency,
                    new_gov.enable_fdm_32x32, new_gov.enable_drs_sgsr);
        }
#endif
    }

    if (gov_changed && cb) {
        cb(&new_gov, &snap, cb_user);
    }
    if (out_snap) {
        *out_snap = snap;
    }
    return 0;
}

void dw8_telemetry_get_latest(dw8_telemetry_snapshot_t *out_snap) {
    if (!out_snap) return;
    pthread_mutex_lock(&g_tel_mtx);
    *out_snap = g_latest;
    pthread_mutex_unlock(&g_tel_mtx);
}

void dw8_telemetry_get_governor_state(dw8_governor_action_t *out_action) {
    if (!out_action) return;
    pthread_mutex_lock(&g_tel_mtx);
    *out_action = g_gov_state;
    pthread_mutex_unlock(&g_tel_mtx);
}

void dw8_telemetry_register_governor_cb(dw8_telemetry_governor_cb_t cb, void *user) {
    pthread_mutex_lock(&g_tel_mtx);
    g_gov_cb = cb;
    g_gov_user = user;
    pthread_mutex_unlock(&g_tel_mtx);
}

void dw8_telemetry_format_summary(const dw8_telemetry_snapshot_t *snap, char *out_buf, size_t cap) {
    if (!snap || !out_buf || cap == 0u) return;
    const char *lvl = "NORMAL";
    if (snap->governor.level == DW8_THERM_LEVEL_ELEVATED) lvl = "ELEVATED";
    else if (snap->governor.level == DW8_THERM_LEVEL_CRITICAL) lvl = "CRITICAL";
    snprintf(out_buf, cap,
             "Pwr=%.2fW (%s) | Bat=%.1fC Skin=%.1fC SoC=%.1fC | %s %d%% | Gov=%s (pe=%d fdm=%d drs=%d)",
             snap->power_w,
             snap->bypass_charging ? "Bypass" : snap->battery_status,
             snap->battery_temp_c,
             snap->skin_max_c,
             snap->soc_ap_c,
             snap->gpu_model,
             snap->gpu_busy_pct,
             lvl,
             snap->governor.prefer_power_efficiency,
             snap->governor.enable_fdm_32x32,
             snap->governor.enable_drs_sgsr);
}

static void *telemetry_poller_main(void *arg) {
    (void)arg;
#if defined(__linux__) || defined(__ANDROID__)
    (void)pthread_setname_np(pthread_self(), "DW8_Telemetry");
#endif
    (void)dw8_sched_pin_role(DW8_THREAD_TELEMETRY);

    while (!__atomic_load_n(&g_poll_stop, __ATOMIC_ACQUIRE)) {
        (void)dw8_telemetry_poll_once(NULL);
        uint32_t ms = __atomic_load_n(&g_poll_interval_ms, __ATOMIC_ACQUIRE);
        if (ms < DW8_TELEMETRY_MIN_POLL_MS) ms = DW8_TELEMETRY_MIN_POLL_MS;
        if (ms > DW8_TELEMETRY_MAX_POLL_MS) ms = DW8_TELEMETRY_MAX_POLL_MS;
        struct timespec ts = {
            (time_t)(ms / 1000u),
            (long)((ms % 1000u) * 1000000u)
        };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int dw8_telemetry_start_poller(uint32_t interval_ms) {
    (void)dw8_telemetry_init();
    if (interval_ms == 0u) interval_ms = DW8_TELEMETRY_DEFAULT_POLL_MS;
    if (interval_ms < DW8_TELEMETRY_MIN_POLL_MS) interval_ms = DW8_TELEMETRY_MIN_POLL_MS;
    if (interval_ms > DW8_TELEMETRY_MAX_POLL_MS) interval_ms = DW8_TELEMETRY_MAX_POLL_MS;

    pthread_mutex_lock(&g_tel_mtx);
    __atomic_store_n(&g_poll_interval_ms, interval_ms, __ATOMIC_RELEASE);
    if (g_poll_running) {
        pthread_mutex_unlock(&g_tel_mtx);
        return 0;
    }
    __atomic_store_n(&g_poll_stop, 0, __ATOMIC_RELEASE);
    int rc = pthread_create(&g_poll_thread, NULL, telemetry_poller_main, NULL);
    if (rc != 0) {
        pthread_mutex_unlock(&g_tel_mtx);
        return -1;
    }
    g_poll_running = 1;
    pthread_mutex_unlock(&g_tel_mtx);
    return 0;
}

void dw8_telemetry_stop_poller(void) {
    pthread_mutex_lock(&g_tel_mtx);
    if (!g_poll_running) {
        pthread_mutex_unlock(&g_tel_mtx);
        return;
    }
    __atomic_store_n(&g_poll_stop, 1, __ATOMIC_RELEASE);
    pthread_t th = g_poll_thread;
    g_poll_running = 0;
    pthread_mutex_unlock(&g_tel_mtx);
    pthread_join(th, NULL);
}
