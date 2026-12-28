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
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include "../../host_pc/dw8_det_runtime.h"
#endif

#include <dlfcn.h>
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
static dw8_governor_action_t    g_gov_state = { 0, 0, 0, DW8_THERM_LEVEL_NORMAL };
static int             g_user_power_mode = DW8_POWER_MODE_BALANCED;
static int             g_cooldown_streak = 0;

/* Dynamic AThermal (libandroid.so) probe state (safe fallback on Host/WSL2) */
typedef void *(*pfn_AThermal_acquireManager_t)(void);
typedef void  (*pfn_AThermal_releaseManager_t)(void *mgr);
typedef int32_t (*pfn_AThermal_getCurrentThermalStatus_t)(void *mgr);
static int             g_athermal_probed = 0;
static int             g_athermal_available = 0;
static int             g_athermal_status = -1;
static void           *g_athermal_dl = NULL;
static void           *g_athermal_mgr = NULL;
static pfn_AThermal_releaseManager_t          g_pfn_athermal_release = NULL;
static pfn_AThermal_getCurrentThermalStatus_t g_pfn_athermal_get_status = NULL;

static uint64_t        g_prev_kgsl_busy = 0ull;
static uint64_t        g_prev_kgsl_total = 0ull;

static dw8_telemetry_governor_cb_t g_gov_cb = NULL;
static void                       *g_gov_user = NULL;

static pthread_t       g_poll_thread;
static int             g_poll_running = 0;
static int             g_poll_stop = 0;
static uint32_t        g_poll_interval_ms = DW8_TELEMETRY_DEFAULT_POLL_MS;
static uint64_t        g_last_tel_log_ns = 0ull;

/* Honest EACCES/EPERM degradation & Android BatteryManager fallback state */
static int             g_sysfs_eacces_warned = 0;
static int             g_force_eacces_test = 0;
static int             g_android_bat_valid = 0;
static float           g_android_bat_temp_c = -1.0f;
static int             g_android_bat_charging = 0;
static int             g_android_bat_bypass = 0;

const char *dw8_telemetry_source_name(dw8_telemetry_source_t src) {
    switch (src) {
        case DW8_TEL_SRC_SIM:         return "SIM";
        case DW8_TEL_SRC_SYSFS:       return "SYSFS";
        case DW8_TEL_SRC_ANDROID_API: return "ANDROID_API";
        case DW8_TEL_SRC_DEGRADED:    return "DEGRADED";
        default:                      return "DEGRADED";
    }
}

void dw8_telemetry_push_android_battery(int temp_decideg_c, int is_charging, int is_bypass) {
    pthread_mutex_lock(&g_tel_mtx);
    g_android_bat_valid    = 1;
    g_android_bat_temp_c   = (float)((double)temp_decideg_c * 0.1);
    g_android_bat_charging = is_charging ? 1 : 0;
    g_android_bat_bypass   = is_bypass ? 1 : 0;
    pthread_mutex_unlock(&g_tel_mtx);
}

void dw8_telemetry_set_force_eacces_for_test(int enable) {
    __atomic_store_n(&g_force_eacces_test, enable ? 1 : 0, __ATOMIC_RELEASE);
}

void dw8_telemetry_reset_eacces_warn_for_test(void) {
    __atomic_store_n(&g_sysfs_eacces_warned, 0, __ATOMIC_RELEASE);
}

static void warn_sysfs_eacces_once(const char *path, int err) {
    int prev = __atomic_exchange_n(&g_sysfs_eacces_warned, 1, __ATOMIC_ACQ_REL);
    if (prev != 0) return;
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_WARN, "DW8Telemetry",
                        "WARN: sysfs EACCES/EPERM (%s, errno=%d) -> DEGRADED",
                        path ? path : "(null)", err);
#else
    fprintf(stderr,
            "[DW8Telemetry] WARN: sysfs EACCES/EPERM (%s, errno=%d) -> DEGRADED\n",
            path ? path : "(null)", err);
#endif
}

static uint64_t tel_monotonic_ns(void) {
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_clock_ns) {
        return dw8_det_clock_ns();
    }
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int read_direct_sysfs_str(const char *path, char *out, size_t cap) {
    if (!path || !out || cap == 0u) return -1;
    if (__atomic_load_n(&g_force_eacces_test, __ATOMIC_ACQUIRE)) {
        errno = EACCES;
        warn_sysfs_eacces_once(path, EACCES);
        return -1;
    }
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

    errno = 0;
    FILE *fp = fopen(path, "r");
    if (!fp) {
        int err = errno;
        if (err == EACCES || err == EPERM) {
            warn_sysfs_eacces_once(path, err);
        }
        return -1;
    }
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
        return -1.0f;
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

static int probe_athermal_locked(void) {
    if (!g_athermal_probed) {
        g_athermal_probed = 1;
        g_athermal_available = 0;
        g_athermal_status = -1;
        void *lib = dlopen("libandroid.so", RTLD_NOLOAD | RTLD_LAZY);
        if (!lib) {
            lib = dlopen("libandroid.so", RTLD_LAZY);
        }
        if (lib) {
            pfn_AThermal_acquireManager_t acq =
                (pfn_AThermal_acquireManager_t)dlsym(lib, "AThermal_acquireManager");
            pfn_AThermal_releaseManager_t rel =
                (pfn_AThermal_releaseManager_t)dlsym(lib, "AThermal_releaseManager");
            pfn_AThermal_getCurrentThermalStatus_t get_st =
                (pfn_AThermal_getCurrentThermalStatus_t)dlsym(lib, "AThermal_getCurrentThermalStatus");
            if (acq && rel && get_st) {
                void *mgr = acq();
                if (mgr) {
                    g_athermal_dl = lib;
                    g_athermal_mgr = mgr;
                    g_pfn_athermal_release = rel;
                    g_pfn_athermal_get_status = get_st;
                    g_athermal_available = 1;
                }
            }
        }
    }
    if (g_athermal_available && g_athermal_mgr && g_pfn_athermal_get_status) {
        int32_t st = g_pfn_athermal_get_status(g_athermal_mgr);
        g_athermal_status = (st >= 0) ? (int)st : -1;
        return g_athermal_status;
    }
    return -1;
}

static int base_pe_for_power_mode_locked(void) {
    return (g_user_power_mode == DW8_POWER_MODE_ECO) ? 1 : 0;
}

int dw8_telemetry_compute_d13_drs_level(int power_mode, int is_bypass, int is_charging) {
    (void)power_mode;
    (void)is_charging;
    /* D-13: battery/non-bypass defaults to DRS 2 (2280x1428, <7.0W ~6.73W); bypass -> DRS 0 full res */
    return is_bypass ? 0 : 2;
}

int dw8_telemetry_get_recommended_drs_level(void) {
    pthread_mutex_lock(&g_tel_mtx);
    int mode = g_user_power_mode;
    int bypass = g_latest.bypass_charging ? 1 : (g_android_bat_valid ? g_android_bat_bypass : 0);
    int charging = g_android_bat_valid ? g_android_bat_charging : 0;
    dw8_therm_level_t lvl = g_gov_state.level;
    pthread_mutex_unlock(&g_tel_mtx);
    if (lvl == DW8_THERM_LEVEL_CRITICAL) return 2;
    return dw8_telemetry_compute_d13_drs_level(mode, bypass, charging);
}

void dw8_telemetry_set_power_mode(int mode) {
    int norm = (mode == DW8_POWER_MODE_ECO || mode == DW8_POWER_MODE_TURBO)
                   ? mode
                   : DW8_POWER_MODE_BALANCED;
    dw8_telemetry_governor_cb_t cb = NULL;
    void *cb_user = NULL;
    dw8_governor_action_t gov;
    dw8_telemetry_snapshot_t snap;
    int changed = 0;

    pthread_mutex_lock(&g_tel_mtx);
    g_user_power_mode = norm;
    int want_pe = (g_gov_state.level == DW8_THERM_LEVEL_NORMAL)
                      ? base_pe_for_power_mode_locked()
                      : 1;
    if (g_gov_state.prefer_power_efficiency != want_pe) {
        g_gov_state.prefer_power_efficiency = want_pe;
        g_latest.governor = g_gov_state;
        changed = 1;
    }
    gov = g_gov_state;
    snap = g_latest;
    cb = g_gov_cb;
    cb_user = g_gov_user;
    pthread_mutex_unlock(&g_tel_mtx);

    dw8_sched_set_prefer_power_efficiency(gov.prefer_power_efficiency);
    if (changed && cb) {
        cb(&gov, &snap, cb_user);
    }
}

int dw8_telemetry_get_power_mode(void) {
    pthread_mutex_lock(&g_tel_mtx);
    int m = g_user_power_mode;
    pthread_mutex_unlock(&g_tel_mtx);
    return m;
}

int dw8_telemetry_probe_athermal(void) {
    pthread_mutex_lock(&g_tel_mtx);
    int st = probe_athermal_locked();
    pthread_mutex_unlock(&g_tel_mtx);
    return st;
}

int dw8_telemetry_get_athermal_status(void) {
    pthread_mutex_lock(&g_tel_mtx);
    int st = g_athermal_status;
    pthread_mutex_unlock(&g_tel_mtx);
    return st;
}

int dw8_telemetry_athermal_is_available(void) {
    pthread_mutex_lock(&g_tel_mtx);
    int avail = g_athermal_available;
    pthread_mutex_unlock(&g_tel_mtx);
    return avail;
}

static dw8_governor_action_t evaluate_governor_locked(const dw8_telemetry_snapshot_t *snap) {
    dw8_governor_action_t next = g_gov_state;
    /* M2.7 / NEW-B02: Respect explicit user/JNI power mode instead of hardcoding pe=1. */
    const int base_pe = base_pe_for_power_mode_locked();
    const int at_status = g_athermal_status;

    /* Never falsely claim NORMAL or "cooled down" from missing/sentinel (-1.0f) telemetry */
    if (!snap->telemetry_valid || snap->telemetry_source == DW8_TEL_SRC_DEGRADED) {
        g_cooldown_streak = 0;
        if (next.level == DW8_THERM_LEVEL_NORMAL) {
            next.prefer_power_efficiency = (at_status >= 2) ? 1 : base_pe;
        }
        return next;
    }

    int bat_valid  = (snap->battery_temp_c >= 0.0f);
    int skin_valid = (snap->skin_max_c >= 0.0f);

    int critical = (bat_valid  && snap->battery_temp_c >= DW8_THERM_CRIT_BATTERY_C) ||
                   (skin_valid && snap->skin_max_c     >= DW8_THERM_CRIT_SKIN_C) ||
                   (at_status >= 3 /* ATHERMAL_STATUS_SEVERE */);
    int elevated = (bat_valid  && snap->battery_temp_c >= DW8_THERM_WARN_BATTERY_C) ||
                   (skin_valid && snap->skin_max_c     >= DW8_THERM_WARN_SKIN_C) ||
                   (snap->power_w > DW8_POWER_LIMIT_WATTS) ||
                   (at_status >= 2 /* ATHERMAL_STATUS_MODERATE */);

    if (critical) {
        g_cooldown_streak = 0;
        next.level                   = DW8_THERM_LEVEL_CRITICAL;
        next.prefer_power_efficiency = 1;
        next.enable_fdm_32x32        = 1;
        next.enable_drs_sgsr         = 1;
    } else if (elevated) {
        g_cooldown_streak = 0;
        next.prefer_power_efficiency = 1;
        /* Keep DRS+SGSR until critical band recovers below elevated hysteresis */
        if (g_gov_state.level == DW8_THERM_LEVEL_CRITICAL &&
            ((bat_valid  && snap->battery_temp_c >= (DW8_THERM_CRIT_BATTERY_C - 0.5f)) ||
             (skin_valid && snap->skin_max_c     >= (DW8_THERM_CRIT_SKIN_C - 0.5f)))) {
            next.level            = DW8_THERM_LEVEL_CRITICAL;
            next.enable_fdm_32x32 = 1;
            next.enable_drs_sgsr  = 1;
        } else {
            next.level            = DW8_THERM_LEVEL_ELEVATED;
            next.enable_fdm_32x32 = 1;
            next.enable_drs_sgsr  = 0;
        }
    } else {
        int bat_cool  = bat_valid  && (snap->battery_temp_c <= (DW8_THERM_WARN_BATTERY_C - 0.8f));
        int skin_cool = skin_valid && (snap->skin_max_c     <= (DW8_THERM_WARN_SKIN_C - 1.0f));
        int pwr_cool  = (snap->power_w <= (DW8_POWER_LIMIT_WATTS - 0.5f));
        int below_recover = (bat_valid || skin_valid) &&
                            (!bat_valid || bat_cool) &&
                            (!skin_valid || skin_cool) &&
                            pwr_cool &&
                            (at_status < 2);
        if (g_gov_state.level == DW8_THERM_LEVEL_NORMAL) {
            next.level                   = DW8_THERM_LEVEL_NORMAL;
            next.prefer_power_efficiency = base_pe;
            next.enable_fdm_32x32        = 0;
            next.enable_drs_sgsr         = 0;
        } else if (below_recover) {
            g_cooldown_streak++;
            if (g_cooldown_streak >= 2) {
                next.level                   = DW8_THERM_LEVEL_NORMAL;
                next.prefer_power_efficiency = base_pe;
                next.enable_fdm_32x32        = 0;
                next.enable_drs_sgsr         = 0;
                g_cooldown_streak            = 0;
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
        g_latest.battery_temp_c  = -1.0f;
        g_latest.skin_front_c    = -1.0f;
        g_latest.skin_back_c     = -1.0f;
        g_latest.skin_user_c     = -1.0f;
        g_latest.skin_max_c      = -1.0f;
        g_latest.soc_ap_c        = -1.0f;
        g_latest.cpu_prime_max_c = -1.0f;
        g_latest.gpu_max_c       = -1.0f;
        g_latest.telemetry_valid = 0;
        g_latest.telemetry_source = DW8_TEL_SRC_DEGRADED;
        snprintf(g_latest.gpu_model, sizeof(g_latest.gpu_model), "Adreno840v2");
        snprintf(g_latest.battery_status, sizeof(g_latest.battery_status), "Unknown");
        g_android_bat_valid = 0;
        g_android_bat_temp_c = -1.0f;
        g_android_bat_charging = 0;
        g_android_bat_bypass = 0;
        g_gov_state.prefer_power_efficiency = base_pe_for_power_mode_locked();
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
    if (g_athermal_mgr && g_pfn_athermal_release) {
        g_pfn_athermal_release(g_athermal_mgr);
    }
    g_athermal_mgr = NULL;
    g_pfn_athermal_release = NULL;
    g_pfn_athermal_get_status = NULL;
    g_athermal_available = 0;
    g_athermal_probed = 0;
    g_athermal_status = -1;
    g_athermal_dl = NULL;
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
    snap.battery_temp_c = ok_bat ? bat_c : -1.0f;

    /* Skin temperatures: tz60 (front), tz61 (back), tz65 (user) */
    int ok_f = 0, ok_b = 0, ok_u = 0;
    snap.skin_front_c = read_tz_celsius(60, &ok_f);
    snap.skin_back_c  = read_tz_celsius(61, &ok_b);
    snap.skin_user_c  = read_tz_celsius(65, &ok_u);
    int any_skin = 0;
    float smax = -1.0f;
    if (ok_f && (!any_skin || snap.skin_front_c > smax)) { smax = snap.skin_front_c; any_skin = 1; }
    if (ok_b && (!any_skin || snap.skin_back_c  > smax)) { smax = snap.skin_back_c;  any_skin = 1; }
    if (ok_u && (!any_skin || snap.skin_user_c  > smax)) { smax = snap.skin_user_c;  any_skin = 1; }
    snap.skin_max_c = any_skin ? smax : -1.0f;

    /* SoC / Prime CPU / GPU thermal zones (skip non-temp zones like tz59/tz74/bcl) */
    int ok_ap = 0;
    snap.soc_ap_c        = read_tz_celsius(81, &ok_ap);
    snap.cpu_prime_max_c = read_max_tz_range(24, 27, ok_ap ? snap.soc_ap_c : -1.0f);
    snap.gpu_max_c       = read_max_tz_range(36, 46, ok_ap ? snap.soc_ap_c : -1.0f);

    int any_sysfs_temp = (ok_bat || any_skin || ok_ap ||
                          snap.cpu_prime_max_c >= 0.0f || snap.gpu_max_c >= 0.0f);
    if (any_sysfs_temp) {
        snap.telemetry_valid  = 1;
        snap.telemetry_source = snap.simulated ? DW8_TEL_SRC_SIM : DW8_TEL_SRC_SYSFS;
    } else {
        pthread_mutex_lock(&g_tel_mtx);
        int ab_valid = g_android_bat_valid;
        float ab_temp = g_android_bat_temp_c;
        int ab_chg = g_android_bat_charging;
        int ab_bypass = g_android_bat_bypass;
        pthread_mutex_unlock(&g_tel_mtx);
        if (ab_valid) {
            snap.battery_temp_c   = ab_temp;
            snap.bypass_charging  = ab_bypass;
            snprintf(snap.battery_status, sizeof(snap.battery_status), "%s",
                     ab_bypass ? "Not charging" : (ab_chg ? "Charging" : "Discharging"));
            snap.telemetry_valid  = 1;
            snap.telemetry_source = DW8_TEL_SRC_ANDROID_API;
        } else {
            snap.telemetry_valid  = 0;
            snap.telemetry_source = DW8_TEL_SRC_DEGRADED;
        }
    }

    /* Device power & bypass charging via /sys/class/power_supply/battery/ */
    int64_t volt_uv = 0, curr_ua = 0, pwr_uw = 0;
    int has_volt = (read_direct_sysfs_i64("/sys/class/power_supply/battery/voltage_now", &volt_uv) == 0);
    int has_curr = (read_direct_sysfs_i64("/sys/class/power_supply/battery/current_now", &curr_ua) == 0);
    int has_pwr  = (read_direct_sysfs_i64("/sys/class/power_supply/battery/power_now",   &pwr_uw)  == 0);
    if (read_direct_sysfs_str("/sys/class/power_supply/battery/status",
                              snap.battery_status, sizeof(snap.battery_status)) == 0) {
        snap.bypass_charging = (strcasecmp(snap.battery_status, "Not charging") == 0) ? 1 : 0;
    } else if (snap.telemetry_source != DW8_TEL_SRC_ANDROID_API) {
        snprintf(snap.battery_status, sizeof(snap.battery_status), "Unknown");
        snap.bypass_charging = 0;
    }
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
    (void)probe_athermal_locked();
    snap.sample_count = g_latest.sample_count + 1ull;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    const int det_frozen = (dw8_det_is_enabled && dw8_det_is_enabled()) ? 1 : 0;
    if (det_frozen) {
        /* RT-C05: Freeze dynamic thermal/power governor tier switching under DW8_DETERMINISTIC=1 */
        new_gov     = g_gov_state;
        gov_changed = 0;
    } else
#endif
    {
        new_gov = evaluate_governor_locked(&snap);
        gov_changed = (memcmp(&new_gov, &g_gov_state, sizeof(new_gov)) != 0) || (snap.sample_count == 1ull);
        g_gov_state = new_gov;
    }
    snap.governor = new_gov;
    g_latest = snap;
    cb = g_gov_cb;
    cb_user = g_gov_user;
    int should_log_tel = 0;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (!det_frozen)
#endif
    {
        if (g_last_tel_log_ns == 0ull ||
            (snap.timestamp_ns > g_last_tel_log_ns && (snap.timestamp_ns - g_last_tel_log_ns) >= 1000000000ull)) {
            g_last_tel_log_ns = snap.timestamp_ns;
            should_log_tel = 1;
        }
    }
    pthread_mutex_unlock(&g_tel_mtx);

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (!det_frozen)
#endif
    {
        dw8_sched_set_gpu_busy_pct(snap.gpu_busy_pct);
        dw8_sched_set_prefer_power_efficiency(new_gov.prefer_power_efficiency);
    }

    if (should_log_tel) {
        const char *lvl = "NORMAL";
        if (!snap.telemetry_valid || snap.telemetry_source == DW8_TEL_SRC_DEGRADED) {
            lvl = "DEGRADED/UNKNOWN";
        } else if (new_gov.level == DW8_THERM_LEVEL_ELEVATED) {
            lvl = "ELEVATED";
        } else if (new_gov.level == DW8_THERM_LEVEL_CRITICAL) {
            lvl = "CRITICAL";
        }
        const char *src_name = dw8_telemetry_source_name(snap.telemetry_source);
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "DW8Telemetry",
                            "src=%s Pwr=%.2fW power_w=%.2f Bat=%.1fC bat_c=%.1f Skin=%.1fC skin_c=%.1f SoC=%.1fC gpu=%s busy=%d%% (%s) gov=%s pe=%d fdm=%d drs=%d",
                            src_name, snap.power_w, snap.power_w,
                            snap.battery_temp_c, snap.battery_temp_c,
                            snap.skin_max_c, snap.skin_max_c,
                            snap.soc_ap_c, snap.gpu_model, snap.gpu_busy_pct,
                            snap.bypass_charging ? "Bypass" : snap.battery_status,
                            lvl, new_gov.prefer_power_efficiency,
                            new_gov.enable_fdm_32x32, new_gov.enable_drs_sgsr);
#else
        if (snap.simulated) {
            fprintf(stderr,
                    "[DW8Telemetry] src=%s Pwr=%.2fW power_w=%.2f Bat=%.1fC bat_c=%.1f Skin=%.1fC skin_c=%.1f SoC=%.1fC gpu=%s busy=%d%% (%s) gov=%s pe=%d fdm=%d drs=%d\n",
                    src_name, snap.power_w, snap.power_w,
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
    if (!snap->telemetry_valid || snap->telemetry_source == DW8_TEL_SRC_DEGRADED) {
        lvl = "DEGRADED/UNKNOWN";
    } else if (snap->governor.level == DW8_THERM_LEVEL_ELEVATED) {
        lvl = "ELEVATED";
    } else if (snap->governor.level == DW8_THERM_LEVEL_CRITICAL) {
        lvl = "CRITICAL";
    }
    snprintf(out_buf, cap,
             "Src=%s | Pwr=%.2fW (%s) | Bat=%.1fC Skin=%.1fC SoC=%.1fC | %s %d%% | Gov=%s (pe=%d fdm=%d drs=%d)",
             dw8_telemetry_source_name(snap->telemetry_source),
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
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled()) {
        /* RT-C05: Freeze 250ms background polling thread under DW8_DETERMINISTIC=1 */
        return 0;
    }
#endif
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
