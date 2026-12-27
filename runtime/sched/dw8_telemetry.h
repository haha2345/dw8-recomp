/*
 * runtime/sched/dw8_telemetry.h
 *
 * Exact Lenovo Legion Y700 Gen 5 (TB323FU) power, thermal & KGSL telemetry
 * poller and thermal governor (CPU 0 background thread, 200-500 ms cadence).
 *
 * Uses direct sysfs paths verified in y700_extra_dump/sys/thermal_power_kgsl.txt
 * (never readdir's power_supply/usb, power_supply/wireless, or kgsl-3d0/).
 */
#ifndef DW8_TELEMETRY_H
#define DW8_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Y700 Gen 5 hard thermal & sustained power limits (SPEC §1 / §4.5.3) */
#define DW8_THERM_LIMIT_BATTERY_C      36.0f
#define DW8_THERM_LIMIT_SKIN_C         40.0f
#define DW8_POWER_LIMIT_WATTS           7.0f

/* Governor action thresholds */
#define DW8_THERM_WARN_BATTERY_C       35.0f
#define DW8_THERM_WARN_SKIN_C          38.5f
#define DW8_THERM_CRIT_BATTERY_C       35.8f
#define DW8_THERM_CRIT_SKIN_C          39.5f

#define DW8_TELEMETRY_DEFAULT_POLL_MS  250u
#define DW8_TELEMETRY_MIN_POLL_MS      200u
#define DW8_TELEMETRY_MAX_POLL_MS      500u

typedef enum {
    DW8_THERM_LEVEL_NORMAL = 0,
    DW8_THERM_LEVEL_ELEVATED,
    DW8_THERM_LEVEL_CRITICAL
} dw8_therm_level_t;

typedef enum {
    DW8_POWER_MODE_BALANCED = 0, /* Auto ADPF / Balanced (120Hz 2:1) */
    DW8_POWER_MODE_ECO      = 1, /* Eco (60Hz, pe=1) */
    DW8_POWER_MODE_TURBO    = 2  /* Turbo (120Hz 2:1, pe=0 while NORMAL) */
} dw8_power_mode_t;

typedef enum {
    DW8_TEL_SRC_SIM = 0,
    DW8_TEL_SRC_SYSFS = 1,
    DW8_TEL_SRC_ANDROID_API = 2,
    DW8_TEL_SRC_DEGRADED = 3
} dw8_telemetry_source_t;

typedef struct {
    int   prefer_power_efficiency;
    int   enable_fdm_32x32;
    int   enable_drs_sgsr;
    dw8_therm_level_t level;
} dw8_governor_action_t;

typedef struct {
    uint64_t timestamp_ns;
    uint64_t sample_count;

    float    battery_temp_c;
    float    skin_front_c;
    float    skin_back_c;
    float    skin_user_c;
    float    skin_max_c;
    float    soc_ap_c;
    float    cpu_prime_max_c;
    float    gpu_max_c;

    float    voltage_v;
    float    current_ma;
    float    power_w;
    int      bypass_charging;
    char     battery_status[32];

    char     gpu_model[32];
    int      gpu_busy_pct;
    uint64_t kgsl_busy_us;
    uint64_t kgsl_total_us;

    int      simulated;
    int      telemetry_valid;
    dw8_telemetry_source_t telemetry_source;
    dw8_governor_action_t governor;
} dw8_telemetry_snapshot_t;

typedef void (*dw8_telemetry_governor_cb_t)(const dw8_governor_action_t *action,
                                            const dw8_telemetry_snapshot_t *snap,
                                            void *user);

int  dw8_telemetry_init(void);
void dw8_telemetry_shutdown(void);

int  dw8_telemetry_start_poller(uint32_t interval_ms);
void dw8_telemetry_stop_poller(void);

int  dw8_telemetry_poll_once(dw8_telemetry_snapshot_t *out_snap);
void dw8_telemetry_get_latest(dw8_telemetry_snapshot_t *out_snap);
void dw8_telemetry_get_governor_state(dw8_governor_action_t *out_action);

void dw8_telemetry_register_governor_cb(dw8_telemetry_governor_cb_t cb, void *user);
void dw8_telemetry_format_summary(const dw8_telemetry_snapshot_t *snap, char *out_buf, size_t cap);

void dw8_telemetry_push_android_battery(int temp_decideg_c, int is_charging, int is_bypass);
const char *dw8_telemetry_source_name(dw8_telemetry_source_t src);

/* M2.7 explicit user power mode (0=Balanced, 1=Eco, 2=Turbo), AThermal dlsym, D-13 DRS */
void dw8_telemetry_set_power_mode(int mode);
int  dw8_telemetry_get_power_mode(void);
int  dw8_telemetry_probe_athermal(void);
int  dw8_telemetry_get_athermal_status(void);
int  dw8_telemetry_athermal_is_available(void);
int  dw8_telemetry_compute_d13_drs_level(int power_mode, int is_bypass, int is_charging);
int  dw8_telemetry_get_recommended_drs_level(void);

/* Test seam for validating sysfs EACCES degradation without root chmod issues */
void dw8_telemetry_set_force_eacces_for_test(int enable);
void dw8_telemetry_reset_eacces_warn_for_test(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_TELEMETRY_H */
